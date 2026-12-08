#pragma once

#include "../integration/uma_coherency_common.h"
#include "c03_p05_barriers_state_oracles.h"

namespace pc_compat::tests {

inline constexpr char kDepthPreSyncCase[] = "depth-twin-compute-presync-mixed-state";
inline constexpr char kDepthPreSyncChild[] = "--depth-twin-presync-child";

inline test_runner::CaseResult RunComputeDepthTwinPreSync(const test_runner::CaseContext& ctx)
{
    using namespace d3d12_internal;
    using namespace cmdlist_binding_detail;
    using test_runner::CaseResult;
    using Microsoft::WRL::ComPtr;
    using Bridge = ScarlettDescriptorBridge;
    c03_p05_oracles::detail::DebugGpuContext gpu;
    std::string reason;
    if (!gpu.Init(reason)) return ctx.requireGpu ? CaseResult::Fail(reason) : CaseResult::Blocked(reason);
    // A fallback device proves neither the hardware barrier contract nor hardware readback.
    if (!gpu.dxgiMod) gpu.dxgiMod = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto factoryFn = gpu.dxgiMod ? std::bit_cast<decltype(&CreateDXGIFactory1)>(
        GetProcAddress(gpu.dxgiMod, "CreateDXGIFactory1")) : nullptr;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 adapterDesc{};
    if (!factoryFn || FAILED(factoryFn(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(gpu.device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) ||
        FAILED(adapter->GetDesc1(&adapterDesc)) || (adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
        const char* why = "No verified physical GPU (DXGI identity unavailable or software/WARP)";
        return ctx.requireGpu ? CaseResult::Fail(why) : CaseResult::Blocked(why);
    }
    std::printf("[compute-depth-presync] hardware adapter=%ls vendor=%04X device=%04X\n",
                adapterDesc.Description, adapterDesc.VendorId, adapterDesc.DeviceId);
    auto list = gpu.CreateScarlettList();
    if (!list) return CaseResult::Fail("Direct list creation failed");

    c03_p05_oracles::detail::ResourceCleanupGuard cleanup;
    Bridge bridge(gpu.device.Get());
    bridge.SetCpuCopyMirrorEnabled(false);
    std::array<Bridge::CpuMirrorToken, 4> titleStorage{};
    const auto title = reinterpret_cast<UINT64>(titleStorage.data());
    Bridge::HeapOptions options{};
    options.xboxCpu = {title, sizeof(Bridge::CpuMirrorToken)};
    options.xboxGpu = {title, sizeof(Bridge::CpuMirrorToken)};
    const D3D12_DESCRIPTOR_HEAP_DESC views{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (FAILED(bridge.CreateHeap(views, options, heap))) return CaseResult::Fail("Title heap creation failed");

    constexpr UINT width = 8u, height = 8u, slices = 2u;
    const D3D12_HEAP_PROPERTIES hp{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC depthDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, width, height,
        slices, 1u, DXGI_FORMAT_R16_TYPELESS, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    ComPtr<ID3D12Resource> depth;
    if (FAILED(gpu.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&depth)))) return CaseResult::Fail("Depth creation failed");
    cleanup.Track(depth.Get());
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R16_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    uav.Texture2DArray.ArraySize = slices;
    std::vector<Bridge::UavShadowEntry> published;
    if (FAILED(bridge.CreateUnorderedAccessView(depth.Get(), nullptr, &uav, {static_cast<SIZE_T>(title)})) ||
        bridge.CollectUavShadowsForGpuRange({title}, 1u, published) != 1u ||
        !published[0].isDepthStencil || published[0].arraySliceCount != slices ||
        published[0].sourceNativeResource.Get() != depth.Get() || !published[0].shadowResource) {
        return CaseResult::Fail("Depth array view did not publish a two-slice UAV twin");
    }
    auto* const twin = published[0].shadowResource.Get();
    const auto twinDesc = twin->GetDesc();
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, slices> footprints{};
    UINT64 bytes = 0u;
    gpu.device->GetCopyableFootprints(&twinDesc, 0u, slices, 0u, footprints.data(), nullptr, nullptr, &bytes);

    const D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, slices};
    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    if (FAILED(gpu.device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap))))
        return CaseResult::Fail("DSV heap creation failed");
    const auto dsvBase = dsvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    const UINT inc = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D16_UNORM;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
    dsv.Texture2DArray.ArraySize = 1u;
    for (UINT s = 0u; s < slices; ++s) {
        dsv.Texture2DArray.FirstArraySlice = s;
        gpu.device->CreateDepthStencilView(depth.Get(), &dsv, {dsvBase + SIZE_T{s} * inc});
    }
    const OptDirectUavShadowTable table{title, 1u};
    auto* const cmd = list->desktop.Get();
    std::array<ComPtr<ID3D12Resource>, 2> readback;
    for (UINT path = 0u; path < readback.size(); ++path) {
        if (FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, readback[path], cleanup))) return CaseResult::Fail("Readback allocation failed");
        // Alternate the clear values so a previously seeded twin cannot pass the second path.
        if (FAILED(list->textureStates.Ensure(*cmd, *gpu.device.Get(), *depth.Get(),
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE)))
            return CaseResult::Fail("Preparing depth write failed");
        for (UINT s = 0u; s < slices; ++s)
            cmd->ClearDepthStencilView({dsvBase + SIZE_T{s} * inc}, D3D12_CLEAR_FLAG_DEPTH,
                static_cast<float>(s ^ path), 0u, 0u, nullptr);
        if (FAILED(list->textureStates.Ensure(*cmd, *gpu.device.Get(), *depth.Get(), 0u, D3D12_RESOURCE_STATE_DEPTH_READ)))
            return CaseResult::Fail("Preparing mixed depth states failed");

        if (path == 0u) {
            ScopedFallbackComputeUavShadowSync scope(list.get(), &bridge);
            scope.CollectAndPreSync(&bridge, title, 1u);
            if (scope.synced.size() != 1u || FAILED(list->recordingStatus))
                return CaseResult::Fail("Native compute pre-sync did not record");
            scope.Finish(false); // no native dispatch: isolate the pre-copy
        } else {
            std::vector<Bridge::UavShadowEntry> synced;
            if (FAILED(CollectAndSyncOptUavShadows(list.get(), cmd, {}, &bridge, {},
                    std::span(&table, 1u), synced)) || synced.size() != 1u)
                return CaseResult::Fail("Translated compute pre-sync did not record");
        }
        if (list->textureStates.Lookup(depth.Get(), 0u) != D3D12_RESOURCE_STATE_DEPTH_READ ||
            list->textureStates.Lookup(depth.Get(), 1u) != D3D12_RESOURCE_STATE_DEPTH_WRITE)
            return CaseResult::Fail("Pre-sync did not preserve both depth states");

        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {twin, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd->ResourceBarrier(1u, &b);
        for (UINT s = 0u; s < slices; ++s) {
            D3D12_TEXTURE_COPY_LOCATION src{twin, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            src.SubresourceIndex = s;
            D3D12_TEXTURE_COPY_LOCATION dst{readback[path].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            dst.PlacedFootprint = footprints[s];
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cmd->ResourceBarrier(1u, &b);
    }
    list->RestoreTextureStates();
    const auto closeHr = ScarlettCommandList::Close(list.get());
    if (!gpu.CheckNoDebugErrors(reason)) return CaseResult::Fail(reason);
    if (FAILED(closeHr)) return CaseResult::Fail("Command list close failed");
    ID3D12CommandList* const submit[]{cmd};
    if (!gpu.SubmitAndWait(submit, 1u, reason) || !gpu.CheckNoDebugErrors(reason))
        return CaseResult::Fail(reason);
    for (UINT path = 0u; path < readback.size(); ++path) {
        std::vector<uint8_t> data(static_cast<SIZE_T>(bytes));
        if (!gpu.ReadbackBytes(readback[path].Get(), 0u, data.data(), data.size()))
            return CaseResult::Fail("Could not read back the twin");
        for (UINT s = 0u; s < slices; ++s) {
            for (UINT y = 0u; y < height; ++y) {
                for (UINT x = 0u; x < width; ++x) {
                    UINT16 value = 0u;
                    std::memcpy(&value, data.data() + footprints[s].Offset +
                        y * footprints[s].Footprint.RowPitch + x * sizeof(value), sizeof(value));
                    if (value != ((s ^ path) ? 0xffffu : 0u)) return CaseResult::Fail("Wrong depth slice contents");
                }
            }
        }
    }
    return CaseResult::Pass("Native and translated compute seeded both active D16 slices, preserved states; 0 debug errors");
}

// This internal entrypoint produces diagnostics, not a second machine-readable suite result.
inline int RunDepthPreSyncChild()
{
    test_runner::CaseContext ctx{};
    ctx.caseId = kDepthPreSyncCase;
    ctx.mandatory = ctx.requireGpu = true;
    const auto result = RunComputeDepthTwinPreSync(ctx);
    const bool passed = result.outcome == test_runner::CaseOutcome::Pass;
    std::printf("[compute-depth-presync-child] %s: %s\n", passed ? "PASS" : "FAIL", result.reason.c_str());
    return passed ? 0 : 1;
}

inline test_runner::CaseResult RunIsolatedComputeDepthTwinPreSync(const test_runner::CaseContext& ctx)
{
    using test_runner::CaseResult;
    if (ctx.options && ctx.options->selectedGroups.empty() && ctx.options->selectedCases.size() == 1u &&
        ctx.options->selectedCases.front() == kDepthPreSyncCase) {
        return RunComputeDepthTwinPreSync(ctx);
    }
    // Enabling the debug layer in a long-lived suite process removes previously created devices.
    // Only the private child runs the oracle. It cannot re-enter this registration.
    std::wstring exe(32768u, L'\0');
    const DWORD len = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (!len || len >= exe.size()) return CaseResult::Fail("Cannot resolve test executable");
    exe.resize(len);
    std::wstring cmd = L"\"" + exe + L"\" ";
    for (const char c : std::string_view(kDepthPreSyncChild)) cmd.push_back(static_cast<wchar_t>(c));
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION child{};
    std::fflush(nullptr);
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) {
        return CaseResult::Fail("Creating isolated depth test process failed: " + std::to_string(GetLastError()));
    }
    CloseHandle(child.hThread);
    const DWORD wait = WaitForSingleObject(child.hProcess, 60000u);
    DWORD code = 1u;
    if (wait != WAIT_OBJECT_0) {
        TerminateProcess(child.hProcess, 1u);
        (void)WaitForSingleObject(child.hProcess, 5000u);
    } else if (!GetExitCodeProcess(child.hProcess, &code)) {
        code = 1u;
    }
    CloseHandle(child.hProcess);
    if (wait != WAIT_OBJECT_0) return CaseResult::Fail("Isolated depth test did not exit within its deadline");
    if (code != 0u) return CaseResult::Fail("Isolated physical-GPU depth test failed: " + std::to_string(code));
    return CaseResult::Pass("Physical-GPU depth pre-sync passed in an isolated debug-layer process");
}

} // namespace pc_compat::tests
