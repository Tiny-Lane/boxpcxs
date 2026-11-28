#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <span>

namespace pc_compat::scarlett_recording {

// Xbox x64 call sites in game_scarlett_master.exe 1.0.2.1. Offsets below are
// bytes into the command-list vtable. Arg 1 is RDX, arg 2 is R8, arg 3 is R9,
// and arg 4 starts at [rsp+0x20] immediately before CALL. The call sites
// discard the return register. The zero arguments do not establish a type.
//
// 0x100 at 0x4E4CAC2 and 0x4E89DEA
//   (list, UINT count=2, XboxDescriptorHeap* const* heaps).
//   The two pointers come from heap-creation outputs for types 0 and 1.
//   Unwrap or replace them with native shader-visible heaps before binding.
// 0x238 at 0x4ED46A3
//   (list, address, uint32 value, 0, 0). Address is a base plus a frame
//   stride and index*4. Translate this observed DWORD-write case only after
//   mapping the Xbox address to a native buffer and byte offset.
// 0x240 at 0x2482B31
//   (list, address = record[0x58] + index*8, 0, 0, uint32 selector=1).
//   This is the type-2 timing record branch. It uses an eight-byte slot and
//   skips the batch resolve at 0x2484330. Timestamp-to-buffer is the candidate
//   desktop operation. The meaning of selector 1 and each zero is unverified.
// 0xE8 at 0x2482B99
//   (list, record[0x58], uint32 record[0x68], uint32 mappedIndex).
//   0x55ACD50 reads mappedIndex from a DWORD array. The call uses the non-type-2
//   branch and is consistent with a query record operation. Its query kind,
//   source representation and exact operation are unverified.
// 0xF0 at 0x24843B0 and 0x2484434
//   (list, record[0x58], uint32 record[0x68], uint32 first, uint32 count,
//    record[0x60], uint64 destinationByteOffset). The selected contiguous
//   ranges use destinationByteOffset=first*8. This is consistent with a
//   query resolve. ResolveTimestamps covers only a confirmed timestamp range.
//
// Pool lifecycle for flags=6: 0x17F6D34 creates the list with the base IID,
// 0x17F6D48 closes it, and pool checkout at 0x2474CCE calls slot 0x458 with
// (list, allocator, 0, 0) and checks HRESULT. 0x4E4CAC2 can then bind heaps on
// the active list. The inline write at 0x32596 uses list[0x18] as its cursor
// after comparing it with list[0x30]. The command-stream adapter owns those
// fields and must preserve ordering between inline packets and virtual calls.
//
// Earlier flags=2 nonmock startup at 0x2478B71/0x2478C70 uses a private IID.
// Call site    List     Slot   EDX       R8D         R9D  [rsp+0x20] qword
// 0x2478B9E    direct   0x420  0x700000  0x00000000  0    0x0000FFFFFFFFFF00
// 0x2478BBF    direct   0x418  0x00C3C0  0x80020000  0    0x0000FFFFFFFFFF00
// 0x2478C93    compute  0x420  0x100000  0x00000000  0    0x0000FFFFFFFFFF00
// 0x2478CB4    compute  0x418  0x00C380  0x00020000  0    0x0000FFFFFFFFFF00
// 0x1560994    active   0x418  0x00C280  0x00020000  0    0x0000FFFFFFFFFF00
// The first four calls form two pairs, each followed by Close. The title
// saves these lists and later passes the selected list to queue slot 0x118
// at 0x2482689. The static call sites load the last argument explicitly.
// The zero start and 256-byte-aligned near-48-bit span are consistent with
// full-range cache/synchronization commands. Public RDNA ACQUIRE_MEM uses
// similar range and control fields. This leaves the Xbox masks, units,
// exact packets, and synchronization scope unverified. A Windows barrier
// requires confirmed producer/consumer sync, access and resource scope.
// A cross-queue dependency requires queue Signal/Wait. Neither is currently
// a verified translation of these two Xbox slots.
//
// These helpers operate on the open desktop list and native D3D12 objects.
// The caller owns address translation, ordering relative to packet commands,
// COPY_DEST transitions, and object lifetimes through GPU completion.

namespace detail {

inline bool IsDirectOrCompute(D3D12_COMMAND_LIST_TYPE type)
{
    return type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_COMPUTE;
}

inline bool IsBufferRange(ID3D12Resource* buffer, UINT64 offset, UINT64 bytes, UINT alignment)
{
    if (!buffer || offset % alignment != 0) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = buffer->GetDesc();
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
           offset <= desc.Width && bytes <= desc.Width - offset;
}

}  // namespace detail

inline HRESULT BindDescriptorHeaps(ID3D12GraphicsCommandList* list,
                                   std::span<ID3D12DescriptorHeap* const> heaps)
{
    if (!list || heaps.size() > 2 || !detail::IsDirectOrCompute(list->GetType())) {
        return E_INVALIDARG;
    }
    unsigned boundTypes = 0;
    for (auto* heap : heaps) {
        if (!heap) {
            return E_INVALIDARG;
        }
        const D3D12_DESCRIPTOR_HEAP_DESC desc = heap->GetDesc();
        if ((desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
             desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) ||
            desc.Flags != D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
            return E_INVALIDARG;
        }
        const unsigned typeBit = 1u << static_cast<unsigned>(desc.Type);
        if ((boundTypes & typeBit) != 0) {
            return E_INVALIDARG;
        }
        boundTypes |= typeBit;
    }
    // The desktop debug layer expects an array pointer even for count zero.
    ID3D12DescriptorHeap* emptyHeap = nullptr;
    list->SetDescriptorHeaps(static_cast<UINT>(heaps.size()), heaps.empty() ? &emptyHeap : heaps.data());
    return S_OK;
}

// Default-mode, 32-bit write to a buffer in COPY_DEST. Requires desktop
// WriteBufferImmediate support for this list's type.
inline HRESULT WriteImmediate32(ID3D12GraphicsCommandList* list, ID3D12Resource* destination,
                                UINT64 byteOffset, UINT32 value)
{
    if (!list || !detail::IsBufferRange(destination, byteOffset, sizeof(value), alignof(UINT32))) {
        return E_INVALIDARG;
    }
    const auto type = list->GetType();
    if (!detail::IsDirectOrCompute(type)) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> list2;
    HRESULT hr = list->QueryInterface(IID_PPV_ARGS(list2.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    hr = list->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
    hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options));
    if (FAILED(hr)) {
        return hr;
    }
    const auto requiredFlag = type == D3D12_COMMAND_LIST_TYPE_DIRECT
        ? D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT : D3D12_COMMAND_LIST_SUPPORT_FLAG_COMPUTE;
    if (!(options.WriteBufferImmediateSupportFlags & requiredFlag)) {
        return E_NOTIMPL;
    }
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER write{destination->GetGPUVirtualAddress() + byteOffset, value};
    list2->WriteBufferImmediate(1, &write, nullptr);
    return S_OK;
}

// Reserve query indices per in-flight use. Keep this heap and the destination
// alive through completion. Results are UINT64 ticks in the submitting queue's
// clock domain and can be read once the submission fence completes.
class TimestampQueries {
public:
    HRESULT Initialize(ID3D12Device* device, UINT count, UINT nodeMask = 0)
    {
        if (!device || count == 0) {
            return E_INVALIDARG;
        }
        if (heap_) {
            return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        }
        const D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, count, nodeMask};
        const HRESULT hr = device->CreateQueryHeap(&desc, IID_PPV_ARGS(heap_.GetAddressOf()));
        if (SUCCEEDED(hr)) {
            count_ = count;
        }
        return hr;
    }

    HRESULT RecordTimestamp(ID3D12GraphicsCommandList* list, UINT index) const
    {
        if (!IsQueryRange(list, index, 1)) {
            return E_INVALIDARG;
        }
        list->EndQuery(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
        return S_OK;
    }

    // Each index in the range must already have an EndQuery ordered before
    // this call, and the destination must be in COPY_DEST.
    HRESULT ResolveTimestamps(ID3D12GraphicsCommandList* list, UINT first, UINT count,
                              ID3D12Resource* destination, UINT64 byteOffset) const
    {
        if (!IsQueryRange(list, first, count) || !IsDestination(destination, byteOffset, count)) {
            return E_INVALIDARG;
        }
        list->ResolveQueryData(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, count, destination, byteOffset);
        return S_OK;
    }

    // A native timestamp directly followed by resolving that single slot.
    // Validate both parts before recording either command.
    HRESULT RecordTimestampToBuffer(ID3D12GraphicsCommandList* list, UINT index,
                                    ID3D12Resource* destination, UINT64 byteOffset) const
    {
        if (!IsQueryRange(list, index, 1) || !IsDestination(destination, byteOffset, 1)) {
            return E_INVALIDARG;
        }
        list->EndQuery(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
        list->ResolveQueryData(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index, 1, destination, byteOffset);
        return S_OK;
    }

private:
    bool IsQueryRange(ID3D12GraphicsCommandList* list, UINT first, UINT count) const
    {
        return list && heap_ && count != 0 && first < count_ && count <= count_ - first &&
               detail::IsDirectOrCompute(list->GetType());
    }

    static bool IsDestination(ID3D12Resource* destination, UINT64 byteOffset, UINT count)
    {
        return detail::IsBufferRange(destination, byteOffset, UINT64{count} * sizeof(UINT64), alignof(UINT64));
    }

    Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap_;
    UINT count_ = 0;
};

}  // namespace pc_compat::scarlett_recording
