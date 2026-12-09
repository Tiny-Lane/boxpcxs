#pragma once

#include "../../descriptors/descriptor_neutral_upload.h"
#include "../fixtures/buffer_readback_fixture.h"
#include "../../test_common_runner.h"

#include <algorithm>
#include <wrl/implements.h>

namespace pc_compat::descriptor_bridge_tests {

// Supplies a removed value or a notification registration error without
// submitting an invalid native command or physically removing the device.
class NeutralInitTestFence final :
    public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, ID3D12Fence> {
public:
    explicit NeutralInitTestFence(UINT64 completed) noexcept : completed_(completed) {}

    UINT64 STDMETHODCALLTYPE GetCompletedValue() noexcept override { return completed_; }
    HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64, HANDLE) noexcept override { return E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE Signal(UINT64) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) noexcept override { return E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) noexcept override { return E_NOTIMPL; }

private:
    UINT64 completed_;
};

inline test_runner::CaseResult CheckNeutralInitFenceErrors()
{
    using descriptor_bridge_detail::NeutralTextureUpload;
    using descriptor_bridge_detail::TakeCompletedNeutralTextureUpload;
    using test_runner::CaseResult;

    auto pending = std::make_unique<NeutralTextureUpload>();
    pending->markerQueued = true;
    pending->fence = Microsoft::WRL::Make<NeutralInitTestFence>(0ull);
    if (!pending->fence) return CaseResult::Fail("Could not create synthetic registration-error fence");
    if (pending->WaitForCompletion(nullptr, 1u) != E_ACCESSDENIED ||
        TakeCompletedNeutralTextureUpload(pending, nullptr, 1u) || !pending ||
        pending->CanRetire(nullptr, 0u)) {
        return CaseResult::Fail("Event registration failure authorized publication or retirement");
    }

    pending->fence = Microsoft::WRL::Make<NeutralInitTestFence>(UINT64_MAX);
    if (!pending->fence) return CaseResult::Fail("Could not create synthetic removed fence");
    if (TakeCompletedNeutralTextureUpload(pending, nullptr, 0u) || !pending ||
        !pending->CanRetire(nullptr, 0u)) {
        return CaseResult::Fail("Removed fence did not distinguish publication from retirement");
    }
    return CaseResult::Pass();
}

inline test_runner::CaseResult CheckNeutralInitLeasesGpu(ID3D12Device* device)
{
    using descriptor_bridge_detail::NeutralTextureUpload;
    using descriptor_bridge_detail::PrepareNeutralTextureUpload;
    using descriptor_bridge_detail::TakeCompletedNeutralTextureUpload;
    using test_runner::CaseResult;

    constexpr uint8_t pixelUnorm[4] = {0x80u, 0x80u, 0x80u, 0x00u};
    constexpr uint8_t pixelSrgb[4] = {0xBCu, 0xBCu, 0xBCu, 0x00u};
    auto pending = PrepareNeutralTextureUpload(device, pixelUnorm, pixelSrgb);
    if (!pending) return CaseResult::Fail("Could not prepare native DEFAULT placeholder uploads");

    const auto objects = [](const NeutralTextureUpload& upload) {
        return std::array<const void*, 13>{
            upload.textures[0].Get(), upload.textures[1].Get(), upload.textures[2].Get(),
            upload.textures[3].Get(), upload.textures[4].Get(), upload.textures[5].Get(),
            upload.textures[6].Get(), upload.textures[7].Get(), upload.staging.Get(),
            upload.allocator.Get(), upload.list.Get(), upload.queue.Get(), upload.fence.Get()};
    };
    const auto submittedObjects = objects(*pending);
    if (std::any_of(submittedObjects.begin(), submittedObjects.end(), [](const void* obj) { return !obj; })) {
        return CaseResult::Fail("The upload lacks a native object it must retain");
    }

    Microsoft::WRL::ComPtr<ID3D12Fence> gate;
    if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.GetAddressOf()))) || !gate ||
        FAILED(pending->queue->Wait(gate.Get(), 1ull))) {
        return CaseResult::Fail("Could not gate the native upload queue");
    }
    ID3D12CommandList* const list = pending->list.Get();
    pending->queue->ExecuteCommandLists(1u, &list);
    // Return a Signal error before invoking the native API so the only work
    // already queued is a legal wait and the real eight-texture initialization.
    const auto failSignal = [](ID3D12CommandQueue*, ID3D12Fence*, UINT64) noexcept -> HRESULT { return E_FAIL; };
    auto premature = TakeCompletedNeutralTextureUpload(pending, device, 0u, failSignal);
    const bool heldAfterSignalError =
        !premature && pending && !pending->markerQueued && objects(*pending) == submittedObjects;
    if (!pending) {
        if (!premature) {
            static_cast<void>(gate->Signal(1ull));
            return CaseResult::Fail("Signal error dropped ownership of the submitted upload");
        }
        pending = std::move(premature);
    }

    // Retry the marker on the original queue. The unsignaled gate makes
    // timeout deterministic even with very fast hardware.
    const HRESULT timeout = pending->WaitForCompletion(device, 10u);
    const bool heldAfterTimeout = timeout == HRESULT_FROM_WIN32(ERROR_TIMEOUT) &&
        pending->markerQueued && !pending->CanRetire(device, 0u) && objects(*pending) == submittedObjects;

    const HRESULT opened = gate->Signal(1ull);
    auto completed = TakeCompletedNeutralTextureUpload(pending, device, NeutralTextureUpload::kWaitMs);
    if (!completed) {
        // Keep pending native work valid even if the machine cannot finish the test.
        if (pending && !pending->CanRetire(device, 0u)) {
            static_cast<void>(pending.release());
            static_cast<void>(gate.Detach());
        }
        return CaseResult::Fail("The submitted upload never produced a completion point");
    }
    if (FAILED(opened) || !heldAfterSignalError || !heldAfterTimeout || pending ||
        objects(*completed) != submittedObjects) {
        return CaseResult::Fail("Signal error or timeout lost an upload dependency or authorized early publication");
    }

    // Match the production handoff: retire staging and recording after proof
    // and retain only the textures. The independent readback sees their bytes.
    auto textures = std::move(completed->textures);
    completed.reset();
    test_fixtures::CommandQueueFixture readback;
    if (FAILED(readback.Initialize(device))) return CaseResult::Fail("Could not initialize the readback queue");

    constexpr std::array<D3D12_RESOURCE_DIMENSION, 4> dimensions{
        D3D12_RESOURCE_DIMENSION_TEXTURE1D, D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, D3D12_RESOURCE_DIMENSION_TEXTURE3D};
    for (size_t i = 0; i < textures.size(); ++i) {
        const size_t shape = i % dimensions.size();
        const bool srgb = i >= dimensions.size();
        const UINT slices = shape == 2u ? 6u : 1u;
        const auto desc = textures[i]->GetDesc();
        const DXGI_FORMAT format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        if (desc.Format != format || desc.Dimension != dimensions[shape] || desc.DepthOrArraySize != slices) {
            return CaseResult::Fail("Completed placeholder has the wrong format or texture shape");
        }
        const uint32_t texel = srgb ? 0x00BCBCBCu : 0x00808080u;
        for (UINT sub = 0; sub < slices; ++sub) {
            if (!test_fixtures::VerifyTextureSubresourceU32(readback, textures[i].Get(), sub, texel,
                                                           srgb ? "sRGB placeholder" : "UNORM placeholder")) {
                return CaseResult::Fail("Completed placeholder texel did not match its format's neutral value");
            }
        }
    }
    return CaseResult::Pass();
}

} // namespace pc_compat::descriptor_bridge_tests
