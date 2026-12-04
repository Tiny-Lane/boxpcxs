#pragma once

#include "../../memory/scarlett_resource_pool_core.h"
#include "../../scarlett_compute_binding.h"
#include "../../uma_upload/uma_upload_layout.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <atomic>
#include <cstring>

namespace pc_compat::d3d12_internal {

namespace native_root_cbv_detail {

inline constexpr UINT64 kMaxCbvBytes =
    UINT64{D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT} * 4ull * sizeof(UINT32);
inline constexpr UINT64 kAlignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;

inline std::atomic<UINT64>& NativeRootCbvInvalidationEpoch() noexcept
{
    static std::atomic<UINT64> s_epoch{1ull};
    return s_epoch;
}

// A root CBV has no explicit byte length, but D3D12 limits it to one 64 KiB
// window. Read each title page through xmem separately: adjacent title pages
// can be backed by non-contiguous CPU aliases.
inline bool ReadNativeRootCbvWindow(
    UINT64 titleVa, std::byte* dest, SIZE_T bytes) noexcept
{
    constexpr UINT64 kTitlePageBytes = 64ull * 1024ull;
    if (!titleVa || !dest || bytes > UINTPTR_MAX - titleVa) {
        return false;
    }
    while (bytes != 0u) {
        const SIZE_T pageRemaining = static_cast<SIZE_T>(
            kTitlePageBytes - (titleVa % kTitlePageBytes));
        const SIZE_T chunk = (std::min)(bytes, pageRemaining);
        // Pass titleVa directly: FastSafeCopyUmaBytesZeroExcept already resolves
        // direct/peer xmem aliases once without double-translating the guest VA.
        if (!uma_upload::FastSafeCopyUmaBytesZeroExcept(titleVa, dest, chunk)) {
            return false;
        }
        titleVa += chunk;
        dest += chunk;
        bytes -= chunk;
    }
    return true;
}

struct UploadBlock {
    static constexpr UINT64 kBytes = 1ull << 20u;

    ID3D12Device* device = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::byte* mapped = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpuBase = 0ull;
    UINT64 used = 0ull;
    UINT64 epoch = 0ull;

    static constexpr D3D12_RESOURCE_DESC kDesc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kBytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE,
    };

    void Reset() noexcept
    {
        if (pc_compat::pool_core::IsProcessShuttingDown()) {
            device = nullptr;
            mapped = nullptr;
            gpuBase = 0ull;
            used = 0ull;
            epoch = 0ull;
            static_cast<void>(resource.Detach());
            return;
        }
        pc_compat::pool_core::SafeUnmapIfSoleOwner(resource.Get(), mapped);
        resource.Reset();
        device = nullptr;
        mapped = nullptr;
        gpuBase = 0ull;
        used = 0ull;
        epoch = 0ull;
    }

    ~UploadBlock() noexcept
    {
        Reset();
    }

    bool Start(ID3D12Device& requestedDevice, UINT64 requestedEpoch) noexcept
    {
        const D3D12_HEAP_PROPERTIES heap = uma_upload_detail::UploadHeapProperties();
        Microsoft::WRL::ComPtr<ID3D12Resource> upload;
        if (FAILED(requestedDevice.CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &kDesc, D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr, IID_PPV_ARGS(upload.GetAddressOf()))) || !upload) {
            return false;
        }
        const D3D12_GPU_VIRTUAL_ADDRESS uploadVa = upload->GetGPUVirtualAddress();
        constexpr D3D12_RANGE kNoCpuReads{0u, 0u};
        void* data = nullptr;
        if (!uploadVa || FAILED(upload->Map(0u, &kNoCpuReads, &data)) || !data) {
            return false;
        }
        Reset();
        device = &requestedDevice;
        resource = std::move(upload);
        mapped = static_cast<std::byte*>(data);
        gpuBase = uploadVa;
        used = 0ull;
        epoch = requestedEpoch;
        return true;
    }
};

inline UploadBlock& ThreadLocalNativeRootCbvBlock() noexcept
{
    static thread_local UploadBlock block;
    return block;
}

} // namespace native_root_cbv_detail

inline void InvalidateNativeRootCbvBlocksForDevice(ID3D12Device* device) noexcept
{
    if (!device) {
        return;
    }
    native_root_cbv_detail::NativeRootCbvInvalidationEpoch().fetch_add(1ull, std::memory_order_acq_rel);
    auto& block = native_root_cbv_detail::ThreadLocalNativeRootCbvBlock();
    if (block.device == device) {
        block.Reset();
    }
}

// Replace an eligible stale native CBV with a snapshot retained by the
// caller's normal root resource lifetime. The native resource is never a
// copy destination. A failed or ineligible snapshot leaves the binding intact.
// Call only after resolving title memory from the native resource registry.
inline bool TryStageNativeRootCbv(
    ID3D12Device* device, UINT64 titleVa, D3D12_ROOT_PARAMETER_TYPE type,
    scarlett_compute::ResolvedRootGpuVa& binding) noexcept
{
    using namespace native_root_cbv_detail;

    if (type != D3D12_ROOT_PARAMETER_TYPE_CBV || binding.isUmaPoolBacked || !titleVa ||
        !binding.resource || binding.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        binding.desc.Flags != D3D12_RESOURCE_FLAG_NONE ||
        titleVa == binding.gpuVirtualAddress || (binding.gpuVirtualAddress % kAlignment) != 0ull) {
        return false;
    }
    ID3D12Resource* const native = binding.resource.Get();
    const UINT64 baseGpuVa = native->GetGPUVirtualAddress();
    if (!baseGpuVa || binding.gpuVirtualAddress < baseGpuVa) {
        return false;
    }
    const UINT64 offset = binding.gpuVirtualAddress - baseGpuVa;
    if (offset >= binding.desc.Width) {
        return false;
    }
    const UINT64 bytes = (std::min)({kMaxCbvBytes, binding.remainingBytes, binding.desc.Width - offset});
    D3D12_HEAP_PROPERTIES nativeHeap{};
    D3D12_HEAP_FLAGS nativeFlags{};
    // UPLOAD heaps stay in GENERIC_READ for their whole GPU lifetime.
    // DEFAULT buffers can be GPU copy destinations even with Flags == NONE.
    if (!bytes || FAILED(native->GetHeapProperties(&nativeHeap, &nativeFlags)) ||
        nativeHeap.Type != D3D12_HEAP_TYPE_UPLOAD) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> deviceHold;
    if (!device) {
        if (FAILED(native->GetDevice(IID_PPV_ARGS(deviceHold.GetAddressOf()))) || !deviceHold) {
            return false;
        }
        device = deviceHold.Get();
    }

    const UINT64 alignedBytes = (bytes + kAlignment - 1ull) & ~(kAlignment - 1ull);
    // A block is append-only. Recorded command lists hold the old block
    // when this thread moves to a fresh block, with no fence or wraparound.
    const UINT64 curEpoch = NativeRootCbvInvalidationEpoch().load(std::memory_order_acquire);
    UploadBlock& block = ThreadLocalNativeRootCbvBlock();
    if (block.device != device || block.epoch != curEpoch) {
        block.Reset();
    }
    if ((!block.resource || alignedBytes > UploadBlock::kBytes - block.used) &&
        !block.Start(*device, curEpoch)) {
        return false;
    }
    const SIZE_T readBytes = static_cast<SIZE_T>(bytes);
    auto* const dest = block.mapped + block.used;
    if (!ReadNativeRootCbvWindow(titleVa, dest, readBytes)) {
        return false;
    }
    if (alignedBytes != bytes) {
        std::memset(dest + readBytes, 0, static_cast<SIZE_T>(alignedBytes - bytes));
    }
    binding.resource = block.resource;
    binding.gpuVirtualAddress = block.gpuBase + block.used;
    binding.remainingBytes = bytes;
    binding.desc = UploadBlock::kDesc;
    block.used += alignedBytes;
    return true;
}

} // namespace pc_compat::d3d12_internal
