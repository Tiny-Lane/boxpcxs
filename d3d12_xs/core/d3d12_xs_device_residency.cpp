#include "d3d12_xs_internal.h"
#include "../scarlett_command_allocator.h"

#include <new>
#include <stdexcept>

namespace pc_compat::d3d12_internal {

namespace {

HRESULT UnwrapPageableIfMaterialized(ID3D12Pageable* object, ID3D12Pageable*& outItem,
    ComPtr<ID3D12Heap>& heap) noexcept
{
    outItem = nullptr;
    if (!object) {
        return S_OK;
    }
    ComPtr<ID3D12Resource> asRes;
    if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(asRes.GetAddressOf()))) && asRes) {
        ID3D12Resource* native = pc_compat::ScarlettResource::UnwrapIfMaterialized(asRes.Get());
        if (!native) {
            // Unmaterialized lazy ScarlettResource: skip without forcing VRAM allocation.
            return S_FALSE;
        }
        if (GetWritableBufferTileLayout(*native)) heap = ReferenceWritableBufferTileHeap(*native);
        // The heap owns residency for a reserved buffer, while its projection
        // and VA remain valid even if the physical pages are evicted.
        outItem = heap ? static_cast<ID3D12Pageable*>(heap.Get()) : static_cast<ID3D12Pageable*>(native);
        return S_OK;
    }
    void* allocView = nullptr;
    if (SUCCEEDED(object->QueryInterface(__uuidof(pc_compat::ScarlettCommandAllocator), &allocView)) && allocView) {
        auto* alloc = static_cast<pc_compat::ScarlettCommandAllocator*>(allocView);
        outItem = pc_compat::ScarlettCommandAllocator::Unwrap(alloc);
        alloc->Release();
        return outItem ? S_OK : S_FALSE;
    }
    // A failed async compile must not turn into a successful empty residency request.
    const HRESULT compute = ScarlettDevice::TryUnwrapComputePageable(object, outItem);
    if (compute != S_FALSE) return compute;
    HRESULT graphics=S_FALSE;
    if (pc_compat::scarlett_pipeline::GraphicsPipelineView::TryUnwrapPageable(object, outItem, &graphics)) {
        return graphics;
    }
    outItem = object;
    return S_OK;
}

// Do not materialize lazy resources merely to change residency.
HRESULT CollectMaterializedPageables(UINT count, ID3D12Pageable* const* objects,
    std::vector<ID3D12Pageable*>& unwrapped, std::vector<ComPtr<ID3D12Heap>>& heaps)
{
    // Both callers start with empty vectors and add at most one pointer per input.
    try {
        unwrapped.reserve(count);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }
    for (UINT i = 0; i < count; ++i) {
        ID3D12Pageable* item = nullptr;
        ComPtr<ID3D12Heap> heap;
        const HRESULT hr = UnwrapPageableIfMaterialized(objects[i], item, heap);
        if (FAILED(hr)) return hr;
        if (hr == S_FALSE) continue;
        if (heap) {
            try {
                heaps.push_back(std::move(heap));
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            } catch (const std::length_error&) {
                return E_OUTOFMEMORY;
            }
        }
        unwrapped.push_back(item);
    }
    return S_OK;
}

} // namespace

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateSharedHandle(
    ScarlettDevice* self, ID3D12DeviceChild* object, const SECURITY_ATTRIBUTES* attributes,
    DWORD access, LPCWSTR name, HANDLE* handle)
{
    return self->desktop->CreateSharedHandle(
        pc_compat::ScarlettResource::UnwrapDeviceChild(object), attributes, access, name, handle);
}

void DrainOrderedAsyncSubmitLaneForGlobalSync() noexcept;

HRESULT STDMETHODCALLTYPE ScarlettDevice::MakeResident(
    ScarlettDevice* self, UINT count, ID3D12Pageable* const* objects)
{
    if (!objects || count == 0u) {
        return self->desktop->MakeResident(count, objects);
    }
    std::vector<ComPtr<ID3D12Heap>> heaps;
    std::vector<ID3D12Pageable*> unwrapped;
    const HRESULT hr = CollectMaterializedPageables(count, objects, unwrapped, heaps);
    if (FAILED(hr)) return hr;
    if (unwrapped.empty()) {
        return S_OK;
    }
    return self->desktop->MakeResident(static_cast<UINT>(unwrapped.size()), unwrapped.data());
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::Evict(
    ScarlettDevice* self, UINT count, ID3D12Pageable* const* objects)
{
    DrainOrderedAsyncSubmitLaneForGlobalSync();
    if (!objects || count == 0u) {
        return self->desktop->Evict(count, objects);
    }
    std::vector<ComPtr<ID3D12Heap>> heaps;
    std::vector<ID3D12Pageable*> unwrapped;
    const HRESULT hr = CollectMaterializedPageables(count, objects, unwrapped, heaps);
    if (FAILED(hr)) return hr;
    if (unwrapped.empty()) {
        return S_OK;
    }
    return self->desktop->Evict(static_cast<UINT>(unwrapped.size()), unwrapped.data());
}

} // namespace pc_compat::d3d12_internal
