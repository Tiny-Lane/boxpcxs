#pragma once

#include "scarlett_command_recording.h"
#include "memory/scarlett_mapped_identity.h"
#include "memory/scarlett_resource_pool_core.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

namespace pc_compat {

// ---------------------------------------------------------------------------
// In-place / existing-heap capability & diagnostic types
// (ID3D12Device13::OpenExistingHeapFromAddress1,
//  ID3D12Device3::OpenExistingHeapFromAddress,
//  ID3D12Device3::OpenExistingHeapFromFileMapping).
//
// All D3D12 interfaces are resolved dynamically via COM QueryInterface with
// zero static d3d12.lib imports.
// ---------------------------------------------------------------------------

enum class ScarlettInPlaceHeapMode : uint8_t {
    Auto = 0,
    ForceOn = 1,
    Disabled = 2
};

enum class ScarlettInPlaceHeapSource : uint8_t {
    None = 0,
    Address1 = 1,
    Address = 2,
    FileMapping = 3
};

enum class ScarlettInPlaceHeapFailureReason : uint8_t {
    None = 0,
    InvalidArgument,
    AlreadyOpen,
    ModeDisabled,
    AlignmentRequired,
    SizeOutOfRange,
    CpuSpanNotCommitted,
    SectionNotCommitted,
    CpuPagesNotReadable,
    CpuPagesNotWritable,
    CpuReadbackUnsafeWriteCombined,
    HardwareUnsupported,
    InterfaceUnavailable,
    SubrangeRequiresAddress1,
    HandleDuplicateFailed,
    OpenHeapFailed,
    PlacedBufferUavUnsupported,
    PlacedBufferCreateFailed,
    ProbeAllocationFailed,
    UnsupportedResourceDesc,
    UnsupportedResourceFlags,
    StaticGraphicsDisabled,
    StaticGraphicsPolicyRejected,
    StaticGraphicsViewUnavailable,
    AllocationFailed,
    PrivateDataAttachFailed,
    FinalizeFailed,
    Unknown,
    Count
};

inline constexpr bool IsScarlettInPlaceHardwareUnsupportedReason(
    ScarlettInPlaceHeapFailureReason reason) noexcept
{
    switch (reason) {
    case ScarlettInPlaceHeapFailureReason::HardwareUnsupported:
    case ScarlettInPlaceHeapFailureReason::InterfaceUnavailable:
    case ScarlettInPlaceHeapFailureReason::SubrangeRequiresAddress1:
    case ScarlettInPlaceHeapFailureReason::PlacedBufferUavUnsupported:
        return true;
    default:
        return false;
    }
}

inline constexpr const char* ScarlettInPlaceHeapFailureReasonName(
    ScarlettInPlaceHeapFailureReason reason) noexcept
{
    switch (reason) {
    case ScarlettInPlaceHeapFailureReason::None: return "none";
    case ScarlettInPlaceHeapFailureReason::InvalidArgument: return "invalid_arg";
    case ScarlettInPlaceHeapFailureReason::AlreadyOpen: return "already_open";
    case ScarlettInPlaceHeapFailureReason::ModeDisabled: return "mode_disabled";
    case ScarlettInPlaceHeapFailureReason::AlignmentRequired: return "alignment_required";
    case ScarlettInPlaceHeapFailureReason::SizeOutOfRange: return "size_out_of_range";
    case ScarlettInPlaceHeapFailureReason::CpuSpanNotCommitted: return "cpu_span_not_committed";
    case ScarlettInPlaceHeapFailureReason::SectionNotCommitted: return "section_not_committed";
    case ScarlettInPlaceHeapFailureReason::CpuPagesNotReadable: return "cpu_pages_not_readable";
    case ScarlettInPlaceHeapFailureReason::CpuPagesNotWritable: return "cpu_pages_not_writable";
    case ScarlettInPlaceHeapFailureReason::CpuReadbackUnsafeWriteCombined: return "cpu_readback_unsafe_wc";
    case ScarlettInPlaceHeapFailureReason::HardwareUnsupported: return "hardware_unsupported";
    case ScarlettInPlaceHeapFailureReason::InterfaceUnavailable: return "interface_unavailable";
    case ScarlettInPlaceHeapFailureReason::SubrangeRequiresAddress1: return "subrange_requires_address1";
    case ScarlettInPlaceHeapFailureReason::HandleDuplicateFailed: return "handle_duplicate_failed";
    case ScarlettInPlaceHeapFailureReason::OpenHeapFailed: return "open_heap_failed";
    case ScarlettInPlaceHeapFailureReason::PlacedBufferUavUnsupported: return "placed_buffer_uav_unsupported";
    case ScarlettInPlaceHeapFailureReason::PlacedBufferCreateFailed: return "placed_buffer_create_failed";
    case ScarlettInPlaceHeapFailureReason::ProbeAllocationFailed: return "probe_allocation_failed";
    case ScarlettInPlaceHeapFailureReason::UnsupportedResourceDesc: return "unsupported_resource_desc";
    case ScarlettInPlaceHeapFailureReason::UnsupportedResourceFlags: return "unsupported_resource_flags";
    case ScarlettInPlaceHeapFailureReason::StaticGraphicsDisabled: return "static_graphics_disabled";
    case ScarlettInPlaceHeapFailureReason::StaticGraphicsPolicyRejected: return "static_graphics_policy_rejected";
    case ScarlettInPlaceHeapFailureReason::StaticGraphicsViewUnavailable: return "static_graphics_view_unavailable";
    case ScarlettInPlaceHeapFailureReason::AllocationFailed: return "allocation_failed";
    case ScarlettInPlaceHeapFailureReason::PrivateDataAttachFailed: return "private_data_attach_failed";
    case ScarlettInPlaceHeapFailureReason::FinalizeFailed: return "finalize_failed";
    case ScarlettInPlaceHeapFailureReason::Unknown:
    case ScarlettInPlaceHeapFailureReason::Count:
    default:
        return "unknown";
    }
}

inline constexpr const char* ScarlettInPlaceHeapSourceName(
    ScarlettInPlaceHeapSource source) noexcept
{
    switch (source) {
    case ScarlettInPlaceHeapSource::None: return "none";
    case ScarlettInPlaceHeapSource::Address1: return "address1";
    case ScarlettInPlaceHeapSource::Address: return "address";
    case ScarlettInPlaceHeapSource::FileMapping: return "file_mapping";
    default: return "unknown";
    }
}

inline constexpr const char* ScarlettInPlaceHeapCpuPagePropertyName(
    D3D12_CPU_PAGE_PROPERTY prop) noexcept
{
    switch (prop) {
    case D3D12_CPU_PAGE_PROPERTY_UNKNOWN: return "unknown";
    case D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE: return "not_available";
    case D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE: return "write_combine";
    case D3D12_CPU_PAGE_PROPERTY_WRITE_BACK: return "write_back";
    default: return "other";
    }
}

struct ScarlettInPlaceHeapPathProbe {
    bool attempted = false;
    bool heapOpened = false;
    bool supported = false;
    bool placedBufferUavSupported = false;
    bool isWriteCombined = false;
    bool cpuReadbackSafe = false;
    D3D12_CPU_PAGE_PROPERTY cpuPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    D3D12_MEMORY_POOL memoryPool = D3D12_MEMORY_POOL_UNKNOWN;
    D3D12_HEAP_FLAGS heapFlags = D3D12_HEAP_FLAG_NONE;
    HRESULT openHr = E_NOTIMPL;
    HRESULT bufferHr = E_NOTIMPL;
    HRESULT uavHr = E_NOTIMPL;
    ScarlettInPlaceHeapFailureReason failureReason = ScarlettInPlaceHeapFailureReason::None;
};

struct ScarlettInPlaceHeapOpenDiagnostics {
    ScarlettInPlaceHeapSource source = ScarlettInPlaceHeapSource::None;
    ScarlettInPlaceHeapFailureReason failureReason = ScarlettInPlaceHeapFailureReason::None;
    HRESULT hr = S_OK;
    HRESULT openHr = E_NOTIMPL;
    HRESULT bufferHr = E_NOTIMPL;
    HRESULT uavHr = E_NOTIMPL;
    D3D12_CPU_PAGE_PROPERTY cpuPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    D3D12_MEMORY_POOL memoryPool = D3D12_MEMORY_POOL_UNKNOWN;
    D3D12_HEAP_FLAGS heapFlags = D3D12_HEAP_FLAG_NONE;
    bool cpuPagesWriteCombined = false;
    bool heapIsWriteCombined = false;
    bool cpuReadbackSafe = false;
    bool uavRequested = false;
    bool uavRequired = false;
    bool hasUav = false;

    [[nodiscard]] bool Succeeded() const noexcept
    {
        return SUCCEEDED(hr) && failureReason == ScarlettInPlaceHeapFailureReason::None;
    }

    [[nodiscard]] bool IsHardwareUnsupported() const noexcept
    {
        return IsScarlettInPlaceHardwareUnsupportedReason(failureReason);
    }
};

namespace scarlett_inplace_detail {

inline constexpr SIZE_T kInPlacePageBytes = 0x10000u;

inline bool IsPageReadable(DWORD protect) noexcept
{
    return mapped_identity::IsProtectionReadable(protect);
}

inline bool IsPageWritable(DWORD protect) noexcept
{
    return mapped_identity::IsProtectionWritableDirect(protect);
}

inline bool IsPageWriteCombinedOrUncached(DWORD protect) noexcept
{
    return (protect & (PAGE_WRITECOMBINE | PAGE_NOCACHE)) != 0u;
}

inline constexpr bool IsHardwareUnsupportedHr(HRESULT hr) noexcept
{
    return hr == DXGI_ERROR_UNSUPPORTED ||
           hr == E_NOTIMPL ||
           hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
}

inline constexpr ScarlettInPlaceHeapFailureReason ClassifyOpenHeapFailure(HRESULT hr) noexcept
{
    if (hr == E_NOINTERFACE) {
        return ScarlettInPlaceHeapFailureReason::InterfaceUnavailable;
    }
    if (IsHardwareUnsupportedHr(hr)) {
        return ScarlettInPlaceHeapFailureReason::HardwareUnsupported;
    }
    return ScarlettInPlaceHeapFailureReason::OpenHeapFailed;
}

inline HRESULT OpenExistingHeapByAddress1(
    ID3D12Device* device,
    const void* address,
    SIZE_T bytes,
    Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
    ID3D12Device13* knownDevice13 = nullptr) noexcept
{
    outHeap.Reset();
    if (!device || !address || bytes == 0u) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3D12Device13> localDevice13;
    ID3D12Device13* dev13 = knownDevice13;
    if (!dev13) {
        const HRESULT qiHr = device->QueryInterface(IID_PPV_ARGS(localDevice13.GetAddressOf()));
        if (FAILED(qiHr) || !localDevice13) {
            return FAILED(qiHr) ? qiHr : E_NOINTERFACE;
        }
        dev13 = localDevice13.Get();
    }
    const HRESULT hr = dev13->OpenExistingHeapFromAddress1(
        address, bytes, IID_PPV_ARGS(outHeap.GetAddressOf()));
    if (FAILED(hr) || !outHeap) {
        outHeap.Reset();
        return FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
    }
    return S_OK;
}

inline HRESULT OpenExistingHeapByAddress(
    ID3D12Device* device,
    const void* address,
    Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
    ID3D12Device3* knownDevice3 = nullptr) noexcept
{
    outHeap.Reset();
    if (!device || !address) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3D12Device3> localDevice3;
    ID3D12Device3* dev3 = knownDevice3;
    if (!dev3) {
        const HRESULT qiHr = device->QueryInterface(IID_PPV_ARGS(localDevice3.GetAddressOf()));
        if (FAILED(qiHr) || !localDevice3) {
            return FAILED(qiHr) ? qiHr : E_NOINTERFACE;
        }
        dev3 = localDevice3.Get();
    }
    const HRESULT hr = dev3->OpenExistingHeapFromAddress(
        address, IID_PPV_ARGS(outHeap.GetAddressOf()));
    if (FAILED(hr) || !outHeap) {
        outHeap.Reset();
        return FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
    }
    return S_OK;
}

inline HRESULT OpenExistingHeapByFileMapping(
    ID3D12Device* device,
    HANDLE fileMappingHandle,
    Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
    ID3D12Device3* knownDevice3 = nullptr) noexcept
{
    outHeap.Reset();
    if (!device || !fileMappingHandle || fileMappingHandle == INVALID_HANDLE_VALUE) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3D12Device3> localDevice3;
    ID3D12Device3* dev3 = knownDevice3;
    if (!dev3) {
        const HRESULT qiHr = device->QueryInterface(IID_PPV_ARGS(localDevice3.GetAddressOf()));
        if (FAILED(qiHr) || !localDevice3) {
            return FAILED(qiHr) ? qiHr : E_NOINTERFACE;
        }
        dev3 = localDevice3.Get();
    }
    const HRESULT hr = dev3->OpenExistingHeapFromFileMapping(
        fileMappingHandle, IID_PPV_ARGS(outHeap.GetAddressOf()));
    if (FAILED(hr) || !outHeap) {
        outHeap.Reset();
        return FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
    }
    return S_OK;
}

inline HRESULT TryCreatePlacedBufferOnExistingHeap(
    ID3D12Device* device,
    ID3D12Heap* heap,
    UINT64 widthBytes,
    bool allowUav,
    bool requireUav,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outBuffer,
    bool& outHasUav,
    HRESULT* outUavHr = nullptr,
    HRESULT* outBufferHr = nullptr) noexcept
{
    outBuffer.Reset();
    outHasUav = false;
    if (outUavHr) {
        *outUavHr = E_NOTIMPL;
    }
    if (outBufferHr) {
        *outBufferHr = E_NOTIMPL;
    }
    if (!device || !heap || widthBytes == 0ull) {
        if (outBufferHr) {
            *outBufferHr = E_INVALIDARG;
        }
        return E_INVALIDARG;
    }
    const D3D12_HEAP_DESC heapDesc = heap->GetDesc();
    if (heapDesc.SizeInBytes < widthBytes) {
        if (outBufferHr) {
            *outBufferHr = E_INVALIDARG;
        }
        return E_INVALIDARG;
    }
    if ((heapDesc.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS) != 0) {
        if (outBufferHr) {
            *outBufferHr = DXGI_ERROR_UNSUPPORTED;
        }
        return DXGI_ERROR_UNSUPPORTED;
    }

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = 0ull;
    desc.Width = widthBytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1u;
    desc.SampleDesc.Quality = 0u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    if ((heapDesc.Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER) != 0) {
        desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(desc.Flags) | static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER));
    }

    if (allowUav || requireUav) {
        D3D12_RESOURCE_DESC uavDesc = desc;
        uavDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(uavDesc.Flags) | static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        Microsoft::WRL::ComPtr<ID3D12Resource> uavBuf;
        const HRESULT hrUav = device->CreatePlacedResource(
            heap, 0ull, &uavDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(uavBuf.GetAddressOf()));
        const HRESULT resolvedUavHr = FAILED(hrUav)
            ? hrUav
            : ((uavBuf && uavBuf->GetGPUVirtualAddress() != 0ull) ? S_OK : DXGI_ERROR_UNSUPPORTED);
        if (outUavHr) {
            *outUavHr = resolvedUavHr;
        }
        if (SUCCEEDED(resolvedUavHr)) {
            if (outBufferHr) {
                *outBufferHr = S_OK;
            }
            outBuffer.Swap(uavBuf);
            outHasUav = true;
            return S_OK;
        }
        if (requireUav) {
            if (outBufferHr) {
                *outBufferHr = resolvedUavHr;
            }
            return resolvedUavHr;
        }
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> buf;
    const HRESULT hr = device->CreatePlacedResource(
        heap, 0ull, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(buf.GetAddressOf()));
    const HRESULT resolvedBufHr = FAILED(hr)
        ? hr
        : (!buf ? E_FAIL : ((buf->GetGPUVirtualAddress() == 0ull) ? DXGI_ERROR_UNSUPPORTED : S_OK));
    if (outBufferHr) {
        *outBufferHr = resolvedBufHr;
    }
    if (FAILED(resolvedBufHr)) {
        return resolvedBufHr;
    }
    outBuffer.Swap(buf);
    outHasUav = false;
    return S_OK;
}

inline void PopulateHeapDescDiagnostics(
    const D3D12_HEAP_DESC& heapDesc,
    bool cpuPagesWriteCombined,
    ScarlettInPlaceHeapOpenDiagnostics& diag) noexcept
{
    diag.cpuPageProperty = heapDesc.Properties.CPUPageProperty;
    diag.memoryPool = heapDesc.Properties.MemoryPoolPreference;
    diag.heapFlags = heapDesc.Flags;
    diag.cpuPagesWriteCombined = cpuPagesWriteCombined;
    diag.heapIsWriteCombined =
        cpuPagesWriteCombined ||
        (heapDesc.Properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE);
    diag.cpuReadbackSafe = !diag.heapIsWriteCombined;
}

inline HRESULT OpenAddressHeapForSpan(
    ID3D12Device* device,
    const void* alignedBase,
    SIZE_T alignedBytes,
    bool singleFullAllocation,
    bool tryAddress1,
    bool tryAddress0,
    Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
    ScarlettInPlaceHeapSource& outSource,
    bool& outAttemptedAny) noexcept
{
    outHeap.Reset();
    outSource = ScarlettInPlaceHeapSource::None;
    outAttemptedAny = false;
    HRESULT openHr = E_NOTIMPL;

    // Prefer ID3D12Device13::OpenExistingHeapFromAddress1 because it accepts
    // explicit 64 KiB-aligned sub-ranges inside larger pools.
    if (tryAddress1) {
        outAttemptedAny = true;
        openHr = OpenExistingHeapByAddress1(device, alignedBase, alignedBytes, outHeap);
        if (SUCCEEDED(openHr) && outHeap) {
            outSource = ScarlettInPlaceHeapSource::Address1;
            return S_OK;
        }
    }

    // Fallback to ID3D12Device3::OpenExistingHeapFromAddress when the span
    // matches a full single Win32 allocation.
    if (!outHeap && singleFullAllocation && tryAddress0) {
        outAttemptedAny = true;
        openHr = OpenExistingHeapByAddress(device, alignedBase, outHeap);
        if (SUCCEEDED(openHr) && outHeap) {
            outSource = ScarlettInPlaceHeapSource::Address;
            return S_OK;
        }
    }

    return FAILED(openHr) ? openHr : DXGI_ERROR_UNSUPPORTED;
}

inline HRESULT CreatePlacedBufferWithDiagnostics(
    ID3D12Device* device,
    ID3D12Heap* heap,
    UINT64 bufferWidthBytes,
    bool cpuPagesWriteCombined,
    bool allowUav,
    bool requireUav,
    bool requireCpuReadbackSafe,
    const wchar_t* debugName,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outBuffer,
    ScarlettInPlaceHeapOpenDiagnostics& diag) noexcept
{
    outBuffer.Reset();
    if (!device || !heap || bufferWidthBytes == 0ull) {
        diag.failureReason = ScarlettInPlaceHeapFailureReason::InvalidArgument;
        diag.hr = E_INVALIDARG;
        return E_INVALIDARG;
    }
    const D3D12_HEAP_DESC heapDesc = heap->GetDesc();
    PopulateHeapDescDiagnostics(heapDesc, cpuPagesWriteCombined, diag);
    if (requireCpuReadbackSafe && diag.heapIsWriteCombined) {
        diag.failureReason = ScarlettInPlaceHeapFailureReason::CpuReadbackUnsafeWriteCombined;
        diag.hr = DXGI_ERROR_UNSUPPORTED;
        return DXGI_ERROR_UNSUPPORTED;
    }

    bool hasUav = false;
    HRESULT uavHr = E_NOTIMPL;
    HRESULT bufHr = E_NOTIMPL;
    const HRESULT createHr = TryCreatePlacedBufferOnExistingHeap(
        device, heap, bufferWidthBytes, allowUav, requireUav,
        outBuffer, hasUav, &uavHr, &bufHr);
    diag.uavHr = uavHr;
    diag.bufferHr = bufHr;
    diag.hasUav = hasUav;
    if (FAILED(createHr) || !outBuffer) {
        outBuffer.Reset();
        const HRESULT resolvedHr = FAILED(createHr) ? createHr : DXGI_ERROR_UNSUPPORTED;
        const bool uavWasAttempted =
            requireUav &&
            (heapDesc.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS) == 0 &&
            heapDesc.SizeInBytes >= bufferWidthBytes;
        diag.failureReason =
            (uavWasAttempted && FAILED(uavHr))
                ? ScarlettInPlaceHeapFailureReason::PlacedBufferUavUnsupported
                : ScarlettInPlaceHeapFailureReason::PlacedBufferCreateFailed;
        diag.hr = resolvedHr;
        return resolvedHr;
    }
    if (debugName) {
        static_cast<void>(outBuffer->SetName(debugName));
    }
    diag.failureReason = ScarlettInPlaceHeapFailureReason::None;
    diag.hr = S_OK;
    return S_OK;
}

inline HRESULT ValidateCommittedCpuSpan(
    std::uintptr_t spanBegin,
    SIZE_T spanBytes,
    bool requireMappedType,
    bool requireWritableCpuPages,
    ScarlettInPlaceHeapFailureReason uncommittedReason,
    bool& outSingleFullAllocation,
    bool& outAnyWriteCombinedPage,
    ScarlettInPlaceHeapFailureReason& outFailureReason) noexcept
{
    outSingleFullAllocation = false;
    outAnyWriteCombinedPage = false;
    outFailureReason = ScarlettInPlaceHeapFailureReason::None;
    if (spanBegin == 0u || spanBytes == 0u || spanBytes > (static_cast<SIZE_T>(-1) - spanBegin)) {
        outFailureReason = ScarlettInPlaceHeapFailureReason::InvalidArgument;
        return E_INVALIDARG;
    }
    const std::uintptr_t spanEnd = spanBegin + spanBytes;
    bool firstRegion = true;
    void* firstAllocBase = nullptr;
    for (std::uintptr_t cursor = spanBegin; cursor < spanEnd;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi)) ||
            mbi.State != MEM_COMMIT ||
            (requireMappedType ? (mbi.Type != MEM_MAPPED)
                               : (mbi.Type != MEM_PRIVATE && mbi.Type != MEM_MAPPED))) {
            outFailureReason = uncommittedReason;
            return E_INVALIDARG;
        }
        if (!IsPageReadable(mbi.Protect)) {
            outFailureReason = ScarlettInPlaceHeapFailureReason::CpuPagesNotReadable;
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        if (requireWritableCpuPages && !IsPageWritable(mbi.Protect)) {
            outFailureReason = ScarlettInPlaceHeapFailureReason::CpuPagesNotWritable;
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        if (IsPageWriteCombinedOrUncached(mbi.Protect)) {
            outAnyWriteCombinedPage = true;
        }
        const auto regionBegin = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        if (mbi.RegionSize == 0u ||
            mbi.RegionSize > (static_cast<SIZE_T>(-1) - regionBegin) ||
            regionBegin + mbi.RegionSize <= cursor) {
            outFailureReason = uncommittedReason;
            return E_INVALIDARG;
        }
        if (firstRegion) {
            firstRegion = false;
            firstAllocBase = mbi.AllocationBase;
            outSingleFullAllocation =
                (mbi.AllocationBase == reinterpret_cast<void*>(spanBegin)) &&
                (mbi.BaseAddress == reinterpret_cast<void*>(spanBegin)) &&
                (mbi.RegionSize == spanBytes);
        } else if (mbi.AllocationBase != firstAllocBase) {
            outSingleFullAllocation = false;
        }
        cursor = regionBegin + mbi.RegionSize;
    }
    return S_OK;
}

// Validates that the entire Win32 section behind fileMappingHandle is backed by
// committed pages (rejecting uncommitted or partially committed SEC_RESERVE
// sections cleanly before calling OpenExistingHeapFromFileMapping).
inline HRESULT ValidateCommittedFileMappingSection(
    HANDLE fileMappingHandle,
    SIZE_T minSectionBytes,
    SIZE_T maxSectionBytes,
    SIZE_T requiredCoveredBytes,
    bool requireWritable,
    SIZE_T& outSectionBytes,
    bool& outAnyWriteCombined,
    ScarlettInPlaceHeapFailureReason& outFailureReason) noexcept
{
    outSectionBytes = 0u;
    outAnyWriteCombined = false;
    outFailureReason = ScarlettInPlaceHeapFailureReason::None;

    void* fullView = MapViewOfFile(fileMappingHandle, FILE_MAP_READ, 0u, 0u, 0u);
    if (!fullView) {
        const DWORD err = GetLastError();
        if (err == ERROR_INVALID_HANDLE) {
            outFailureReason = ScarlettInPlaceHeapFailureReason::InvalidArgument;
            return E_INVALIDARG;
        }
        if (err == ERROR_NOT_ENOUGH_MEMORY) {
            outFailureReason = ScarlettInPlaceHeapFailureReason::SizeOutOfRange;
            return DXGI_ERROR_UNSUPPORTED;
        }
        outFailureReason = ScarlettInPlaceHeapFailureReason::CpuPagesNotReadable;
        return HRESULT_FROM_WIN32(err ? err : ERROR_ACCESS_DENIED);
    }

    SIZE_T totalBytes = 0u;
    bool anyWc = false;
    auto cursor = reinterpret_cast<std::uintptr_t>(fullView);
    for (;;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi))) {
            if (totalBytes > 0u) {
                break;
            }
            UnmapViewOfFile(fullView);
            outFailureReason = ScarlettInPlaceHeapFailureReason::SectionNotCommitted;
            return E_INVALIDARG;
        }
        if (mbi.AllocationBase != fullView) {
            break;
        }
        if (mbi.Type != MEM_MAPPED || mbi.State != MEM_COMMIT) {
            UnmapViewOfFile(fullView);
            outFailureReason = ScarlettInPlaceHeapFailureReason::SectionNotCommitted;
            return E_INVALIDARG;
        }
        if (!IsPageReadable(mbi.Protect)) {
            UnmapViewOfFile(fullView);
            outFailureReason = ScarlettInPlaceHeapFailureReason::CpuPagesNotReadable;
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        if (IsPageWriteCombinedOrUncached(mbi.Protect)) {
            anyWc = true;
        }
        const auto regionBegin = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        if (mbi.RegionSize == 0u ||
            mbi.RegionSize > (static_cast<SIZE_T>(-1) - regionBegin) ||
            regionBegin + mbi.RegionSize <= cursor) {
            UnmapViewOfFile(fullView);
            outFailureReason = ScarlettInPlaceHeapFailureReason::SectionNotCommitted;
            return E_INVALIDARG;
        }
        const SIZE_T step = static_cast<SIZE_T>((regionBegin + mbi.RegionSize) - cursor);
        if (step > (static_cast<SIZE_T>(-1) - totalBytes)) {
            UnmapViewOfFile(fullView);
            outFailureReason = ScarlettInPlaceHeapFailureReason::SizeOutOfRange;
            return DXGI_ERROR_UNSUPPORTED;
        }
        totalBytes += step;
        cursor = regionBegin + mbi.RegionSize;
    }
    UnmapViewOfFile(fullView);

    if (totalBytes == 0u || totalBytes < minSectionBytes || totalBytes > maxSectionBytes ||
        (requiredCoveredBytes > 0u && requiredCoveredBytes > totalBytes)) {
        outFailureReason = ScarlettInPlaceHeapFailureReason::SizeOutOfRange;
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (requireWritable) {
        void* rwView = MapViewOfFile(
            fileMappingHandle, FILE_MAP_WRITE, 0u, 0u,
            requiredCoveredBytes > 0u ? requiredCoveredBytes : totalBytes);
        if (!rwView) {
            outFailureReason = ScarlettInPlaceHeapFailureReason::CpuPagesNotWritable;
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        UnmapViewOfFile(rwView);
    }

    outSectionBytes = totalBytes;
    outAnyWriteCombined = anyWc;
    return S_OK;
}

}  // namespace scarlett_inplace_detail

// ---------------------------------------------------------------------------
// Hardware-probed in-place zero-copy heap support
// ---------------------------------------------------------------------------

struct ScarlettInPlaceHeapCapabilities {
    LUID adapterLuid{};
    bool probed = false;
    bool isUma = false;
    bool isCacheCoherentUma = false;
    bool supportsDevice3 = false;
    bool supportsDevice13 = false;
    bool supportsOpenFromAddress1 = false;
    bool supportsOpenFromAddress = false;
    bool supportsOpenFromFileMapping = false;
    bool supportsAddress1PlacedBufferUav = false;
    bool supportsAddress0PlacedBufferUav = false;
    bool supportsFileMappingPlacedBufferUav = false;
    bool supportsPlacedBufferUav = false;
    bool addressHeapIsWriteCombined = false;
    bool fileMappingHeapIsWriteCombined = false;
    HRESULT lastAddress1Hr = E_NOTIMPL;
    HRESULT lastAddress0Hr = E_NOTIMPL;
    HRESULT lastFileMappingHr = E_NOTIMPL;
    ScarlettInPlaceHeapPathProbe address1{};
    ScarlettInPlaceHeapPathProbe address0{};
    ScarlettInPlaceHeapPathProbe fileMapping{};

    [[nodiscard]] bool SupportsAddressZeroCopy() const noexcept
    {
        return supportsOpenFromAddress1 || supportsOpenFromAddress;
    }

    [[nodiscard]] bool SupportsAddressPlacedBufferUav() const noexcept
    {
        if (supportsOpenFromAddress1) {
            return supportsAddress1PlacedBufferUav;
        }
        if (supportsOpenFromAddress) {
            return supportsAddress0PlacedBufferUav;
        }
        return false;
    }

    [[nodiscard]] bool SupportsFileMappingPlacedBufferUav() const noexcept
    {
        return supportsOpenFromFileMapping && supportsFileMappingPlacedBufferUav;
    }
};

struct ScarlettInPlaceHeapTelemetrySnapshot {
    static constexpr size_t kFailureReasonCount =
        static_cast<size_t>(ScarlettInPlaceHeapFailureReason::Count);

    uint64_t inPlaceHeapCreated = 0;
    uint64_t inPlaceHeapBytes = 0;
    uint64_t inPlaceHeapFallback = 0;
    uint64_t inPlaceHeapLiveCount = 0;
    uint64_t inPlaceHeapLiveBytes = 0;
    uint64_t inPlaceHeapPeakBytes = 0;
    uint64_t inPlaceHeapAddress1Count = 0;
    uint64_t inPlaceHeapAddress0Count = 0;
    uint64_t inPlaceHeapFileMappingCount = 0;
    uint64_t inPlaceHeapWriteCombinedCount = 0;
    uint64_t inPlaceHeapReadbackSafeCount = 0;
    uint64_t inPlaceHeapWithUavCount = 0;
    std::array<uint64_t, kFailureReasonCount> fallbackByReason{};
    ScarlettInPlaceHeapFailureReason lastFailureReason = ScarlettInPlaceHeapFailureReason::None;
    HRESULT lastFailureHr = S_OK;

    [[nodiscard]] uint64_t FallbackCount(ScarlettInPlaceHeapFailureReason reason) const noexcept
    {
        const size_t idx = static_cast<size_t>(reason);
        return idx < kFailureReasonCount ? fallbackByReason[idx] : 0ull;
    }
};

class ScarlettInPlaceHeapTelemetry {
public:
    ScarlettInPlaceHeapTelemetry() noexcept
    {
        for (auto& counter : fallbackByReason_) {
            counter.store(0ull, std::memory_order_relaxed);
        }
    }

    static ScarlettInPlaceHeapTelemetry& Instance() noexcept
    {
        static ScarlettInPlaceHeapTelemetry instance;
        return instance;
    }

    void RecordCreated(
        uint64_t bytes,
        ScarlettInPlaceHeapSource source,
        bool isWriteCombined = false,
        bool hasUav = false) noexcept
    {
        inPlaceHeapCreated_.fetch_add(1ull, std::memory_order_relaxed);
        inPlaceHeapBytes_.fetch_add(bytes, std::memory_order_relaxed);
        inPlaceHeapLiveCount_.fetch_add(1ull, std::memory_order_relaxed);
        const uint64_t liveAfter =
            inPlaceHeapLiveBytes_.fetch_add(bytes, std::memory_order_acq_rel) + bytes;
        uint64_t peak = inPlaceHeapPeakBytes_.load(std::memory_order_relaxed);
        while (liveAfter > peak &&
               !inPlaceHeapPeakBytes_.compare_exchange_weak(
                   peak, liveAfter, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        }
        switch (source) {
        case ScarlettInPlaceHeapSource::Address1:
            inPlaceHeapAddress1Count_.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case ScarlettInPlaceHeapSource::Address:
            inPlaceHeapAddress0Count_.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case ScarlettInPlaceHeapSource::FileMapping:
            inPlaceHeapFileMappingCount_.fetch_add(1ull, std::memory_order_relaxed);
            break;
        default:
            break;
        }
        if (isWriteCombined) {
            inPlaceHeapWriteCombinedCount_.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            inPlaceHeapReadbackSafeCount_.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (hasUav) {
            inPlaceHeapWithUavCount_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    void RecordDestroyed(uint64_t bytes) noexcept
    {
        SatSub(inPlaceHeapLiveCount_, 1ull);
        SatSub(inPlaceHeapLiveBytes_, bytes);
    }

    void RecordFallback(
        ScarlettInPlaceHeapFailureReason reason = ScarlettInPlaceHeapFailureReason::Unknown,
        HRESULT hr = E_FAIL) noexcept
    {
        inPlaceHeapFallback_.fetch_add(1ull, std::memory_order_relaxed);
        const size_t idx = static_cast<size_t>(reason);
        if (idx < fallbackByReason_.size()) {
            fallbackByReason_[idx].fetch_add(1ull, std::memory_order_relaxed);
        }
        lastFailureReason_.store(static_cast<uint8_t>(reason), std::memory_order_relaxed);
        lastFailureHr_.store(hr, std::memory_order_relaxed);
    }

    [[nodiscard]] ScarlettInPlaceHeapTelemetrySnapshot Snapshot() const noexcept
    {
        ScarlettInPlaceHeapTelemetrySnapshot snap{};
        snap.inPlaceHeapCreated = inPlaceHeapCreated_.load(std::memory_order_relaxed);
        snap.inPlaceHeapBytes = inPlaceHeapBytes_.load(std::memory_order_relaxed);
        snap.inPlaceHeapFallback = inPlaceHeapFallback_.load(std::memory_order_relaxed);
        snap.inPlaceHeapLiveCount = inPlaceHeapLiveCount_.load(std::memory_order_relaxed);
        snap.inPlaceHeapLiveBytes = inPlaceHeapLiveBytes_.load(std::memory_order_acquire);
        snap.inPlaceHeapPeakBytes = inPlaceHeapPeakBytes_.load(std::memory_order_acquire);
        snap.inPlaceHeapAddress1Count = inPlaceHeapAddress1Count_.load(std::memory_order_relaxed);
        snap.inPlaceHeapAddress0Count = inPlaceHeapAddress0Count_.load(std::memory_order_relaxed);
        snap.inPlaceHeapFileMappingCount = inPlaceHeapFileMappingCount_.load(std::memory_order_relaxed);
        snap.inPlaceHeapWriteCombinedCount = inPlaceHeapWriteCombinedCount_.load(std::memory_order_relaxed);
        snap.inPlaceHeapReadbackSafeCount = inPlaceHeapReadbackSafeCount_.load(std::memory_order_relaxed);
        snap.inPlaceHeapWithUavCount = inPlaceHeapWithUavCount_.load(std::memory_order_relaxed);
        for (size_t i = 0u; i < snap.fallbackByReason.size(); ++i) {
            snap.fallbackByReason[i] = fallbackByReason_[i].load(std::memory_order_relaxed);
        }
        snap.lastFailureReason = static_cast<ScarlettInPlaceHeapFailureReason>(
            lastFailureReason_.load(std::memory_order_relaxed));
        snap.lastFailureHr = lastFailureHr_.load(std::memory_order_relaxed);
        return snap;
    }

private:
    static void SatSub(std::atomic<uint64_t>& counter, uint64_t delta) noexcept
    {
        uint64_t cur = counter.load(std::memory_order_relaxed);
        for (;;) {
            const uint64_t next = (cur > delta) ? (cur - delta) : 0ull;
            if (counter.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    std::atomic<uint64_t> inPlaceHeapCreated_{0ull};
    std::atomic<uint64_t> inPlaceHeapBytes_{0ull};
    std::atomic<uint64_t> inPlaceHeapFallback_{0ull};
    std::atomic<uint64_t> inPlaceHeapLiveCount_{0ull};
    std::atomic<uint64_t> inPlaceHeapLiveBytes_{0ull};
    std::atomic<uint64_t> inPlaceHeapPeakBytes_{0ull};
    std::atomic<uint64_t> inPlaceHeapAddress1Count_{0ull};
    std::atomic<uint64_t> inPlaceHeapAddress0Count_{0ull};
    std::atomic<uint64_t> inPlaceHeapFileMappingCount_{0ull};
    std::atomic<uint64_t> inPlaceHeapWriteCombinedCount_{0ull};
    std::atomic<uint64_t> inPlaceHeapReadbackSafeCount_{0ull};
    std::atomic<uint64_t> inPlaceHeapWithUavCount_{0ull};
    std::array<std::atomic<uint64_t>,
               ScarlettInPlaceHeapTelemetrySnapshot::kFailureReasonCount> fallbackByReason_;
    std::atomic<uint8_t> lastFailureReason_{0u};
    std::atomic<HRESULT> lastFailureHr_{S_OK};
};

namespace scarlett_inplace_detail {

inline std::atomic<uint8_t>& ModeOverrideSlot() noexcept
{
    // 0xFF = unset (read PC_COMPAT_INPLACE_HEAP env var)
    static std::atomic<uint8_t> overrideMode{0xFFu};
    return overrideMode;
}

inline bool EqualsIgnoreCaseAscii(const wchar_t* a, const wchar_t* b) noexcept
{
    if (!a || !b) {
        return false;
    }
    while (*a != L'\0' && *b != L'\0') {
        if (std::towlower(*a) != std::towlower(*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == L'\0' && *b == L'\0';
}

inline ScarlettInPlaceHeapMode ReadModeFromEnvironment() noexcept
{
    wchar_t value[32]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_INPLACE_HEAP", value, 32u);
    if (len == 0u || len >= 32u) {
        return ScarlettInPlaceHeapMode::Auto;
    }
    if (EqualsIgnoreCaseAscii(value, L"0") ||
        EqualsIgnoreCaseAscii(value, L"off") ||
        EqualsIgnoreCaseAscii(value, L"false") ||
        EqualsIgnoreCaseAscii(value, L"disable") ||
        EqualsIgnoreCaseAscii(value, L"disabled")) {
        return ScarlettInPlaceHeapMode::Disabled;
    }
    if (EqualsIgnoreCaseAscii(value, L"1") ||
        EqualsIgnoreCaseAscii(value, L"on") ||
        EqualsIgnoreCaseAscii(value, L"true") ||
        EqualsIgnoreCaseAscii(value, L"force") ||
        EqualsIgnoreCaseAscii(value, L"enable") ||
        EqualsIgnoreCaseAscii(value, L"enabled")) {
        return ScarlettInPlaceHeapMode::ForceOn;
    }
    return ScarlettInPlaceHeapMode::Auto;
}

inline void EvaluateProbedExistingHeap(
    ID3D12Device* device,
    Microsoft::WRL::ComPtr<ID3D12Heap>& heap,
    HRESULT openHr,
    SIZE_T probeBytes,
    ScarlettInPlaceHeapPathProbe& outProbe,
    HRESULT& outLegacyLastHr) noexcept
{
    outProbe.attempted = true;
    outProbe.openHr = openHr;
    outLegacyLastHr = openHr;
    if (FAILED(openHr) || !heap) {
        outProbe.failureReason = ClassifyOpenHeapFailure(openHr);
        heap.Reset();
        return;
    }

    outProbe.heapOpened = true;
    const D3D12_HEAP_DESC hd = heap->GetDesc();
    outProbe.cpuPageProperty = hd.Properties.CPUPageProperty;
    outProbe.memoryPool = hd.Properties.MemoryPoolPreference;
    outProbe.heapFlags = hd.Flags;
    outProbe.isWriteCombined =
        (hd.Properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE);

    Microsoft::WRL::ComPtr<ID3D12Resource> buf;
    bool hasUav = false;
    HRESULT uavHr = E_NOTIMPL;
    HRESULT bufHr = E_NOTIMPL;
    const HRESULT createHr = TryCreatePlacedBufferOnExistingHeap(
        device, heap.Get(), probeBytes, true, false, buf, hasUav, &uavHr, &bufHr);
    outProbe.uavHr = uavHr;
    outProbe.bufferHr = bufHr;
    if (SUCCEEDED(createHr)) {
        outProbe.supported = true;
        outProbe.placedBufferUavSupported = hasUav;
        outProbe.cpuReadbackSafe = !outProbe.isWriteCombined;
        outProbe.failureReason = ScarlettInPlaceHeapFailureReason::None;
    } else {
        outLegacyLastHr = createHr;
        outProbe.failureReason = ScarlettInPlaceHeapFailureReason::PlacedBufferCreateFailed;
    }
    buf.Reset();
    heap.Reset();
}

struct CapabilityCache {
    static constexpr size_t kMaxAdapters = 4u;
    std::mutex mutex;
    std::array<ScarlettInPlaceHeapCapabilities, kMaxAdapters> entries{};
    size_t count = 0u;
};

inline CapabilityCache& GetCapabilityCache() noexcept
{
    static CapabilityCache cache;
    return cache;
}

}  // namespace scarlett_inplace_detail

inline ScarlettInPlaceHeapMode QueryScarlettInPlaceHeapMode() noexcept
{
    const uint8_t overrideVal = scarlett_inplace_detail::ModeOverrideSlot().load(std::memory_order_acquire);
    if (overrideVal <= static_cast<uint8_t>(ScarlettInPlaceHeapMode::Disabled)) {
        return static_cast<ScarlettInPlaceHeapMode>(overrideVal);
    }
    static const ScarlettInPlaceHeapMode envMode = scarlett_inplace_detail::ReadModeFromEnvironment();
    return envMode;
}

inline void SetScarlettInPlaceHeapModeOverride(ScarlettInPlaceHeapMode mode) noexcept
{
    scarlett_inplace_detail::ModeOverrideSlot().store(
        static_cast<uint8_t>(mode), std::memory_order_release);
}

inline void ClearScarlettInPlaceHeapModeOverride() noexcept
{
    scarlett_inplace_detail::ModeOverrideSlot().store(0xFFu, std::memory_order_release);
}

// Probes ID3D12Device13::OpenExistingHeapFromAddress1,
// ID3D12Device3::OpenExistingHeapFromAddress, and
// ID3D12Device3::OpenExistingHeapFromFileMapping on the given adapter and
// caches the result per adapter LUID.
inline ScarlettInPlaceHeapCapabilities ProbeScarlettInPlaceHeapCapabilities(
    ID3D12Device* device,
    bool forceReprobe = false) noexcept
{
    ScarlettInPlaceHeapCapabilities caps{};
    if (!device) {
        return caps;
    }

    const LUID luid = device->GetAdapterLuid();
    auto& cache = scarlett_inplace_detail::GetCapabilityCache();
    if (!forceReprobe) {
        std::lock_guard<std::mutex> lock(cache.mutex);
        for (size_t i = 0u; i < cache.count; ++i) {
            if (cache.entries[i].probed &&
                cache.entries[i].adapterLuid.LowPart == luid.LowPart &&
                cache.entries[i].adapterLuid.HighPart == luid.HighPart) {
                return cache.entries[i];
            }
        }
    }

    caps.adapterLuid = luid;
    caps.probed = true;

    D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch)))) {
        caps.isUma = (arch.UMA != FALSE);
        caps.isCacheCoherentUma = (arch.CacheCoherentUMA != FALSE);
    }

    Microsoft::WRL::ComPtr<ID3D12Device3> device3;
    caps.supportsDevice3 = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(device3.GetAddressOf()))) &&
                           device3 != nullptr;

    Microsoft::WRL::ComPtr<ID3D12Device13> device13;
    caps.supportsDevice13 = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(device13.GetAddressOf()))) &&
                            device13 != nullptr;

    constexpr SIZE_T kProbeBytes = scarlett_inplace_detail::kInPlacePageBytes;
    void* probePage = VirtualAlloc(nullptr, kProbeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (probePage) {
        if (caps.supportsDevice13) {
            Microsoft::WRL::ComPtr<ID3D12Heap> heap;
            const HRESULT hr = scarlett_inplace_detail::OpenExistingHeapByAddress1(
                device, probePage, kProbeBytes, heap, device13.Get());
            scarlett_inplace_detail::EvaluateProbedExistingHeap(
                device, heap, hr, kProbeBytes, caps.address1, caps.lastAddress1Hr);
            if (caps.address1.supported) {
                caps.supportsOpenFromAddress1 = true;
                caps.supportsAddress1PlacedBufferUav = caps.address1.placedBufferUavSupported;
                caps.addressHeapIsWriteCombined = caps.address1.isWriteCombined;
                caps.supportsPlacedBufferUav =
                    caps.supportsPlacedBufferUav || caps.address1.placedBufferUavSupported;
            }
        } else {
            caps.address1.openHr = E_NOINTERFACE;
            caps.address1.failureReason = ScarlettInPlaceHeapFailureReason::InterfaceUnavailable;
        }
        if (caps.supportsDevice3) {
            Microsoft::WRL::ComPtr<ID3D12Heap> heap;
            const HRESULT hr = scarlett_inplace_detail::OpenExistingHeapByAddress(
                device, probePage, heap, device3.Get());
            scarlett_inplace_detail::EvaluateProbedExistingHeap(
                device, heap, hr, kProbeBytes, caps.address0, caps.lastAddress0Hr);
            if (caps.address0.supported) {
                caps.supportsOpenFromAddress = true;
                caps.supportsAddress0PlacedBufferUav = caps.address0.placedBufferUavSupported;
                if (!caps.supportsOpenFromAddress1) {
                    caps.addressHeapIsWriteCombined = caps.address0.isWriteCombined;
                }
                caps.supportsPlacedBufferUav =
                    caps.supportsPlacedBufferUav || caps.address0.placedBufferUavSupported;
            }
        } else {
            caps.address0.openHr = E_NOINTERFACE;
            caps.address0.failureReason = ScarlettInPlaceHeapFailureReason::InterfaceUnavailable;
        }
        VirtualFree(probePage, 0, MEM_RELEASE);
    } else {
        const HRESULT allocHr = HRESULT_FROM_WIN32(GetLastError());
        caps.address1.openHr = caps.supportsDevice13 ? allocHr : E_NOINTERFACE;
        caps.address1.failureReason = caps.supportsDevice13
            ? ScarlettInPlaceHeapFailureReason::ProbeAllocationFailed
            : ScarlettInPlaceHeapFailureReason::InterfaceUnavailable;
        caps.address0.openHr = caps.supportsDevice3 ? allocHr : E_NOINTERFACE;
        caps.address0.failureReason = caps.supportsDevice3
            ? ScarlettInPlaceHeapFailureReason::ProbeAllocationFailed
            : ScarlettInPlaceHeapFailureReason::InterfaceUnavailable;
    }

    if (caps.supportsDevice3) {
        HANDLE probeMapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u,
            static_cast<DWORD>(kProbeBytes), nullptr);
        if (probeMapping) {
            Microsoft::WRL::ComPtr<ID3D12Heap> heap;
            const HRESULT hr = scarlett_inplace_detail::OpenExistingHeapByFileMapping(
                device, probeMapping, heap, device3.Get());
            scarlett_inplace_detail::EvaluateProbedExistingHeap(
                device, heap, hr, kProbeBytes, caps.fileMapping, caps.lastFileMappingHr);
            if (caps.fileMapping.supported) {
                caps.supportsOpenFromFileMapping = true;
                caps.supportsFileMappingPlacedBufferUav = caps.fileMapping.placedBufferUavSupported;
                caps.fileMappingHeapIsWriteCombined = caps.fileMapping.isWriteCombined;
                caps.supportsPlacedBufferUav =
                    caps.supportsPlacedBufferUav || caps.fileMapping.placedBufferUavSupported;
            }
            CloseHandle(probeMapping);
        } else {
            caps.fileMapping.openHr = HRESULT_FROM_WIN32(GetLastError());
            caps.fileMapping.failureReason = ScarlettInPlaceHeapFailureReason::ProbeAllocationFailed;
        }
    } else {
        caps.fileMapping.openHr = E_NOINTERFACE;
        caps.fileMapping.failureReason = ScarlettInPlaceHeapFailureReason::InterfaceUnavailable;
    }

    {
        std::lock_guard<std::mutex> lock(cache.mutex);
        for (size_t i = 0u; i < cache.count; ++i) {
            if (cache.entries[i].adapterLuid.LowPart == luid.LowPart &&
                cache.entries[i].adapterLuid.HighPart == luid.HighPart) {
                cache.entries[i] = caps;
                return caps;
            }
        }
        if (cache.count < scarlett_inplace_detail::CapabilityCache::kMaxAdapters) {
            cache.entries[cache.count++] = caps;
        }
    }
    return caps;
}

// Slot 0x238 (list, titleAddress, DWORD value, 0, 0) uses a CPU-visible
// title-owned Win32 page. The Win32 page remains caller-owned.
// D3D12 maps its backing memory through a separate GPU virtual address.
class ScarlettGpuSharedMemory {
public:
    static constexpr SIZE_T kPageBytes = scarlett_inplace_detail::kInPlacePageBytes;
    static constexpr SIZE_T kMaxNativeSharedHeapBytes = 4u * 1024u * 1024u;
    static constexpr UINT64 kWrite64RingBytes = kPageBytes;

    ~ScarlettGpuSharedMemory() noexcept
    {
        if (write64Ring_ && mappedWrite64Ring_.load(std::memory_order_acquire) != nullptr) {
            if (!pool_core::IsProcessShuttingDown() && pool_core::IsComExclusivelyOwned(write64Ring_.Get())) {
                write64Ring_->Unmap(0u, nullptr);
            }
        }
        mappedWrite64Ring_.store(nullptr, std::memory_order_release);
        pool_core::SafeReleaseComOnTeardown(write64Ring_);
        if (telemetryCreated_ && !pool_core::IsProcessShuttingDown()) {
            ScarlettInPlaceHeapTelemetry::Instance().RecordDestroyed(
                static_cast<uint64_t>(regionBytes_));
            telemetryCreated_ = false;
        }
    }

    // Call once per allocation, with its exact Win32 base. Keep the allocation
    // committed until every submission using it has retired and the last heap
    // and resource references have been released. Serialize setup and teardown.
    HRESULT Open(ID3D12Device* device, void* allocationBase)
    {
        if (!device || !allocationBase) {
            return E_INVALIDARG;
        }
        if (buffer_ || cpuFallback_) {
            return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        }
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(allocationBase, &region, sizeof(region)) ||
            region.AllocationBase != allocationBase) {
            return E_INVALIDARG;
        }
        if (region.Type != MEM_PRIVATE && region.Type != MEM_MAPPED) {
            return E_INVALIDARG;
        }
        const bool isCommitted = region.State == MEM_COMMIT;
        const bool isReservedBase = region.State == MEM_RESERVE;
        if (!isCommitted && !isReservedBase) {
            return E_INVALIDARG;
        }
        if (isCommitted && (region.BaseAddress != allocationBase ||
                            !IsWritableProtection(region.Protect) ||
                            region.RegionSize < sizeof(UINT64))) {
            return E_INVALIDARG;
        }

        Microsoft::WRL::ComPtr<IUnknown> deviceIdentity;
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(deviceIdentity.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }

        nativeDiagnostics_ = {};
        nativeDiagnostics_.hr = DXGI_ERROR_UNSUPPORTED;
        const bool canTryNative = isCommitted && region.RegionSize >= kPageBytes &&
                                  region.RegionSize <= kMaxNativeSharedHeapBytes &&
                                  (region.RegionSize % kPageBytes) == 0;
        if (canTryNative) {
            const ScarlettInPlaceHeapMode mode = QueryScarlettInPlaceHeapMode();
            if (mode == ScarlettInPlaceHeapMode::Disabled) {
                nativeDiagnostics_.failureReason = ScarlettInPlaceHeapFailureReason::ModeDisabled;
                nativeDiagnostics_.hr = DXGI_ERROR_UNSUPPORTED;
            } else {
                ScarlettInPlaceHeapCapabilities caps{};
                bool tryAddress1 = (mode == ScarlettInPlaceHeapMode::ForceOn);
                bool tryAddress0 = (mode == ScarlettInPlaceHeapMode::ForceOn);
                bool allowOpenAttempt = true;
                if (mode == ScarlettInPlaceHeapMode::Auto) {
                    caps = ProbeScarlettInPlaceHeapCapabilities(device);
                    tryAddress1 = caps.supportsOpenFromAddress1;
                    tryAddress0 = caps.supportsOpenFromAddress;
                    if (!caps.SupportsAddressZeroCopy()) {
                        allowOpenAttempt = false;
                        nativeDiagnostics_.openHr =
                            caps.supportsDevice13 ? caps.address1.openHr : caps.address0.openHr;
                        nativeDiagnostics_.bufferHr =
                            caps.supportsDevice13 ? caps.address1.bufferHr : caps.address0.bufferHr;
                        nativeDiagnostics_.failureReason =
                            (!caps.supportsDevice13 && !caps.supportsDevice3)
                                ? ScarlettInPlaceHeapFailureReason::InterfaceUnavailable
                                : ScarlettInPlaceHeapFailureReason::HardwareUnsupported;
                        nativeDiagnostics_.hr = DXGI_ERROR_UNSUPPORTED;
                    }
                }
                if (allowOpenAttempt) {
                    Microsoft::WRL::ComPtr<ID3D12Heap> heap;
                    ScarlettInPlaceHeapSource source = ScarlettInPlaceHeapSource::None;
                    bool attemptedAny = false;
                    const HRESULT openHr = scarlett_inplace_detail::OpenAddressHeapForSpan(
                        device, allocationBase, region.RegionSize, /*singleFullAllocation=*/true,
                        tryAddress1, tryAddress0, heap, source, attemptedAny);
                    nativeDiagnostics_.source = source;
                    nativeDiagnostics_.openHr = openHr;
                    if (SUCCEEDED(openHr) && heap) {
                        const D3D12_HEAP_DESC heapDesc = heap->GetDesc();
                        const bool pageWc =
                            scarlett_inplace_detail::IsPageWriteCombinedOrUncached(region.Protect);
                        if (heapDesc.SizeInBytes == region.RegionSize) {
                            Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
                            const HRESULT bufHr =
                                scarlett_inplace_detail::CreatePlacedBufferWithDiagnostics(
                                    device, heap.Get(), region.RegionSize, pageWc,
                                    /*allowUav=*/false, /*requireUav=*/false,
                                    /*requireCpuReadbackSafe=*/false, L"ScarlettGpuSharedMemory",
                                    buffer, nativeDiagnostics_);
                            if (SUCCEEDED(bufHr) && buffer) {
                                deviceIdentity_.Swap(deviceIdentity);
                                heap_.Swap(heap);
                                buffer_.Swap(buffer);
                                cpuBase_ = reinterpret_cast<std::uintptr_t>(allocationBase);
                                regionBytes_ = region.RegionSize;
                                cpuFallback_ = false;
                                telemetryCreated_ = true;
                                ScarlettInPlaceHeapTelemetry::Instance().RecordCreated(
                                    static_cast<uint64_t>(regionBytes_), source,
                                    nativeDiagnostics_.heapIsWriteCombined,
                                    nativeDiagnostics_.hasUav);
                                return S_OK;
                            }
                        } else {
                            scarlett_inplace_detail::PopulateHeapDescDiagnostics(
                                heapDesc, pageWc, nativeDiagnostics_);
                            nativeDiagnostics_.hr = DXGI_ERROR_UNSUPPORTED;
                            nativeDiagnostics_.failureReason =
                                ScarlettInPlaceHeapFailureReason::SizeOutOfRange;
                        }
                    } else {
                        nativeDiagnostics_.hr = FAILED(openHr) ? openHr : DXGI_ERROR_UNSUPPORTED;
                        nativeDiagnostics_.failureReason = attemptedAny
                            ? scarlett_inplace_detail::ClassifyOpenHeapFailure(openHr)
                            : ScarlettInPlaceHeapFailureReason::HardwareUnsupported;
                    }
                }
            }
        } else if (!isCommitted) {
            nativeDiagnostics_.failureReason = ScarlettInPlaceHeapFailureReason::CpuSpanNotCommitted;
        } else if ((region.RegionSize % kPageBytes) != 0u) {
            nativeDiagnostics_.failureReason = ScarlettInPlaceHeapFailureReason::AlignmentRequired;
        } else {
            nativeDiagnostics_.failureReason = ScarlettInPlaceHeapFailureReason::SizeOutOfRange;
        }

        ScarlettInPlaceHeapTelemetry::Instance().RecordFallback(
            nativeDiagnostics_.failureReason, nativeDiagnostics_.hr);
        deviceIdentity_.Swap(deviceIdentity);
        cpuBase_ = reinterpret_cast<std::uintptr_t>(allocationBase);
        regionBytes_ = isCommitted ? region.RegionSize : 0;
        cpuFallback_ = true;
        return S_OK;
    }

    // Record on the original open list in command order. The buffer enters
    // and leaves this call in COMMON. The caller orders shared-page access
    // across queues and uses the completion fence before CPU consumption or
    // reuse of bytes touched by the GPU.
    HRESULT RecordWrite(ID3D12GraphicsCommandList* list, std::uintptr_t titleAddress, UINT32 value) const
    {
        UINT64 offset;
        std::uintptr_t resolvedCpuAddress = 0;
        const HRESULT validation = ValidateWrite(list, titleAddress, sizeof(value), offset, &resolvedCpuAddress);
        if (FAILED(validation)) {
            return validation;
        }
        if (cpuFallback_) {
            *reinterpret_cast<volatile UINT32*>(resolvedCpuAddress) = value;
            return S_OK;
        }

        Transition(list, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        const HRESULT hr = scarlett_recording::WriteImmediate32(list, buffer_.Get(), offset, value);
        Transition(list, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        return hr;
    }

    // Slot 0x250 writes one aligned QWORD. Store the upload in the current
    // recording's resources before recording the copy. Include each upload
    // in the queue's keepAlive for every submission that executes this list.
    // Drop the recording's references on successful list Reset or destruction.
    HRESULT RecordWrite64(ID3D12GraphicsCommandList* list, std::uintptr_t titleAddress, UINT64 value,
                          std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& recordingUploads) const
    {
        UINT64 offset;
        std::uintptr_t resolvedCpuAddress = 0;
        HRESULT hr = ValidateWrite(list, titleAddress, sizeof(value), offset, &resolvedCpuAddress);
        if (FAILED(hr)) {
            return hr;
        }
        if (cpuFallback_) {
            *reinterpret_cast<volatile UINT64*>(resolvedCpuAddress) = value;
            return S_OK;
        }

        std::byte* ringMapped = nullptr;
        hr = EnsureWrite64Ring(ringMapped);
        if (FAILED(hr)) {
            return hr;
        }
        const UINT64 slotOffset =
            write64RingCursor_.fetch_add(sizeof(UINT64), std::memory_order_relaxed) & (kWrite64RingBytes - 1ull);
        std::memcpy(ringMapped + slotOffset, &value, sizeof(value));
        try {
            recordingUploads.push_back(write64Ring_);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }

        Transition(list, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buffer_.Get(), offset, write64Ring_.Get(), slotOffset, sizeof(value));
        Transition(list, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        return S_OK;
    }

    // Add both references to submission keepAlive alongside the allocator.
    // The bridge must remain alive until the queue retains these references.
    [[nodiscard]] std::array<IUnknown*, 2> SubmissionObjects() const noexcept
    {
        if (cpuFallback_) {
            return {deviceIdentity_.Get(), deviceIdentity_.Get()};
        }
        return {heap_.Get(), buffer_.Get()};
    }

    [[nodiscard]] bool IsCpuFallback() const noexcept { return cpuFallback_; }
    [[nodiscard]] const ScarlettInPlaceHeapOpenDiagnostics& LastNativeDiagnostics() const noexcept
    {
        return nativeDiagnostics_;
    }
    [[nodiscard]] HRESULT LastNativeOpenHr() const noexcept { return nativeDiagnostics_.hr; }
    [[nodiscard]] ScarlettInPlaceHeapFailureReason NativeFailureReason() const noexcept
    {
        return nativeDiagnostics_.failureReason;
    }
    [[nodiscard]] D3D12_CPU_PAGE_PROPERTY HeapCpuPageProperty() const noexcept
    {
        return nativeDiagnostics_.cpuPageProperty;
    }
    [[nodiscard]] D3D12_MEMORY_POOL HeapMemoryPool() const noexcept { return nativeDiagnostics_.memoryPool; }
    [[nodiscard]] bool IsHeapWriteCombined() const noexcept { return nativeDiagnostics_.heapIsWriteCombined; }
    [[nodiscard]] bool IsHeapCpuReadbackSafe() const noexcept { return nativeDiagnostics_.cpuReadbackSafe; }

private:
    static bool IsWritableProtection(DWORD protect) noexcept
    {
        return scarlett_inplace_detail::IsPageWritable(protect);
    }

    static std::uintptr_t ResolveUmaAlias(std::uintptr_t address) noexcept
    {
        return static_cast<std::uintptr_t>(mapped_identity::TranslateAlias(static_cast<UINT64>(address)));
    }

    HRESULT ValidateWrite(ID3D12GraphicsCommandList* list, std::uintptr_t address,
                          UINT64 bytes, UINT64& offset, std::uintptr_t* resolvedCpuAddress = nullptr) const
    {
        if (!list || (!buffer_ && !cpuFallback_) || address < cpuBase_) {
            return E_INVALIDARG;
        }
        offset = address - cpuBase_;
        if (offset % bytes != 0 || !scarlett_recording::detail::IsDirectOrCompute(list->GetType())) {
            return E_INVALIDARG;
        }
        if (!cpuFallback_ && offset > regionBytes_ - bytes) {
            return E_INVALIDARG;
        }
        Microsoft::WRL::ComPtr<IUnknown> listDevice;
        const HRESULT ownerHr = list->GetDevice(IID_PPV_ARGS(listDevice.GetAddressOf()));
        if (FAILED(ownerHr)) {
            return ownerHr;
        }
        if (listDevice.Get() != deviceIdentity_.Get()) {
            return E_INVALIDARG;
        }
        if (!cpuFallback_) {
            return S_OK;
        }
        std::uintptr_t effective = address;
        MEMORY_BASIC_INFORMATION targetRegion{};
        bool ok = VirtualQuery(reinterpret_cast<const void*>(effective), &targetRegion, sizeof(targetRegion)) != 0 &&
                  targetRegion.AllocationBase == reinterpret_cast<const void*>(cpuBase_) &&
                  targetRegion.State == MEM_COMMIT && IsWritableProtection(targetRegion.Protect);
        if (!ok) {
            const std::uintptr_t alias = ResolveUmaAlias(address);
            if (alias != address) {
                effective = alias;
                ok = VirtualQuery(reinterpret_cast<const void*>(effective), &targetRegion, sizeof(targetRegion)) != 0 &&
                     targetRegion.State == MEM_COMMIT && IsWritableProtection(targetRegion.Protect);
            }
        }
        if (!ok || targetRegion.RegionSize < bytes) {
            return E_INVALIDARG;
        }
        const auto targetBase = reinterpret_cast<std::uintptr_t>(targetRegion.BaseAddress);
        if (effective < targetBase || effective - targetBase > targetRegion.RegionSize - bytes) {
            return E_INVALIDARG;
        }
        if (resolvedCpuAddress) {
            *resolvedCpuAddress = effective;
        }
        return S_OK;
    }

    void Transition(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES before,
                    D3D12_RESOURCE_STATES after) const
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {buffer_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        list->ResourceBarrier(1, &barrier);
    }

    HRESULT EnsureWrite64Ring(std::byte*& outMapped) const noexcept
    {
        outMapped = mappedWrite64Ring_.load(std::memory_order_acquire);
        if (outMapped != nullptr) {
            return S_OK;
        }
        std::lock_guard<std::mutex> lock(write64RingMutex_);
        outMapped = mappedWrite64Ring_.load(std::memory_order_relaxed);
        if (outMapped != nullptr) {
            return S_OK;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        HRESULT hr = deviceIdentity_.As(&device);
        if (FAILED(hr) || !device) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                        D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kWrite64RingBytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Microsoft::WRL::ComPtr<ID3D12Resource> ring;
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                             D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ring));
        if (FAILED(hr) || !ring) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0, 0};
        hr = ring->Map(0, &noRead, &mapped);
        if (FAILED(hr) || !mapped) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        write64Ring_.Swap(ring);
        outMapped = static_cast<std::byte*>(mapped);
        mappedWrite64Ring_.store(outMapped, std::memory_order_release);
        return S_OK;
    }

    Microsoft::WRL::ComPtr<IUnknown> deviceIdentity_;
    Microsoft::WRL::ComPtr<ID3D12Heap> heap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer_;
    mutable std::mutex write64RingMutex_;
    mutable Microsoft::WRL::ComPtr<ID3D12Resource> write64Ring_;
    mutable std::atomic<std::byte*> mappedWrite64Ring_{nullptr};
    mutable std::atomic<UINT64> write64RingCursor_{0};
    std::uintptr_t cpuBase_ = 0;
    SIZE_T regionBytes_ = 0;
    bool cpuFallback_ = false;
    bool telemetryCreated_ = false;
    ScarlettInPlaceHeapOpenDiagnostics nativeDiagnostics_{};
};

struct ScarlettInPlaceHeapOpenOptions {
    SIZE_T minHeapBytes = ScarlettGpuSharedMemory::kPageBytes;
    SIZE_T maxHeapBytes = 512u * 1024u * 1024u;
    bool allowUav = false;
    bool requireUav = false;
    bool requireWritableCpuPages = false;
    bool requireCpuReadbackSafe = false;
    bool allowSubrangeRounding = true;
    bool retainMappingHandle = true;
    // When true, caller commits Created/Live telemetry via CommitDeferredTelemetry()
    // after post-open attachments (e.g. SetPrivateDataInterface / leases) succeed.
    bool deferTelemetryCommit = false;
    const wchar_t* debugName = nullptr;
};

// Zero-copy GPU heap wrapping existing committed CPU memory or a Win32 file
// mapping handle. Callers keep SubmissionObjects() alive through queue
// retirement before releasing the heap and any retained section handle.
class ScarlettInPlaceHeap {
public:
    static constexpr SIZE_T kAlignmentBytes = ScarlettGpuSharedMemory::kPageBytes;

    ScarlettInPlaceHeap() noexcept = default;

    ~ScarlettInPlaceHeap() noexcept
    {
        static_cast<void>(ResetAndRelease());
    }

    ScarlettInPlaceHeap(const ScarlettInPlaceHeap&) = delete;
    ScarlettInPlaceHeap& operator=(const ScarlettInPlaceHeap&) = delete;

    HRESULT OpenFromAddress(
        ID3D12Device* device,
        const void* cpuAddress,
        SIZE_T requestedBytes,
        const ScarlettInPlaceHeapOpenOptions& options = {}) noexcept
    {
        if (IsOpen()) {
            return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        }
        ScarlettInPlaceHeapOpenDiagnostics diag{};
        diag.uavRequested = options.allowUav || options.requireUav;
        diag.uavRequired = options.requireUav;
        if (!device || !cpuAddress || requestedBytes == 0u) {
            return FailOpen(diag, ScarlettInPlaceHeapFailureReason::InvalidArgument, E_INVALIDARG);
        }

        const ScarlettInPlaceHeapMode mode = QueryScarlettInPlaceHeapMode();
        if (mode == ScarlettInPlaceHeapMode::Disabled) {
            return FailOpen(diag, ScarlettInPlaceHeapFailureReason::ModeDisabled, DXGI_ERROR_UNSUPPORTED);
        }

        const auto rawBegin = reinterpret_cast<std::uintptr_t>(cpuAddress);
        if (requestedBytes > (static_cast<SIZE_T>(-1) - rawBegin)) {
            return FailOpen(diag, ScarlettInPlaceHeapFailureReason::InvalidArgument, E_INVALIDARG);
        }
        std::uintptr_t alignedBegin = rawBegin;
        SIZE_T alignedBytes = requestedBytes;
        if ((rawBegin % kAlignmentBytes) != 0u || (requestedBytes % kAlignmentBytes) != 0u) {
            if (!options.allowSubrangeRounding) {
                return FailOpen(diag, ScarlettInPlaceHeapFailureReason::AlignmentRequired, E_INVALIDARG);
            }
            alignedBegin = rawBegin & ~(static_cast<std::uintptr_t>(kAlignmentBytes - 1u));
            const std::uintptr_t rawEnd = rawBegin + requestedBytes;
            if (alignedBegin < kAlignmentBytes ||
                rawEnd > (static_cast<std::uintptr_t>(-1) - (kAlignmentBytes - 1u))) {
                return FailOpen(diag, ScarlettInPlaceHeapFailureReason::InvalidArgument, E_INVALIDARG);
            }
            const std::uintptr_t alignedEnd =
                (rawEnd + (kAlignmentBytes - 1u)) & ~(static_cast<std::uintptr_t>(kAlignmentBytes - 1u));
            if (alignedEnd <= alignedBegin) {
                return FailOpen(diag, ScarlettInPlaceHeapFailureReason::InvalidArgument, E_INVALIDARG);
            }
            alignedBytes = static_cast<SIZE_T>(alignedEnd - alignedBegin);
        }
        if (alignedBytes < options.minHeapBytes || alignedBytes > options.maxHeapBytes) {
            return FailOpen(diag, ScarlettInPlaceHeapFailureReason::SizeOutOfRange, DXGI_ERROR_UNSUPPORTED);
        }

        // Walk VirtualQuery over the full aligned span to ensure every page is
        // committed and check write-combined / writability attributes.
        bool singleFullAllocation = false;
        bool anyWriteCombinedPage = false;
        {
            ScarlettInPlaceHeapFailureReason spanFail = ScarlettInPlaceHeapFailureReason::None;
            const HRESULT spanHr = scarlett_inplace_detail::ValidateCommittedCpuSpan(
                alignedBegin, alignedBytes, /*requireMappedType=*/false,
                options.requireWritableCpuPages,
                ScarlettInPlaceHeapFailureReason::CpuSpanNotCommitted,
                singleFullAllocation, anyWriteCombinedPage, spanFail);
            if (FAILED(spanHr)) {
                return FailOpen(diag, spanFail, spanHr);
            }
        }

        diag.cpuPagesWriteCombined = anyWriteCombinedPage;
        if (options.requireCpuReadbackSafe && anyWriteCombinedPage) {
            diag.heapIsWriteCombined = true;
            diag.cpuReadbackSafe = false;
            return FailOpen(
                diag, ScarlettInPlaceHeapFailureReason::CpuReadbackUnsafeWriteCombined,
                DXGI_ERROR_UNSUPPORTED);
        }

        ScarlettInPlaceHeapCapabilities caps{};
        if (mode == ScarlettInPlaceHeapMode::Auto) {
            caps = ProbeScarlettInPlaceHeapCapabilities(device);
            if (!caps.SupportsAddressZeroCopy()) {
                diag.openHr = caps.supportsDevice13 ? caps.address1.openHr : caps.address0.openHr;
                diag.bufferHr = caps.supportsDevice13 ? caps.address1.bufferHr : caps.address0.bufferHr;
                const ScarlettInPlaceHeapFailureReason reason =
                    (!caps.supportsDevice13 && !caps.supportsDevice3)
                        ? ScarlettInPlaceHeapFailureReason::InterfaceUnavailable
                        : ScarlettInPlaceHeapFailureReason::HardwareUnsupported;
                return FailOpen(diag, reason, DXGI_ERROR_UNSUPPORTED);
            }
            if (options.requireCpuReadbackSafe && caps.addressHeapIsWriteCombined) {
                diag.heapIsWriteCombined = true;
                diag.cpuReadbackSafe = false;
                diag.cpuPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
                return FailOpen(
                    diag, ScarlettInPlaceHeapFailureReason::CpuReadbackUnsafeWriteCombined,
                    DXGI_ERROR_UNSUPPORTED);
            }
        }

        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        ScarlettInPlaceHeapSource source = ScarlettInPlaceHeapSource::None;
        bool attemptedAnyOpen = false;
        const bool tryAddress1 =
            (mode == ScarlettInPlaceHeapMode::ForceOn) || caps.supportsOpenFromAddress1;
        const bool tryAddress0 =
            ((mode == ScarlettInPlaceHeapMode::ForceOn) || caps.supportsOpenFromAddress);
        const HRESULT openHr = scarlett_inplace_detail::OpenAddressHeapForSpan(
            device, reinterpret_cast<const void*>(alignedBegin), alignedBytes,
            singleFullAllocation, tryAddress1, tryAddress0, heap, source, attemptedAnyOpen);

        if (!heap) {
            diag.openHr = openHr;
            ScarlettInPlaceHeapFailureReason reason = ScarlettInPlaceHeapFailureReason::HardwareUnsupported;
            if (!attemptedAnyOpen) {
                if (!singleFullAllocation && caps.supportsOpenFromAddress && !caps.supportsOpenFromAddress1) {
                    reason = ScarlettInPlaceHeapFailureReason::SubrangeRequiresAddress1;
                }
            } else {
                reason = scarlett_inplace_detail::ClassifyOpenHeapFailure(openHr);
            }
            return FailOpen(diag, reason, FAILED(openHr) ? openHr : DXGI_ERROR_UNSUPPORTED);
        }

        diag.source = source;
        diag.openHr = openHr;
        return CompleteOpenedHeap(
            device,
            std::move(heap),
            source,
            alignedBytes,
            alignedBytes,
            static_cast<SIZE_T>(rawBegin - alignedBegin),
            anyWriteCombinedPage,
            nullptr,
            options,
            diag);
    }

    HRESULT OpenFromFileMapping(
        ID3D12Device* device,
        HANDLE fileMappingHandle,
        SIZE_T requestedBytes = 0u,
        const void* cpuView = nullptr,
        const ScarlettInPlaceHeapOpenOptions& options = {}) noexcept
    {
        if (IsOpen()) {
            return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        }
        ScarlettInPlaceHeapOpenDiagnostics diag{};
        diag.uavRequested = options.allowUav || options.requireUav;
        diag.uavRequired = options.requireUav;
        if (!device || !fileMappingHandle || fileMappingHandle == INVALID_HANDLE_VALUE) {
            return FailOpen(diag, ScarlettInPlaceHeapFailureReason::InvalidArgument, E_INVALIDARG);
        }

        const ScarlettInPlaceHeapMode mode = QueryScarlettInPlaceHeapMode();
        if (mode == ScarlettInPlaceHeapMode::Disabled) {
            return FailOpen(diag, ScarlettInPlaceHeapFailureReason::ModeDisabled, DXGI_ERROR_UNSUPPORTED);
        }

        SIZE_T alignedRequestedBytes = 0u;
        if (requestedBytes > 0u) {
            if ((requestedBytes % kAlignmentBytes) != 0u) {
                if (!options.allowSubrangeRounding) {
                    return FailOpen(diag, ScarlettInPlaceHeapFailureReason::AlignmentRequired, E_INVALIDARG);
                }
                if (requestedBytes > (static_cast<SIZE_T>(-1) - (kAlignmentBytes - 1u))) {
                    return FailOpen(diag, ScarlettInPlaceHeapFailureReason::SizeOutOfRange, DXGI_ERROR_UNSUPPORTED);
                }
                alignedRequestedBytes =
                    (requestedBytes + (kAlignmentBytes - 1u)) & ~(kAlignmentBytes - 1u);
            } else {
                alignedRequestedBytes = requestedBytes;
            }
            if (alignedRequestedBytes < options.minHeapBytes ||
                alignedRequestedBytes > options.maxHeapBytes) {
                return FailOpen(diag, ScarlettInPlaceHeapFailureReason::SizeOutOfRange, DXGI_ERROR_UNSUPPORTED);
            }
        }

        // Validate full section commitment so uncommitted or partially committed
        // SEC_RESERVE sections fail deterministically before calling into D3D12.
        SIZE_T sectionBytes = 0u;
        bool sectionWriteCombined = false;
        {
            ScarlettInPlaceHeapFailureReason secFail = ScarlettInPlaceHeapFailureReason::None;
            const HRESULT secHr = scarlett_inplace_detail::ValidateCommittedFileMappingSection(
                fileMappingHandle, options.minHeapBytes, options.maxHeapBytes,
                alignedRequestedBytes, options.requireWritableCpuPages,
                sectionBytes, sectionWriteCombined, secFail);
            if (FAILED(secHr)) {
                return FailOpen(diag, secFail, secHr);
            }
        }

        bool viewWriteCombined = sectionWriteCombined;
        if (cpuView) {
            const SIZE_T viewCheckBytes = alignedRequestedBytes > 0u ? alignedRequestedBytes : sectionBytes;
            bool unusedSingleAlloc = false;
            bool cpuViewWc = false;
            ScarlettInPlaceHeapFailureReason viewFail = ScarlettInPlaceHeapFailureReason::None;
            const HRESULT viewHr = scarlett_inplace_detail::ValidateCommittedCpuSpan(
                reinterpret_cast<std::uintptr_t>(cpuView), viewCheckBytes,
                /*requireMappedType=*/true, options.requireWritableCpuPages,
                ScarlettInPlaceHeapFailureReason::SectionNotCommitted,
                unusedSingleAlloc, cpuViewWc, viewFail);
            if (FAILED(viewHr)) {
                return FailOpen(diag, viewFail, viewHr);
            }
            viewWriteCombined = viewWriteCombined || cpuViewWc;
        }
        diag.cpuPagesWriteCombined = viewWriteCombined;
        if (options.requireCpuReadbackSafe && viewWriteCombined) {
            diag.heapIsWriteCombined = true;
            diag.cpuReadbackSafe = false;
            return FailOpen(
                diag, ScarlettInPlaceHeapFailureReason::CpuReadbackUnsafeWriteCombined,
                DXGI_ERROR_UNSUPPORTED);
        }

        if (mode == ScarlettInPlaceHeapMode::Auto) {
            const auto caps = ProbeScarlettInPlaceHeapCapabilities(device);
            if (!caps.supportsOpenFromFileMapping) {
                diag.openHr = caps.fileMapping.openHr;
                diag.bufferHr = caps.fileMapping.bufferHr;
                const ScarlettInPlaceHeapFailureReason reason = caps.supportsDevice3
                    ? ScarlettInPlaceHeapFailureReason::HardwareUnsupported
                    : ScarlettInPlaceHeapFailureReason::InterfaceUnavailable;
                return FailOpen(diag, reason, DXGI_ERROR_UNSUPPORTED);
            }
            if (options.requireCpuReadbackSafe && caps.fileMappingHeapIsWriteCombined) {
                diag.heapIsWriteCombined = true;
                diag.cpuReadbackSafe = false;
                diag.cpuPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
                return FailOpen(
                    diag, ScarlettInPlaceHeapFailureReason::CpuReadbackUnsafeWriteCombined,
                    DXGI_ERROR_UNSUPPORTED);
            }
        }

        Microsoft::WRL::ComPtr<ID3D12Device3> device3;
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(device3.GetAddressOf()));
        if (FAILED(hr) || !device3) {
            const HRESULT qiHr = FAILED(hr) ? hr : E_NOINTERFACE;
            diag.openHr = qiHr;
            return FailOpen(diag, ScarlettInPlaceHeapFailureReason::InterfaceUnavailable, qiHr);
        }

        HANDLE retainedHandle = nullptr;
        if (options.retainMappingHandle) {
            if (!DuplicateHandle(
                    GetCurrentProcess(), fileMappingHandle, GetCurrentProcess(),
                    &retainedHandle, 0u, FALSE, DUPLICATE_SAME_ACCESS)) {
                return FailOpen(
                    diag, ScarlettInPlaceHeapFailureReason::HandleDuplicateFailed,
                    HRESULT_FROM_WIN32(GetLastError()));
            }
        }

        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        hr = scarlett_inplace_detail::OpenExistingHeapByFileMapping(
            device, retainedHandle ? retainedHandle : fileMappingHandle, heap, device3.Get());
        if (FAILED(hr) || !heap) {
            if (retainedHandle) {
                CloseHandle(retainedHandle);
            }
            const HRESULT resolvedHr = FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
            diag.openHr = resolvedHr;
            return FailOpen(diag, scarlett_inplace_detail::ClassifyOpenHeapFailure(resolvedHr), resolvedHr);
        }

        const D3D12_HEAP_DESC heapDesc = heap->GetDesc();
        const SIZE_T heapSize = static_cast<SIZE_T>(heapDesc.SizeInBytes);
        const SIZE_T bufferWidthBytes =
            (alignedRequestedBytes > 0u) ? alignedRequestedBytes : heapSize;
        if (heapDesc.SizeInBytes == 0ull || heapDesc.SizeInBytes > SIZE_MAX ||
            heapSize < options.minHeapBytes || heapSize > options.maxHeapBytes ||
            bufferWidthBytes > heapSize) {
            heap.Reset();
            if (retainedHandle) {
                CloseHandle(retainedHandle);
            }
            diag.openHr = hr;
            return FailOpen(
                diag, ScarlettInPlaceHeapFailureReason::SizeOutOfRange, DXGI_ERROR_UNSUPPORTED);
        }

        diag.source = ScarlettInPlaceHeapSource::FileMapping;
        diag.openHr = hr;
        diag.cpuPagesWriteCombined = viewWriteCombined;
        return CompleteOpenedHeap(
            device,
            std::move(heap),
            ScarlettInPlaceHeapSource::FileMapping,
            heapSize,
            bufferWidthBytes,
            0u,
            viewWriteCombined,
            retainedHandle,
            options,
            diag);
    }

    // Commits deferred Created/Live telemetry after caller-side post-open
    // attachments (e.g. SetPrivateDataInterface and backing leases) succeed.
    void CommitDeferredTelemetry() noexcept
    {
        if (IsOpen() && !telemetryCommitted_) {
            telemetryCommitted_ = true;
            ScarlettInPlaceHeapTelemetry::Instance().RecordCreated(
                static_cast<uint64_t>(heapSizeBytes_), source_,
                lastDiagnostics_.heapIsWriteCombined, lastDiagnostics_.hasUav);
        }
    }

    // Releases the placed resource, in-place heap, and retained file-mapping handle.
    HRESULT ResetAndRelease() noexcept
    {
        const bool wasCommitted = (heap_ != nullptr) && telemetryCommitted_;
        const uint64_t releasedBytes = static_cast<uint64_t>(heapSizeBytes_);

        buffer_.Reset();
        heap_.Reset();
        deviceIdentity_.Reset();
        if (ownedMappingHandle_) {
            CloseHandle(ownedMappingHandle_);
            ownedMappingHandle_ = nullptr;
        }
        source_ = ScarlettInPlaceHeapSource::None;
        heapSizeBytes_ = 0u;
        bufferSizeBytes_ = 0u;
        byteOffsetInHeap_ = 0u;
        telemetryCommitted_ = false;
        lastDiagnostics_ = {};

        if (wasCommitted) {
            ScarlettInPlaceHeapTelemetry::Instance().RecordDestroyed(releasedBytes);
        }
        return S_OK;
    }

    [[nodiscard]] bool IsOpen() const noexcept { return heap_ != nullptr && buffer_ != nullptr; }
    [[nodiscard]] ScarlettInPlaceHeapSource Source() const noexcept { return source_; }
    [[nodiscard]] ID3D12Heap* Heap() const noexcept { return heap_.Get(); }
    [[nodiscard]] ID3D12Resource* Resource() const noexcept { return buffer_.Get(); }
    [[nodiscard]] SIZE_T HeapSizeBytes() const noexcept { return heapSizeBytes_; }
    [[nodiscard]] SIZE_T BufferSizeBytes() const noexcept { return bufferSizeBytes_; }
    [[nodiscard]] SIZE_T ByteOffsetInHeap() const noexcept { return byteOffsetInHeap_; }
    [[nodiscard]] const ScarlettInPlaceHeapOpenDiagnostics& LastDiagnostics() const noexcept
    {
        return lastDiagnostics_;
    }
    [[nodiscard]] bool IsWriteCombined() const noexcept { return lastDiagnostics_.heapIsWriteCombined; }
    [[nodiscard]] bool IsCpuReadbackSafe() const noexcept { return lastDiagnostics_.cpuReadbackSafe; }
    [[nodiscard]] bool HasUav() const noexcept { return lastDiagnostics_.hasUav; }

    [[nodiscard]] std::array<IUnknown*, 2> SubmissionObjects() const noexcept
    {
        return {heap_.Get(), buffer_.Get()};
    }

private:
    HRESULT FailOpen(
        ScarlettInPlaceHeapOpenDiagnostics& diag,
        ScarlettInPlaceHeapFailureReason reason,
        HRESULT hr) noexcept
    {
        diag.failureReason = reason;
        diag.hr = hr;
        lastDiagnostics_ = diag;
        ScarlettInPlaceHeapTelemetry::Instance().RecordFallback(reason, hr);
        return hr;
    }

    HRESULT CompleteOpenedHeap(
        ID3D12Device* device,
        Microsoft::WRL::ComPtr<ID3D12Heap> heap,
        ScarlettInPlaceHeapSource source,
        SIZE_T heapSizeBytes,
        SIZE_T bufferWidthBytes,
        SIZE_T byteOffsetInHeap,
        bool cpuPagesWriteCombined,
        HANDLE ownedMappingHandle,
        const ScarlettInPlaceHeapOpenOptions& options,
        ScarlettInPlaceHeapOpenDiagnostics& diag) noexcept
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        const HRESULT createHr = scarlett_inplace_detail::CreatePlacedBufferWithDiagnostics(
            device, heap.Get(), bufferWidthBytes, cpuPagesWriteCombined,
            options.allowUav, options.requireUav, options.requireCpuReadbackSafe,
            options.debugName, buffer, diag);
        if (FAILED(createHr) || !buffer) {
            heap.Reset();
            if (ownedMappingHandle) {
                CloseHandle(ownedMappingHandle);
            }
            const HRESULT resolvedHr = FAILED(createHr) ? createHr : DXGI_ERROR_UNSUPPORTED;
            const ScarlettInPlaceHeapFailureReason reason =
                (diag.failureReason != ScarlettInPlaceHeapFailureReason::None)
                    ? diag.failureReason
                    : ScarlettInPlaceHeapFailureReason::PlacedBufferCreateFailed;
            return FailOpen(diag, reason, resolvedHr);
        }

        return FinalizeOpen(
            device, std::move(heap), std::move(buffer), source,
            heapSizeBytes, bufferWidthBytes, byteOffsetInHeap, ownedMappingHandle,
            options.deferTelemetryCommit, diag);
    }

    HRESULT FinalizeOpen(
        ID3D12Device* device,
        Microsoft::WRL::ComPtr<ID3D12Heap> heap,
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer,
        ScarlettInPlaceHeapSource source,
        SIZE_T heapSizeBytes,
        SIZE_T bufferSizeBytes,
        SIZE_T byteOffsetInHeap,
        HANDLE ownedMappingHandle,
        bool deferTelemetryCommit,
        ScarlettInPlaceHeapOpenDiagnostics& diag) noexcept
    {
        Microsoft::WRL::ComPtr<IUnknown> identity;
        const HRESULT idHr = device->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()));
        if (FAILED(idHr)) {
            if (ownedMappingHandle) {
                CloseHandle(ownedMappingHandle);
            }
            return FailOpen(diag, ScarlettInPlaceHeapFailureReason::FinalizeFailed, idHr);
        }

        deviceIdentity_.Swap(identity);
        heap_.Swap(heap);
        buffer_.Swap(buffer);
        source_ = source;
        heapSizeBytes_ = heapSizeBytes;
        bufferSizeBytes_ = bufferSizeBytes;
        byteOffsetInHeap_ = byteOffsetInHeap;
        ownedMappingHandle_ = ownedMappingHandle;
        telemetryCommitted_ = !deferTelemetryCommit;
        diag.failureReason = ScarlettInPlaceHeapFailureReason::None;
        diag.hr = S_OK;
        lastDiagnostics_ = diag;
        if (telemetryCommitted_) {
            ScarlettInPlaceHeapTelemetry::Instance().RecordCreated(
                static_cast<uint64_t>(heapSizeBytes_), source_,
                diag.heapIsWriteCombined, diag.hasUav);
        }
        return S_OK;
    }

    Microsoft::WRL::ComPtr<IUnknown> deviceIdentity_;
    Microsoft::WRL::ComPtr<ID3D12Heap> heap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer_;
    HANDLE ownedMappingHandle_ = nullptr;
    ScarlettInPlaceHeapSource source_ = ScarlettInPlaceHeapSource::None;
    SIZE_T heapSizeBytes_ = 0u;
    SIZE_T bufferSizeBytes_ = 0u;
    SIZE_T byteOffsetInHeap_ = 0u;
    bool telemetryCommitted_ = false;
    ScarlettInPlaceHeapOpenDiagnostics lastDiagnostics_{};
};

}  // namespace pc_compat
