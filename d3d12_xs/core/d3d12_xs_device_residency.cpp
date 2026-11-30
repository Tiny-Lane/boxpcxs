#include "d3d12_xs_internal.h"
#include "../scarlett_command_allocator.h"

namespace pc_compat::d3d12_internal {

namespace {

bool UnwrapPageableIfMaterialized(ID3D12Pageable* object, ID3D12Pageable*& outItem) noexcept
{
    outItem = nullptr;
    if (!object) {
        return true;
    }
    ComPtr<ID3D12Resource> asRes;
    if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(asRes.GetAddressOf()))) && asRes) {
        ID3D12Resource* native = pc_compat::ScarlettResource::UnwrapIfMaterialized(asRes.Get());
        if (!native) {
            // Unmaterialized lazy ScarlettResource: skip without forcing VRAM allocation.
            return false;
        }
        outItem = native;
        return true;
    }
    void* allocView = nullptr;
    if (SUCCEEDED(object->QueryInterface(__uuidof(pc_compat::ScarlettCommandAllocator), &allocView)) && allocView) {
        auto* alloc = static_cast<pc_compat::ScarlettCommandAllocator*>(allocView);
        outItem = pc_compat::ScarlettCommandAllocator::Unwrap(alloc);
        alloc->Release();
        return outItem != nullptr;
    }
    if (ScarlettDevice::TryUnwrapComputePageable(object, outItem) ||
        pc_compat::scarlett_pipeline::GraphicsPipelineView::TryUnwrapPageable(object, outItem)) {
        return outItem != nullptr;
    }
    outItem = object;
    return true;
}

// Do not materialize lazy resources merely to change residency.
std::vector<ID3D12Pageable*> CollectMaterializedPageables(UINT count, ID3D12Pageable* const* objects)
{
    std::vector<ID3D12Pageable*> unwrapped;
    unwrapped.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        ID3D12Pageable* item = nullptr;
        if (!UnwrapPageableIfMaterialized(objects[i], item)) {
            continue;
        }
        unwrapped.push_back(item);
    }
    return unwrapped;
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
    const auto unwrapped = CollectMaterializedPageables(count, objects);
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
    const auto unwrapped = CollectMaterializedPageables(count, objects);
    if (unwrapped.empty()) {
        return S_OK;
    }
    g_srvWriteBufInvalidateEpoch.fetch_add(1u, std::memory_order_release);
    g_srvWriteTexInvalidateEpoch.fetch_add(1u, std::memory_order_release);
    return self->desktop->Evict(static_cast<UINT>(unwrapped.size()), unwrapped.data());
}

} // namespace pc_compat::d3d12_internal
