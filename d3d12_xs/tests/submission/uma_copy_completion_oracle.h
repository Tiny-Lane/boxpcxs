#pragma once

#include "../../core/uma/uma_texture_ahead.h"
#include "../../test_common_runner.h"
#include "../../uma_upload/uma_upload_layout.h"
#include "../fixtures/buffer_readback_fixture.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <memory>
#include <span>
#include <type_traits>
#include <vector>

namespace pc_compat::tests {

inline test_runner::CaseResult RunUmaCopyPartialCompletion(const test_runner::CaseContext& ctx)
{
    using test_runner::CaseResult;
    using namespace test_fixtures;
    using Uploader = d3d12_internal::cmdlist3d::uma_internal::UmaTextureAheadUploader;
    using Microsoft::WRL::ComPtr;

    NativeDeviceFixture gpu;
    if (FAILED(gpu.Initialize(D3D_FEATURE_LEVEL_11_0, /*keepDllPinned=*/true))) {
        return ctx.requireGpu ? CaseResult::Fail("D3D12 device unavailable")
                              : CaseResult::Blocked("D3D12 device unavailable");
    }
    ID3D12Device* const device = gpu.Device();
    const std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> dxgi(
        LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), &FreeLibrary);
    const auto createFactory = dxgi ? std::bit_cast<decltype(&CreateDXGIFactory1)>(
        GetProcAddress(dxgi.get(), "CreateDXGIFactory1")) : nullptr;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 adapterDesc{};
    if (!createFactory || FAILED(createFactory(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) ||
        FAILED(adapter->GetDesc1(&adapterDesc)) || (adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
        return ctx.requireGpu ? CaseResult::Fail("No verified hardware GPU")
                              : CaseResult::Blocked("No verified hardware GPU");
    }
    std::printf("[uma-copy-completion] hardware adapter=%ls vendor=%04X device=%04X\n",
        adapterDesc.Description, adapterDesc.VendorId, adapterDesc.DeviceId);

    const auto nativeDesc = Texture2DDesc(4u, 3u, DXGI_FORMAT_R8G8B8A8_UNORM);
    auto scarlettDesc = nativeDesc;
    scarlettDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ScarlettTextureLayout layout{};
    if (FAILED(ComputeScarlettTextureLayout(scarlettDesc, layout)) || layout.totalSizeBytes == 0u) {
        return CaseResult::Fail("Could not lay out the linear texture");
    }
    constexpr uint32_t kMixedWord = 0x2CCAEF87u;
    constexpr uint32_t kSilentWord = 0x78A139D4u;
    std::vector<uint32_t> source((layout.totalSizeBytes + sizeof(uint32_t) - 1u) / sizeof(uint32_t), kMixedWord);
    const auto hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> texture;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &nativeDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture)))) {
        return CaseResult::Fail("Could not create the native texture");
    }
    CommandQueueFixture readback;
    if (FAILED(readback.Initialize(device))) return CaseResult::Fail("Could not create the readback queue");

    size_t notified = 0u;
    Uploader::BatchCompletion completion{};
    const auto uploader = Uploader::Create(device);
    if (!uploader) return CaseResult::Fail("Could not create the Copy uploader");
    const auto callback = [&](const Uploader::BatchCompletion& result) noexcept {
        completion = result;
        ++notified;
    };
    Uploader::CopyJob valid{};
    valid.destTexture = texture.Get();
    valid.scarlettDesc = &scarlettDesc;
    valid.nativeDesc = &nativeDesc;
    valid.cpuSrc = source.data();
    valid.precomputedLayout = &layout;
    const std::array rejected{Uploader::CopyJob{}};
    const std::array mixed{valid, Uploader::CopyJob{}};
    std::vector<HRESULT> results;
    UINT64 fenceValue = 99ull;
    if (uploader->SubmitCopyBatch(rejected, callback, &fenceValue, &results) != E_FAIL ||
        fenceValue != 0ull || results.size() != 1u || results[0] != E_INVALIDARG ||
        uploader->PollCompleted() != 0u || notified != 0u) {
        return CaseResult::Fail("Rejected jobs must not publish a Copy completion");
    }

    if (uploader->SubmitCopyBatch(mixed, callback, &fenceValue, &results) != S_OK ||
        fenceValue == 0ull || results.size() != 2u || results[0] != S_OK || results[1] != E_INVALIDARG ||
        notified != 0u) {
        return CaseResult::Fail("Partial Copy submission lost its per-job HRESULT or notified early");
    }
    if (FAILED(WaitForNativeFence(uploader->GetCopyFence(), fenceValue, 15000u, nullptr, device)) ||
        uploader->PollCompleted() != 1u || notified != 1u ||
        completion.fenceValue != fenceValue || completion.batchResult != S_OK || completion.succeededJobs != 1u ||
        uploader->PollCompleted() != 0u) {
        return CaseResult::Fail("Partial Copy completion did not report one successful job exactly once");
    }
    if (!VerifyTextureSubresourceU32(readback, texture.Get(), 0u, kMixedWord, "partial Copy")) {
        return CaseResult::Fail("Mixed batch's accepted upload did not reach the GPU texture");
    }

    std::fill(source.begin(), source.end(), kSilentWord);
    UINT64 silentFence = 0ull;
    if (uploader->SubmitCopyBatch(std::span(&valid, 1u), {}, &silentFence, nullptr) != S_OK ||
        silentFence <= fenceValue ||
        FAILED(WaitForNativeFence(uploader->GetCopyFence(), silentFence, 15000u, nullptr, device)) ||
        uploader->PollCompleted() != 0u || notified != 1u ||
        !VerifyTextureSubresourceU32(readback, texture.Get(), 0u, kSilentWord, "callback-free Copy")) {
        return CaseResult::Fail("Callback-free batch did not upload or changed PollCompleted callback count");
    }
    return CaseResult::Pass("Rejected, partial and callback-free submissions; accepted texels match GPU readback");
}

} // namespace pc_compat::tests
