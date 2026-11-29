#pragma once

#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include "scarlett_gpu_shared_memory.h"
#include "scarlett_vram_budget.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace pc_compat {

inline constexpr SIZE_T kScarlettAddressPageBytes = 64 * 1024;

// Host-side bounds for a registered CPU view. The owner keeps the allocation
// alive and synchronizes writes and protection changes while it is being read.
struct ScarlettAddressRange {
    UINT_PTR begin{};
    SIZE_T bytes{};
    const void* allocationBase{};
    bool mappedViews{};
};

namespace scarlett_resource_detail {

inline bool IsReadable(DWORD protect) noexcept
{
    if (protect & PAGE_GUARD) {
        return false;
    }
    switch (protect & 0xff) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

inline HRESULT CheckAddressSpan(
    UINT_PTR begin, SIZE_T bytes, bool requireRead, ScarlettAddressRange& range) noexcept
{
    if (!begin || !bytes || bytes > UINTPTR_MAX - begin) {
        return E_INVALIDARG;
    }
    const UINT_PTR end = begin + bytes;
    for (UINT_PTR cursor = begin; cursor < end;) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &region, sizeof(region)) ||
            (region.State != MEM_COMMIT && region.State != MEM_RESERVE)) {
            return E_INVALIDARG;
        }
        if (!range.allocationBase) {
            range.allocationBase = region.AllocationBase;
            // XMemMapPhysicalPages can map each 64 KiB page as a separate
            // section view at the next address in the registered span.
            range.mappedViews = region.Type == MEM_MAPPED;
        }
        if (range.mappedViews ? region.Type != MEM_MAPPED : range.allocationBase != region.AllocationBase) {
            return E_INVALIDARG;
        }
        if (requireRead && (region.State != MEM_COMMIT || !IsReadable(region.Protect))) {
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        const auto regionBegin = reinterpret_cast<UINT_PTR>(region.BaseAddress);
        if (region.RegionSize > UINTPTR_MAX - regionBegin || regionBegin + region.RegionSize <= cursor) {
            return E_INVALIDARG;
        }
        cursor = regionBegin + region.RegionSize;
    }
    return S_OK;
}

inline constexpr D3D12_HEAP_PROPERTIES HeapProperties(D3D12_HEAP_TYPE type) noexcept
{
    return {type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
}

inline constexpr bool IsScarlettDepthStencilFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_D16_UNORM:
        return true;
    default:
        return false;
    }
}

inline constexpr bool IsScarlettTypelessFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC7_TYPELESS:
        return true;
    default:
        return false;
    }
}

inline constexpr bool IsScarlettNonClearableFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_UNKNOWN:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case DXGI_FORMAT_R8G8_B8G8_UNORM:
    case DXGI_FORMAT_G8R8_G8B8_UNORM:
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
    case DXGI_FORMAT_AYUV:
    case DXGI_FORMAT_Y410:
    case DXGI_FORMAT_Y416:
    case DXGI_FORMAT_NV12:
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016:
    case DXGI_FORMAT_420_OPAQUE:
    case DXGI_FORMAT_YUY2:
    case DXGI_FORMAT_Y210:
    case DXGI_FORMAT_Y216:
    case DXGI_FORMAT_NV11:
    case DXGI_FORMAT_AI44:
    case DXGI_FORMAT_IA44:
    case DXGI_FORMAT_P8:
    case DXGI_FORMAT_A8P8:
    case DXGI_FORMAT_P208:
    case DXGI_FORMAT_V208:
    case DXGI_FORMAT_V408:
        return true;
    default:
        return false;
    }
}

inline constexpr DXGI_FORMAT TypelessFamilyForClearFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return DXGI_FORMAT_R32G32B32_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return DXGI_FORMAT_R32G32_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32G8X24_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
        return DXGI_FORMAT_R16G16_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        return DXGI_FORMAT_R8G8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
        return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        return DXGI_FORMAT_R8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

inline constexpr bool IsCastCompatibleClearFormat(
    DXGI_FORMAT resourceFormat, DXGI_FORMAT clearFormat, bool forDepthStencil) noexcept
{
    if (resourceFormat == DXGI_FORMAT_UNKNOWN || clearFormat == DXGI_FORMAT_UNKNOWN ||
        IsScarlettTypelessFormat(clearFormat) || IsScarlettNonClearableFormat(clearFormat)) {
        return false;
    }
    if (forDepthStencil != IsScarlettDepthStencilFormat(clearFormat)) {
        return false;
    }
    if (!IsScarlettTypelessFormat(resourceFormat)) {
        return resourceFormat == clearFormat;
    }
    const DXGI_FORMAT resFamily = TypelessFamilyForClearFormat(resourceFormat);
    const DXGI_FORMAT clrFamily = TypelessFamilyForClearFormat(clearFormat);
    return resFamily != DXGI_FORMAT_UNKNOWN && resFamily == clrFamily;
}

inline constexpr DXGI_FORMAT DefaultTypedClearFormat(
    DXGI_FORMAT resourceFormat, bool forDepthStencil) noexcept
{
    if (resourceFormat == DXGI_FORMAT_UNKNOWN || IsScarlettNonClearableFormat(resourceFormat)) {
        return DXGI_FORMAT_UNKNOWN;
    }
    if (forDepthStencil) {
        switch (resourceFormat) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
            return DXGI_FORMAT_D32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            return DXGI_FORMAT_D24_UNORM_S8_UINT;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
            return DXGI_FORMAT_D16_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
        }
    }
    if (IsScarlettDepthStencilFormat(resourceFormat)) {
        return DXGI_FORMAT_UNKNOWN;
    }
    if (!IsScarlettTypelessFormat(resourceFormat)) {
        return resourceFormat;
    }
    switch (resourceFormat) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32G32B32_TYPELESS:    return DXGI_FORMAT_R32G32B32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:       return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:     return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:       return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:          return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R8G8_TYPELESS:         return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R16_TYPELESS:          return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8_TYPELESS:           return DXGI_FORMAT_R8_UNORM;
    default:                                return DXGI_FORMAT_UNKNOWN;
    }
}

} // namespace scarlett_resource_detail

// Resolves a valid Desktop D3D12 optimized clear value for RTV/DSV textures
// (both typed and typeless) so CreateCommittedResource never leaves pOptimizedClearValue
// null when a format-compatible optimized clear value can be safely supplied.
// Returns nullptr for buffers, non-RT/DS textures, or non-clearable formats so D3D12
// Debug Layer #816/#817 errors are never introduced.
inline const D3D12_CLEAR_VALUE* ResolveScarlettOptimizedClearValue(
    const D3D12_RESOURCE_DESC& nativeDesc,
    const D3D12_CLEAR_VALUE* requested,
    D3D12_CLEAR_VALUE& outClear,
    DXGI_FORMAT preferredViewFormat = DXGI_FORMAT_UNKNOWN) noexcept
{
    using namespace scarlett_resource_detail;
    outClear = {};
    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return nullptr;
    }
    const bool hasRt = (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    const bool hasDs = (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    if (hasRt == hasDs) {
        // Neither flag set, or invalid combined RTV+DSV flag pair.
        return nullptr;
    }

    D3D12_CLEAR_VALUE snapshot{};
    bool hasSnapshot = false;
    if (requested) {
        SIZE_T copied = 0;
        if (ReadProcessMemory(GetCurrentProcess(), requested, &snapshot, sizeof(snapshot), &copied) &&
            copied == sizeof(snapshot)) {
            hasSnapshot = true;
        }
    }

    DXGI_FORMAT chosenFormat = DXGI_FORMAT_UNKNOWN;
    if (hasSnapshot && IsCastCompatibleClearFormat(nativeDesc.Format, snapshot.Format, hasDs)) {
        chosenFormat = snapshot.Format;
    } else if (preferredViewFormat != DXGI_FORMAT_UNKNOWN &&
               IsCastCompatibleClearFormat(nativeDesc.Format, preferredViewFormat, hasDs)) {
        chosenFormat = preferredViewFormat;
    } else {
        chosenFormat = DefaultTypedClearFormat(nativeDesc.Format, hasDs);
    }
    if (chosenFormat == DXGI_FORMAT_UNKNOWN) {
        return nullptr;
    }

    outClear.Format = chosenFormat;
    if (hasDs) {
        if (hasSnapshot && std::isfinite(snapshot.DepthStencil.Depth) &&
            snapshot.DepthStencil.Depth >= 0.0f && snapshot.DepthStencil.Depth <= 1.0f) {
            outClear.DepthStencil = snapshot.DepthStencil;
        } else {
            // Scarlett / RAGE9 main scene uses Reverse-Z (0.0f far plane).
            outClear.DepthStencil.Depth = 0.0f;
            outClear.DepthStencil.Stencil = 0u;
        }
    } else {
        if (hasSnapshot &&
            std::isfinite(snapshot.Color[0]) && std::isfinite(snapshot.Color[1]) &&
            std::isfinite(snapshot.Color[2]) && std::isfinite(snapshot.Color[3])) {
            for (int i = 0; i < 4; ++i) {
                outClear.Color[i] = snapshot.Color[i];
            }
        } else {
            outClear.Color[0] = 0.0f;
            outClear.Color[1] = 0.0f;
            outClear.Color[2] = 0.0f;
            outClear.Color[3] = 0.0f;
        }
    }
    return &outClear;
}

// Validates a 64 KiB page-aligned title address span registered via slot 0x250.
// An arena can have reserved pages here; readability is checked on upload.
inline HRESULT ValidateScarlettAddressRange(
    const void* address, UINT pages, ScarlettAddressRange* out) noexcept
{
    if (!out) {
        return E_POINTER;
    }
    *out = {};
    const auto begin = reinterpret_cast<UINT_PTR>(address);
    if (begin % kScarlettAddressPageBytes || !pages) {
        return E_INVALIDARG;
    }
    const UINT64 byteCount = static_cast<UINT64>(pages) * kScarlettAddressPageBytes;
    if (byteCount > SIZE_MAX) {
        return E_INVALIDARG;
    }
    const auto bytes = static_cast<SIZE_T>(byteCount);
    ScarlettAddressRange detected{begin, bytes};
    const HRESULT hr = scarlett_resource_detail::CheckAddressSpan(begin, bytes, false, detected);
    if (SUCCEEDED(hr)) {
        *out = detected;
    }
    return hr;
}

// Zero-copy in-place heap binding over committed CPU memory or a file mapping.
// Always track GPU submission fences via TrackFence / RetireInPlace before releasing
// backing CPU memory or destroying this binding.
struct ScarlettZeroCopyBufferBinding {
    bool isInPlace = false;
    std::shared_ptr<ScarlettInPlaceHeap> inPlaceHeap;
    SIZE_T byteOffsetInResource = 0u;
    std::weak_ptr<ScarlettVramBudget> budgetWeak;
    UINT64 accountedInPlaceBytes = 0ull;

    ScarlettZeroCopyBufferBinding() noexcept = default;

    ~ScarlettZeroCopyBufferBinding() noexcept
    {
        Reset();
    }

    ScarlettZeroCopyBufferBinding(const ScarlettZeroCopyBufferBinding&) = delete;
    ScarlettZeroCopyBufferBinding& operator=(const ScarlettZeroCopyBufferBinding&) = delete;

    ScarlettZeroCopyBufferBinding(ScarlettZeroCopyBufferBinding&& other) noexcept
        : isInPlace(other.isInPlace),
          inPlaceHeap(std::move(other.inPlaceHeap)),
          byteOffsetInResource(other.byteOffsetInResource),
          budgetWeak(std::move(other.budgetWeak)),
          accountedInPlaceBytes(other.accountedInPlaceBytes)
    {
        other.isInPlace = false;
        other.byteOffsetInResource = 0u;
        other.accountedInPlaceBytes = 0ull;
    }

    ScarlettZeroCopyBufferBinding& operator=(ScarlettZeroCopyBufferBinding&& other) noexcept
    {
        if (this != &other) {
            Reset();
            isInPlace = other.isInPlace;
            inPlaceHeap = std::move(other.inPlaceHeap);
            byteOffsetInResource = other.byteOffsetInResource;
            budgetWeak = std::move(other.budgetWeak);
            accountedInPlaceBytes = other.accountedInPlaceBytes;
            other.isInPlace = false;
            other.byteOffsetInResource = 0u;
            other.accountedInPlaceBytes = 0ull;
        }
        return *this;
    }

    void Reset() noexcept
    {
        if (inPlaceHeap) {
            inPlaceHeap.reset();
        }
        if (accountedInPlaceBytes > 0ull) {
            if (auto budget = budgetWeak.lock()) {
                budget->RecordInPlaceHeapFree(accountedInPlaceBytes);
            }
            accountedInPlaceBytes = 0ull;
        }
        budgetWeak.reset();
        isInPlace = false;
        byteOffsetInResource = 0u;
    }

    // Transfers the in-place heap to a fence-gated retirement queue so it is never
    // destroyed while GPU commands are pending.
    void RetireInPlace(
        ScarlettInPlaceHeapRetireQueue& retireQueue,
        ID3D12Fence* fence,
        UINT64 fenceValue) noexcept
    {
        if (inPlaceHeap) {
            retireQueue.Enqueue(std::move(inPlaceHeap), fence, fenceValue);
        }
        if (accountedInPlaceBytes > 0ull) {
            if (auto budget = budgetWeak.lock()) {
                budget->RecordInPlaceHeapFree(accountedInPlaceBytes);
            }
            accountedInPlaceBytes = 0ull;
        }
        budgetWeak.reset();
        isInPlace = false;
        byteOffsetInResource = 0u;
    }

    [[nodiscard]] ID3D12Resource* Resource() const noexcept
    {
        return (isInPlace && inPlaceHeap) ? inPlaceHeap->Resource() : nullptr;
    }

    [[nodiscard]] ID3D12Heap* InPlaceHeapObject() const noexcept
    {
        return (isInPlace && inPlaceHeap) ? inPlaceHeap->Heap() : nullptr;
    }

    [[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS GpuVirtualAddress() const noexcept
    {
        return (isInPlace && inPlaceHeap) ? inPlaceHeap->GpuVirtualAddress() : 0ull;
    }

    [[nodiscard]] bool IsCpuReadbackSafe() const noexcept
    {
        return isInPlace ? (inPlaceHeap != nullptr && inPlaceHeap->IsCpuReadbackSafe()) : true;
    }

    void TrackFence(ID3D12Fence* fence, UINT64 fenceValue) const noexcept
    {
        if (isInPlace && inPlaceHeap) {
            inPlaceHeap->TrackFence(fence, fenceValue);
        }
    }
};

// Attempts to open a zero-copy in-place GPU buffer directly over a committed CPU
// pool (via OpenExistingHeapFromAddress1 / OpenExistingHeapFromAddress) or a Win32
// file mapping handle (via OpenExistingHeapFromFileMapping).
// Returns S_OK on zero-copy success; returns a failure HRESULT on fallback.
inline HRESULT TryOpenScarlettInPlaceBuffer(
    ID3D12Device& device,
    const void* address,
    const D3D12_RESOURCE_DESC& desc,
    ScarlettZeroCopyBufferBinding* out,
    HANDLE fileMappingHandle = nullptr,
    bool requireCpuReadbackSafe = false,
    std::shared_ptr<ScarlettVramBudget> budget = nullptr,
    const wchar_t* debugName = nullptr) noexcept
{
    if (!out) {
        return E_POINTER;
    }
    out->Reset();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        desc.Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR ||
        desc.Width == 0ull || desc.Width > SIZE_MAX ||
        desc.Height != 1u || desc.DepthOrArraySize != 1u || desc.MipLevels != 1u ||
        desc.Format != DXGI_FORMAT_UNKNOWN ||
        desc.SampleDesc.Count != 1u || desc.SampleDesc.Quality != 0u) {
        ScarlettInPlaceHeapTelemetry::Instance().RecordFallback();
        return DXGI_ERROR_UNSUPPORTED;
    }

    const bool wantsUav = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    const D3D12_RESOURCE_FLAGS allowedFlags = static_cast<D3D12_RESOURCE_FLAGS>(
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
    if ((static_cast<UINT>(desc.Flags) & ~static_cast<UINT>(allowedFlags)) != 0u) {
        ScarlettInPlaceHeapTelemetry::Instance().RecordFallback();
        return DXGI_ERROR_UNSUPPORTED;
    }

    ScarlettInPlaceHeapOpenOptions opts{};
    opts.allowUav = wantsUav;
    opts.requireUav = wantsUav;
    opts.requireCpuReadbackSafe = requireCpuReadbackSafe;
    opts.debugName = debugName;

    std::shared_ptr<ScarlettInPlaceHeap> heap;
    try {
        heap = std::make_shared<ScarlettInPlaceHeap>();
    } catch (...) {
        ScarlettInPlaceHeapTelemetry::Instance().RecordFallback();
        return E_OUTOFMEMORY;
    }

    HRESULT hr = DXGI_ERROR_UNSUPPORTED;
    if (fileMappingHandle && fileMappingHandle != INVALID_HANDLE_VALUE) {
        hr = heap->OpenFromFileMapping(
            &device, fileMappingHandle, static_cast<SIZE_T>(desc.Width), address, opts);
    } else if (address != nullptr) {
        hr = heap->OpenFromAddress(&device, address, static_cast<SIZE_T>(desc.Width), opts);
    } else {
        ScarlettInPlaceHeapTelemetry::Instance().RecordFallback();
        return E_INVALIDARG;
    }
    if (FAILED(hr) || !heap->IsOpen()) {
        return FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
    }

    if (!budget) {
        budget = ScarlettVramBudget::GetPrimaryInstance();
    }
    out->isInPlace = true;
    out->byteOffsetInResource = heap->ByteOffsetInHeap();
    out->accountedInPlaceBytes = static_cast<UINT64>(heap->HeapSizeBytes());
    out->inPlaceHeap = std::move(heap);
    if (budget && out->accountedInPlaceBytes > 0ull) {
        budget->RecordInPlaceHeapAlloc(out->accountedInPlaceBytes);
        out->budgetWeak = budget;
    }
    return S_OK;
}

using ScarlettReserveDisplayMemory = HRESULT (*)(SIZE_T bytes, void** memory) noexcept;

// Creates a startup 2D color render target for Scarlett committed display surfaces.
// The desktop resource starts in COMMON and the caller transitions it before use.
inline HRESULT CreateScarlettStartupRenderTarget(
    ID3D12Device& device, const D3D12_HEAP_PROPERTIES* heap, UINT flags,
    const D3D12_RESOURCE_DESC* desc, UINT state, const D3D12_CLEAR_VALUE* clear,
    const void* extra1, UINT extraCount, const void* extra2, REFIID iid, void** out,
    ScarlettReserveDisplayMemory reserve) noexcept
{
    using namespace scarlett_resource_detail;
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!heap || !desc || !reserve) {
        return E_INVALIDARG;
    }
    constexpr auto defaultHeap = HeapProperties(D3D12_HEAP_TYPE_DEFAULT);
    constexpr auto renderTarget = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    constexpr auto renderTargetUav = static_cast<D3D12_RESOURCE_FLAGS>(
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    constexpr UINT xboxTextureFlags = 0x00300000;
    const auto nativeFlags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<UINT>(desc->Flags) & ~xboxTextureFlags);
    const bool startupFlags = (state == 6 && nativeFlags == renderTarget) ||
                              (state == 3 && nativeFlags == renderTargetUav);
    if (flags != 8 || !startupFlags || extra1 || extraCount || extra2 ||
        heap->Type != defaultHeap.Type || heap->CPUPageProperty != defaultHeap.CPUPageProperty ||
        heap->MemoryPoolPreference != defaultHeap.MemoryPoolPreference ||
        heap->CreationNodeMask != 1 || heap->VisibleNodeMask != 1 ||
        desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc->Alignment != 0 ||
        desc->DepthOrArraySize != 1 || desc->MipLevels != 1 ||
        desc->SampleDesc.Count != 1 || desc->SampleDesc.Quality != 0 ||
        desc->Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (!desc->Width || !desc->Height || (clear && clear->Format != desc->Format)) {
        return E_INVALIDARG;
    }
    // Limit this path to typed color resources whose views use the same format.
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{desc->Format, {}, {}};
    const HRESULT formatStatus = device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));
    if (FAILED(formatStatus) || !(support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto native = *desc;
    native.Flags = nativeFlags;
    const auto info = device.GetResourceAllocationInfo(1, 1, &native);
    if (!info.SizeInBytes || info.SizeInBytes == UINT64_MAX || info.SizeInBytes > SIZE_MAX ||
        info.SizeInBytes % kScarlettAddressPageBytes) {
        return E_INVALIDARG;
    }
    D3D12_CLEAR_VALUE defaultClear{};
    const D3D12_CLEAR_VALUE* effectiveClear = clear;
    if (!effectiveClear) {
        effectiveClear = ResolveScarlettOptimizedClearValue(native, nullptr, defaultClear);
    }
    Microsoft::WRL::ComPtr<ID3D12Resource> target;
    const HRESULT created = device.CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &native,
        D3D12_RESOURCE_STATE_COMMON, effectiveClear, IID_PPV_ARGS(target.GetAddressOf()));
    if (FAILED(created)) {
        return created;
    }
    void* result = nullptr;
    const HRESULT queried = target->QueryInterface(iid, &result);
    if (FAILED(queried)) {
        return queried;
    }
    void* titleMemory = nullptr;
    const HRESULT reserved = reserve(static_cast<SIZE_T>(info.SizeInBytes), &titleMemory);
    if (FAILED(reserved) || !titleMemory) {
        static_cast<IUnknown*>(result)->Release();
        return FAILED(reserved) ? reserved : E_UNEXPECTED;
    }
    *out = result;
    return S_OK;
}

} // namespace pc_compat
