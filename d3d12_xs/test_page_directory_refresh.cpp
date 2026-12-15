#include "memory/scarlett_translated_page_directory.h"
#include "memory/page_directory_test_access.h"
#include "memory/scarlett_backing_budget.h"
#include "memory/scarlett_buffer_alias_layout.h"
#include "memory/scarlett_writable_buffer_family.h"
#include "memory/scarlett_writable_buffer_publication.h"
#include "memory/scarlett_writable_buffer_initialization.h"
#include "scarlett_command_submission.h"
#include "uma_upload/uma_upload_uploader.h"
#include "memory/scarlett_texture_readback.h"
#include "scarlett_resource_proxy.h"
#include "scarlett_gpu_written_tracker.h"
#include "memory/scarlett_write_watch_journal.h"
#include "scarlett_resource_format_policy.h"
#include "scarlett_resource_bridge.h"
#include "memory/scarlett_mapped_identity.h"
#include "../xmem/xmem_region_metadata.h"
#include "test_common_runner.h"
#include "tests/fixtures/buffer_readback_fixture.h"
#include "tests/fixtures/guard_clock_fixture.h"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace pc_compat;
using translated_shader_cache::PageDirectoryEntry;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (false)

constexpr int kCasePass = 0;
constexpr int kCaseFail = 1;
constexpr int kCaseSkip = 2;

struct PageDirRunContext {
    ID3D12Device* device = nullptr;
    std::wstring xmemPath;
    bool requireXmem = false;
    bool requireInPlaceHw = false;
    bool explicitTarget = false;
};

struct Allocation {
    uint8_t* ptr = nullptr;
    ~Allocation() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
};

static HMODULE TryLoadXMemDll(const std::wstring& explicitPath) {
    return pc_compat::test_fixtures::TryLoadXMemModule(explicitPath);
}

static bool IsRequireInPlaceHwEnabled(const PageDirRunContext& ctx) noexcept {
    if (ctx.requireInPlaceHw) return true;
    wchar_t value[8]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_REQUIRE_INPLACE_HW", value, 8u);
    return len == 1u && value[0] == L'1';
}

// Exercise the actual host import, not just CPU aliasing. A driver that
// refuses existing-address heaps is a supported fallback, not a test failure.
static int CheckStaticGraphicsNativeHeap(const PageDirRunContext& ctx, std::string* outDetail) {
    ID3D12Device* const device = ctx.device;
    const bool requireHw = IsRequireInPlaceHwEnabled(ctx);
    const HMODULE xmem = TryLoadXMemDll(ctx.xmemPath);
    if (!xmem) {
        if (!ctx.xmemPath.empty() || ctx.requireXmem || ctx.explicitTarget) {
            if (outDetail) *outDetail = "xmem.dll unavailable (pass --xmem <path>)";
            return kCaseFail;
        }
        std::puts("SKIP: native static graphics heap (xmem unavailable)");
        if (outDetail) *outDetail = "xmem.dll not found (pass --xmem <path> or --require-xmem)";
        return kCaseSkip;
    }
    using VaFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
    using AllocFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    using FreeFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    const auto reserve = std::bit_cast<VaFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    const auto alloc = std::bit_cast<AllocFn>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"));
    const auto map = std::bit_cast<MapFn>(GetProcAddress(xmem, "XMemMapPhysicalPages"));
    const auto freePages = std::bit_cast<FreeFn>(GetProcAddress(xmem, "XMemFreePhysicalPages"));
    CHECK(reserve && alloc && map && freePages);
    constexpr size_t page = 65536;
    auto* title = static_cast<uint8_t*>(reserve(nullptr, 2 * page, 0x42000u, 7ull, PAGE_NOACCESS));
    CHECK(title && VirtualFree(title, page, MEM_RELEASE | 2u));
    ULONG_PTR pfns[2]{}, count = 2;
    CHECK(alloc(0x280ull, &count, pfns) && count == 2);
    for (size_t i = 0; i < 2; ++i) {
        auto* va = title + i * page;
        CHECK(reserve(va, page, 0x20406000u, 0x27ull, 0x1004u) == va);
        CHECK(map(va, 1, pfns + i) == va);
    }

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 2 * page;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_INPLACE_STATIC_XMEM", L"1"));
    ScarlettZeroCopyBufferBinding binding;
    HRESULT opened = DXGI_ERROR_UNSUPPORTED;
    {
        pc_compat::test_fixtures::ScopedEnvVar modeEnv(L"PC_COMPAT_INPLACE_HEAP", L"1");
        CHECK(QueryScarlettInPlaceHeapMode() == ScarlettInPlaceHeapMode::ForceOn);
        opened = TryOpenScarlettInPlaceBuffer(*device, title, desc, &binding,
            nullptr, false, {}, L"static graphics test", true);
    }
    if (SUCCEEDED(opened)) {
        CHECK(binding.Resource() && binding.ByteOffsetInResource() == 0);
        CHECK(binding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::None);
        CHECK(binding.Diagnostics().cpuReadbackSafe == !binding.Diagnostics().heapIsWriteCombined);
        const ScarlettInPlaceHeapSource openedSource = binding.Diagnostics().source;
        ComPtr<ID3D12Resource> native = binding.Resource();
        binding.Reset(); // GPU resource alone must retain the heap AND its independent view.
        title[0] = 0x53;
        title[page] = 0xa7;
        D3D12_HEAP_PROPERTIES readHeap{};
        readHeap.Type = D3D12_HEAP_TYPE_READBACK;
        readHeap.CreationNodeMask = readHeap.VisibleNodeMask = 1;
        desc.Width = 8;
        ComPtr<ID3D12Resource> readback;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&readHeap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.GetAddressOf()))));
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12Fence> fence;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(allocator.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))));
        list->CopyBufferRegion(readback.Get(), 0, native.Get(), 0, 4);
        list->CopyBufferRegion(readback.Get(), 4, native.Get(), page, 4);
        CHECK(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), 1)));
        CHECK(SUCCEEDED(pc_compat::test_fixtures::WaitForNativeFence(fence.Get(), 1ull, 10000u, nullptr, device)) &&
              fence->GetCompletedValue() == 1);
        void* data = nullptr;
        CHECK(SUCCEEDED(readback->Map(0, nullptr, &data)) && data);
        const auto* bytes = static_cast<const uint8_t*>(data);
        const bool shared = bytes[0] == 0x53 && bytes[4] == 0xa7;
        const D3D12_RANGE noWrite{0, 0};
        readback->Unmap(0, &noWrite);
        CHECK(shared);
        std::printf(
            "PASS: native static graphics heap reads live title writes after binding retirement (source=%s)\n",
            ScarlettInPlaceHeapSourceName(openedSource));
    } else {
        CHECK(SUCCEEDED(device->GetDeviceRemovedReason()));
        CHECK(binding.Diagnostics().failureReason != ScarlettInPlaceHeapFailureReason::None);
        std::printf(
            "SKIP: native static graphics heap declined by host (hr=0x%08lX reason=%s openHr=0x%08lX cpuPage=%s wc=%d)\n",
            static_cast<unsigned long>(opened),
            ScarlettInPlaceHeapFailureReasonName(binding.Diagnostics().failureReason),
            static_cast<unsigned long>(binding.Diagnostics().openHr),
            ScarlettInPlaceHeapCpuPagePropertyName(binding.Diagnostics().cpuPageProperty),
            binding.Diagnostics().heapIsWriteCombined ? 1 : 0);
        CHECK(!requireHw);
    }
    for (size_t i = 0; i < 2; ++i) {
        auto* va = title + i * page;
        CHECK(map(va, 1, nullptr) == va && VirtualFree(va, 0, MEM_RELEASE));
    }
    CHECK(freePages(2, pfns));
    // Keep the module loaded for the other cross-DLL tests.
    return 0;
}

// Verifies the three-API in-place heap capability matrix (Address1, Address,
// FileMapping), deterministic failure-reason & telemetry classification, and
// WC/readback/L0-UAV diagnostics while preserving host-unsupported paths as
// SKIP classifications rather than reporting them as PASS.
static int CheckInPlaceHeapCapabilityMatrix(const PageDirRunContext& ctx) {
    ID3D12Device* const device = ctx.device;
    const bool requireHw = IsRequireInPlaceHwEnabled(ctx);
    // Group by real PC_COMPAT_INPLACE_HEAP values; the guard restores the
    // launch-time value when this case exits, including CHECK early returns.
    std::optional<pc_compat::test_fixtures::ScopedEnvVar> modeEnv;
    struct VirtualAllocGuard {
        void* ptr = nullptr;
        ~VirtualAllocGuard() {
            if (ptr) {
                VirtualFree(ptr, 0, MEM_RELEASE);
            }
        }
    };
    struct ViewGuard {
        void* view = nullptr;
        ~ViewGuard() {
            if (view) {
                UnmapViewOfFile(view);
            }
        }
    };

    constexpr SIZE_T kPage = ScarlettInPlaceHeap::kAlignmentBytes;
    const auto makeBufferDesc = [](UINT64 widthBytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = widthBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = flags;
        return desc;
    };

    const ScarlettInPlaceHeapCapabilities caps = ProbeScarlettInPlaceHeapCapabilities(device, true);
    const LUID adapterLuid = device->GetAdapterLuid();
    CHECK(caps.probed);
    CHECK(caps.adapterLuid.LowPart == adapterLuid.LowPart &&
          caps.adapterLuid.HighPart == adapterLuid.HighPart);
    CHECK(caps.supportsOpenFromAddress1 == caps.address1.supported);
    CHECK(caps.supportsOpenFromAddress == caps.address0.supported);
    CHECK(caps.supportsOpenFromFileMapping == caps.fileMapping.supported);
    CHECK(caps.supportsAddress1PlacedBufferUav ==
          (caps.address1.supported && caps.address1.placedBufferUavSupported));
    CHECK(caps.supportsAddress0PlacedBufferUav ==
          (caps.address0.supported && caps.address0.placedBufferUavSupported));
    CHECK(caps.supportsFileMappingPlacedBufferUav ==
          (caps.fileMapping.supported && caps.fileMapping.placedBufferUavSupported));
    CHECK(caps.SupportsAddressZeroCopy() == (caps.address1.supported || caps.address0.supported));
    CHECK(caps.SupportsAddressPlacedBufferUav() ==
          (caps.supportsOpenFromAddress1 ? caps.supportsAddress1PlacedBufferUav
                                         : (caps.supportsOpenFromAddress && caps.supportsAddress0PlacedBufferUav)));
    CHECK(caps.SupportsFileMappingPlacedBufferUav() ==
          (caps.supportsOpenFromFileMapping && caps.supportsFileMappingPlacedBufferUav));
    CHECK(caps.supportsPlacedBufferUav ==
          (caps.address1.placedBufferUavSupported ||
           caps.address0.placedBufferUavSupported ||
           caps.fileMapping.placedBufferUavSupported));

    const auto verifyProbePath = [](const char* label, const ScarlettInPlaceHeapPathProbe& p) -> int {
        if (p.supported) {
            CHECK(p.attempted && p.heapOpened && SUCCEEDED(p.openHr) && SUCCEEDED(p.bufferHr));
            CHECK(p.failureReason == ScarlettInPlaceHeapFailureReason::None);
            CHECK(p.cpuReadbackSafe == !p.isWriteCombined);
            CHECK(p.placedBufferUavSupported == SUCCEEDED(p.uavHr));
            std::printf(
                "PASS: in-place probe %s supported (openHr=0x%08lX bufHr=0x%08lX uavHr=0x%08lX uav=%d cpuPage=%s wc=%d readbackSafe=%d)\n",
                label,
                static_cast<unsigned long>(p.openHr),
                static_cast<unsigned long>(p.bufferHr),
                static_cast<unsigned long>(p.uavHr),
                p.placedBufferUavSupported ? 1 : 0,
                ScarlettInPlaceHeapCpuPagePropertyName(p.cpuPageProperty),
                p.isWriteCombined ? 1 : 0,
                p.cpuReadbackSafe ? 1 : 0);
        } else {
            CHECK(p.failureReason != ScarlettInPlaceHeapFailureReason::None);
            CHECK(!p.placedBufferUavSupported && !p.cpuReadbackSafe);
            if (!p.attempted) {
                CHECK(p.failureReason == ScarlettInPlaceHeapFailureReason::InterfaceUnavailable ||
                      p.failureReason == ScarlettInPlaceHeapFailureReason::ProbeAllocationFailed);
            } else if (!p.heapOpened) {
                CHECK(FAILED(p.openHr));
            } else {
                CHECK(FAILED(p.bufferHr));
            }
            std::printf(
                "SKIP: in-place probe %s unsupported by host (reason=%s openHr=0x%08lX bufHr=0x%08lX uavHr=0x%08lX)\n",
                label,
                ScarlettInPlaceHeapFailureReasonName(p.failureReason),
                static_cast<unsigned long>(p.openHr),
                static_cast<unsigned long>(p.bufferHr),
                static_cast<unsigned long>(p.uavHr));
        }
        return 0;
    };
    CHECK(verifyProbePath("Address1", caps.address1) == 0);
    CHECK(verifyProbePath("Address", caps.address0) == 0);
    CHECK(verifyProbePath("FileMapping", caps.fileMapping) == 0);

    VirtualAllocGuard rwSpan;
    rwSpan.ptr = VirtualAlloc(nullptr, 2u * kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(rwSpan.ptr != nullptr);

    pc_compat::test_fixtures::ScopedHandle section;
    section.Reset(CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u, static_cast<DWORD>(2u * kPage), nullptr));
    CHECK(section.Get() != nullptr);
    ViewGuard sectionView;
    sectionView.view = MapViewOfFile(section.Get(), FILE_MAP_ALL_ACCESS, 0u, 0u, 2u * kPage);
    CHECK(sectionView.view != nullptr);

    // Lightweight direct queue + upload/readback/UAV helpers for real GPU data-path checks.
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(allocator.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateCommandList(0u, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(cmdList.GetAddressOf()))));
    CHECK(SUCCEEDED(cmdList->Close()));
    uint64_t nextFenceVal = 1ull;

    D3D12_HEAP_PROPERTIES rbHeapProps{};
    rbHeapProps.Type = D3D12_HEAP_TYPE_READBACK;
    rbHeapProps.CreationNodeMask = rbHeapProps.VisibleNodeMask = 1u;
    ComPtr<ID3D12Resource> rbBuf;
    const auto smallBufDesc = makeBufferDesc(256u);
    CHECK(SUCCEEDED(device->CreateCommittedResource(
        &rbHeapProps, D3D12_HEAP_FLAG_NONE, &smallBufDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf()))));

    D3D12_HEAP_PROPERTIES upHeapProps{};
    upHeapProps.Type = D3D12_HEAP_TYPE_UPLOAD;
    upHeapProps.CreationNodeMask = upHeapProps.VisibleNodeMask = 1u;
    ComPtr<ID3D12Resource> upBuf;
    CHECK(SUCCEEDED(device->CreateCommittedResource(
        &upHeapProps, D3D12_HEAP_FLAG_NONE, &smallBufDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upBuf.GetAddressOf()))));

    D3D12_DESCRIPTOR_HEAP_DESC visHeapDesc{};
    visHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    visHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    visHeapDesc.NumDescriptors = 1u;
    ComPtr<ID3D12DescriptorHeap> uavVisHeap;
    CHECK(SUCCEEDED(device->CreateDescriptorHeap(&visHeapDesc, IID_PPV_ARGS(uavVisHeap.GetAddressOf()))));

    D3D12_DESCRIPTOR_HEAP_DESC cpuHeapDesc = visHeapDesc;
    cpuHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ComPtr<ID3D12DescriptorHeap> uavCpuHeap;
    CHECK(SUCCEEDED(device->CreateDescriptorHeap(&cpuHeapDesc, IID_PPV_ARGS(uavCpuHeap.GetAddressOf()))));

    auto submitAndWait = [&]() -> bool {
        ID3D12CommandList* lists[] = {cmdList.Get()};
        queue->ExecuteCommandLists(1u, lists);
        const uint64_t val = nextFenceVal++;
        if (FAILED(queue->Signal(fence.Get(), val))) {
            return false;
        }
        return SUCCEEDED(pc_compat::test_fixtures::WaitForNativeFence(fence.Get(), val, 10000u, nullptr, device));
    };

    auto gpuReadDword = [&](ID3D12Resource* src, UINT64 offset, uint32_t& outVal) -> bool {
        outVal = 0u;
        if (FAILED(allocator->Reset()) || FAILED(cmdList->Reset(allocator.Get(), nullptr))) {
            return false;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmdList->ResourceBarrier(1u, &b);
        cmdList->CopyBufferRegion(rbBuf.Get(), 0ull, src, offset, sizeof(uint32_t));
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        cmdList->ResourceBarrier(1u, &b);
        if (FAILED(cmdList->Close()) || !submitAndWait()) {
            return false;
        }
        void* mapped = nullptr;
        const D3D12_RANGE readRange{0u, sizeof(uint32_t)};
        if (FAILED(rbBuf->Map(0u, &readRange, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(&outVal, mapped, sizeof(uint32_t));
        const D3D12_RANGE noWrite{0u, 0u};
        rbBuf->Unmap(0u, &noWrite);
        return true;
    };

    auto gpuWriteDword = [&](ID3D12Resource* dst, UINT64 offset, uint32_t val) -> bool {
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0u, 0u};
        if (FAILED(upBuf->Map(0u, &noRead, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(mapped, &val, sizeof(uint32_t));
        const D3D12_RANGE writeRange{0u, sizeof(uint32_t)};
        upBuf->Unmap(0u, &writeRange);
        if (FAILED(allocator->Reset()) || FAILED(cmdList->Reset(allocator.Get(), nullptr))) {
            return false;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        cmdList->ResourceBarrier(1u, &b);
        cmdList->CopyBufferRegion(dst, offset, upBuf.Get(), 0ull, sizeof(uint32_t));
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        cmdList->ResourceBarrier(1u, &b);
        return SUCCEEDED(cmdList->Close()) && submitAndWait();
    };

    auto gpuClearUavUint = [&](ID3D12Resource* uavBuf, UINT64 widthBytes, uint32_t clearVal) -> bool {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = DXGI_FORMAT_R32_UINT;
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uavDesc.Buffer.FirstElement = 0ull;
        uavDesc.Buffer.NumElements = static_cast<UINT>(widthBytes / sizeof(uint32_t));
        uavDesc.Buffer.StructureByteStride = 0u;
        uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
        device->CreateUnorderedAccessView(
            uavBuf, nullptr, &uavDesc, uavCpuHeap->GetCPUDescriptorHandleForHeapStart());
        device->CreateUnorderedAccessView(
            uavBuf, nullptr, &uavDesc, uavVisHeap->GetCPUDescriptorHandleForHeapStart());

        if (FAILED(allocator->Reset()) || FAILED(cmdList->Reset(allocator.Get(), nullptr))) {
            return false;
        }
        ID3D12DescriptorHeap* heaps[] = {uavVisHeap.Get()};
        cmdList->SetDescriptorHeaps(1u, heaps);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {uavBuf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        cmdList->ResourceBarrier(1u, &b);
        const UINT clearValues[4] = {clearVal, clearVal, clearVal, clearVal};
        cmdList->ClearUnorderedAccessViewUint(
            uavVisHeap->GetGPUDescriptorHandleForHeapStart(),
            uavCpuHeap->GetCPUDescriptorHandleForHeapStart(),
            uavBuf, clearValues, 0u, nullptr);
        D3D12_RESOURCE_BARRIER post[2]{};
        post[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        post[0].UAV.pResource = uavBuf;
        post[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        post[1].Transition = {uavBuf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON};
        cmdList->ResourceBarrier(2u, post);
        return SUCCEEDED(cmdList->Close()) && submitAndWait();
    };

    // Deterministic failure-reason & telemetry checks (independent of host support).
    const auto beforeSnap = ScarlettInPlaceHeapTelemetry::Instance().Snapshot();
    {
        modeEnv.emplace(L"PC_COMPAT_INPLACE_HEAP", L"0");
        CHECK(QueryScarlettInPlaceHeapMode() == ScarlettInPlaceHeapMode::Disabled);
        ScarlettInPlaceHeap disabledAddr;
        CHECK(disabledAddr.OpenFromAddress(device, rwSpan.ptr, kPage) == DXGI_ERROR_UNSUPPORTED);
        CHECK(disabledAddr.LastDiagnostics().failureReason == ScarlettInPlaceHeapFailureReason::ModeDisabled);
        CHECK(!disabledAddr.LastDiagnostics().IsHardwareUnsupported());

        ScarlettInPlaceHeap disabledMap;
        CHECK(disabledMap.OpenFromFileMapping(device, section.Get(), kPage, sectionView.view) ==
              DXGI_ERROR_UNSUPPORTED);
        CHECK(disabledMap.LastDiagnostics().failureReason == ScarlettInPlaceHeapFailureReason::ModeDisabled);
        CHECK(!disabledMap.LastDiagnostics().IsHardwareUnsupported());
    }
    {
        modeEnv.emplace(L"PC_COMPAT_INPLACE_HEAP", L"1");
        CHECK(QueryScarlettInPlaceHeapMode() == ScarlettInPlaceHeapMode::ForceOn);

        ScarlettInPlaceHeap alignHeap;
        ScarlettInPlaceHeapOpenOptions alignOpts{};
        alignOpts.allowSubrangeRounding = false;
        CHECK(alignHeap.OpenFromAddress(
                  device, static_cast<const uint8_t*>(rwSpan.ptr) + 4096u, kPage, alignOpts) == E_INVALIDARG);
        CHECK(alignHeap.LastDiagnostics().failureReason == ScarlettInPlaceHeapFailureReason::AlignmentRequired);

        ScarlettInPlaceHeap sizeHeap;
        ScarlettInPlaceHeapOpenOptions sizeOpts{};
        sizeOpts.minHeapBytes = 2u * kPage;
        CHECK(sizeHeap.OpenFromAddress(device, rwSpan.ptr, kPage, sizeOpts) == DXGI_ERROR_UNSUPPORTED);
        CHECK(sizeHeap.LastDiagnostics().failureReason == ScarlettInPlaceHeapFailureReason::SizeOutOfRange);

        VirtualAllocGuard reservedOnly;
        reservedOnly.ptr = VirtualAlloc(nullptr, kPage, MEM_RESERVE, PAGE_NOACCESS);
        CHECK(reservedOnly.ptr != nullptr);
        ScarlettInPlaceHeap uncommittedHeap;
        CHECK(uncommittedHeap.OpenFromAddress(device, reservedOnly.ptr, kPage) == E_INVALIDARG);
        CHECK(uncommittedHeap.LastDiagnostics().failureReason == ScarlettInPlaceHeapFailureReason::CpuSpanNotCommitted);

        // Uncommitted and partially committed SEC_RESERVE sections must fail cleanly.
        pc_compat::test_fixtures::ScopedHandle reserveSection;
        reserveSection.Reset(CreateFileMappingW(
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
            0u, static_cast<DWORD>(2u * kPage), nullptr));
        CHECK(reserveSection.Get() != nullptr);
        {
            ScarlettInPlaceHeap secReserveHeap;
            CHECK(secReserveHeap.OpenFromFileMapping(device, reserveSection.Get(), kPage, nullptr) ==
                  E_INVALIDARG);
            CHECK(secReserveHeap.LastDiagnostics().failureReason ==
                  ScarlettInPlaceHeapFailureReason::SectionNotCommitted);
        }
        {
            ViewGuard reserveView;
            reserveView.view = MapViewOfFile(reserveSection.Get(), FILE_MAP_ALL_ACCESS, 0u, 0u, 2u * kPage);
            CHECK(reserveView.view != nullptr);
            CHECK(VirtualAlloc(reserveView.view, kPage, MEM_COMMIT, PAGE_READWRITE) == reserveView.view);
            ScarlettInPlaceHeap secPartialHeap;
            CHECK(secPartialHeap.OpenFromFileMapping(device, reserveSection.Get(), kPage, reserveView.view) ==
                  E_INVALIDARG);
            CHECK(secPartialHeap.LastDiagnostics().failureReason ==
                  ScarlettInPlaceHeapFailureReason::SectionNotCommitted);
        }

        VirtualAllocGuard noAccess;
        noAccess.ptr = VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
        CHECK(noAccess.ptr != nullptr);
        ScarlettInPlaceHeap unreadableHeap;
        CHECK(unreadableHeap.OpenFromAddress(device, noAccess.ptr, kPage) == HRESULT_FROM_WIN32(ERROR_NOACCESS));
        CHECK(unreadableHeap.LastDiagnostics().failureReason == ScarlettInPlaceHeapFailureReason::CpuPagesNotReadable);

        VirtualAllocGuard readOnly;
        readOnly.ptr = VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READONLY);
        CHECK(readOnly.ptr != nullptr);
        ScarlettInPlaceHeap nonWritableHeap;
        ScarlettInPlaceHeapOpenOptions writeOpts{};
        writeOpts.requireWritableCpuPages = true;
        CHECK(nonWritableHeap.OpenFromAddress(device, readOnly.ptr, kPage, writeOpts) ==
              HRESULT_FROM_WIN32(ERROR_NOACCESS));
        CHECK(nonWritableHeap.LastDiagnostics().failureReason == ScarlettInPlaceHeapFailureReason::CpuPagesNotWritable);

        VirtualAllocGuard wcPage;
        wcPage.ptr = VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (!wcPage.ptr) {
            wcPage.ptr = VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE | PAGE_NOCACHE);
        }
        if (wcPage.ptr) {
            ScarlettInPlaceHeap wcHeap;
            ScarlettInPlaceHeapOpenOptions rbOpts{};
            rbOpts.requireCpuReadbackSafe = true;
            CHECK(wcHeap.OpenFromAddress(device, wcPage.ptr, kPage, rbOpts) == DXGI_ERROR_UNSUPPORTED);
            CHECK(wcHeap.LastDiagnostics().failureReason ==
                  ScarlettInPlaceHeapFailureReason::CpuReadbackUnsafeWriteCombined);
            CHECK(wcHeap.LastDiagnostics().cpuPagesWriteCombined &&
                  wcHeap.LastDiagnostics().heapIsWriteCombined &&
                  !wcHeap.LastDiagnostics().cpuReadbackSafe);
        } else {
            std::puts("SKIP: WC/uncached CPU page allocation unavailable for readback-safety check");
        }

        ScarlettZeroCopyBufferBinding bridgeBinding;
        D3D12_RESOURCE_DESC texDesc{};
        texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Width = 64u;
        texDesc.Height = 64u;
        texDesc.DepthOrArraySize = 1u;
        texDesc.MipLevels = 1u;
        texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texDesc.SampleDesc.Count = 1u;
        CHECK(TryOpenScarlettInPlaceBuffer(*device, rwSpan.ptr, texDesc, &bridgeBinding) == DXGI_ERROR_UNSUPPORTED);
        CHECK(bridgeBinding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::UnsupportedResourceDesc);

        const auto rtDesc = makeBufferDesc(kPage, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        CHECK(TryOpenScarlettInPlaceBuffer(*device, rwSpan.ptr, rtDesc, &bridgeBinding) == DXGI_ERROR_UNSUPPORTED);
        CHECK(bridgeBinding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::UnsupportedResourceFlags);

        const auto uavDesc = makeBufferDesc(kPage, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        CHECK(TryOpenScarlettInPlaceBuffer(
                  *device, rwSpan.ptr, uavDesc, &bridgeBinding, nullptr, false, {}, nullptr, true) ==
              DXGI_ERROR_UNSUPPORTED);
        CHECK(bridgeBinding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::StaticGraphicsPolicyRejected);
    }
    const auto afterDeterministicSnap = ScarlettInPlaceHeapTelemetry::Instance().Snapshot();
    CHECK(afterDeterministicSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::ModeDisabled) ==
          beforeSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::ModeDisabled) + 2ull);
    CHECK(afterDeterministicSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::AlignmentRequired) ==
          beforeSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::AlignmentRequired) + 1ull);
    CHECK(afterDeterministicSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::SizeOutOfRange) ==
          beforeSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::SizeOutOfRange) + 1ull);
    CHECK(afterDeterministicSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::CpuSpanNotCommitted) ==
          beforeSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::CpuSpanNotCommitted) + 1ull);
    CHECK(afterDeterministicSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::SectionNotCommitted) ==
          beforeSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::SectionNotCommitted) + 2ull);
    CHECK(afterDeterministicSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::CpuPagesNotReadable) ==
          beforeSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::CpuPagesNotReadable) + 1ull);
    CHECK(afterDeterministicSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::CpuPagesNotWritable) ==
          beforeSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::CpuPagesNotWritable) + 1ull);
    CHECK(afterDeterministicSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::UnsupportedResourceDesc) ==
          beforeSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::UnsupportedResourceDesc) + 1ull);
    CHECK(afterDeterministicSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::UnsupportedResourceFlags) ==
          beforeSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::UnsupportedResourceFlags) + 1ull);
    CHECK(afterDeterministicSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::StaticGraphicsPolicyRejected) ==
          beforeSnap.FallbackCount(ScarlettInPlaceHeapFailureReason::StaticGraphicsPolicyRejected) + 1ull);
    std::puts("PASS: in-place failure-reason and telemetry classification verified");

    // Live Auto-mode verification: distinguish actual success from unsupported hardware.
    modeEnv.emplace(L"PC_COMPAT_INPLACE_HEAP", L"auto");
    CHECK(QueryScarlettInPlaceHeapMode() == ScarlettInPlaceHeapMode::Auto);
    {
        ScarlettZeroCopyBufferBinding addrBinding;
        const auto fullDesc = makeBufferDesc(2u * kPage);
        const auto beforeLive = ScarlettInPlaceHeapTelemetry::Instance().Snapshot();
        const HRESULT addrHr = TryOpenScarlettInPlaceBuffer(
            *device, rwSpan.ptr, fullDesc, &addrBinding, nullptr, false, {}, L"inplace addr test", false);
        if (caps.SupportsAddressZeroCopy()) {
            CHECK(SUCCEEDED(addrHr));
            CHECK(addrBinding.Resource() != nullptr && addrBinding.ByteOffsetInResource() == 0u);
            CHECK(addrBinding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::None);
            const ScarlettInPlaceHeapSource expectedSource = caps.address1.supported
                ? ScarlettInPlaceHeapSource::Address1
                : ScarlettInPlaceHeapSource::Address;
            CHECK(addrBinding.Diagnostics().source == expectedSource);
            CHECK(addrBinding.Diagnostics().cpuReadbackSafe == !addrBinding.Diagnostics().heapIsWriteCombined);
            CHECK(!addrBinding.Diagnostics().hasUav);
            const auto midLive = ScarlettInPlaceHeapTelemetry::Instance().Snapshot();
            CHECK(midLive.inPlaceHeapCreated == beforeLive.inPlaceHeapCreated + 1ull);
            CHECK(midLive.inPlaceHeapLiveCount == beforeLive.inPlaceHeapLiveCount + 1ull);
            // Verify real GPU read and GPU write visibility on the in-place address buffer.
            {
                auto* cpuBytes = static_cast<uint8_t*>(rwSpan.ptr);
                const uint32_t kCpuWord = 0xA11CE001u;
                const uint32_t kGpuWord = 0xB0B00002u;
                std::memcpy(cpuBytes, &kCpuWord, sizeof(kCpuWord));
                uint32_t gpuObserved = 0u;
                CHECK(gpuReadDword(addrBinding.Resource(), 0ull, gpuObserved));
                CHECK(gpuObserved == kCpuWord);
                CHECK(gpuWriteDword(addrBinding.Resource(), 256ull, kGpuWord));
                uint32_t cpuObserved = 0u;
                std::memcpy(&cpuObserved, cpuBytes + 256u, sizeof(cpuObserved));
                CHECK(cpuObserved == kGpuWord);
            }
            std::printf(
                "PASS: in-place address heap GPU read/write verified (source=%s cpuPage=%s wc=%d readbackSafe=%d)\n",
                ScarlettInPlaceHeapSourceName(addrBinding.Diagnostics().source),
                ScarlettInPlaceHeapCpuPagePropertyName(addrBinding.Diagnostics().cpuPageProperty),
                addrBinding.Diagnostics().heapIsWriteCombined ? 1 : 0,
                addrBinding.Diagnostics().cpuReadbackSafe ? 1 : 0);
            addrBinding.Reset();
            CHECK(ScarlettInPlaceHeapTelemetry::Instance().Snapshot().inPlaceHeapLiveCount ==
                  beforeLive.inPlaceHeapLiveCount);

            // A view imported by address is a different driver path from
            // importing its section handle. The title CopyMemory source is
            // a mapped view, so probe that path with actual GPU readback.
            ScarlettInPlaceHeap mappedAddressHeap;
            const HRESULT mappedAddressHr = mappedAddressHeap.OpenFromAddress(
                device, sectionView.view, kPage);
            std::printf("Mapped source address import hr=0x%08lX\n",
                        static_cast<unsigned long>(mappedAddressHr));
            if (SUCCEEDED(mappedAddressHr)) {
                const uint32_t mappedSourceWord = 0xA163F024u;
                std::memcpy(sectionView.view, &mappedSourceWord, sizeof(mappedSourceWord));
                uint32_t gpuMappedSourceWord = 0u;
                CHECK(gpuReadDword(mappedAddressHeap.Resource(), 0ull, gpuMappedSourceWord));
                CHECK(gpuMappedSourceWord == mappedSourceWord);
                std::puts("PASS: address import read original mapped source bytes on the GPU");
                CHECK(SUCCEEDED(mappedAddressHeap.ResetAndRelease()));
            }

            // Sub-range test distinguishes Address1 support from Address0-only hosts.
            ScarlettInPlaceHeap subrangeHeap;
            ScarlettInPlaceHeapOpenOptions subOpts{};
            subOpts.allowSubrangeRounding = false;
            const HRESULT subHr = subrangeHeap.OpenFromAddress(
                device, static_cast<const uint8_t*>(rwSpan.ptr) + kPage, kPage, subOpts);
            if (caps.address1.supported) {
                CHECK(SUCCEEDED(subHr) && subrangeHeap.Source() == ScarlettInPlaceHeapSource::Address1);
                auto* page0 = static_cast<uint8_t*>(rwSpan.ptr);
                auto* page1 = page0 + kPage;
                const uint32_t kPage0Sentinel = 0xDEADBEEFu;
                const uint32_t kSubCpuWord0 = 0x51A1C0DEu;
                const uint32_t kSubCpuWord1 = 0x51A1BEEFu;
                const uint32_t kSubGpuWord = 0x600DF00Du;
                std::memcpy(page0, &kPage0Sentinel, sizeof(kPage0Sentinel));
                std::memcpy(page1, &kSubCpuWord0, sizeof(kSubCpuWord0));
                std::memcpy(page1 + 256u, &kSubCpuWord1, sizeof(kSubCpuWord1));
                uint32_t read0 = 0u;
                uint32_t read1 = 0u;
                CHECK(gpuReadDword(subrangeHeap.Resource(), 0ull, read0) && read0 == kSubCpuWord0);
                CHECK(gpuReadDword(subrangeHeap.Resource(), 256ull, read1) && read1 == kSubCpuWord1);
                CHECK(gpuWriteDword(subrangeHeap.Resource(), 512ull, kSubGpuWord));
                uint32_t cpuSubObserved = 0u;
                uint32_t sentinelAfter = 0u;
                std::memcpy(&cpuSubObserved, page1 + 512u, sizeof(cpuSubObserved));
                std::memcpy(&sentinelAfter, page0, sizeof(sentinelAfter));
                CHECK(cpuSubObserved == kSubGpuWord && sentinelAfter == kPage0Sentinel);
                std::puts("PASS: in-place Address1 sub-range heap GPU read/write verified");
            } else {
                CHECK(FAILED(subHr));
                CHECK(subrangeHeap.LastDiagnostics().failureReason ==
                      ScarlettInPlaceHeapFailureReason::SubrangeRequiresAddress1);
                CHECK(subrangeHeap.LastDiagnostics().IsHardwareUnsupported());
                std::puts("SKIP: in-place sub-range heap unsupported without Address1");
            }

            // L0 UAV capability verification.
            ScarlettZeroCopyBufferBinding uavBinding;
            const auto uavDesc = makeBufferDesc(2u * kPage, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            const HRESULT uavHr = TryOpenScarlettInPlaceBuffer(
                *device, rwSpan.ptr, uavDesc, &uavBinding, nullptr, false, {}, L"inplace addr uav", false);
            const bool expectedAddrUav = caps.address1.supported
                ? caps.address1.placedBufferUavSupported
                : caps.address0.placedBufferUavSupported;
            if (expectedAddrUav) {
                CHECK(SUCCEEDED(uavHr) && uavBinding.Diagnostics().hasUav && SUCCEEDED(uavBinding.Diagnostics().uavHr));
                auto* cpuBytes = static_cast<uint8_t*>(rwSpan.ptr);
                const uint32_t kBeforeUav = 0x11223344u;
                const uint32_t kUavClearVal = 0x7A7B7C7Du;
                std::memcpy(cpuBytes, &kBeforeUav, sizeof(kBeforeUav));
                uint32_t beforeRead = 0u;
                CHECK(gpuReadDword(uavBinding.Resource(), 0ull, beforeRead) && beforeRead == kBeforeUav);
                CHECK(gpuClearUavUint(uavBinding.Resource(), 2u * kPage, kUavClearVal));
                uint32_t cpuWord0 = 0u;
                uint32_t cpuWordPage1 = 0u;
                uint32_t gpuWord0 = 0u;
                uint32_t gpuWordPage1 = 0u;
                std::memcpy(&cpuWord0, cpuBytes, sizeof(cpuWord0));
                std::memcpy(&cpuWordPage1, cpuBytes + kPage, sizeof(cpuWordPage1));
                CHECK(gpuReadDword(uavBinding.Resource(), 0ull, gpuWord0));
                CHECK(gpuReadDword(uavBinding.Resource(), kPage, gpuWordPage1));
                CHECK(cpuWord0 == kUavClearVal && cpuWordPage1 == kUavClearVal);
                CHECK(gpuWord0 == kUavClearVal && gpuWordPage1 == kUavClearVal);
                std::puts("PASS: in-place address L0 UAV buffer GPU clear + CPU/GPU readback verified");
            } else {
                CHECK(FAILED(uavHr));
                CHECK(uavBinding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::PlacedBufferUavUnsupported);
                CHECK(uavBinding.Diagnostics().IsHardwareUnsupported() && FAILED(uavBinding.Diagnostics().uavHr));
                std::printf(
                    "SKIP: in-place address L0 UAV unsupported by host (uavHr=0x%08lX)\n",
                    static_cast<unsigned long>(uavBinding.Diagnostics().uavHr));
            }

            // CPU readback safety verification.
            ScarlettZeroCopyBufferBinding rbBinding;
            const HRESULT rbHr = TryOpenScarlettInPlaceBuffer(
                *device, rwSpan.ptr, fullDesc, &rbBinding, nullptr, true, {}, L"inplace addr rb", false);
            if (caps.addressHeapIsWriteCombined) {
                CHECK(rbHr == DXGI_ERROR_UNSUPPORTED);
                CHECK(rbBinding.Diagnostics().failureReason ==
                      ScarlettInPlaceHeapFailureReason::CpuReadbackUnsafeWriteCombined);
                CHECK(rbBinding.Diagnostics().heapIsWriteCombined && !rbBinding.Diagnostics().cpuReadbackSafe);
                std::puts("PASS: WC in-place address heap rejected when CPU readback safety is required");
            } else {
                CHECK(SUCCEEDED(rbHr) && rbBinding.Diagnostics().cpuReadbackSafe && !rbBinding.Diagnostics().heapIsWriteCombined);
                std::puts("PASS: readback-safe in-place address heap succeeded");
            }
        } else {
            CHECK(addrHr == DXGI_ERROR_UNSUPPORTED);
            CHECK(addrBinding.Diagnostics().IsHardwareUnsupported());
            CHECK(addrBinding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::HardwareUnsupported ||
                  addrBinding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::InterfaceUnavailable);
            std::printf(
                "SKIP: in-place address heap unsupported by host (reason=%s openHr=0x%08lX)\n",
                ScarlettInPlaceHeapFailureReasonName(addrBinding.Diagnostics().failureReason),
                static_cast<unsigned long>(addrBinding.Diagnostics().openHr));
            CHECK(!requireHw);
        }
    }

    {
        ScarlettZeroCopyBufferBinding mapBinding;
        const auto mapDesc = makeBufferDesc(kPage);
        const HRESULT mapHr = TryOpenScarlettInPlaceBuffer(
            *device, sectionView.view, mapDesc, &mapBinding, section.Get(), false, {}, L"inplace map test", false);
        if (caps.supportsOpenFromFileMapping) {
            CHECK(SUCCEEDED(mapHr));
            CHECK(mapBinding.Resource() != nullptr && mapBinding.Diagnostics().source == ScarlettInPlaceHeapSource::FileMapping);
            CHECK(mapBinding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::None);
            CHECK(mapBinding.Diagnostics().cpuReadbackSafe == !mapBinding.Diagnostics().heapIsWriteCombined);
            // Verify placed buffer honors requestedBytes (kPage) inside the larger 2*kPage section heap.
            CHECK(mapBinding.Resource()->GetDesc().Width == kPage);
            CHECK(mapBinding.inPlaceHeap->BufferSizeBytes() == kPage);
            CHECK(mapBinding.inPlaceHeap->HeapSizeBytes() == 2u * kPage);
            {
                auto* secBytes = static_cast<uint8_t*>(sectionView.view);
                const uint32_t kMapCpuWord = 0xF11E1234u;
                const uint32_t kMapGpuWord = 0xCAFEBABEu;
                std::memcpy(secBytes, &kMapCpuWord, sizeof(kMapCpuWord));
                uint32_t gpuRead = 0u;
                CHECK(gpuReadDword(mapBinding.Resource(), 0ull, gpuRead) && gpuRead == kMapCpuWord);
                CHECK(gpuWriteDword(mapBinding.Resource(), 1024ull, kMapGpuWord));
                uint32_t cpuRead = 0u;
                std::memcpy(&cpuRead, secBytes + 1024u, sizeof(cpuRead));
                CHECK(cpuRead == kMapGpuWord);
            }
            std::printf(
                "PASS: in-place file-mapping heap GPU read/write & sub-size verified (cpuPage=%s wc=%d readbackSafe=%d)\n",
                ScarlettInPlaceHeapCpuPagePropertyName(mapBinding.Diagnostics().cpuPageProperty),
                mapBinding.Diagnostics().heapIsWriteCombined ? 1 : 0,
                mapBinding.Diagnostics().cpuReadbackSafe ? 1 : 0);
            mapBinding.Reset();

            ScarlettZeroCopyBufferBinding mapUavBinding;
            const auto mapUavDesc = makeBufferDesc(kPage, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            const HRESULT mapUavHr = TryOpenScarlettInPlaceBuffer(
                *device, sectionView.view, mapUavDesc, &mapUavBinding, section.Get(), false, {},
                L"inplace map uav", false);
            if (caps.fileMapping.placedBufferUavSupported) {
                CHECK(SUCCEEDED(mapUavHr) && mapUavBinding.Diagnostics().hasUav && SUCCEEDED(mapUavBinding.Diagnostics().uavHr));
                auto* secBytes = static_cast<uint8_t*>(sectionView.view);
                const uint32_t kBeforeMapUav = 0x22334455u;
                const uint32_t kMapUavClearVal = 0x6E6F7071u;
                std::memcpy(secBytes, &kBeforeMapUav, sizeof(kBeforeMapUav));
                uint32_t beforeRead = 0u;
                CHECK(gpuReadDword(mapUavBinding.Resource(), 0ull, beforeRead) && beforeRead == kBeforeMapUav);
                CHECK(gpuClearUavUint(mapUavBinding.Resource(), kPage, kMapUavClearVal));
                uint32_t cpuWord0 = 0u;
                uint32_t cpuWord4k = 0u;
                uint32_t gpuWord0 = 0u;
                uint32_t gpuWord4k = 0u;
                std::memcpy(&cpuWord0, secBytes, sizeof(cpuWord0));
                std::memcpy(&cpuWord4k, secBytes + 4096u, sizeof(cpuWord4k));
                CHECK(gpuReadDword(mapUavBinding.Resource(), 0ull, gpuWord0));
                CHECK(gpuReadDword(mapUavBinding.Resource(), 4096ull, gpuWord4k));
                CHECK(cpuWord0 == kMapUavClearVal && cpuWord4k == kMapUavClearVal);
                CHECK(gpuWord0 == kMapUavClearVal && gpuWord4k == kMapUavClearVal);
                std::puts("PASS: in-place file-mapping L0 UAV buffer GPU clear + CPU/GPU readback verified");
            } else {
                CHECK(FAILED(mapUavHr));
                CHECK(mapUavBinding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::PlacedBufferUavUnsupported);
                CHECK(mapUavBinding.Diagnostics().IsHardwareUnsupported() && FAILED(mapUavBinding.Diagnostics().uavHr));
                std::printf(
                    "SKIP: in-place file-mapping L0 UAV unsupported by host (uavHr=0x%08lX)\n",
                    static_cast<unsigned long>(mapUavBinding.Diagnostics().uavHr));
            }

            ScarlettZeroCopyBufferBinding mapRbBinding;
            const HRESULT mapRbHr = TryOpenScarlettInPlaceBuffer(
                *device, sectionView.view, mapDesc, &mapRbBinding, section.Get(), true, {},
                L"inplace map rb", false);
            if (caps.fileMappingHeapIsWriteCombined) {
                CHECK(mapRbHr == DXGI_ERROR_UNSUPPORTED);
                CHECK(mapRbBinding.Diagnostics().failureReason ==
                      ScarlettInPlaceHeapFailureReason::CpuReadbackUnsafeWriteCombined);
                std::puts("PASS: WC in-place file-mapping heap rejected when CPU readback safety is required");
            } else {
                CHECK(SUCCEEDED(mapRbHr) && mapRbBinding.Diagnostics().cpuReadbackSafe && !mapRbBinding.Diagnostics().heapIsWriteCombined);
                std::puts("PASS: readback-safe in-place file-mapping heap succeeded");
            }
        } else {
            CHECK(mapHr == DXGI_ERROR_UNSUPPORTED);
            CHECK(mapBinding.Diagnostics().IsHardwareUnsupported());
            CHECK(mapBinding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::HardwareUnsupported ||
                  mapBinding.Diagnostics().failureReason == ScarlettInPlaceHeapFailureReason::InterfaceUnavailable);
            std::printf(
                "SKIP: in-place file-mapping heap unsupported by host (reason=%s openHr=0x%08lX)\n",
                ScarlettInPlaceHeapFailureReasonName(mapBinding.Diagnostics().failureReason),
                static_cast<unsigned long>(mapBinding.Diagnostics().openHr));
            CHECK(!requireHw);
        }
    }

    {
        VirtualAllocGuard shmPage;
        constexpr SIZE_T arenaBytes = 5u * 1024u * 1024u;
        shmPage.ptr = VirtualAlloc(nullptr, arenaBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(shmPage.ptr != nullptr);
        const auto beforeShm = ScarlettInPlaceHeapTelemetry::Instance().Snapshot();
        {
            ScarlettFrameValueWriter writer;
            ScarlettZeroCopyBufferBinding binding;
            auto* const page = static_cast<std::byte*>(shmPage.ptr) + arenaBytes - kPage;
            const D3D12_RESOURCE_DESC desc{
                D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kPage, 1u, 1u, 1u,
                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            const HRESULT openHr = TryOpenScarlettInPlaceBuffer(*device, page, desc, &binding);
            const auto& diagnostics = binding.Diagnostics();
            if (SUCCEEDED(openHr)) {
                CHECK(diagnostics.Succeeded());
                CHECK(diagnostics.cpuReadbackSafe == !diagnostics.heapIsWriteCombined);
                std::printf(
                    "PASS: frame marker imported one page inside a 5 MiB allocation (cpuPage=%s wc=%d readbackSafe=%d)\n",
                    ScarlettInPlaceHeapCpuPagePropertyName(diagnostics.cpuPageProperty),
                    diagnostics.heapIsWriteCombined ? 1 : 0,
                    diagnostics.cpuReadbackSafe ? 1 : 0);

                auto* const target = binding.Resource();
                CHECK(target && target->GetDesc().Width == kPage);
                constexpr UINT64 kFirstValue = 0xBA9876543210FEDCull;
                constexpr UINT64 kFillValue = 0x123456789ABCDE00ull;
                constexpr UINT64 kPageSlots = kPage / sizeof(UINT64);
                std::vector<ComPtr<ID3D12Resource>> firstUploads;
                CHECK(SUCCEEDED(allocator->Reset()) && SUCCEEDED(cmdList->Reset(allocator.Get(), nullptr)));
                CHECK(SUCCEEDED(writer.Record(*device, *cmdList.Get(), *target, 0ull,
                    kFirstValue, /*isDword=*/false, firstUploads)));
                CHECK(SUCCEEDED(writer.Record(*device, *cmdList.Get(), *target, 20ull,
                    0xA1B2C3D4u, /*isDword=*/true, firstUploads)));
                test_fixtures::RecordCopyCommonBufferToReadback(
                    cmdList.Get(), rbBuf.Get(), 0u, target, 0u, sizeof(UINT64));
                CHECK(SUCCEEDED(cmdList->Close()) && submitAndWait());
                UINT64 observed = 0;
                CHECK(SUCCEEDED(test_fixtures::ReadbackBufferBytes(rbBuf.Get(), 0u, &observed, sizeof(observed))) &&
                      observed == kFirstValue);
                UINT64 cpuQword = 0ull;
                UINT32 cpuDword = 0u;
                std::memcpy(&cpuQword, page, sizeof(cpuQword));
                std::memcpy(&cpuDword, page + 20u, sizeof(cpuDword));
                CHECK(cpuQword == kFirstValue && cpuDword == 0xA1B2C3D4u);

                // Keep the completed first recording replayable while another
                // recording advances past the end of its original upload page.
                std::vector<ComPtr<ID3D12Resource>> fillUploads;
                test_fixtures::CommandQueueFixture fill;
                CHECK(SUCCEEDED(fill.Initialize(device, D3D12_COMMAND_LIST_TYPE_DIRECT, false)));
                for (UINT64 i = 0; i < kPageSlots; ++i) {
                    CHECK(SUCCEEDED(writer.Record(*device, *fill.List(), *target,
                        sizeof(UINT64), kFillValue + i, /*isDword=*/false, fillUploads)));
                }
                test_fixtures::RecordCopyCommonBufferToReadback(
                    fill.List(), rbBuf.Get(), sizeof(UINT64), target, sizeof(UINT64), sizeof(UINT64));
                CHECK(SUCCEEDED(fill.SubmitAndWait()));
                CHECK(SUCCEEDED(test_fixtures::ReadbackBufferBytes(rbBuf.Get(), sizeof(UINT64), &observed, sizeof(observed))) &&
                      observed == kFillValue + kPageSlots - 1u);
                CHECK(submitAndWait());
                CHECK(SUCCEEDED(test_fixtures::ReadbackBufferBytes(rbBuf.Get(), 0u, &observed, sizeof(observed))) &&
                      observed == kFirstValue);
                CHECK(firstUploads.size() == 1u && fillUploads.size() == 2u);
                std::puts("PASS: native QWORD marker retained its source bytes across upload-page advance and replay");
            } else {
                CHECK(FAILED(diagnostics.hr) &&
                      diagnostics.failureReason != ScarlettInPlaceHeapFailureReason::None);
                std::printf(
                    "SKIP: exact frame marker page import unavailable (hr=0x%08lX reason=%s)\n",
                    static_cast<unsigned long>(diagnostics.hr),
                    ScarlettInPlaceHeapFailureReasonName(diagnostics.failureReason));
                CHECK(!requireHw);
            }
        }
        CHECK(ScarlettInPlaceHeapTelemetry::Instance().Snapshot().inPlaceHeapLiveCount ==
              beforeShm.inPlaceHeapLiveCount);
    }

    CHECK(SUCCEEDED(device->GetDeviceRemovedReason()));
    return 0;
}

template<class SubmitAndWait>
static int CheckArenaPressure(
    ID3D12Device* device, ID3D12GraphicsCommandList* list, SubmitAndWait&& submitAndWait)
{
    using Directory = ScarlettTranslatedPageDirectory;
    constexpr uint32_t pageBytes = Directory::kPageBytes;
    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    struct Allocation {
        uint8_t* bytes = nullptr;
        ~Allocation() { if (bytes) VirtualFree(bytes, 0, MEM_RELEASE); }
    } memory;
    for (uintptr_t va = 0x1a00000000ull; va < 0x1b00000000ull && !memory.bytes; va += 0x1000000ull) {
        memory.bytes = static_cast<uint8_t*>(VirtualAlloc(
            reinterpret_cast<void*>(va), 7u * pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    CHECK(memory.bytes);
    const uint64_t address = reinterpret_cast<uint64_t>(memory.bytes);
    const uint64_t first = address >> Directory::kPageShift;
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hd.NumDescriptors = 16u;
    CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.GetAddressOf()))));
    Directory::HeapRunAllocation run{};
    run.visibleHeap = heap.Get();
    run.cpuStart = heap->GetCPUDescriptorHandleForHeapStart();
    run.descriptorIncrement = device->GetDescriptorHandleIncrementSize(hd.Type);
    run.slotCount = hd.NumDescriptors;
    const auto init = [&](Directory& directory, uint32_t pages) {
        Directory::Config config{};
        config.arenaBytes = uint64_t{pages} * pageBytes;
        config.maxArenaPages = pages;
        config.defaultViewWindowBytes = pageBytes;
        config.useSharedWriteWatchJournal = false;
        return SUCCEEDED(PageDirectoryTestAccess::Initialize(directory, device, {}, nullptr, nullptr, config)) &&
               SUCCEEDED(directory.RegisterHeapRun(run));
    };
    const auto makeRequest = [&](uint64_t frame) {
        Directory::DispatchPrepareRequest req{};
        req.cmdList = list;
        req.visibleHeap = heap.Get();
        req.frameIndex = frame;
        return req;
    };

    {
        // Fill every slot at frame 10. Only page 3 can be reclaimed at frame 12.
        Directory directory;
        CHECK(init(directory, 6u));
        auto req = makeRequest(10ull);
        (void)directory.PrepareForDispatch(req);
        for (const uint64_t slot : {0ull, 2ull, 3ull, 4ull}) {
            CHECK(PageDirectoryTestAccess::MapPage(directory, first + slot));
        }
        Directory::SubmissionUpload upload;
        CHECK(directory.PrepareSubmissionUpload(type, upload) == S_OK);
        CHECK(submitAndWait(upload.list.Get()));
        upload = {};

        ComPtr<Directory::RecordingReferences> recording;
        req.rootAddresses = &address;
        req.rootAddressCount = 1u;
        req.recordingReferences = std::addressof(recording);
        CHECK(directory.PrepareForDispatch(req).ready);
        CHECK(recording && recording->pages.contains(first));

        req = makeRequest(10ull);
        Directory::BvhBuildCompletionTicket bvhTicket;
        req.bvhOutput = {address + 4ull * pageBytes, sizeof(uint32_t)};
        req.bvhCompletion = &bvhTicket;
        CHECK(directory.PrepareForDispatch(req).ready && bvhTicket.keepAlive);

        CHECK(PageDirectoryTestAccess::MapPage(directory, first + 1ull));
        CHECK(directory.PrepareSubmissionUpload(type, upload) == S_OK);
        CHECK(submitAndWait(upload.list.Get()));
        CHECK(!PageDirectoryTestAccess::UnmapArenaPage(directory, first + 1ull));
        memory.bytes[2u * pageBytes] = 0x7eu;
        CHECK(PageDirectoryTestAccess::RefreshArenaPages(directory, first + 2ull, first + 3ull, 11ull) == 1u);
        CHECK(PageDirectoryTestAccess::MapPage(directory, first + 5ull)); // First upload is still pending.
        CHECK(directory.PrepareForDispatch(makeRequest(12ull)).ready);
        CHECK(directory.SnapshotStats().arenaPageCount == 6u);
        CHECK(PageDirectoryTestAccess::MapPage(directory, first + 6ull));

        PageDirectoryEntry entry{};
        CHECK(!PageDirectoryTestAccess::LookupPageEntry(directory, first + 3ull, entry));
        for (const uint64_t slot : {0ull, 1ull, 2ull, 4ull, 5ull, 6ull}) {
            CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, first + slot, entry));
        }
        const auto stats = directory.SnapshotStats();
        CHECK(stats.arenaEvictPages == 1ull && stats.arenaEvictTier3 == 1ull);
        CHECK(stats.arenaEvictTier4 == 0ull && stats.arenaEvictDrains == 0ull);
        std::puts("PASS: tier 3 preserves recording, upload, dirty, initial and BVH pages");
    }

    // Both runs fill the arena before a late packed header extends the source
    // to a second page. The second run also keeps the completed upload's holder.
    for (const bool retainUpload : {false, true}) {
        Directory directory;
        CHECK(init(directory, 2u));
        auto req = makeRequest(20ull);
        (void)directory.PrepareForDispatch(req);
        CHECK(PageDirectoryTestAccess::MapPage(directory, first));
        Directory::SubmissionUpload previous;
        CHECK(directory.PrepareSubmissionUpload(type, previous) == S_OK);
        CHECK(submitAndWait(previous.list.Get()));
        if (!retainUpload) {
            previous = {};
            req.frameIndex = 21ull;
        }
        const uint64_t packedAddress = address + pageBytes;
        std::memset(memory.bytes + pageBytes, 0, 2u * sizeof(uint32_t));
        ComPtr<Directory::RecordingReferences> recording;
        req.rootAddresses = &packedAddress;
        req.rootAddressCount = 1u;
        req.isBuilder = true;
        req.recordingReferences = std::addressof(recording);
        CHECK(directory.PrepareForDispatch(req).ready);
        CHECK(recording && !recording->packedSourceCandidates.at(packedAddress));
        CHECK(recording->pages.contains(first + 1ull));
        CHECK(directory.SnapshotStats().arenaPageCount == 2u);
        constexpr uint32_t header[]{0x81020006u, 2u * pageBytes / 64u - 1u};
        std::memcpy(memory.bytes + pageBytes, header, sizeof(header));
        Directory::RecordingReferences* recordings[]{recording.Get()};
        Directory::SubmissionUpload upload;
        if (retainUpload) {
            CHECK(directory.PrepareSubmissionUpload(type, upload, nullptr, recordings) ==
                  HRESULT_FROM_WIN32(ERROR_RETRY));
            CHECK(!upload.list && directory.PrepareForDispatch(makeRequest(20ull)).ready);
        }

        struct DrainContext {
            Directory* directory = nullptr;
            Directory::SubmissionUpload* previous = nullptr;
            uint32_t calls = 0u;
            uint32_t pagesWhileDraining = 0u;
        } context{&directory, &previous};
        HRESULT hr = E_FAIL;
        if (retainUpload) {
            Directory::SetSubmissionDrainCallback([](void* opaque) noexcept {
                auto& ctx = *static_cast<DrainContext*>(opaque);
                // SnapshotStats takes the same mutex. Retire the completed
                // upload and release its PageLeaseHolder inside the callback.
                ctx.pagesWhileDraining = ctx.directory->SnapshotStats().arenaPageCount;
                ++ctx.calls;
                *ctx.previous = {};
            }, &context);
            hr = directory.PrepareSubmissionUpload(type, upload, nullptr, recordings);
            Directory::SetSubmissionDrainCallback(nullptr, nullptr);
            CHECK(context.calls == 1u && context.pagesWhileDraining == 2u);
        } else {
            hr = directory.PrepareSubmissionUpload(type, upload, nullptr, recordings);
        }
        CHECK(hr == S_OK && upload.list && submitAndWait(upload.list.Get()));
        PageDirectoryEntry entry{};
        CHECK(!PageDirectoryTestAccess::LookupPageEntry(directory, first, entry));
        CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, first + 1ull, entry));
        CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, first + 2ull, entry));
        CHECK(recording->pages.contains(first + 2ull));
        const auto stats = directory.SnapshotStats();
        CHECK(stats.arenaEvictPages == 1ull);
        if (retainUpload) {
            CHECK(stats.arenaEvictTier4 == 1ull && stats.arenaEvictDrains == 1ull);
            std::puts("PASS: unlocked submission drain releases leases and permits a same-frame retry");
        } else {
            CHECK(stats.arenaEvictTier3 == 1ull && stats.arenaEvictDrains == 0ull);
            std::puts("PASS: late packed source maps across a full arena by reclaiming a prior-frame page");
        }
    }
    return 0;
}

// Physical-alias workload: two 4 MiB title ranges, 8 MiB total physical
// allocation, 128 arena pages, full GPU data readback after A-B-A remap.
static int CheckPhysicalAliasArenaStress(const PageDirRunContext& ctx, std::string* outDetail) {
    ID3D12Device* const device = ctx.device;
    const HMODULE xmem = TryLoadXMemDll(ctx.xmemPath);
    if (!xmem) {
        if (!ctx.xmemPath.empty() || ctx.requireXmem || ctx.explicitTarget) {
            if (outDetail) *outDetail = "xmem.dll unavailable (pass --xmem <path>)";
            return kCaseFail;
        }
        std::puts("SKIP: physical alias stress (xmem unavailable)");
        if (outDetail) *outDetail = "xmem.dll not found (pass --xmem <path> or --require-xmem)";
        return kCaseSkip;
    }
    using VaFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
    using AllocFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    using FreeFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    using AccountingFn = BOOL(WINAPI*)(XMEM_COMPAT_MEMORY_ACCOUNTING*);
    const auto reserve = std::bit_cast<VaFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    const auto alloc = std::bit_cast<AllocFn>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"));
    const auto map = std::bit_cast<MapFn>(GetProcAddress(xmem, "XMemMapPhysicalPages"));
    const auto freePages = std::bit_cast<FreeFn>(GetProcAddress(xmem, "XMemFreePhysicalPages"));
    const auto accounting = std::bit_cast<AccountingFn>(GetProcAddress(xmem, "XMemCompatQueryMemoryAccounting"));
    CHECK(reserve && alloc && map && freePages && accounting);
    constexpr SIZE_T page = ScarlettTranslatedPageDirectory::kPageBytes;
    constexpr ULONG_PTR pages = 64;
    constexpr SIZE_T bytes = page * pages;
    XMEM_COMPAT_MEMORY_ACCOUNTING before{}, mapped{}, released{};
    CHECK(accounting(&before));
    ULONG_PTR pfns[2 * pages]{}, count = 2 * pages;
    CHECK(alloc(0x280ull, &count, pfns) && count == 2 * pages);
    XMEM_COMPAT_MEMORY_ACCOUNTING reserved{};
    CHECK(accounting(&reserved) && reserved.physicalBytes - before.physicalBytes == 2 * bytes &&
          reserved.sectionCommittedBytes == before.sectionCommittedBytes);
    auto* a = static_cast<uint8_t*>(reserve(nullptr, bytes, MEM_RESERVE | 0x20400000u, 0x21ull, PAGE_READWRITE));
    auto* b = static_cast<uint8_t*>(reserve(nullptr, bytes, MEM_RESERVE | 0x20400000u, 0x21ull, PAGE_READWRITE));
    CHECK(a && b && a != b);
    CHECK(map(a, pages, pfns) == a && map(b, pages, pfns) == b);
    const UINT64 vaA = reinterpret_cast<UINT64>(a);
    const UINT64 vaB = reinterpret_cast<UINT64>(b);
    CHECK(accounting(&mapped));
    CHECK(mapped.sectionCommittedBytes - before.sectionCommittedBytes == bytes);
    const auto firstA = mapped_identity::QueryDirectPhysicalSpan(vaA, bytes);
    const auto firstB = mapped_identity::QueryDirectPhysicalSpan(vaB, bytes);
    CHECK(firstA.SameObservation(firstB));
    CHECK(!firstA.SamePhysicalBytes(mapped_identity::QueryDirectPhysicalSpan(vaA + 4, bytes - 4)));
    const auto fill = [&](uint8_t* dst, uint32_t seed) {
        auto* words = reinterpret_cast<uint32_t*>(dst);
        for (SIZE_T i = 0; i < bytes / sizeof(uint32_t); ++i)
            words[i] = seed ^ static_cast<uint32_t>(i * 0x9e3779b9u);
    };
    fill(a, 0x12345678u);
    CHECK(std::memcmp(a, b, bytes) == 0);

    ScarlettTranslatedPageDirectory dir;
    ScarlettTranslatedPageDirectory::Config config{};
    config.minTitleAddress = 0x10000ull;
    config.arenaBytes = bytes;
    config.maxArenaPages = 2 * pages;
    config.useSharedWriteWatchJournal = false;
    CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(dir, device, {}, {}, nullptr, config)));
    std::unordered_set<uint64_t> refs;
    for (const auto va : {vaA, vaB}) {
        for (ULONG_PTR i = 0; i < pages; ++i) {
            const UINT64 index = va / page + i;
            CHECK(PageDirectoryTestAccess::MapPage(dir, index));
            refs.insert(index);
        }
    }
    D3D12_HEAP_PROPERTIES readHeap{};
    readHeap.Type = D3D12_HEAP_TYPE_READBACK;
    readHeap.CreationNodeMask = readHeap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 2 * bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    CHECK(SUCCEEDED(device->CreateCommittedResource(&readHeap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))));
    D3D12_COMMAND_QUEUE_DESC qd{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
    CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    CHECK(SUCCEEDED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))));
    CHECK(SUCCEEDED(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))));
    CHECK(SUCCEEDED(list->Close()));
    UINT64 fenceValue = 0;
    const auto submit = [&](ID3D12CommandList* command) {
        queue->ExecuteCommandLists(1, &command);
        if (FAILED(queue->Signal(fence.Get(), ++fenceValue))) return false;
        return SUCCEEDED(pc_compat::test_fixtures::WaitForNativeFence(fence.Get(), fenceValue, 10000u, nullptr, device)) &&
               fence->GetCompletedValue() == fenceValue;
    };
    const auto verify = [&]() -> bool {
        ScarlettTranslatedPageDirectory::SubmissionUpload upload;
        if (dir.PrepareSubmissionUpload(qd.Type, upload, &refs) != S_OK ||
            !upload.list || !submit(upload.list.Get())) return false;
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return false;
        std::vector<ComPtr<ID3D12Resource>> sources;
        for (UINT side = 0; side < 2; ++side) {
            for (ULONG_PTR i = 0; i < pages; ++i) {
                const UINT64 index = (side ? vaB : vaA) / page + i;
                PageDirectoryEntry entry{};
                auto native = PageDirectoryTestAccess::ArenaResource(dir, index);
                if (!native || !PageDirectoryTestAccess::LookupPageEntry(dir, index, entry)) return false;
                if (std::none_of(sources.begin(), sources.end(), [&](const auto& s) { return s.Get() == native.Get(); })) {
                    D3D12_RESOURCE_BARRIER barrier{};
                    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    barrier.Transition = {native.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
                    list->ResourceBarrier(1, &barrier);
                    sources.push_back(native);
                }
                list->CopyBufferRegion(readback.Get(), side * bytes + i * page,
                                       native.Get(), entry.byteOffsetInCopy, page);
            }
        }
        for (auto& native : sources) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {native.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
            list->ResourceBarrier(1, &barrier);
        }
        if (FAILED(list->Close()) || !submit(list.Get())) return false;
        void* data = nullptr;
        if (FAILED(readback->Map(0, nullptr, &data)) || !data) return false;
        const bool equal = std::memcmp(data, a, bytes) == 0 &&
            std::memcmp(static_cast<uint8_t*>(data) + bytes, b, bytes) == 0;
        const D3D12_RANGE noWrite{0,0};
        readback->Unmap(0, &noWrite);
        return equal;
    };
    CHECK(verify());
    const auto firstStats = dir.SnapshotStats();
    CHECK(firstStats.arenaPageCount == 2 * pages && firstStats.arenaMirrorCommittedBytes == bytes);
    // Write through the second explicit alias without a mapping generation
    // change. Neither independent arena copy may reuse a stale guard proof.
    fill(b, 0x3456789au);
    CHECK(firstA.SameObservation(mapped_identity::QueryDirectPhysicalSpan(vaA, bytes)));
    CHECK(verify());
    CHECK(dir.SnapshotStats().arenaMirrorCommittedBytes == bytes);
    // Change only alias B; the original VA must continue to read its old PFNs.
    CHECK(map(b, pages, pfns + pages) == b);
    XMEM_COMPAT_MEMORY_ACCOUNTING remapped{};
    CHECK(accounting(&remapped) && remapped.sectionCommittedBytes - before.sectionCommittedBytes == 2 * bytes);
    fill(b, 0xabcdef01u);
    CHECK(!firstA.SamePhysicalBytes(mapped_identity::QueryDirectPhysicalSpan(vaB, bytes)));
    CHECK(!firstB.SameObservation(mapped_identity::QueryDirectPhysicalSpan(vaB, bytes)));
    CHECK(verify());
    CHECK(dir.SnapshotStats().arenaMirrorCommittedBytes == 2 * bytes);
    CHECK(map(b, pages, pfns) == b);
    const auto again = mapped_identity::QueryDirectPhysicalSpan(vaB, bytes);
    CHECK(firstB.SamePhysicalBytes(again) && !firstB.SameObservation(again));
    fill(b, 0x87654321u);
    CHECK(verify());
    CHECK(dir.SnapshotStats().arenaMirrorCommittedBytes == bytes);
    // GPU writes must split a shared historical CPU baseline before
    // publishing a delta; a neighboring CPU write must remain intact.
    {
        const uint64_t pageA = vaA / page;
        auto arena = PageDirectoryTestAccess::ArenaResource(dir, pageA);
        PageDirectoryEntry entry{};
        CHECK(arena && PageDirectoryTestAccess::LookupPageEntry(dir, pageA, entry));
        ScarlettTranslatedPageDirectory::ArenaReadbackBatch batch;
        CHECK(dir.PrepareArenaReadback(qd.Type, {pageA}, batch) == S_OK);
        CHECK(batch.records.size() == 1 && submit(batch.before.list.Get()));
        constexpr uint32_t gpuWord = 0xfaceb00cu;
        constexpr uint32_t cpuWord = 0x10293847u;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        hp.CreationNodeMask = hp.VisibleNodeMask = 1;
        auto uploadDesc = desc;
        uploadDesc.Width = sizeof(gpuWord);
        ComPtr<ID3D12Resource> source;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &uploadDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&source))));
        void* dst = nullptr;
        const D3D12_RANGE noRead{0,0};
        CHECK(SUCCEEDED(source->Map(0, &noRead, &dst)) && dst);
        std::memcpy(dst, &gpuWord, sizeof(gpuWord));
        source->Unmap(0, nullptr);
        CHECK(SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)));
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {arena.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        list->ResourceBarrier(1, &barrier);
        list->CopyBufferRegion(arena.Get(), entry.byteOffsetInCopy, source.Get(), 0, sizeof(gpuWord));
        CHECK(SUCCEEDED(list->Close()) && submit(list.Get()));
        std::memcpy(b + sizeof(uint32_t), &cpuWord, sizeof(cpuWord));
        CHECK(submit(batch.after.list.Get()));
        CHECK(dir.PublishArenaReadback(batch.records[0]) == S_OK);
        CHECK(std::memcmp(a, &gpuWord, sizeof(gpuWord)) == 0 &&
              std::memcmp(b + sizeof(uint32_t), &cpuWord, sizeof(cpuWord)) == 0);
        CHECK(dir.SnapshotStats().arenaMirrorCommittedBytes == bytes + page);
        CHECK(verify());
        CHECK(dir.SnapshotStats().arenaMirrorCommittedBytes == bytes);
    }
    // Removing the first VA must not retire a shared CPU baseline still
    // needed by the other VA. Release the remaining owner last.
    for (ULONG_PTR i = 0; i < pages; ++i) CHECK(PageDirectoryTestAccess::UnmapArenaPage(dir, vaA / page + i));
    CHECK(dir.SnapshotStats().arenaMirrorCommittedBytes == bytes);
    for (ULONG_PTR i = 0; i < pages; ++i) CHECK(PageDirectoryTestAccess::UnmapArenaPage(dir, vaB / page + i));
    const auto finalStats = dir.SnapshotStats();
    CHECK(finalStats.arenaPageCount == 0 && finalStats.arenaMirrorCommittedBytes == 0);
    CHECK(map(a, pages, nullptr) == a && map(b, pages, nullptr) == b);
    CHECK(VirtualFree(a, 0, MEM_RELEASE) && VirtualFree(b, 0, MEM_RELEASE));
    CHECK(freePages(2 * pages, pfns) && accounting(&released));
    CHECK(released.sectionCommittedBytes == before.sectionCommittedBytes &&
          released.physicalBytes == before.physicalBytes);
    std::printf("PASS: physical alias stress, 5 x %llu GPU readback bytes, XMem initial section delta=%llu, remapped section delta=%llu, arena shared mirror=%llu, remapped mirror=%llu, final section/mirror delta=0\n",
        static_cast<unsigned long long>(2 * bytes),
        static_cast<unsigned long long>(mapped.sectionCommittedBytes - before.sectionCommittedBytes),
        static_cast<unsigned long long>(remapped.sectionCommittedBytes - before.sectionCommittedBytes),
        static_cast<unsigned long long>(firstStats.arenaMirrorCommittedBytes),
        static_cast<unsigned long long>(2 * bytes));
    return 0;
}

static int CheckWritableBufferAliasLayout() {
    constexpr UINT32 committed = XMEM_COMPAT_PHYSICAL_LAYOUT_CPU_COMMITTED;
    // Recorded under mapping generation 87632. The 8 MiB window's first two
    // runs are disjoint from the writer and its third run aliases the writer.
    const std::array<XMemCompatPhysicalLayoutSpan, 1> writer{{
        {0ull, 0xC00000ull, 0xAFC100000ull, 0x25F40ull, 0x8340000ull, 2u, committed},
    }};
    const std::array<XMemCompatPhysicalLayoutSpan, 3> smallerVaPeer{{
        {0ull, 0x90000ull, 0xAF3C60000ull, 0x24E70ull, 0x7270000ull, 2u, committed},
        {0x90000ull, 0x6C0000ull, 0xAF3CF0000ull, 0x25080ull, 0x7480000ull, 2u, committed},
        {0x750000ull, 0xB0000ull, 0xAF43B0000ull, 0x25F40ull, 0x8340000ull, 2u, committed},
    }};
    constexpr UINT64 middleLogical = 0x5A42D2ull;
    const std::array<XMemCompatPhysicalLayoutSpan, 1> middlePeer{{
        {0ull, 0x5B0000ull, 0xAF4A90000ull, 0x25FF0ull, 0x83F0000ull, 2u, committed},
    }};
    const std::array<XMemCompatPhysicalLayoutSpan, 1> lastPeer{{
        {0ull, 0x400000ull, 0xAF7440000ull, 0x265A0ull, 0x89A0000ull, 2u, committed},
    }};
    const std::array<WritableBufferAliasWindow, 4> observed{{
        {0xC00000ull, writer}, {0x800000ull, smallerVaPeer}, {middleLogical, middlePeer}, {0x400000ull, lastPeer},
    }};
    constexpr std::array<UINT64, 4> expected{0x750000ull, 0ull, 0x800000ull, 0xDB0000ull};
    constexpr UINT64 expectedBytes = 0x1350000ull;
    std::array<UINT64, 4> origins{};
    UINT64 nativeBytes = 0ull;
    CHECK(SolveWritableBufferAliasLayout(observed, origins, nativeBytes) == S_OK);
    CHECK(origins == expected && nativeBytes == expectedBytes);

    // Alignment padding is outside the descriptor even if it lacks a mapping.
    auto variant = observed;
    const std::array<XMemCompatPhysicalLayoutSpan, 2> paddingHole{{
        {0ull, middleLogical, 0xAF4A90000ull, 0x25FF0ull, 0x83F0000ull, 2u, committed},
        {middleLogical, 0x5B0000ull - middleLogical, 0ull, 0ull, 0ull, 0u, 0u},
    }};
    variant[2].spans = paddingHole;
    CHECK(SolveWritableBufferAliasLayout(variant, origins, nativeBytes) == S_OK);
    CHECK(origins == expected && nativeBytes == expectedBytes);

    // An interior view retains its byte offset within the first PFN. CPU
    // commitment does not change the identity of an otherwise live section.
    constexpr UINT64 interior = 0x38ull;
    auto interiorPeer = lastPeer;
    interiorPeer[0].bytes -= interior;
    interiorPeer[0].cpuVa += interior;
    interiorPeer[0].sectionOffset += interior;
    interiorPeer[0].flags = 0u;
    variant[3] = {0x400000ull - interior, interiorPeer};
    auto expectedInterior = expected;
    expectedInterior[3] += interior;
    CHECK(SolveWritableBufferAliasLayout(variant, origins, nativeBytes) == S_OK);
    CHECK(origins == expectedInterior && nativeBytes == expectedBytes);

    const auto isRejected = [&](const auto& candidate) {
        return SolveWritableBufferAliasLayout(candidate, origins, nativeBytes) == DXGI_ERROR_UNSUPPORTED &&
            origins == expectedInterior && nativeBytes == expectedBytes;
    };

    // Mapping one writer run at two offsets in the 8 MiB window cannot be projected.
    variant = observed;
    auto repeated = smallerVaPeer;
    repeated[0].firstPfn = writer[0].firstPfn;
    repeated[0].sectionOffset = writer[0].sectionOffset;
    variant[1].spans = repeated;
    CHECK(isRejected(variant));

    // The first half fixes the origin of the 4 MiB peer. Its remapped second
    // half would then collide with different physical bytes of the writer.
    variant = observed;
    const std::array<XMemCompatPhysicalLayoutSpan, 2> collision{{
        {0ull, 0x200000ull, 0xAF7440000ull, 0x265A0ull, 0x89A0000ull, 2u, committed},
        {0x200000ull, 0x200000ull, 0xAF7640000ull, 0x27000ull, 0x9400000ull, 2u, committed},
    }};
    variant[3].spans = collision;
    CHECK(isRejected(variant));

    // These windows have either lost live bytes or no longer belong to the family.
    variant = observed;
    auto missing = smallerVaPeer;
    missing[1] = {0x90000ull, 0x6C0000ull, 0ull, 0ull, 0ull, 0u, 0u};
    variant[1].spans = missing;
    CHECK(isRejected(variant));
    variant = observed;
    auto detached = lastPeer;
    detached[0].firstPfn = collision[1].firstPfn;
    detached[0].sectionOffset = collision[1].sectionOffset;
    variant[3].spans = detached;
    CHECK(isRejected(variant));

    std::puts("PASS: Writable buffer alias layout for captured scatter mappings and conflicting variants");
    return 0;
}

static int CheckWritableBufferAliasFamily(
    const PageDirRunContext& ctx,
    bool checkColdPublication,
    std::string* outDetail)
{
    ID3D12Device& device = *ctx.device;
    const HMODULE xmem = TryLoadXMemDll(ctx.xmemPath);
    if (!xmem || !GetProcAddress(xmem, "XMemCompatAcquireDirectPhysicalLayoutLease")) {
        if (!ctx.xmemPath.empty() || ctx.requireXmem || ctx.explicitTarget) {
            if (outDetail) *outDetail = "XMem physical layout lease export unavailable";
            return kCaseFail;
        }
        std::puts("SKIP: XMem physical layout lease unavailable");
        if (outDetail) *outDetail = "XMem physical layout lease unavailable (pass --xmem <path> or --require-xmem)";
        return kCaseSkip;
    }
    using Reserve = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
    using Allocate = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using Map = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    using Free = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    const auto reserve = std::bit_cast<Reserve>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    const auto allocate = std::bit_cast<Allocate>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"));
    const auto map = std::bit_cast<Map>(GetProcAddress(xmem, "XMemMapPhysicalPages"));
    const auto free = std::bit_cast<Free>(GetProcAddress(xmem, "XMemFreePhysicalPages"));
    CHECK(reserve && allocate && map && free);

    // Use the four real logical windows from the prison workload. Separate
    // the first peer's three PFN runs by physical pages outside the family.
    constexpr ULONG_PTR page = 0x10000u;
    constexpr UINT64 capacity = 0x1350000ull;
    constexpr std::array<UINT64, 4u> widths{0x800000u, 0xC00000u, 0x5A42D2u, 0x400000u};
    constexpr std::array<UINT64, 4u> origins{0u, 0x750000u, 0x800000u, 0xDB0000u};
    std::vector<ULONG_PTR> pfns(capacity / page + 2u);
    ULONG_PTR count = pfns.size();
    constexpr DWORD xbox64k = 0x20400000u;
    CHECK(allocate(xbox64k | PAGE_READWRITE, &count, pfns.data()) && count == pfns.size());
    std::array<void*, widths.size()> bases{};
    std::array<ULONG_PTR, widths.size()> pageCounts{};
    for (size_t i = 0u; i < widths.size(); ++i) {
        const ULONG_PTR first = origins[i] / page;
        const ULONG_PTR pages = (widths[i] + page - 1ull) / page;
        pageCounts[i] = pages;
        bases[i] = reserve(nullptr, pages * page, MEM_RESERVE | xbox64k, 0x21ull, PAGE_READWRITE);
        CHECK(bases[i]);
        std::vector<ULONG_PTR> mapping(pages);
        for (ULONG_PTR j = 0u; j < pages; ++j) {
            const ULONG_PTR index = first + j;
            mapping[j] = pfns[index + (index >= 0x09u) + (index >= 0x75u)];
        }
        CHECK(map(bases[i], pages, mapping.data()) == bases[i]);
    }
    const auto registry = ScarlettResourceAddressRegistry::Create();
    CHECK(registry);
    struct FamilyTestContext {
        FamilyTestContext(ID3D12Device& device, std::shared_ptr<ScarlettResourceAddressRegistry> registry)
            : device(device), materializer(device, std::move(registry)) {}
        ID3D12Device& device;
        ColdWritableBufferFamilies materializer;
        std::atomic<UINT> publishedAllocations{0u};
        std::atomic<UINT> fallbacks{0u};
    };
    auto testContext = std::make_shared<FamilyTestContext>(device, registry);
    ScarlettResourceAddressRegistry::Registration writerRegistration;
    std::array<UINT64, widths.size()> tokens{};
    std::array<ComPtr<ID3D12Resource>, widths.size()> proxies{};
    ComPtr<ID3D12Resource> existing;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    for (size_t i = 0u; i < widths.size(); ++i) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = widths[i];
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1u;
        desc.SampleDesc.Count = 1u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const UINT64 title = reinterpret_cast<UINT64>(bases[i]);
        const UINT64 mapped = pageCounts[i] * page;
        if (i == 1u && !checkColdPublication) {
            CHECK(SUCCEEDED(device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(existing.GetAddressOf()))));
            writerRegistration = registry->Register(title, mapped, existing.Get(), &desc);
            CHECK(writerRegistration.Valid());
        } else {
            ScarlettResourceLazySpec spec{};
            spec.desktopDevice = &device;
            spec.plannedHeap = heap;
            spec.nativeDesc = desc;
            spec.owner = testContext;
            spec.ctx = testContext.get();
            spec.mayMaterializeProjectedBuffer = checkColdPublication;
            if (checkColdPublication) {
                spec.familyFn = [](void* context, ScarlettResource& proxy) noexcept {
                    auto& test = *static_cast<FamilyTestContext*>(context);
                    return test.materializer.Materialize(proxy, [](void* context, ID3D12Resource&) noexcept {
                        static_cast<FamilyTestContext*>(context)->publishedAllocations.fetch_add(1u, std::memory_order_relaxed);
                        return S_OK;
                    }, context);
                };
            }
            spec.fn = [](void* context, ScarlettResource& proxy, ScarlettResourceMaterialization& result) noexcept {
                auto& test = *static_cast<FamilyTestContext*>(context);
                test.fallbacks.fetch_add(1u, std::memory_order_relaxed);
                const auto planned = proxy.PlannedNativeDesc();
                const D3D12_HEAP_PROPERTIES plannedHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                    D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                return test.device.CreateCommittedResource(&plannedHeap, D3D12_HEAP_FLAG_NONE, &planned,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(result.native.GetAddressOf()));
            };
            CHECK(SUCCEEDED(ScarlettResource::CreateLazy(spec, title, mapped, true,
                IID_PPV_ARGS(proxies[i].GetAddressOf()), registry, &desc)));
        }
        ScarlettResourceAddressRegistry::SpanMetadata member{};
        CHECK(registry->TryPeekAnyMetadata(title, member, desc.Dimension) && member.token);
        tokens[i] = member.token;
    }
    WritableBufferFamilyPlan plan{};
    // Start at the 4 MiB peer. It has no physical overlap with the 8 MiB
    // peer and can reach it only through the already materialized writer.
    CHECK(PlanWritableBufferFamily(*registry, tokens.back(), plan) == S_OK &&
          plan.members.size() == widths.size() && plan.nativeBytes == capacity && plan.physicalLayout &&
          plan.registryEpoch == registry->BufferMutationEpoch());
    for (size_t i = 0u; i < widths.size(); ++i) {
        CHECK(plan.members[i].binding.token == tokens[i] &&
              plan.members[i].binding.hasNative == (i == 1u && !checkColdPublication) &&
              plan.members[i].nativeOrigin == origins[i]);
    }
    CHECK(plan.cpuSpans.size() == 2u &&
          plan.cpuSpans[0].nativeOffset == 0u && plan.cpuSpans[0].bytes == widths[0] &&
          plan.cpuSpans[1].nativeOffset == widths[0] &&
          plan.cpuSpans[1].titleVa == reinterpret_cast<UINT64>(bases[1]) + widths[0] - origins[1] &&
          plan.cpuSpans[1].bytes + widths[0] == capacity);

    if (checkColdPublication) {
        std::array<ScarlettResource*, widths.size()> members{};
        for (size_t i = 0u; i < members.size(); ++i) {
            members[i] = ScarlettResource::TryFromResource(proxies[i].Get());
            CHECK(members[i]);
        }
        for (const auto& span : plan.cpuSpans) {
            auto* destination = reinterpret_cast<uint8_t*>(static_cast<UINT_PTR>(span.titleVa));
            for (UINT64 offset = 0ull; offset < span.bytes; offset += page) {
                const auto bytes = static_cast<size_t>((std::min)(UINT64{page}, span.bytes - offset));
                const auto marker = static_cast<int>((span.nativeOffset + offset) / page % 251ull + 1ull);
                std::memset(destination + offset, marker, bytes);
            }
        }
        // Initialize a real candidate, then change XMem topology before
        // publishing. Every token and proxy must still be cold on rejection.
        const D3D12_COMMAND_QUEUE_DESC copyDesc{D3D12_COMMAND_LIST_TYPE_COPY, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        ComPtr<ID3D12CommandQueue> copyQueue;
        CHECK(SUCCEEDED(device.CreateCommandQueue(&copyDesc, IID_PPV_ARGS(copyQueue.GetAddressOf()))));
        ScarlettCommandSubmission copySubmission(copyQueue.Get());
        ComPtr<ID3D12Resource> stale;
        CHECK(InitializeWritableBufferFamily(device, copySubmission, plan,
            members[0]->PlannedNativeDesc(), stale) == S_OK);
        void* spare = reserve(nullptr, page, MEM_RESERVE | xbox64k, 0x21ull, PAGE_READWRITE);
        CHECK(spare && map(spare, 1u, pfns.data() + 9u) == spare);
        CHECK(ScarlettResource::PublishColdWritableBufferFamily(plan, members, *stale.Get()) ==
            HRESULT_FROM_WIN32(ERROR_RETRY));
        for (size_t i = 0u; i < members.size(); ++i) {
            ScarlettResourceAddressRegistry::ResolvedEntry reg{};
            CHECK(registry->ResolveBufferRegistration(tokens[i], reg) && !reg.native &&
                !reg.isProjectedBuffer && !members[i]->IsMaterialized());
        }
        CHECK(!GetWritableBufferBackingLayout(*stale.Get()));
        std::vector<pc_compat::mapped_identity::PhysicalLayoutLease> recordedLayouts;
        IUnknown* const rejectedObjects[]{stale.Get()};
        AppendWritableBufferBackingLayouts(rejectedObjects, recordedLayouts);
        CHECK(recordedLayouts.empty());
        stale.Reset();
        CHECK(map(spare, 1u, nullptr) == spare && VirtualFree(spare, 0u, MEM_RELEASE));

        ID3D12Resource* first = nullptr;
        ID3D12Resource* last = nullptr;
        std::thread useFirst([&] { first = members.front()->EnsureNative(); });
        std::thread useLast([&] { last = members.back()->EnsureNative(); });
        useFirst.join();
        useLast.join();
        CHECK(first && first == last && first->GetDesc().Width == capacity &&
            testContext->publishedAllocations.load() == 1u && testContext->fallbacks.load() == 0u);
        IUnknown* const recordingObjects[]{&device, first, last};
        AppendWritableBufferBackingLayouts(recordingObjects, recordedLayouts);
        CHECK(recordedLayouts.size() == 1u && recordedLayouts.front() == GetWritableBufferBackingLayout(*first));
        recordedLayouts.clear();
        for (size_t i = 0u; i < members.size(); ++i) {
            UINT64 offset = 0ull;
            ScarlettResourceAddressRegistry::ResolvedEntry reg{};
            CHECK(members[i]->NativeResourceIfMaterialized() == first && members[i]->HasBufferProjection() &&
                members[i]->TranslateBufferRange(offset, widths[i]) && offset == origins[i] &&
                registry->ResolveBufferRegistration(tokens[i], reg) && reg.native.Get() == first &&
                reg.isProjectedBuffer && reg.nativeBaseOffset == origins[i] && reg.backingBytes == widths[i] &&
                GetWritableBufferRegistrationLayout(reg) == GetWritableBufferBackingLayout(*first));
        }
        {
            // A later overlapping registration of this same native resource
            // has no standing to publish bytes from the old physical layout.
            auto added = registry->RegisterProjectedBuffer(reinterpret_cast<UINT64>(bases.front()),
                widths.front(), first, origins.front());
            ScarlettResourceAddressRegistry::ResolvedEntry entry{};
            CHECK(added.Valid() && registry->ResolveBufferRegistration(added.Token(), entry) &&
                !GetWritableBufferRegistrationLayout(entry));
        }

        ComPtr<ID3D12Resource> readback;
        auto desc = first->GetDesc();
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        const D3D12_HEAP_PROPERTIES readbackHeap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        CHECK(SUCCEEDED(device.CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.GetAddressOf()))));
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        const D3D12_COMMAND_QUEUE_DESC queueDesc{D3D12_COMMAND_LIST_TYPE_COPY};
        CHECK(SUCCEEDED(device.CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf()))) &&
            SUCCEEDED(device.CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(allocator.GetAddressOf()))) &&
            SUCCEEDED(device.CreateCommandList(0u, queueDesc.Type, allocator.Get(), nullptr,
                IID_PPV_ARGS(list.GetAddressOf()))));
        list->CopyBufferRegion(readback.Get(), 0ull, first, 0ull, capacity);
        CHECK(SUCCEEDED(list->Close()));
        ScarlettCommandSubmission submission(queue.Get());
        const std::array layouts{GetWritableBufferBackingLayout(*first)};
        ID3D12CommandList* const commands[]{list.Get()};
        IUnknown* const keepAlive[]{allocator.Get(), first, readback.Get()};
        UINT64 fence = 0ull;
        CHECK(layouts[0] && SUCCEEDED(submission.Execute(1u, commands, &fence, keepAlive,
            false, false, nullptr, nullptr, 0u, {}, layouts)) && SUCCEEDED(submission.Wait(fence)));
        void* bytes = nullptr;
        const D3D12_RANGE readRange{0u, capacity}, empty{};
        CHECK(SUCCEEDED(readback->Map(0u, &readRange, &bytes)) && bytes);
        bool seedMatches = true;
        for (const auto& span : plan.cpuSpans) {
            const auto* source = reinterpret_cast<const void*>(static_cast<UINT_PTR>(span.titleVa));
            seedMatches &= std::memcmp(static_cast<const uint8_t*>(bytes) + span.nativeOffset,
                source, static_cast<size_t>(span.bytes)) == 0;
        }
        readback->Unmap(0u, &empty);
        CHECK(seedMatches);
    } else {
        // A repeated PFN in the 8 MiB registration would force distinct logical
        // offsets onto the same native bytes. Preserve the previous plan on failure.
        CHECK(map(bases[0], 1u, pfns.data() + 0x77u) == bases[0]);
        const auto* leased = plan.physicalLayout.get();
        CHECK(PlanWritableBufferFamily(*registry, tokens.back(), plan) == DXGI_ERROR_UNSUPPORTED &&
              plan.nativeBytes == capacity && plan.physicalLayout.get() == leased);
    }
    plan = {};
    writerRegistration.Reset();
    for (size_t i = 0u; i < bases.size(); ++i) {
        proxies[i].Reset();
        CHECK(map(bases[i], pageCounts[i], nullptr) == bases[i] && VirtualFree(bases[i], 0u, MEM_RELEASE));
    }
    CHECK(free(count, pfns.data()));
    // Keep xmem.dll loaded: mapped_identity caches exported function pointers.
    std::puts(checkColdPublication ? "PASS: cold writable family publishes one seeded native and rejects stale atomic attach"
        : "PASS: writable physical family discovers transitive deferred and native windows and exact seed spans");
    return 0;
}

struct PageDirectoryCoreFixture final {
    static constexpr size_t kPageBytes = ScarlettTranslatedPageDirectory::kPageBytes;
    static constexpr D3D12_COMMAND_LIST_TYPE kQueueType = D3D12_COMMAND_LIST_TYPE_DIRECT;

    ID3D12Device* device = nullptr;
    test_fixtures::CommandQueueFixture qf;
    ComPtr<ID3D12CommandAllocator> allocatorB;
    ComPtr<ID3D12GraphicsCommandList> listB;
    ComPtr<ID3D12Resource> readback;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};

    bool Initialize(ID3D12Device* dev, UINT64 readbackBytes = 64ull)
    {
        device = dev;
        if (!device) return false;
        if (FAILED(qf.Initialize(device, kQueueType, true))) return false;
        if (FAILED(device->CreateCommandAllocator(kQueueType, IID_PPV_ARGS(allocatorB.GetAddressOf())))) return false;
        if (FAILED(device->CreateCommandList(0u, kQueueType, allocatorB.Get(), nullptr, IID_PPV_ARGS(listB.GetAddressOf())))) return false;
        if (FAILED(listB->Close())) return false;
        if (FAILED(test_fixtures::CreateCommittedBuffer(
                device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readbackBytes, readback))) {
            return false;
        }
        heapDesc = {};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        heapDesc.NumDescriptors = 16u;
        return true;
    }

    static ScarlettTranslatedPageDirectory::Config DefaultConfig() noexcept
    {
        ScarlettTranslatedPageDirectory::Config cfg{};
        cfg.arenaBytes = 4u * kPageBytes;
        cfg.maxArenaPages = 4u;
        cfg.defaultViewWindowBytes = 4u * kPageBytes;
        return cfg;
    }

    bool CreateHeapAndRegister(
        ScarlettTranslatedPageDirectory& dir,
        ComPtr<ID3D12DescriptorHeap>& outHeap) const
    {
        if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(outHeap.GetAddressOf())))) {
            return false;
        }
        ScarlettTranslatedPageDirectory::HeapRunAllocation run{};
        run.visibleHeap = outHeap.Get();
        run.cpuStart = outHeap->GetCPUDescriptorHandleForHeapStart();
        run.descriptorIncrement = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
        run.slotCount = heapDesc.NumDescriptors;
        return SUCCEEDED(dir.RegisterHeapRun(run));
    }

    bool ResetListB() noexcept
    {
        return SUCCEEDED(allocatorB->Reset()) && SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr));
    }

    bool SubmitList(ID3D12CommandList* cmd) noexcept
    {
        return SUCCEEDED(qf.ExecuteListAndWait(cmd, 10000u));
    }

    bool SubmitBatch(UINT count, ID3D12CommandList* const* cmds) noexcept
    {
        return SUCCEEDED(qf.ExecuteBatchAndWait(count, cmds, 10000u));
    }

    bool CloseAndSubmitListB() noexcept
    {
        return SUCCEEDED(listB->Close()) && SubmitList(listB.Get());
    }

    bool CopyCommonBufferToReadbackAndRead(
        ID3D12Resource* src, UINT64 srcOffset, void* dst, size_t bytes) noexcept
    {
        if (!ResetListB()) return false;
        D3D12_RESOURCE_BARRIER b = test_fixtures::TransitionBarrier(
            src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        listB->ResourceBarrier(1u, &b);
        listB->CopyBufferRegion(readback.Get(), 0ull, src, srcOffset, bytes);
        if (!CloseAndSubmitListB()) return false;
        return SUCCEEDED(test_fixtures::ReadbackBufferBytes(readback.Get(), 0ull, dst, bytes));
    }

    bool ReadbackBytes(UINT64 offset, void* dst, size_t bytes) const noexcept
    {
        return SUCCEEDED(test_fixtures::ReadbackBufferBytes(readback.Get(), offset, dst, bytes));
    }

    static bool AllocWriteWatch4PagesWithHole(test_fixtures::ScopedVirtualAlloc& out) noexcept
    {
        if (!out.AllocateInTitleRange(0x1800000000ull, 0x1a00000000ull, 0x1000000ull,
                                      4u * kPageBytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)) {
            return false;
        }
        if (!::VirtualFree(out.Bytes() + kPageBytes, kPageBytes, MEM_DECOMMIT)) {
            return false;
        }
        out.Bytes()[0] = 1u;
        out.Bytes()[2u * kPageBytes] = 2u;
        out.Bytes()[3u * kPageBytes] = 3u;
        return true;
    }

    static bool AllocWriteWatch4PagesCommitted(test_fixtures::ScopedVirtualAlloc& out) noexcept
    {
        if (!out.AllocateInTitleRange(0x1800000000ull, 0x1a00000000ull, 0x1000000ull,
                                      4u * kPageBytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)) {
            return false;
        }
        out.Bytes()[0] = 1u;
        out.Bytes()[kPageBytes] = 0x61u;
        out.Bytes()[2u * kPageBytes] = 2u;
        out.Bytes()[3u * kPageBytes] = 3u;
        return true;
    }
};

// Decomposed from CheckPageDirectoryCorePipeline: WriteWatch hole traversal, address ranges,
// journal sync, GPU directory readback, out-of-order submission B-before-A, pinned BVH partial-read
// rejection, late streaming write delivery, and failed page read throttling/recommit recovery.
static int CheckPageDirectoryHoleAndLateUpload(ID3D12Device* device) {
    constexpr size_t pageBytes = PageDirectoryCoreFixture::kPageBytes;
    PageDirectoryCoreFixture fx;
    CHECK(fx.Initialize(device));

    test_fixtures::ScopedVirtualAlloc memory;
    CHECK(PageDirectoryCoreFixture::AllocWriteWatch4PagesWithHole(memory));
    const uint64_t address = memory.Address();
    const uint64_t first = address / pageBytes;

    ScarlettWriteWatchJournal journal(true);
    ScarlettTranslatedPageDirectory directory;
    auto ranges = std::make_shared<ScarlettAddressRangeTable>();
    auto registry = ScarlettResourceAddressRegistry::Create();
    CHECK(registry);
    CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(directory, device, registry, ranges, &journal, PageDirectoryCoreFixture::DefaultConfig())));

    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK(fx.CreateHeapAndRegister(directory, heap));
    auto unregisterHeap = test_fixtures::MakeScopeExit([&]() noexcept {
        directory.UnregisterHeap(heap.Get());
    });

    CHECK(SUCCEEDED(fx.qf.BeginRecording()));
    // Use the same upload prologue and lease ownership as queue submission.
    // Keep every recorded snapshot alive until the ordered batch retires.
    std::array<ScarlettTranslatedPageDirectory::SubmissionUpload, 5> initialUploads{};
    std::array<ID3D12CommandList*, 6> initialLists{};
    size_t initialListCount = 0u;
    size_t initialUploadCount = 0u;
    // Include clean referenced pages as well as pending dirty pages: the
    // submission prologue must revalidate late CPU writes to those pages.
    const std::unordered_set<uint64_t> initialReferences{first, first + 2u, first + 3u};
    const auto recordInitialUpload = [&]() {
        auto& upload = initialUploads.at(initialUploadCount++);
        const HRESULT hr = directory.PrepareSubmissionUpload(
            PageDirectoryCoreFixture::kQueueType, upload, &initialReferences);
        if (hr == S_OK && upload.list) {
            initialLists[initialListCount++] = upload.list.Get();
            return true;
        }
        return hr == S_FALSE && !upload.list;
    };
    ScarlettTranslatedPageDirectory::DispatchPrepareRequest req{};
    req.cmdList = fx.qf.List();
    req.visibleHeap = heap.Get();
    req.frameIndex = 1u;
    req.rootAddresses = &address;
    req.rootAddressCount = 1u;
    req.isBuilder = true;
    CHECK(directory.PrepareForDispatch(req).ready);
    PageDirectoryEntry entries[4]{};
    CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, first, entries[0]));
    CHECK(!PageDirectoryTestAccess::LookupPageEntry(directory, first + 1u, entries[1]));
    // Heuristic windows must not consume unrelated readable pages after a hole.
    CHECK(!PageDirectoryTestAccess::LookupPageEntry(directory, first + 2u, entries[2]));
    CHECK(!PageDirectoryTestAccess::LookupPageEntry(directory, first + 3u, entries[3]));

    HANDLE pool = nullptr;
    CHECK(SUCCEEDED(ranges->Register(address + 2u * pageBytes, 2u, &pool)));
    HANDLE duplicate = nullptr, overlap = nullptr;
    CHECK(SUCCEEDED(ranges->Register(address + 2u * pageBytes, 2u, &duplicate)));
    CHECK(SUCCEEDED(ranges->Register(address + pageBytes, 2u, &overlap)));
    CHECK(pool && duplicate && overlap && pool != duplicate && pool != overlap);
    CHECK(ranges->Contains(address + pageBytes, 3u * pageBytes));
    CHECK(SUCCEEDED(ranges->Unregister(duplicate)));
    CHECK(ranges->Unregister(duplicate) == E_INVALIDARG);
    CHECK(SUCCEEDED(ranges->Unregister(overlap)));
    CHECK(!ranges->Contains(address + pageBytes));
    CHECK(ranges->Contains(address + 2u * pageBytes, 2u * pageBytes));
    CHECK(ranges->SnapshotStats().registeredRanges == 1u);

    // A traversal-only dispatch may name an address through constants and
    // have no root descriptors. This must bypass the steady-state fast path.
    const uint64_t traversalAddress = address + 2u * pageBytes + 256u;
    const uint32_t constants[]{static_cast<uint32_t>(traversalAddress),
        static_cast<uint32_t>(traversalAddress >> 32u)};
    req.isBuilder = false;
    req.rootAddresses = nullptr;
    req.rootAddressCount = 0u;
    req.rootConstants = constants;
    req.rootConstantCount = 2u;
    CHECK(directory.PrepareForDispatch(req).ready);
    CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, first + 2u, entries[2]));
    CHECK(!PageDirectoryTestAccess::LookupPageEntry(directory, first + 3u, entries[3]));
    req.isBuilder = true;
    req.rootAddresses = &address;
    req.rootAddressCount = 1u;
    req.rootConstants = nullptr;
    req.rootConstantCount = 0u;
    CHECK(directory.PrepareForDispatch(req).ready);
    CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, first + 3u, entries[3]));
    CHECK(directory.SnapshotStats().arenaPageCount == 3u);
    CHECK(recordInitialUpload());

    // A second consumer publishes a write in the same frame as the initial
    // upload, and again after the next frame's journal sample.
    std::vector<ScarlettWriteWatchJournal::DirtyRange> dirty;
    uint64_t observed = 0u;
    for (uint64_t frame : {1ull, 2ull}) {
        req.frameIndex = frame;
        CHECK(directory.PrepareForDispatch(req).ready);
        CHECK(recordInitialUpload());
        const auto before = directory.SnapshotStats();
        memory.Bytes()[2u * pageBytes + 4096u] = static_cast<uint8_t>(0x50u + frame);
        CHECK(journal.QueryDirtySubPagesDetailed(memory.Bytes() + 2u * pageBytes, pageBytes,
            journal.CurrentEpoch(), dirty, observed) ==
              ScarlettWriteWatchJournal::QueryStatus::Ok);
        CHECK(!dirty.empty());
        CHECK(directory.PrepareForDispatch(req).ready);
        CHECK(recordInitialUpload());
        const auto after = directory.SnapshotStats();
        CHECK(after.arenaDwordsMerged > before.arenaDwordsMerged);
        CHECK(after.arenaPageUploads > before.arenaPageUploads);
    }

    // Submit all prologues in recording order before the consumer, with no
    // intermediate fence waits or implicit decay between command lists.
    D3D12_RESOURCE_BARRIER barrier = test_fixtures::TransitionBarrier(
        directory.DirectoryGpuResource(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    fx.qf.List()->ResourceBarrier(1u, &barrier);
    fx.qf.List()->CopyBufferRegion(
        fx.readback.Get(), 0ull, barrier.Transition.pResource, first * sizeof(PageDirectoryEntry), sizeof(entries));
    CHECK(SUCCEEDED(fx.qf.CloseIfOpen()));
    CHECK(initialListCount >= 3u);
    initialLists[initialListCount++] = fx.qf.List();
    CHECK(fx.SubmitBatch(static_cast<UINT>(initialListCount), initialLists.data()));
    initialUploads = {};
    PageDirectoryEntry readbackEntries[4]{};
    CHECK(fx.ReadbackBytes(0ull, readbackEntries, sizeof(readbackEntries)));
    CHECK(std::memcmp(readbackEntries, entries, sizeof(entries)) == 0);
    // Verify the final same-frame/next-frame delta in actual GPU memory too.
    auto initialArena = PageDirectoryTestAccess::ArenaResource(directory, first + 2u);
    uint32_t initialWord = 0u;
    CHECK(initialArena && fx.CopyCommonBufferToReadbackAndRead(
        initialArena.Get(), entries[2].byteOffsetInCopy + 4096u, &initialWord, sizeof(initialWord)));
    CHECK(initialWord == 0x52u);

    // The missing page has never been published. Prepare it while recording
    // A, then use the production submission prologue to execute B first.
    CHECK(VirtualAlloc(memory.Bytes() + pageBytes, pageBytes, MEM_COMMIT, PAGE_READWRITE));
    memory.Bytes()[pageBytes] = 0x7cu;
    CHECK(SUCCEEDED(fx.qf.BeginRecording()));
    const uint64_t newAddress = address + pageBytes;
    req.frameIndex = 3u;
    req.isBuilder = false;
    req.rootAddresses = &newAddress;
    CHECK(directory.PrepareForDispatch(req).ready);
    PageDirectoryEntry expected{};
    CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, first + 1u, expected));
    CHECK(SUCCEEDED(fx.qf.CloseIfOpen()));

    CHECK(fx.ResetListB());
    req.cmdList = fx.listB.Get();
    const auto pendingBefore = directory.SnapshotStats();
    CHECK(directory.PrepareForDispatch(req).ready);
    const auto pendingAfter = directory.SnapshotStats();
    CHECK(pendingAfter.arenaRefreshPiecesRead == pendingBefore.arenaRefreshPiecesRead);
    CHECK(pendingAfter.arenaPageUploads == pendingBefore.arenaPageUploads);
    // A freshly mapped BVH output is pinned at recording time. It must
    // still undergo the initial full upload and reject partial reads.
    ScarlettTranslatedPageDirectory::BvhBuildCompletionTicket initialBvhTicket{};
    req.bvhOutput = {newAddress, 64u};
    req.bvhCompletion = &initialBvhTicket;
    CHECK(directory.PrepareForDispatch(req).ready && initialBvhTicket.keepAlive);
    req.bvhCompletion = nullptr;
    req.bvhOutput = {};
    // Pending initial snapshots still react to newly observed CPU writes.
    memory.Bytes()[pageBytes] = 0x7du;
    CHECK(journal.QueryDirtySubPagesDetailed(memory.Bytes() + pageBytes, pageBytes,
        journal.CurrentEpoch(), dirty, observed) ==
          ScarlettWriteWatchJournal::QueryStatus::Ok);
    CHECK(directory.PrepareForDispatch(req).ready);
    CHECK(directory.SnapshotStats().arenaDwordsMerged > pendingAfter.arenaDwordsMerged);

    barrier = test_fixtures::TransitionBarrier(
        directory.DirectoryGpuResource(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(
        fx.readback.Get(), 0ull, barrier.Transition.pResource,
        (first + 1u) * sizeof(PageDirectoryEntry), sizeof(PageDirectoryEntry));
    auto arena = PageDirectoryTestAccess::ArenaResource(directory, first + 1u);
    CHECK(arena);
    // No intervening journal sample: the streaming write arrives after
    // recording B, but before its upload prologue is prepared.
    memory.Bytes()[pageBytes] = 0x9eu;
    barrier = test_fixtures::TransitionBarrier(
        arena.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(
        fx.readback.Get(), sizeof(PageDirectoryEntry),
        arena.Get(), expected.byteOffsetInCopy, sizeof(uint32_t));
    CHECK(SUCCEEDED(fx.listB->Close()));

    PageDirectoryEntry beforeUpload{}, afterUpload{};
    ScarlettTranslatedPageDirectory::SubmissionUpload upload;
    // A first publication may not expose a partially refreshed snapshot.
    // Protect one CPU subpage after recording, then restore it and retry.
    test_fixtures::ScopedVirtualProtect subpageNoAccess;
    CHECK(subpageNoAccess.Apply(memory.Bytes() + pageBytes + 4096u, 4096u, PAGE_NOACCESS));
    const auto beforeFailedSubmit = directory.SnapshotStats();
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload) ==
          HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY));
    CHECK(!upload.list && !upload.allocator);
    CHECK(directory.SnapshotStats().arenaPageUploads == beforeFailedSubmit.arenaPageUploads);
    CHECK(directory.SnapshotStats().arenaSubmitRefreshFailures > beforeFailedSubmit.arenaSubmitRefreshFailures);

    // An unrelated submission must not publish or fail on that incomplete
    // page. It stays pending and inaccessible until its own complete read.
    const std::unordered_set<uint64_t> unrelated{first};
    const std::unordered_set<uint64_t> required{first + 1u};
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &unrelated) == S_OK && upload.list);
    PageDirectoryEntry hidden{};
    CHECK(!PageDirectoryTestAccess::LookupPageEntry(directory, first + 1u, hidden));
    CHECK(directory.SnapshotStats().arenaPageUploads == beforeFailedSubmit.arenaPageUploads);
    CHECK(fx.SubmitList(upload.list.Get()));
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &required) ==
          HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY));
    CHECK(!upload.list);
    const auto failedCount = directory.SnapshotStats().arenaSubmitRefreshFailures;
    CHECK(subpageNoAccess.Restore());
    std::puts("PASS: pinned fresh BVH page rejects partial initial reads; unrelated incomplete page deferred");

    const auto beforeRetry = directory.SnapshotStats();
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload) == S_OK && upload.list);
    const auto afterRetry = directory.SnapshotStats();
    CHECK(afterRetry.arenaRefreshPiecesRead == beforeRetry.arenaRefreshPiecesRead + 16u);
    CHECK(afterRetry.arenaRefreshInitialPiecesRead == beforeRetry.arenaRefreshInitialPiecesRead + 16u);
    CHECK(afterRetry.arenaRefreshReadCalls == beforeRetry.arenaRefreshReadCalls + 1u);
    CHECK(afterRetry.arenaSubmitInitialRefreshPages == beforeRetry.arenaSubmitInitialRefreshPages + 1u);
    // A late upload and its consumer share one native submission, with
    // no implicit state decay between the two lists.
    ID3D12CommandList* lateUploadAndConsumer[]{upload.list.Get(), fx.listB.Get()};
    CHECK(fx.SubmitBatch(static_cast<UINT>(std::size(lateUploadAndConsumer)), lateUploadAndConsumer));
    CHECK(fx.ReadbackBytes(0ull, &beforeUpload, sizeof(beforeUpload)));
    CHECK(directory.SnapshotStats().arenaSubmitRefreshPages > 0u);
    CHECK(directory.SnapshotStats().arenaSubmitRefreshFailures == failedCount);
    uint32_t lateWord = 0u;
    CHECK(fx.ReadbackBytes(sizeof(PageDirectoryEntry), &lateWord, sizeof(lateWord)));
    CHECK(lateWord == 0x9eu);
    std::printf("PASS: late streaming write reached GPU before consumer: %08X\n", lateWord);
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload) == S_FALSE && !upload.list);
    CHECK(fx.SubmitList(fx.qf.List()));
    CHECK(fx.SubmitList(fx.listB.Get()));
    CHECK(fx.ReadbackBytes(0ull, &afterUpload, sizeof(afterUpload)));
    CHECK(std::memcmp(&afterUpload, &expected, sizeof(expected)) == 0);
    const bool stale = std::memcmp(&beforeUpload, &expected, sizeof(expected)) != 0;
    std::printf("Submission order diagnostic: expected=%08X/%08X B-before-A=%08X/%08X B-after-A=%08X/%08X stale=%u\n",
        expected.copyIndexAndFlags, expected.byteOffsetInCopy,
        beforeUpload.copyIndexAndFlags, beforeUpload.byteOffsetInCopy,
        afterUpload.copyIndexAndFlags, afterUpload.byteOffsetInCopy, stale ? 1u : 0u);
    CHECK(!stale);

    // Unreadable CPU pages must not trigger sixteen failed reads per
    // dispatch indefinitely. A failed page remains retryable.
    CHECK(VirtualFree(memory.Bytes() + pageBytes, pageBytes, MEM_DECOMMIT));
    const auto failBefore = directory.SnapshotStats();
    (void)PageDirectoryTestAccess::RefreshArenaPages(directory, first + 1u, first + 2u, 4u);
    const auto failOnce = directory.SnapshotStats();
    CHECK(failOnce.arenaRefreshReadFailures > failBefore.arenaRefreshReadFailures);
    (void)PageDirectoryTestAccess::RefreshArenaPages(directory, first + 1u, first + 2u, 4u);
    const auto failTwice = directory.SnapshotStats();
    CHECK(failTwice.arenaReadRetrySuppressed == failOnce.arenaReadRetrySuppressed + 1u);
    CHECK(failTwice.arenaRefreshReadFailures == failOnce.arenaRefreshReadFailures);
    CHECK(VirtualAlloc(memory.Bytes() + pageBytes, pageBytes, MEM_COMMIT, PAGE_READWRITE));
    memory.Bytes()[pageBytes] = 0x61u;
    (void)PageDirectoryTestAccess::RefreshArenaPages(directory, first + 1u, first + 2u, 5u);
    CHECK(directory.SnapshotStats().arenaDwordsMerged > failTwice.arenaDwordsMerged);
    std::puts("PASS: failed page read is throttled and recovers on recommit");
    std::puts("PASS: native GPU page directory crosses an unmapped hole and refreshes a same-frame journal write");
    return 0;
}

// Decomposed from CheckPageDirectoryCorePipeline: GPU-written dword preservation across CPU delta
// and late write, repeated recording window hits, coalesced subpage reads, clean replay,
// retirement reference pinning, and automatic sweep preserving pinned BVH output across decommit.
static int CheckPageDirectoryDeltaReplayAndBvhPin(ID3D12Device* device) {
    constexpr size_t pageBytes = PageDirectoryCoreFixture::kPageBytes;
    PageDirectoryCoreFixture fx;
    CHECK(fx.Initialize(device));

    test_fixtures::ScopedVirtualAlloc memory;
    CHECK(PageDirectoryCoreFixture::AllocWriteWatch4PagesCommitted(memory));
    const uint64_t address = memory.Address();
    const uint64_t first = address / pageBytes;
    const uint64_t newAddress = address + pageBytes;

    ScarlettWriteWatchJournal journal(true);
    ScarlettTranslatedPageDirectory directory;
    auto ranges = std::make_shared<ScarlettAddressRangeTable>();
    CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(directory, device, {}, ranges, &journal, PageDirectoryCoreFixture::DefaultConfig())));

    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK(fx.CreateHeapAndRegister(directory, heap));
    auto unregisterHeap = test_fixtures::MakeScopeExit([&]() noexcept {
        directory.UnregisterHeap(heap.Get());
    });

    ScarlettTranslatedPageDirectory::DispatchPrepareRequest req{};
    req.cmdList = fx.listB.Get();
    req.visibleHeap = heap.Get();
    req.frameIndex = 5u;
    req.rootAddresses = &newAddress;
    req.rootAddressCount = 1u;
    CHECK(directory.PrepareForDispatch(req).ready);
    PageDirectoryEntry expected{};
    CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, first + 1u, expected));
    auto arena = PageDirectoryTestAccess::ArenaResource(directory, first + 1u);
    CHECK(arena);

    ScarlettTranslatedPageDirectory::SubmissionUpload upload;
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload) == S_OK);
    CHECK(upload.list && fx.SubmitList(upload.list.Get()));

    // GPU changes a dword in the arena; CPU subsequently changes an
    // adjacent dword in its stale mirror. The differential prologue
    // must not restore the GPU-written dword from the CPU snapshot.
    const uint32_t gpuWord = 0xdeadbeefu;
    ComPtr<ID3D12Resource> gpuWriteSource;
    CHECK(SUCCEEDED(test_fixtures::CreateSeededUploadBuffer(device, &gpuWord, sizeof(gpuWord), gpuWriteSource)));
    CHECK(fx.ResetListB());
    D3D12_RESOURCE_BARRIER barrier = test_fixtures::TransitionBarrier(
        arena.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(arena.Get(), expected.byteOffsetInCopy + 4u, gpuWriteSource.Get(), 0ull, 4u);
    CHECK(fx.CloseAndSubmitListB());

    memory.Bytes()[pageBytes] = 0x32u;
    (void)PageDirectoryTestAccess::RefreshArenaPages(directory, first + 1u, first + 2u, 6u);
    // A second CPU write arrives after recording the first delta.
    memory.Bytes()[pageBytes + 8u] = 0x44u;
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload) == S_OK);
    CHECK(fx.SubmitList(upload.list.Get()));
    uint32_t words[3]{};
    CHECK(fx.CopyCommonBufferToReadbackAndRead(arena.Get(), expected.byteOffsetInCopy, words, sizeof(words)));
    CHECK(words[0] == 0x32u && words[1] == gpuWord && words[2] == 0x44u);
    std::printf("PASS: CPU delta and late write preserve GPU-owned dword: %08X/%08X/%08X\n", words[0], words[1], words[2]);

    // Record a reference while the page is clean, then write after recording.
    // Submission must not take the no-dirty-work fast path.
    ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> recordingRefs;
    req.recordingReferences = std::addressof(recordingRefs);
    req.rootAddresses = &newAddress;
    CHECK(directory.PrepareForDispatch(req).ready);
    CHECK(recordingRefs && recordingRefs->pages.contains(first + 1u));
    const auto beforeRepeatPrepare = directory.SnapshotStats();
    for (unsigned i = 0u; i < 32u; ++i) {
        CHECK(directory.PrepareForDispatch(req).ready);
    }
    const auto afterRepeatPrepare = directory.SnapshotStats();
    CHECK(afterRepeatPrepare.arenaRecordingWindowHits >= beforeRepeatPrepare.arenaRecordingWindowHits + 32u);
    CHECK(afterRepeatPrepare.arenaRecordingWindowPagesAvoided >= beforeRepeatPrepare.arenaRecordingWindowPagesAvoided + 32u);
    CHECK(afterRepeatPrepare.arenaRefreshReadCalls == beforeRepeatPrepare.arenaRefreshReadCalls);
    // Verify the single-recording submit path uses the pinned-page map
    // directly, including late CPU writes, without a temporary union.
    ScarlettTranslatedPageDirectory::RecordingReferences* recordedLists[]{recordingRefs.Get()};
    CHECK(!PageDirectoryTestAccess::UnmapArenaPage(directory, first + 1u));
    // A fence batch holds the same object after a recording is reset.
    ComPtr<IUnknown> fenceHold = recordingRefs;
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, nullptr, recordedLists) == S_FALSE);
    const auto beforeLateSubmitWrite = directory.SnapshotStats();
    memory.Bytes()[pageBytes + 8u] = 0x55u;
    memory.Bytes()[pageBytes + 4096u] = 0x66u;
    // Adjacent dirty subpages must use one read, without rescanning
    // the remaining clean pieces or overwriting GPU-owned DWORDs.
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, nullptr, recordedLists) == S_OK);
    const auto afterLateSubmitWrite = directory.SnapshotStats();
    CHECK(afterLateSubmitWrite.arenaRefreshPiecesRead == beforeLateSubmitWrite.arenaRefreshPiecesRead + 2u);
    CHECK(afterLateSubmitWrite.arenaRefreshReadCalls == beforeLateSubmitWrite.arenaRefreshReadCalls + 1u);
    CHECK(afterLateSubmitWrite.arenaReadCallsCoalesced == beforeLateSubmitWrite.arenaReadCallsCoalesced + 1u);
    CHECK(afterLateSubmitWrite.arenaSubmitJournalQuerySuccesses == beforeLateSubmitWrite.arenaSubmitJournalQuerySuccesses + 1u);
    CHECK(afterLateSubmitWrite.arenaSubmitJournalQueryFailures == beforeLateSubmitWrite.arenaSubmitJournalQueryFailures);
    CHECK(fx.SubmitList(upload.list.Get()));
    CHECK(fx.CopyCommonBufferToReadbackAndRead(arena.Get(), expected.byteOffsetInCopy, words, sizeof(words)));
    CHECK(words[0] == 0x32u && words[1] == gpuWord && words[2] == 0x55u);

    const auto beforeCleanReplay = directory.SnapshotStats();
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, nullptr, recordedLists) == S_FALSE);
    const auto afterCleanReplay = directory.SnapshotStats();
    CHECK(afterCleanReplay.arenaRefreshInitialPiecesRead == beforeCleanReplay.arenaRefreshInitialPiecesRead);
    CHECK(afterCleanReplay.arenaSubmitInitialRefreshPages == beforeCleanReplay.arenaSubmitInitialRefreshPages);
    CHECK(afterCleanReplay.arenaRefreshReadCalls == beforeCleanReplay.arenaRefreshReadCalls);
    CHECK(afterCleanReplay.arenaRefreshPiecesRead == beforeCleanReplay.arenaRefreshPiecesRead);
    CHECK(afterCleanReplay.arenaSubmitJournalQuerySuccesses == beforeCleanReplay.arenaSubmitJournalQuerySuccesses + 1u);
    CHECK(afterCleanReplay.arenaSubmitJournalCleanPages == beforeCleanReplay.arenaSubmitJournalCleanPages + 1u);
    req.recordingReferences = nullptr;
    recordingRefs.Reset();
    CHECK(!PageDirectoryTestAccess::UnmapArenaPage(directory, first + 1u));
    fenceHold.Reset();
    std::puts("PASS: repeated recording windows reused; late CPU delta survives GPU submission and replay; recording and retirement references prevent reuse");

    ScarlettTranslatedPageDirectory::BvhBuildCompletionTicket ticket{};
    req.frameIndex = 6u;
    req.writtenAddresses = &newAddress;
    req.writtenAddressCount = 1u;
    req.bvhOutput = {newAddress, 64u};
    req.bvhCompletion = &ticket;
    CHECK(directory.PrepareForDispatch(req).ready);
    CHECK(ticket.keepAlive && ticket.address != 0u);
    req.writtenAddresses = nullptr;
    req.writtenAddressCount = 0u;
    req.bvhCompletion = nullptr;
    req.rootAddresses = &address;
    CHECK(VirtualFree(memory.Bytes() + pageBytes, pageBytes, MEM_DECOMMIT));
    (void)PageDirectoryTestAccess::RefreshArenaPages(directory, first + 1u, first + 2u, 7u);
    for (uint64_t frame = 7u; frame < 21u; ++frame) {
        req.frameIndex = frame;
        CHECK(directory.PrepareForDispatch(req).ready);
    }
    PageDirectoryEntry retained{};
    CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, first + 1u, retained));
    CHECK(std::memcmp(&retained, &expected, sizeof(expected)) == 0);
    std::puts("PASS: automatic sweep preserves pinned BVH output across CPU decommit");
    return 0;
}

// Decomposed from CheckPageDirectoryCorePipeline: 1024 GPU-written tracker ranges, differential
// GPU writeback across page/subpage boundaries, explicit VA subrange aliases, and projected buffer canaries.
static int CheckPageDirectoryTrackerDiffPublishAndAliases(ID3D12Device* device) {
    constexpr size_t pageBytes = PageDirectoryCoreFixture::kPageBytes;
    PageDirectoryCoreFixture fx;
    CHECK(fx.Initialize(device));

    ScarlettWriteWatchJournal journal(true);
    ScarlettTranslatedPageDirectory directory;
    auto ranges = std::make_shared<ScarlettAddressRangeTable>();
    auto registry = ScarlettResourceAddressRegistry::Create();
    CHECK(registry);
    CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(directory, device, registry, ranges, &journal, PageDirectoryCoreFixture::DefaultConfig())));

    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK(fx.CreateHeapAndRegister(directory, heap));
    auto unregisterHeap = test_fixtures::MakeScopeExit([&]() noexcept {
        directory.UnregisterHeap(heap.Get());
    });

    test_fixtures::ScopedVirtualAlloc title;
    CHECK(title.AllocateInTitleRange(0x1a00000000ull, 0x1b00000000ull, 0x1000000ull,
                                     2u * pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    const uint64_t titleVa = title.Address();

    ComPtr<ID3D12Resource> native;
    CHECK(SUCCEEDED(test_fixtures::CreateCommittedBuffer(
        device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
        2u * pageBytes, native, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)));

    // Shared buffers can accumulate hundreds of independent GPU-written
    // suballocations. Their intervening CPU-owned bytes must stay visible.
    auto& tracker = GpuWrittenResourceTracker::Instance();
    tracker.ForgetResource(native.Get());
    auto forgetNative = test_fixtures::MakeScopeExit([&]() noexcept {
        tracker.ForgetResource(native.Get());
    });
    constexpr UINT64 rangeCount = 1024u;
    for (UINT64 i = rangeCount; i > 0u; --i) {
        const UINT64 begin = (i - 1u) * 64u;
        tracker.MarkWritten(native.Get(), begin, begin + 16u);
    }
    std::vector<GpuWrittenResourceTracker::ByteRange> written;
    bool whole = false;
    CHECK(tracker.GetRangeSnapshot(native.Get(), written, whole) == S_OK);
    CHECK(!whole && written.size() == rangeCount);
    for (UINT64 i = 0u; i < rangeCount; ++i) {
        CHECK(written[i].begin == i * 64u && written[i].end == i * 64u + 16u);
        CHECK(tracker.IsRangeWritten(native.Get(), i * 64u, 16u));
        CHECK(!tracker.IsRangeWritten(native.Get(), i * 64u + 16u, 48u));
    }
    tracker.MarkWritten(native.Get(), 16u, 128u); // bridge two actual gaps
    CHECK(tracker.GetRangeSnapshot(native.Get(), written, whole) == S_OK);
    CHECK(!whole && written.size() == rangeCount - 2u);
    CHECK(written.front().begin == 0u && written.front().end == 144u);
    CHECK(!tracker.IsRangeWritten(native.Get(), 144u, 48u));
    const uint64_t epochBeforePublish = tracker.QueryWriteEpoch(native.Get());
    CHECK(epochBeforePublish > 0u);
    const auto ownBefore = tracker.QueryOwnership(native.Get(), 0u, 144u);
    CHECK(ownBefore.ownership == GpuWrittenResourceTracker::ResourceOwnership::GpuPartial);
    CHECK(ownBefore.rangeWritten && ownBefore.writeEpoch == epochBeforePublish);
    tracker.RecordReadbackPublished(native.Get());
    const auto ownAfter = tracker.QueryOwnership(native.Get(), 0u, 144u);
    CHECK(ownAfter.readbackPublishEpoch == epochBeforePublish);
    CHECK(ownAfter.rangeWritten); // GPU-written protection preserved after readback publication
    tracker.ForgetResource(native.Get());
    CHECK(tracker.GetRangeSnapshot(native.Get(), written, whole) == S_FALSE && written.empty() && !whole);
    CHECK(tracker.QueryWriteEpoch(native.Get()) == 0u);
    std::puts("PASS: 1024 GPU-written ranges preserve CPU-owned gaps and merge only adjacent writes");

    ComPtr<ID3D12Resource> proxy;
    CHECK(SUCCEEDED(ScarlettResource::Wrap(native.Get(), titleVa, 2u * pageBytes, true,
        IID_PPV_ARGS(proxy.GetAddressOf()), registry)));
    ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    CHECK(registry->ResolveAny(titleVa, resolved) && resolved.native.Get() == native.Get() &&
        resolved.proxy.Get() == proxy.Get());
    CHECK(directory.RegisterTitleBuffer(native.Get(), titleVa, 2u * pageBytes, true));
    constexpr uint64_t offset = pageBytes - 4u;
    CHECK(directory.IsWritableTitleBufferRange(titleVa + offset, 12u, native.Get(), offset));
    CHECK(!directory.IsWritableTitleBufferRange(titleVa + offset, 12u, fx.readback.Get(), offset));
    CHECK(!directory.IsWritableTitleBufferRange(titleVa + offset, 12u, native.Get(), offset + 4u));
    CHECK(!directory.IsWritableTitleBufferRange(titleVa + offset, pageBytes + 8u, native.Get(), offset));

    const uint32_t snapshots[]{0x11111111u, 0x22222222u, 0x33333333u,
        0xabcdef01u, 0x22222222u, 0xabcdef03u};
    ComPtr<ID3D12Resource> gpuWriteSource;
    CHECK(SUCCEEDED(test_fixtures::CreateSeededUploadBuffer(device, snapshots, sizeof(snapshots), gpuWriteSource)));
    std::memcpy(title.Bytes() + offset, snapshots, 12u);

    PlacedBufferReadback delta{};
    delta.source = delta.destination = native;
    delta.titleBuffer = proxy;
    delta.titleBacking = title.Bytes();
    delta.destinationOffset = offset;
    delta.titlePitch = delta.rowBytes = 12u;
    delta.hostFootprint = {12u, {DXGI_FORMAT_UNKNOWN, 12u, 1u, 1u, 12u}};
    delta.readback = fx.readback;
    delta.compareBeforeOffset = 0u;
    CHECK(delta.CaptureMappingGeneration());
    CHECK(fx.ResetListB());
    D3D12_RESOURCE_BARRIER barrier = test_fixtures::TransitionBarrier(
        native.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(native.Get(), offset, gpuWriteSource.Get(), 0ull, 12u);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(fx.readback.Get(), 0ull, native.Get(), offset, 12u);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(native.Get(), offset, gpuWriteSource.Get(), 12ull, 12u);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(fx.readback.Get(), 12ull, native.Get(), offset, 12u);
    const uint32_t cpuWord = 0xaabbccddu;
    std::memcpy(title.Bytes() + offset + 4u, &cpuWord, 4u);
    CHECK(fx.CloseAndSubmitListB());
    const auto readbackStats = SnapshotPlacedBufferReadbackStats();
    CHECK(delta.Publish() == S_OK);
    uint32_t words[3]{};
    std::memcpy(words, title.Bytes() + offset, sizeof(words));
    CHECK(words[0] == snapshots[3] && words[1] == cpuWord && words[2] == snapshots[5]);
    CHECK(SnapshotPlacedBufferReadbackStats().publishedBytes == readbackStats.publishedBytes + 8u);
    std::puts("PASS: differential GPU writeback preserves neighboring CPU DWORD across a page boundary");

    // The first page alone is not enough to validate a queued writeback.
    CHECK(delta.CaptureMappingGeneration());
    std::memcpy(title.Bytes() + offset, &cpuWord, 4u);
    {
        test_fixtures::ScopedVirtualProtect secondPageGuard;
        CHECK(secondPageGuard.Apply(title.Bytes() + pageBytes, pageBytes, PAGE_NOACCESS));
        CHECK(delta.Publish() == S_FALSE);
        std::memcpy(words, title.Bytes() + offset, 4u);
        CHECK(words[0] == cpuWord);
        CHECK(secondPageGuard.Restore());
    }
    std::puts("PASS: invalid second page rejects the entire queued writeback");

    // Both DWORD runs lie in one 64 KiB title page, but in two Windows
    // pages. A read-only second subpage must prevent even the first write.
    delta.destinationOffset = 4096u - 4u;
    std::memcpy(title.Bytes() + delta.destinationOffset, snapshots, 12u);
    CHECK(delta.CaptureMappingGeneration());
    {
        test_fixtures::ScopedVirtualProtect subpageRo;
        CHECK(subpageRo.Apply(title.Bytes() + 4096u, 4096u, PAGE_READONLY));
        CHECK(delta.Publish() == S_FALSE);
        std::memcpy(words, title.Bytes() + delta.destinationOffset, sizeof(words));
        CHECK(words[0] == snapshots[0] && words[1] == snapshots[1] && words[2] == snapshots[2]);
        CHECK(subpageRo.Restore());
    }
    CHECK(delta.Publish() == S_OK);
    std::puts("PASS: protected 4 KiB subpage rejects the entire queued writeback");

    // Explicit subrange aliases of the same native buffer share its raw
    // UAV slot, while keeping separate virtual extents and permissions.
    test_fixtures::ScopedVirtualAlloc alias;
    CHECK(alias.AllocateInTitleRange(0x1a80000000ull, 0x1b00000000ull, 0x1000000ull,
                                     pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    const uint64_t aliasVa = alias.Address();
    const auto copiesBeforeAlias = directory.SnapshotStats().titleBufferCopyCount;
    PageDirectoryEntry primaryEntry{}, aliasEntry{};
    CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, (titleVa + pageBytes) / pageBytes, primaryEntry));
    CHECK(directory.RegisterTitleBuffer(native.Get(), aliasVa, pageBytes, false, pageBytes));
    CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, aliasVa / pageBytes, aliasEntry));
    CHECK(translated_shader_cache::DecodePageDirectoryCopyIndex(aliasEntry.copyIndexAndFlags) ==
          translated_shader_cache::DecodePageDirectoryCopyIndex(primaryEntry.copyIndexAndFlags));
    CHECK(aliasEntry.byteOffsetInCopy == pageBytes &&
          aliasEntry.byteOffsetInCopy == primaryEntry.byteOffsetInCopy);
    CHECK(directory.SnapshotStats().titleBufferCopyCount == copiesBeforeAlias);
    // BVH reads accept a read-only alias but still require the original
    // backing allocation, exact native offset and full title VA range.
    CHECK(directory.IsReadableTitleBufferRange(aliasVa, pageBytes, native.Get(), pageBytes));
    CHECK(!directory.IsReadableTitleBufferRange(aliasVa, 4u, fx.readback.Get(), pageBytes));
    CHECK(!directory.IsReadableTitleBufferRange(aliasVa, 4u, native.Get(), 0u));
    CHECK(!directory.IsReadableTitleBufferRange(aliasVa, pageBytes + 4u, native.Get(), pageBytes));
    CHECK(!directory.IsWritableTitleBufferRange(aliasVa, 4u, native.Get(), pageBytes));
    CHECK(directory.IsWritableTitleBufferRange(titleVa + pageBytes, 4u, native.Get(), pageBytes));
    CHECK(!directory.RegisterTitleBuffer(native.Get(), aliasVa, pageBytes, true, 0u));
    CHECK(directory.RegisterTitleBuffer(native.Get(), aliasVa, pageBytes, true, pageBytes));
    CHECK(directory.IsWritableTitleBufferRange(aliasVa, 4u, native.Get(), pageBytes));
    CHECK(!directory.IsWritableTitleBufferRange(aliasVa, 4u, native.Get(), 0u));
    CHECK(!directory.IsWritableTitleBufferRange(aliasVa, pageBytes + 4u, native.Get(), pageBytes));

    CHECK(directory.UnregisterTitleBufferBinding(native.Get(), titleVa));
    CHECK(!directory.IsWritableTitleBufferRange(titleVa + pageBytes, 4u, native.Get(), pageBytes));
    CHECK(directory.IsWritableTitleBufferRange(aliasVa, 4u, native.Get(), pageBytes));
    CHECK(directory.SnapshotStats().titleBufferCopyCount == copiesBeforeAlias);

    // Verify the alias and removed VA in the actual GPU directory, not
    // just the CPU shadow. Read the data at the alias's native offset too.
    CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, aliasVa / pageBytes, aliasEntry));
    const std::unordered_set<uint64_t> noArenaPages;
    ScarlettTranslatedPageDirectory::SubmissionUpload aliasUpload;
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, aliasUpload, &noArenaPages) == S_OK);
    CHECK(aliasUpload.list && fx.SubmitList(aliasUpload.list.Get()));
    CHECK(fx.ResetListB());
    barrier = test_fixtures::TransitionBarrier(
        directory.DirectoryGpuResource(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(fx.readback.Get(), 0ull, barrier.Transition.pResource,
        (titleVa + pageBytes) / pageBytes * sizeof(PageDirectoryEntry), sizeof(PageDirectoryEntry));
    fx.listB->CopyBufferRegion(fx.readback.Get(), sizeof(PageDirectoryEntry), barrier.Transition.pResource,
        aliasVa / pageBytes * sizeof(PageDirectoryEntry), sizeof(PageDirectoryEntry));
    barrier.Transition.pResource = native.Get();
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(fx.readback.Get(), 2u * sizeof(PageDirectoryEntry),
        native.Get(), aliasEntry.byteOffsetInCopy, 2u * sizeof(uint32_t));
    CHECK(fx.CloseAndSubmitListB());
    PageDirectoryEntry gpuEntries[2]{};
    uint32_t gpuWords[2]{};
    CHECK(fx.ReadbackBytes(0ull, gpuEntries, sizeof(gpuEntries)));
    CHECK(fx.ReadbackBytes(sizeof(gpuEntries), gpuWords, sizeof(gpuWords)));
    CHECK(gpuEntries[0].copyIndexAndFlags == 0u && gpuEntries[0].byteOffsetInCopy == 0u);
    CHECK(std::memcmp(&gpuEntries[1], &aliasEntry, sizeof(aliasEntry)) == 0);
    CHECK(gpuWords[0] == snapshots[4] && gpuWords[1] == snapshots[5]);
    CHECK(directory.UnregisterTitleBufferBinding(native.Get(), aliasVa));
    CHECK(!directory.IsReadableTitleBufferRange(aliasVa, 4u, native.Get(), pageBytes));
    CHECK(!directory.IsWritableTitleBufferRange(aliasVa, 4u, native.Get(), pageBytes));
    CHECK(directory.SnapshotStats().titleBufferCopyCount + 1u == copiesBeforeAlias);
    CHECK(!directory.UnregisterTitleBuffer(native.Get()));
    std::puts("PASS: explicit VA subrange aliases share one native raw UAV; GPU directory and native data readback exact");

    // Resolve an interior title page through the registry while leaving the
    // neighboring native pages outside the registered title extent.
    test_fixtures::ScopedVirtualAlloc projectedTitle;
    CHECK(projectedTitle.AllocateInTitleRange(0x1b10000000ull, 0x1b20000000ull, 0x1000000ull,
                                              3u * pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    const uint64_t projectedVa = projectedTitle.Address();
    const uint64_t projectedPage = projectedVa / pageBytes;
    ComPtr<ID3D12Resource> projectedNative;
    CHECK(SUCCEEDED(test_fixtures::CreateCommittedBuffer(
        device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
        4u * pageBytes, projectedNative, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)));
    auto projection = registry->RegisterProjectedBuffer(
        projectedVa, 2u * pageBytes, projectedNative.Get(), pageBytes);
    CHECK(projection.Valid());
    CHECK(PageDirectoryTestAccess::MapPage(directory, projectedPage + 1u, false));
    CHECK(!PageDirectoryTestAccess::MapPage(directory, projectedPage + 2u, false));
    PageDirectoryEntry projectedEntry{};
    CHECK(PageDirectoryTestAccess::LookupPageEntry(directory, projectedPage + 1u, projectedEntry));
    CHECK(projectedEntry.byteOffsetInCopy == 2u * pageBytes);
    CHECK(translated_shader_cache::IsPageDirectoryEntryReadOnly(projectedEntry.copyIndexAndFlags));

    ScarlettTranslatedPageDirectory::SubmissionUpload projectedUpload;
    CHECK(directory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, projectedUpload, &noArenaPages) == S_OK);
    CHECK(projectedUpload.list && fx.SubmitList(projectedUpload.list.Get()));
    const UINT64 nativeWriteOffsets[]{pageBytes - sizeof(uint32_t), 2u * pageBytes, 3u * pageBytes};
    CHECK(fx.ResetListB());
    barrier = test_fixtures::TransitionBarrier(
        projectedNative.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    fx.listB->ResourceBarrier(1u, &barrier);
    for (UINT i = 0u; i < std::size(nativeWriteOffsets); ++i) {
        fx.listB->CopyBufferRegion(projectedNative.Get(), nativeWriteOffsets[i], gpuWriteSource.Get(),
            i * sizeof(uint32_t), sizeof(uint32_t));
    }
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    fx.listB->ResourceBarrier(1u, &barrier);
    barrier = test_fixtures::TransitionBarrier(
        directory.DirectoryGpuResource(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(fx.readback.Get(), 0ull, barrier.Transition.pResource,
        (projectedPage + 1u) * sizeof(PageDirectoryEntry), sizeof(gpuEntries));
    const UINT64 nativeReadOffsets[]{
        nativeWriteOffsets[0], projectedEntry.byteOffsetInCopy, nativeWriteOffsets[2]};
    for (UINT i = 0u; i < std::size(nativeReadOffsets); ++i) {
        fx.listB->CopyBufferRegion(fx.readback.Get(), sizeof(gpuEntries) + i * sizeof(uint32_t),
            projectedNative.Get(), nativeReadOffsets[i], sizeof(uint32_t));
    }
    CHECK(fx.CloseAndSubmitListB());
    uint32_t projectedReadback[std::size(nativeWriteOffsets)]{};
    CHECK(fx.ReadbackBytes(0ull, gpuEntries, sizeof(gpuEntries)));
    CHECK(fx.ReadbackBytes(sizeof(gpuEntries), projectedReadback, sizeof(projectedReadback)));
    CHECK(std::memcmp(&gpuEntries[0], &projectedEntry, sizeof(projectedEntry)) == 0);
    CHECK(gpuEntries[1].copyIndexAndFlags == 0u && gpuEntries[1].byteOffsetInCopy == 0u);
    CHECK(std::memcmp(projectedReadback, snapshots, sizeof(projectedReadback)) == 0);
    projection.Reset();
    CHECK(directory.UnregisterTitleBufferBinding(projectedNative.Get(), projectedVa));
    CHECK(!PageDirectoryTestAccess::MapPage(directory, projectedPage + 1u, false));
    std::puts("PASS: registry projection preserves the second page GPU address and both neighboring canaries");
    return 0;
}

// Decomposed from CheckPageDirectoryCorePipeline: XMem A-B-A PFN remap rejecting stale readbacks,
// certified single-alias XMem MEM_MAPPED RO-guard arm/VEH/fast-skip, and Phase 10A multi-run differential Publish.
static int CheckPageDirectoryXmemAbaRoGuardPublish(const PageDirRunContext& ctx, std::string* outDetail) {
    constexpr size_t pageBytes = PageDirectoryCoreFixture::kPageBytes;
    const HMODULE xmem = TryLoadXMemDll(ctx.xmemPath);
    if (!xmem) {
        if (!ctx.xmemPath.empty()) {
            if (outDetail) *outDetail = "failed to load explicit xmem.dll";
            return kCaseFail;
        }
        if (outDetail) *outDetail = "xmem.dll unavailable";
        return kCaseSkip;
    }
    using AllocFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using FreeFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    using VaFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
    const auto alloc = std::bit_cast<AllocFn>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"));
    const auto freePages = std::bit_cast<FreeFn>(GetProcAddress(xmem, "XMemFreePhysicalPages"));
    const auto map = std::bit_cast<MapFn>(GetProcAddress(xmem, "XMemMapPhysicalPages"));
    const auto reserve = std::bit_cast<VaFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    CHECK(alloc && freePages && map && reserve);

    PageDirectoryCoreFixture fx;
    CHECK(fx.Initialize(ctx.device));

    const uint32_t snapshots[]{0x11111111u, 0x22222222u, 0x33333333u,
        0xabcdef01u, 0x22222222u, 0xabcdef03u};
    ComPtr<ID3D12Resource> gpuWriteSource;
    CHECK(SUCCEEDED(test_fixtures::CreateSeededUploadBuffer(ctx.device, snapshots, sizeof(snapshots), gpuWriteSource)));
    ComPtr<ID3D12Resource> native;
    CHECK(SUCCEEDED(test_fixtures::CreateCommittedBuffer(
        ctx.device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
        2u * pageBytes, native, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)));

    ULONG_PTR pfns[2]{};
    ULONG_PTR count = 2u;
    constexpr DWORD mem64k = 0x20400000u;
    CHECK(alloc(0x180ull, &count, pfns) && count == 2u);
    auto* raw = static_cast<uint8_t*>(reserve(reinterpret_cast<void*>(0x1b00000000ull),
        pageBytes, MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
    CHECK(raw && map(raw, 1u, pfns));
    const uint64_t rawVa = reinterpret_cast<uint64_t>(raw);
    auto xmemCleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        if (ScarlettReadOnlyPageGuard::IsEnabled()) {
            ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(rawVa, pageBytes);
        }
        if (raw) {
            (void)map(raw, 1u, nullptr);
            ::VirtualFree(raw, 0u, MEM_RELEASE);
            raw = nullptr;
        }
        (void)freePages(2u, pfns);
    });
    std::memset(raw, 0, pageBytes);
    const uint64_t rawPage = rawVa / pageBytes;

    ScarlettWriteWatchJournal journal(true);
    auto ranges = std::make_shared<ScarlettAddressRangeTable>();
    ScarlettTranslatedPageDirectory fresh;
    CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(fresh, ctx.device, {}, ranges, &journal, PageDirectoryCoreFixture::DefaultConfig())));
    CHECK(PageDirectoryTestAccess::MapPage(fresh, rawPage));
    ScarlettTranslatedPageDirectory::SubmissionUpload upload;
    CHECK(fresh.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload) == S_OK);
    CHECK(fx.SubmitList(upload.list.Get()));
    PageDirectoryEntry rawEntry{};
    CHECK(PageDirectoryTestAccess::LookupPageEntry(fresh, rawPage, rawEntry));
    auto rawArena = PageDirectoryTestAccess::ArenaResource(fresh, rawPage);
    CHECK(rawArena);

    ScarlettTranslatedPageDirectory::ArenaReadbackBatch staleBatch;
    CHECK(fresh.PrepareArenaReadback(PageDirectoryCoreFixture::kQueueType, {rawPage}, staleBatch) == S_OK);
    CHECK(staleBatch.records.size() == 1u);
    CHECK(fx.SubmitList(staleBatch.before.list.Get()));
    CHECK(fx.ResetListB());
    D3D12_RESOURCE_BARRIER barrier = test_fixtures::TransitionBarrier(
        rawArena.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(rawArena.Get(), rawEntry.byteOffsetInCopy, gpuWriteSource.Get(), 0ull, 4u);
    CHECK(fx.CloseAndSubmitListB());
    CHECK(fx.SubmitList(staleBatch.after.list.Get()));

    // A pending CPU publication must not survive the PFN replacement.
    // Populate fx.readback with before/after snapshots (snapshots[0..2] vs snapshots[3..5])
    // matching delta so PlacedBufferReadback::Publish() reaches the remap rejection check.
    CHECK(fx.ResetListB());
    fx.listB->CopyBufferRegion(fx.readback.Get(), 0ull, gpuWriteSource.Get(), 0ull, sizeof(snapshots));
    CHECK(fx.CloseAndSubmitListB());
    ComPtr<ID3D12Resource> rawProxy;
    CHECK(SUCCEEDED(ScarlettResource::Wrap(native.Get(), rawVa, pageBytes, true,
        IID_PPV_ARGS(rawProxy.GetAddressOf()))));
    PlacedBufferReadback oldReadback{};
    oldReadback.source = oldReadback.destination = native;
    oldReadback.titleBuffer = rawProxy;
    oldReadback.titleBacking = raw;
    oldReadback.destinationOffset = 0u;
    oldReadback.titlePitch = oldReadback.rowBytes = 12u;
    oldReadback.hostFootprint = {12u, {DXGI_FORMAT_UNKNOWN, 12u, 1u, 1u, 12u}};
    oldReadback.readback = fx.readback;
    oldReadback.compareBeforeOffset = 0u;
    CHECK(oldReadback.CaptureMappingGeneration());
    CHECK(map(raw, 1u, nullptr) && map(raw, 1u, pfns + 1));
    std::memset(raw, 0, pageBytes);
    CHECK(oldReadback.Publish() == S_FALSE);
    CHECK(*reinterpret_cast<uint32_t*>(raw) == 0u);
    std::unordered_set<uint64_t> rawReferences{rawPage};
    CHECK(fresh.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &rawReferences) == S_OK);
    CHECK(fx.SubmitList(upload.list.Get()));
    uint32_t readWord = 0u;
    CHECK(fx.CopyCommonBufferToReadbackAndRead(rawArena.Get(), rawEntry.byteOffsetInCopy, &readWord, sizeof(readWord)));
    CHECK(readWord == 0u);

    // Returning the VA to its original PFN makes the destination
    // valid again, but the arena mirror now belongs to the second PFN.
    CHECK(map(raw, 1u, nullptr) && map(raw, 1u, pfns));
    CHECK(*reinterpret_cast<uint32_t*>(raw) == 0u);
    const auto staleStats = SnapshotPlacedBufferReadbackStats();
    CHECK(fresh.PublishArenaReadback(staleBatch.records[0]) == S_FALSE);
    CHECK(*reinterpret_cast<uint32_t*>(raw) == 0u);
    CHECK(SnapshotPlacedBufferReadbackStats().droppedRemap == staleStats.droppedRemap + 1u);
    CHECK(!PageDirectoryTestAccess::UnmapArenaPage(fresh, rawPage)); // rejection must not release the GPU lease

    // Capture a new submission before its upload prologue, as the
    // queue does. Republish A, then the old A record must still fail.
    ScarlettTranslatedPageDirectory::ArenaReadbackBatch newBatch;
    CHECK(fresh.PrepareArenaReadback(PageDirectoryCoreFixture::kQueueType, rawReferences, newBatch) == S_OK);
    CHECK(newBatch.records.size() == 1u);
    CHECK(fresh.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &rawReferences) == S_OK);
    CHECK(fx.SubmitList(upload.list.Get()));
    CHECK(fresh.PublishArenaReadback(staleBatch.records[0]) == S_FALSE);
    CHECK(*reinterpret_cast<uint32_t*>(raw) == 0u);
    CHECK(SnapshotPlacedBufferReadbackStats().droppedRemap == staleStats.droppedRemap + 2u);
    CHECK(fx.SubmitList(newBatch.before.list.Get()));
    CHECK(fx.ResetListB());
    barrier = test_fixtures::TransitionBarrier(
        rawArena.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(rawArena.Get(), rawEntry.byteOffsetInCopy, gpuWriteSource.Get(), 0ull, 4u);
    CHECK(fx.CloseAndSubmitListB());
    CHECK(fx.SubmitList(newBatch.after.list.Get()));
    CHECK(fresh.PublishArenaReadback(newBatch.records[0]) == S_OK);
    CHECK(*reinterpret_cast<uint32_t*>(raw) == snapshots[0]);
    CHECK(!PageDirectoryTestAccess::UnmapArenaPage(fresh, rawPage));

    // A certified single-alias XMem MEM_MAPPED page arms the read-only guard,
    // skips unchanged reads and catches CPU writes through the exception handler.
    if (ScarlettReadOnlyPageGuard::IsEnabled()) {
        const auto roInit = fresh.SnapshotStats();
        CHECK(roInit.arenaGuardPreArms >= 1u);
        CHECK(roInit.arenaGuardNonStreamArms >= 1u);
        const auto rbGuardState = ScarlettReadOnlyPageGuard::SharedInstance().QueryPageState(rawVa);
        CHECK(!rbGuardState.armed && !rbGuardState.backedOff && !rbGuardState.faultCooldownActive);
        CHECK(SUCCEEDED(fresh.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &rawReferences)));
        if (upload.list) CHECK(fx.SubmitList(upload.list.Get()));
        const auto beforeFast = fresh.SnapshotStats();
        CHECK(fresh.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &rawReferences) == S_FALSE);
        const auto afterFast = fresh.SnapshotStats();
        CHECK(afterFast.arenaGuardFastGenSkips > beforeFast.arenaGuardFastGenSkips);
        CHECK(afterFast.arenaRefreshReadCalls == beforeFast.arenaRefreshReadCalls);
        // Direct CPU write faults the armed single-alias XMem guard and uploads to GPU.
        constexpr uint32_t cpuGuardWord = 0xCAFEBABEu;
        std::memcpy(raw + 8u, &cpuGuardWord, sizeof(cpuGuardWord));
        CHECK(fresh.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &rawReferences) == S_OK);
        CHECK(fx.SubmitList(upload.list.Get()));
        uint32_t observedWord = 0u;
        CHECK(fx.CopyCommonBufferToReadbackAndRead(
            rawArena.Get(), rawEntry.byteOffsetInCopy + 8u, &observedWord, sizeof(observedWord)));
        CHECK(observedWord == cpuGuardWord);
        std::puts("PASS: certified single-alias xmem mapped page arms RO-guard, fast-skips unchanged reads, and uploads CPU writes on VEH fault");
    }

    // Phase 10A: Multi-run differential Publish() on an XMem physical page exercises
    // single-lock batched XMemCompatWriteMappedCheckedRuns while preserving gap DWORDs.
    {
        ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(rawVa, pageBytes);
        ComPtr<ID3D12Resource> multiRb;
        CHECK(SUCCEEDED(test_fixtures::CreateCommittedBuffer(
            ctx.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, sizeof(snapshots), multiRb)));
        CHECK(fx.ResetListB());
        fx.listB->CopyBufferRegion(multiRb.Get(), 0u, gpuWriteSource.Get(), 0u, sizeof(snapshots));
        CHECK(fx.CloseAndSubmitListB());

        auto multiRunReadback = oldReadback;
        multiRunReadback.readback = multiRb;
        const uint32_t initRawWords[3]{0x10101010u, 0x20202020u, 0x30303030u};
        std::memcpy(raw, initRawWords, sizeof(initRawWords));
        CHECK(multiRunReadback.CaptureMappingGeneration());
        CHECK(multiRunReadback.Publish() == S_OK);
        uint32_t pubRawWords[3]{};
        std::memcpy(pubRawWords, raw, sizeof(pubRawWords));
        CHECK(pubRawWords[0] == snapshots[3] && pubRawWords[1] == 0x20202020u &&
              pubRawWords[2] == snapshots[5]);
        std::puts("PASS: Phase 10A multi-run differential Publish() via XMemCompatWriteMappedCheckedRuns preserves gap DWORD");
    }

    newBatch = {};
    staleBatch = {};
    xmemCleanup.Dismiss();
    if (ScarlettReadOnlyPageGuard::IsEnabled()) {
        ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(rawVa, pageBytes);
    }
    CHECK(map(raw, 1u, nullptr) && VirtualFree(raw, 0u, MEM_RELEASE) && freePages(2u, pfns));
    std::puts("PASS: xmem A-B-A republish rejects old GPU snapshots and accepts the new submission");
    return 0;
}

// Decomposed from CheckPageDirectoryCorePipeline: raw slot-memory GPU delta readback without proxy,
// non-WriteWatch failed-query backoff, private RO-guard VEH/VirtualProtect detection, and WC preservation.
static int CheckPageDirectoryRawArenaReadbackAndRoGuard(ID3D12Device* device) {
    constexpr size_t pageBytes = PageDirectoryCoreFixture::kPageBytes;
    PageDirectoryCoreFixture fx;
    CHECK(fx.Initialize(device));

    test_fixtures::ScopedVirtualAlloc memory;
    CHECK(PageDirectoryCoreFixture::AllocWriteWatch4PagesWithHole(memory));
    const uint64_t address = memory.Address();
    const uint64_t first = address / pageBytes;

    ScarlettWriteWatchJournal journal(true);
    auto ranges = std::make_shared<ScarlettAddressRangeTable>();
    HANDLE pool = nullptr;
    CHECK(SUCCEEDED(ranges->Register(address + 2u * pageBytes, 2u, &pool)));

    const uint32_t snapshots[]{0x11111111u, 0x22222222u, 0x33333333u,
        0xabcdef01u, 0x22222222u, 0xabcdef03u};
    const uint32_t cpuWord = 0xaabbccddu;
    ComPtr<ID3D12Resource> gpuWriteSource;
    CHECK(SUCCEEDED(test_fixtures::CreateSeededUploadBuffer(device, snapshots, sizeof(snapshots), gpuWriteSource)));

    // Raw slot-memory output has no resource proxy. Verify the actual
    // before/after GPU snapshots, lease, and neighboring CPU writes.
    ScarlettTranslatedPageDirectory rawDirectory;
    CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(rawDirectory, device, {}, ranges, &journal, PageDirectoryCoreFixture::DefaultConfig())));
    const uint32_t initialRaw[]{0x11112222u, 0x33334444u};
    std::memcpy(memory.Bytes(), initialRaw, sizeof(initialRaw));
    CHECK(PageDirectoryTestAccess::MapPage(rawDirectory, first));
    CHECK(PageDirectoryTestAccess::MapPage(rawDirectory, first + 2u));
    ScarlettTranslatedPageDirectory::SubmissionUpload upload;
    CHECK(rawDirectory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload) == S_OK);
    CHECK(fx.SubmitList(upload.list.Get()));
    PageDirectoryEntry rawOutputEntry{};
    CHECK(PageDirectoryTestAccess::LookupPageEntry(rawDirectory, first, rawOutputEntry));
    ScarlettTranslatedPageDirectory::ArenaReadbackBatch rawBatch;
    CHECK(rawDirectory.PrepareArenaReadback(PageDirectoryCoreFixture::kQueueType, {first, first + 2u}, rawBatch) == S_OK);
    CHECK(rawBatch.records.size() == 2u);
    if (rawBatch.records[0].titleBacking != memory.Bytes()) {
        std::swap(rawBatch.records[0], rawBatch.records[1]);
    }
    CHECK(rawBatch.records[0].titleBacking == memory.Bytes() && !rawBatch.records[0].titleBuffer);
    CHECK(rawBatch.records[1].titleBacking == memory.Bytes() + 2u * pageBytes);
    CHECK(rawBatch.records[0].readback.Get() == rawBatch.records[1].readback.Get());
    CHECK(rawBatch.records[0].compareBeforeOffset != rawBatch.records[1].compareBeforeOffset);
    CHECK(rawBatch.records[0].readback->GetDesc().Width == 4u * pageBytes);
    CHECK(!PageDirectoryTestAccess::UnmapArenaPage(rawDirectory, first)); // slot leased by pending readback
    CHECK(fx.ResetListB());
    D3D12_RESOURCE_BARRIER barrier = test_fixtures::TransitionBarrier(
        rawBatch.records[0].source.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    fx.listB->ResourceBarrier(1u, &barrier);
    fx.listB->CopyBufferRegion(barrier.Transition.pResource, rawOutputEntry.byteOffsetInCopy,
        gpuWriteSource.Get(), 0ull, sizeof(uint32_t));
    CHECK(SUCCEEDED(fx.listB->Close()));
    ID3D12CommandList* snapshotAndConsumer[]{rawBatch.before.list.Get(), fx.listB.Get()};
    CHECK(fx.SubmitBatch(static_cast<UINT>(std::size(snapshotAndConsumer)), snapshotAndConsumer));
    std::memcpy(memory.Bytes() + sizeof(uint32_t), &cpuWord, sizeof(cpuWord));
    CHECK(fx.SubmitList(rawBatch.after.list.Get()));
    const auto rawStats = SnapshotPlacedBufferReadbackStats();
    CHECK(rawDirectory.PublishArenaReadback(rawBatch.records[0]) == S_OK);
    CHECK(rawDirectory.PublishArenaReadback(rawBatch.records[1]) == S_OK);
    uint32_t words[2]{};
    std::memcpy(words, memory.Bytes(), sizeof(initialRaw));
    CHECK(words[0] == snapshots[0] && words[1] == cpuWord);
    CHECK(SnapshotPlacedBufferReadbackStats().publishedBytes == rawStats.publishedBytes + 4u);
    const auto mirrorStats = rawDirectory.SnapshotStats();
    std::unordered_set<uint64_t> rawOutputReferences{first};
    CHECK(rawDirectory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &rawOutputReferences) == S_OK);
    CHECK(rawDirectory.SnapshotStats().arenaDwordsMerged == mirrorStats.arenaDwordsMerged + 1u);
    CHECK(fx.SubmitList(upload.list.Get()));
    CHECK(rawDirectory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &rawOutputReferences) == S_FALSE);
    CHECK(!PageDirectoryTestAccess::UnmapArenaPage(rawDirectory, first));
    rawBatch = {};
    CHECK(PageDirectoryTestAccess::UnmapArenaPage(rawDirectory, first));
    std::puts("PASS: raw arena GPU delta publishes without a proxy and preserves adjacent CPU DWORD");

    // Non-WriteWatch private memory must still upload late CPU deltas during failed-query backoff.
    {
        test_fixtures::ScopedVirtualAlloc title;
        CHECK(title.AllocateInTitleRange(0x1a00000000ull, 0x1b00000000ull, 0x1000000ull,
                                         2u * pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        const uint64_t titleVa = title.Address();
        auto disarmTitle = test_fixtures::MakeScopeExit([&]() noexcept {
            if (ScarlettReadOnlyPageGuard::IsEnabled()) {
                ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(titleVa, 2u * pageBytes);
            }
        });
        ScarlettTranslatedPageDirectory untracked;
        CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(untracked, device, {}, ranges, &journal, PageDirectoryCoreFixture::DefaultConfig())));
        const uint64_t untrackedPage = titleVa / pageBytes;
        CHECK(PageDirectoryTestAccess::MapPage(untracked, untrackedPage));
        const std::unordered_set<uint64_t> refs{untrackedPage};
        CHECK(untracked.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &refs) == S_OK);
        CHECK(fx.SubmitList(upload.list.Get()));
        const auto beforeProbe = untracked.SnapshotStats();
        CHECK(untracked.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &refs) == S_FALSE);
        const auto afterProbe = untracked.SnapshotStats();
        CHECK(afterProbe.arenaJournalQueryFailures == beforeProbe.arenaJournalQueryFailures + 1u);
        title.Bytes()[64] ^= 0x5au;
        CHECK(untracked.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &refs) == S_OK);
        const auto afterWrite = untracked.SnapshotStats();
        CHECK(afterWrite.arenaSubmitJournalRetrySuppressed == afterProbe.arenaSubmitJournalRetrySuppressed + 1u);
        CHECK(afterWrite.arenaRefreshPiecesRead == afterProbe.arenaRefreshPiecesRead + 16u);
        CHECK(afterWrite.arenaDwordsMerged == afterProbe.arenaDwordsMerged + 1u);
        CHECK(fx.SubmitList(upload.list.Get()));
        std::puts("PASS: failed WriteWatch probes back off without suppressing late CPU deltas");
    }

    // Non-WriteWatch private memory (kind==0) arms private RO-guard after WriteWatch fails,
    // skips clean 64 KiB reads, catches CPU writes via VEH, and catches external VirtualProtect.
    if (ScarlettReadOnlyPageGuard::IsEnabled()) {
        test_fixtures::ScopedVirtualAlloc priv;
        CHECK(priv.AllocateInTitleRange(0x1c00000000ull, 0x1d00000000ull, 0x1000000ull,
                                        pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        priv.Bytes()[0] = 0x11u;
        const uint64_t privAddr = priv.Address();
        auto disarmPriv = test_fixtures::MakeScopeExit([&]() noexcept {
            ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(privAddr, pageBytes);
        });
        const uint64_t privPage = privAddr / pageBytes;
        ScarlettTranslatedPageDirectory privDir;
        CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(privDir, device, {}, ranges, &journal, PageDirectoryCoreFixture::DefaultConfig())));
        CHECK(PageDirectoryTestAccess::MapPage(privDir, privPage));
        const std::unordered_set<uint64_t> privRefs{privPage};
        // Initial upload, then first post-upload probe fails WriteWatch and arms private RO-guard.
        CHECK(privDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &privRefs) == S_OK);
        CHECK(fx.SubmitList(upload.list.Get()));
        upload = {};
        CHECK(privDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &privRefs) == S_FALSE);
        const auto afterArm = privDir.SnapshotStats();
        CHECK(afterArm.arenaGuardArms >= 1u);
        // Second clean submit MUST skip via private RO-guard with ZERO reads and ZERO journal failures.
        CHECK(privDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &privRefs) == S_FALSE);
        const auto afterSkip = privDir.SnapshotStats();
        CHECK(afterSkip.arenaGuardCleanSkips == afterArm.arenaGuardCleanSkips + 1u);
        CHECK(afterSkip.arenaRefreshReadCalls == afterArm.arenaRefreshReadCalls);
        CHECK(afterSkip.arenaJournalQueryFailures == afterArm.arenaJournalQueryFailures);
        // Direct CPU write must trigger VEH and upload the delta.
        priv.Bytes()[16] = 0x99u;
        CHECK(privDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &privRefs) == S_OK);
        CHECK(privDir.SnapshotStats().arenaDwordsMerged == afterSkip.arenaDwordsMerged + 1u);
        CHECK(fx.SubmitList(upload.list.Get()));
        upload = {};
        // External VirtualProtect(RW) + write without VEH must still be detected by IsPrivatePageStillClean.
        Sleep(static_cast<DWORD>(ScarlettReadOnlyPageGuard::kReArmCooldownMs + 50ull));
        CHECK(privDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &privRefs) == S_FALSE);
        const auto afterRearm = privDir.SnapshotStats();
        DWORD prevProt = 0u;
        CHECK(VirtualProtect(priv.Bytes(), pageBytes, PAGE_READWRITE, &prevProt));
        priv.Bytes()[32] = 0xCCu;
        CHECK(privDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, &privRefs) == S_OK);
        CHECK(privDir.SnapshotStats().arenaDwordsMerged == afterRearm.arenaDwordsMerged + 1u);
        CHECK(fx.SubmitList(upload.list.Get()));
        upload = {};
        std::puts("PASS: kind==0 private RO-guard skips clean reads, catches VEH writes, and detects external VirtualProtect");

        // PAGE_READWRITE | PAGE_WRITECOMBINE private pages must preserve
        // PAGE_WRITECOMBINE across RO-guard arming, VEH fault recovery,
        // and QueryPrivateGuardableAllocationBase on already-armed pages.
        test_fixtures::ScopedVirtualAlloc wcPriv;
        CHECK(wcPriv.Allocate(pageBytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH,
                              PAGE_READWRITE | PAGE_WRITECOMBINE));
        wcPriv.Bytes()[0] = 0x2Au;
        const uint64_t wcAddr = wcPriv.Address();
        auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
        auto disarmWc = test_fixtures::MakeScopeExit([&]() noexcept {
            roGuard.DisarmRange(wcAddr, pageBytes);
        });
        const uint64_t wcAllocBase = ScarlettReadOnlyPageGuard::QueryPrivateWritableAllocationBase(wcAddr);
        CHECK(wcAllocBase == wcAddr);
        uint64_t wcEpoch = 0ull;
        CHECK(roGuard.TryArmPage(wcAddr, 0ull, ScarlettReadOnlyPageGuard::kUnknownPfnSlot, wcEpoch));
        CHECK(roGuard.IsPrivatePageStillClean(wcAddr, wcAllocBase, wcEpoch));
        CHECK(ScarlettReadOnlyPageGuard::QueryPrivateGuardableAllocationBase(wcAddr) == wcAllocBase);
        MEMORY_BASIC_INFORMATION wcArmedMbi{};
        CHECK(VirtualQuery(wcPriv.Bytes(), &wcArmedMbi, sizeof(wcArmedMbi)) != 0u &&
              wcArmedMbi.Protect == (PAGE_READONLY | PAGE_WRITECOMBINE));
        // Trigger VEH write fault and verify PAGE_WRITECOMBINE is preserved.
        wcPriv.Bytes()[8] = 0x7Bu;
        CHECK(!roGuard.IsPrivatePageStillClean(wcAddr, wcAllocBase, wcEpoch));
        MEMORY_BASIC_INFORMATION wcFaultMbi{};
        CHECK(VirtualQuery(wcPriv.Bytes(), &wcFaultMbi, sizeof(wcFaultMbi)) != 0u &&
              wcFaultMbi.Protect == (PAGE_READWRITE | PAGE_WRITECOMBINE) &&
              wcPriv.Bytes()[8] == 0x7Bu);
        std::puts("PASS: PAGE_WRITECOMBINE RO-guard preserves WC attributes across arm and VEH restore");
    }
    return 0;
}

// Decomposed from CheckPageDirectoryCorePipeline: concurrent 4-thread first-touch arena sharing,
// partial arena budget & slot reclamation, and packed BVH late header / same-frame missing page mapping.
static int CheckPageDirectoryConcurrencyTailAndPackedBvh(ID3D12Device* device) {
    constexpr size_t pageBytes = PageDirectoryCoreFixture::kPageBytes;
    PageDirectoryCoreFixture fx;
    CHECK(fx.Initialize(device));

    test_fixtures::ScopedVirtualAlloc memory;
    CHECK(PageDirectoryCoreFixture::AllocWriteWatch4PagesWithHole(memory));
    const uint64_t address = memory.Address();
    const uint64_t first = address / pageBytes;

    ScarlettWriteWatchJournal journal(true);
    auto ranges = std::make_shared<ScarlettAddressRangeTable>();
    const auto baseConfig = PageDirectoryCoreFixture::DefaultConfig();

    // Concurrent first-touch must grow only one GPU arena for four pages.
    {
        auto parallelConfig = baseConfig;
        parallelConfig.arenaBytes = 16u * pageBytes;
        parallelConfig.maxArenaPages = 64u;
        ScarlettTranslatedPageDirectory parallelDirectory;
        CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(parallelDirectory, device, {}, ranges, &journal, parallelConfig)));
        CHECK(VirtualAlloc(memory.Bytes() + pageBytes, pageBytes, MEM_COMMIT, PAGE_READWRITE));
        std::atomic<unsigned> ready{0u};
        std::atomic<bool> go{false}, ok{true};
        std::array<std::thread, 4> threads;
        for (unsigned i = 0u; i < threads.size(); ++i) {
            threads[i] = std::thread([&, i] {
                ready.fetch_add(1u);
                while (!go.load()) std::this_thread::yield();
                if (!PageDirectoryTestAccess::MapPage(parallelDirectory, first + i)) ok.store(false);
            });
        }
        while (ready.load() != threads.size()) std::this_thread::yield();
        go.store(true);
        for (auto& thread : threads) thread.join();
        CHECK(ok.load());
        const auto stats = parallelDirectory.SnapshotStats();
        CHECK(stats.arenaCount == 1u && stats.arenaPageCount == 4u);
        CHECK(PageDirectoryTestAccess::ArenaResource(parallelDirectory, first)->GetDesc().Width == 16u * pageBytes);
        std::puts("PASS: concurrent first-touch shares one committed GPU arena");
    }

    // A non-multiple budget must not allocate an unused tail of GPU memory or CPU mirror.
    // Repeated explicit remaps before submission must retain only one dirty entry per live slot.
    {
        auto tailConfig = baseConfig;
        tailConfig.arenaBytes = 2u * pageBytes;
        tailConfig.maxArenaPages = 3u;
        ScarlettTranslatedPageDirectory tailDirectory;
        CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(tailDirectory, device, {}, ranges, &journal, tailConfig)));
        CHECK(PageDirectoryTestAccess::MapPage(tailDirectory, first));
        const auto initialMirror = tailDirectory.SnapshotStats();
        CHECK(initialMirror.arenaMirrorReservedBytes == 2u * pageBytes);
        CHECK(initialMirror.arenaMirrorCommittedBytes == pageBytes);

        ComPtr<ID3D12DescriptorHeap> tailHeap;
        CHECK(fx.CreateHeapAndRegister(tailDirectory, tailHeap));
        auto unregTail = test_fixtures::MakeScopeExit([&]() noexcept {
            tailDirectory.UnregisterHeap(tailHeap.Get());
        });
        {
            ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> tailRefs;
            ScarlettTranslatedPageDirectory::DispatchPrepareRequest tailReq{};
            tailReq.cmdList = fx.qf.List();
            tailReq.visibleHeap = tailHeap.Get();
            tailReq.frameIndex = 1u;
            tailReq.rootAddresses = &address;
            tailReq.rootAddressCount = 1u;
            tailReq.recordingReferences = std::addressof(tailRefs);
            CHECK(tailDirectory.PrepareForDispatch(tailReq).ready);
            const auto beforeAdd = tailDirectory.SnapshotStats();
            CHECK(PageDirectoryTestAccess::MapPage(tailDirectory, first + 2u));
            CHECK(tailDirectory.PrepareForDispatch(tailReq).ready);
            CHECK(tailDirectory.SnapshotStats().arenaRecordingWindowHits == beforeAdd.arenaRecordingWindowHits + 1u);
            CHECK(PageDirectoryTestAccess::UnmapArenaPage(tailDirectory, first + 2u));
            const auto beforeRemove = tailDirectory.SnapshotStats();
            CHECK(tailDirectory.PrepareForDispatch(tailReq).ready);
            CHECK(tailDirectory.SnapshotStats().arenaRecordingWindowHits == beforeRemove.arenaRecordingWindowHits);
            std::puts("PASS: unrelated additions preserve prepared windows; removals invalidate them");
        }
        CHECK(PageDirectoryTestAccess::MapPage(tailDirectory, first + 2u));
        CHECK(PageDirectoryTestAccess::MapPage(tailDirectory, first + 3u));
        CHECK(tailDirectory.SnapshotStats().arenaCount == 2u);
        CHECK(PageDirectoryTestAccess::ArenaResource(tailDirectory, first)->GetDesc().Width == 2u * pageBytes);
        CHECK(PageDirectoryTestAccess::ArenaResource(tailDirectory, first + 3u)->GetDesc().Width == pageBytes);
        for (unsigned i = 0u; i < 64u; ++i) {
            CHECK(PageDirectoryTestAccess::UnmapArenaPage(tailDirectory, first));
            CHECK(PageDirectoryTestAccess::MapPage(tailDirectory, first));
            CHECK(PageDirectoryTestAccess::UnmapArenaPage(tailDirectory, first + 2u));
            CHECK(PageDirectoryTestAccess::MapPage(tailDirectory, first + 2u));
        }
        const auto tailStats = tailDirectory.SnapshotStats();
        CHECK(tailStats.arenaPageCount == 3u && tailStats.arenaCount == 2u);
        CHECK(tailStats.arenaMirrorReservedBytes == 3u * pageBytes);
        CHECK(tailStats.arenaMirrorCommittedBytes == 3u * pageBytes);
        ScarlettTranslatedPageDirectory::SubmissionUpload upload;
        CHECK(tailDirectory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload) == S_OK);
        CHECK(tailDirectory.SnapshotStats().arenaSubmitRefreshPages == tailStats.arenaSubmitRefreshPages + 3u);
        CHECK(tailDirectory.SnapshotStats().arenaPageUploads == tailStats.arenaPageUploads + 3u);
        CHECK(fx.SubmitList(upload.list.Get()));
        CHECK(tailDirectory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload) == S_FALSE);
        CHECK(PageDirectoryTestAccess::UnmapArenaPage(tailDirectory, first + 3u));
        CHECK(PageDirectoryTestAccess::UnmapArenaPage(tailDirectory, first));
        CHECK(PageDirectoryTestAccess::UnmapArenaPage(tailDirectory, first + 2u));
        const auto emptyMirror = tailDirectory.SnapshotStats();
        CHECK(emptyMirror.arenaPageCount == 0u);
        CHECK(emptyMirror.arenaMirrorReservedBytes == 3u * pageBytes);
        CHECK(emptyMirror.arenaMirrorCommittedBytes == 0u);
        CHECK(PageDirectoryTestAccess::MapPage(tailDirectory, first + 3u) && PageDirectoryTestAccess::MapPage(tailDirectory, first) && PageDirectoryTestAccess::MapPage(tailDirectory, first + 2u));
        const auto recommittedMirror = tailDirectory.SnapshotStats();
        CHECK(recommittedMirror.arenaCount == 2u);
        CHECK(recommittedMirror.arenaMirrorCommittedBytes == 3u * pageBytes);
        std::puts("PASS: partial arena budget and repeated slot reclamation preserve exact live dirty work");
    }

    // Two packed sources: one valid header with an unmapped second page, one whose header
    // arrives only after recording. Force one page per arena so late mapping publishes fresh copy indices.
    {
        auto packedConfig = baseConfig;
        packedConfig.arenaBytes = pageBytes;
        packedConfig.defaultViewWindowBytes = pageBytes;
        ScarlettTranslatedPageDirectory packedDirectory;
        CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(packedDirectory, device, {}, ranges, &journal, packedConfig)));
        ComPtr<ID3D12DescriptorHeap> packedHeap;
        CHECK(fx.CreateHeapAndRegister(packedDirectory, packedHeap));
        auto unregPacked = test_fixtures::MakeScopeExit([&]() noexcept {
            packedDirectory.UnregisterHeap(packedHeap.Get());
        });
        CHECK(VirtualFree(memory.Bytes() + pageBytes, pageBytes, MEM_DECOMMIT));
        const uint32_t packedHeader[]{0x81020006u, 2u * static_cast<uint32_t>(pageBytes) / 64u - 1u};
        std::memcpy(memory.Bytes(), packedHeader, sizeof(packedHeader));
        std::memset(memory.Bytes() + 2u * pageBytes, 0, sizeof(packedHeader));
        const uint64_t packedAddresses[]{address, address + 2u * pageBytes};
        ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> packedRefs;
        ScarlettTranslatedPageDirectory::DispatchPrepareRequest packedReq{};
        packedReq.cmdList = fx.qf.List();
        packedReq.visibleHeap = packedHeap.Get();
        packedReq.frameIndex = 1u;
        packedReq.rootAddresses = packedAddresses;
        packedReq.rootAddressCount = std::size(packedAddresses);
        packedReq.isBuilder = true;
        packedReq.recordingReferences = std::addressof(packedRefs);
        CHECK(packedDirectory.PrepareForDispatch(packedReq).ready);
        CHECK(packedRefs && packedRefs->packedSourceCandidates.at(address));
        CHECK(!packedRefs->packedSourceCandidates.at(packedAddresses[1]));
        PageDirectoryEntry hidden{};
        CHECK(!PageDirectoryTestAccess::LookupPageEntry(packedDirectory, first + 1u, hidden));
        CHECK(!PageDirectoryTestAccess::LookupPageEntry(packedDirectory, first + 3u, hidden));
        CHECK(VirtualAlloc(memory.Bytes() + pageBytes, pageBytes, MEM_COMMIT, PAGE_READWRITE));
        std::memcpy(memory.Bytes() + 2u * pageBytes, packedHeader, sizeof(packedHeader));
        constexpr uint32_t latePackedWord = 0x5ABCD123u;
        std::memcpy(memory.Bytes() + 3u * pageBytes, &latePackedWord, sizeof(latePackedWord));
        ScarlettTranslatedPageDirectory::SubmissionUpload upload;
        ScarlettTranslatedPageDirectory::RecordingReferences* packedRecordings[]{packedRefs.Get()};
        CHECK(packedDirectory.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, upload, nullptr, packedRecordings) == S_OK);
        CHECK(packedRefs->pages.size() == 4u);
        CHECK(PageDirectoryTestAccess::LookupPageEntry(packedDirectory, first + 1u, hidden));
        PageDirectoryEntry latePackedEntry{};
        CHECK(PageDirectoryTestAccess::LookupPageEntry(packedDirectory, first + 3u, latePackedEntry));
        CHECK(packedDirectory.BuildBindingForHeap(packedHeap.Get()).populatedCopyCount == 4u);
        CHECK(fx.SubmitList(upload.list.Get()));
        auto packedArena = PageDirectoryTestAccess::ArenaResource(packedDirectory, first + 3u);
        CHECK(packedArena);
        uint32_t packedWord = 0u;
        CHECK(fx.CopyCommonBufferToReadbackAndRead(
            packedArena.Get(), latePackedEntry.byteOffsetInCopy, &packedWord, sizeof(packedWord)));
        CHECK(packedWord == latePackedWord);
        CHECK(!PageDirectoryTestAccess::UnmapArenaPage(packedDirectory, first + 3u));
        packedRefs.Reset();
        CHECK(!PageDirectoryTestAccess::UnmapArenaPage(packedDirectory, first + 3u));
        upload = {};
        CHECK(PageDirectoryTestAccess::UnmapArenaPage(packedDirectory, first + 3u));
        std::puts("PASS: packed BVH late header and same-frame missing page map at submission; GPU data exact and slots retained");
    }
    return 0;
}

// Decomposed from CheckPageDirectoryCorePipeline: builder classification, bounded ordinary UAV
// windows, lock-free recording hits, cross-list frame cache, parallel out-of-lock sampling, and upload leases.
static int CheckPageDirectoryDispatchClassificationAndUavWindows(ID3D12Device* device) {
    constexpr size_t pageBytes = PageDirectoryCoreFixture::kPageBytes;
    PageDirectoryCoreFixture fx;
    CHECK(fx.Initialize(device));

    test_fixtures::ScopedVirtualAlloc memory;
    CHECK(PageDirectoryCoreFixture::AllocWriteWatch4PagesCommitted(memory));
    const uint64_t address = memory.Address();
    const uint64_t first = address / pageBytes;

    SlotMemoryDispatchClassInput traversalIn{};
    traversalIn.usesDescriptorTables = true;
    traversalIn.usesViewAddressUserData = true;
    CHECK(ClassifySlotMemoryDispatch(traversalIn) == SlotMemoryDispatchKind::ReadOnlyTraversal);

    SlotMemoryDispatchClassInput ordinaryUavIn{};
    ordinaryUavIn.usesDescriptorTables = true;
    ordinaryUavIn.usesViewAddressUserData = true;
    ordinaryUavIn.hasNativeRootDescriptors = true;
    ordinaryUavIn.hasAnyWrittenAddress = true;
    CHECK(ClassifySlotMemoryDispatch(ordinaryUavIn) == SlotMemoryDispatchKind::OrdinaryUavWriter);

    SlotMemoryDispatchClassInput spilledBuilderIn{};
    spilledBuilderIn.usesDispatchThreadsX = true;
    spilledBuilderIn.usesRootAddressUserData = true;
    spilledBuilderIn.hasRawRootUav = true;
    spilledBuilderIn.hasAnyWrittenAddress = true;
    CHECK(ClassifySlotMemoryDispatch(spilledBuilderIn) == SlotMemoryDispatchKind::StructureBuilder);

    // OrdinaryUavWriter with a written address on a 4-page allocation must map ONLY 1 page (64 KiB).
    ScarlettWriteWatchJournal journal(true);
    auto ranges = std::make_shared<ScarlettAddressRangeTable>();
    auto uavConfig = PageDirectoryCoreFixture::DefaultConfig();
    uavConfig.defaultWrittenWindowBytes = 4u * pageBytes;
    uavConfig.defaultViewWindowBytes = 4u * pageBytes;
    ScarlettTranslatedPageDirectory uavDir;
    CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(uavDir, device, {}, ranges, &journal, uavConfig)));
    ComPtr<ID3D12DescriptorHeap> uavHeap;
    CHECK(fx.CreateHeapAndRegister(uavDir, uavHeap));
    auto unregUav = test_fixtures::MakeScopeExit([&]() noexcept {
        uavDir.UnregisterHeap(uavHeap.Get());
    });

    ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> uavRefs;
    const uint32_t shiftedConst = static_cast<uint32_t>((address + 2u * pageBytes) >> 8u);
    ScarlettTranslatedPageDirectory::DispatchPrepareRequest uavReq{};
    uavReq.cmdList = fx.qf.List();
    uavReq.visibleHeap = uavHeap.Get();
    uavReq.frameIndex = 1u;
    uavReq.writtenAddresses = &address;
    uavReq.writtenAddressCount = 1u;
    uavReq.rootConstants = &shiftedConst;
    uavReq.rootConstantCount = 1u;
    uavReq.isBuilder = false;
    uavReq.dispatchKind = SlotMemoryDispatchKind::OrdinaryUavWriter;
    uavReq.recordingReferences = std::addressof(uavRefs);
    CHECK(uavDir.PrepareForDispatch(uavReq).ready);
    PageDirectoryEntry uavEntry{};
    CHECK(PageDirectoryTestAccess::LookupPageEntry(uavDir, first, uavEntry));
    CHECK(!PageDirectoryTestAccess::LookupPageEntry(uavDir, first + 1u, uavEntry));
    CHECK(!PageDirectoryTestAccess::LookupPageEntry(uavDir, first + 2u, uavEntry));
    CHECK(uavDir.SnapshotStats().arenaPageCount == 1u);

    // Repeated prepare with non-address root constants still hits the lock-free recording window path.
    const uint32_t nonAddrConsts[]{0x3F800000u, 0x40000000u, 42u, 0u};
    uavReq.rootConstants = nonAddrConsts;
    uavReq.rootConstantCount = static_cast<size_t>(std::size(nonAddrConsts));
    const auto beforeLf = uavDir.SnapshotStats();
    for (unsigned i = 0u; i < 8u; ++i) {
        CHECK(uavDir.PrepareForDispatch(uavReq).ready);
    }
    const auto afterLf = uavDir.SnapshotStats();
    CHECK(afterLf.arenaLockFreeWindowHits >= beforeLf.arenaLockFreeWindowHits + 8u);
    CHECK(afterLf.arenaRecordingWindowHits >= beforeLf.arenaRecordingWindowHits + 8u);

    // Multi-recording submission deduplicates overlapping arena pages in O(1),
    // and fresh command lists in the same frame hit the cross-list frame cache lock-free.
    ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> uavRefs2;
    uavReq.recordingReferences = std::addressof(uavRefs2);
    const auto beforeCrossListLf = uavDir.SnapshotStats();
    CHECK(uavDir.PrepareForDispatch(uavReq).ready);
    CHECK(uavRefs2 && uavRefs2->pages.contains(first));
    const auto afterCrossListLf = uavDir.SnapshotStats();
    CHECK(afterCrossListLf.arenaLockFreeWindowHits >= beforeCrossListLf.arenaLockFreeWindowHits + 1u);
    CHECK(afterCrossListLf.arenaRecordingWindowHits >= beforeCrossListLf.arenaRecordingWindowHits + 1u);
    ScarlettTranslatedPageDirectory::SubmissionUpload dedupUpload;
    ScarlettTranslatedPageDirectory::RecordingReferences* dupRecs[]{uavRefs.Get(), uavRefs2.Get()};
    const auto beforeDedup = uavDir.SnapshotStats();
    (void)uavDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, dedupUpload, nullptr, dupRecs);
    const auto afterDedup = uavDir.SnapshotStats();
    CHECK(afterDedup.arenaSubmitRefreshPages <= beforeDedup.arenaSubmitRefreshPages + 1u);
    dedupUpload = {};
    uavRefs2.Reset();
    uavReq.recordingReferences = std::addressof(uavRefs);

    // Parallel out-of-lock sampling across multiple recording threads must remain consistent.
    std::atomic<bool> parallelOk{true};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            for (uint64_t iter = 0u; iter < 16u; ++iter) {
                (void)PageDirectoryTestAccess::RefreshArenaPages(uavDir, first, first + 1u, 2u + iter + static_cast<uint64_t>(t));
                PageDirectoryEntry e{};
                if (!PageDirectoryTestAccess::LookupPageEntry(uavDir, first, e)) {
                    parallelOk.store(false, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    CHECK(parallelOk.load());
    CHECK(uavDir.SnapshotStats().arenaOutOfLockSamples > 0u);
    uavRefs.Reset();

    // A short, unaligned view ending exactly at the page boundary leaves the following page unmapped.
    const uint64_t shortWindow = sizeof(uint32_t);
    const uint64_t shortAddress = address + pageBytes - shortWindow;
    uavReq.writtenAddresses = &shortAddress;
    uavReq.writtenAddressWindowBytes = &shortWindow;
    uavReq.frameIndex = 19ull;
    CHECK(uavDir.PrepareForDispatch(uavReq).ready);
    CHECK(PageDirectoryTestAccess::LookupPageEntry(uavDir, first, uavEntry));
    CHECK(!PageDirectoryTestAccess::LookupPageEntry(uavDir, first + 1u, uavEntry));

    // Passing real writtenAddressWindowBytes maps the exact bounded span (3 pages) without over-mapping page 4.
    const uint64_t exactWindow = 3ull * pageBytes;
    uavReq.writtenAddresses = &address;
    uavReq.writtenAddressWindowBytes = &exactWindow;
    uavReq.frameIndex = 20u;
    uavReq.recordingReferences = std::addressof(uavRefs);
    CHECK(uavDir.PrepareForDispatch(uavReq).ready);
    CHECK(PageDirectoryTestAccess::LookupPageEntry(uavDir, first, uavEntry));
    CHECK(PageDirectoryTestAccess::LookupPageEntry(uavDir, first + 1u, uavEntry));
    CHECK(PageDirectoryTestAccess::LookupPageEntry(uavDir, first + 2u, uavEntry));
    CHECK(!PageDirectoryTestAccess::LookupPageEntry(uavDir, first + 3u, uavEntry));

    // PendingUploadSnapshot page leases pin snapshotted arena pages through upload retirement.
    memory.Bytes()[2u * pageBytes] = 0xABu;
    ScarlettTranslatedPageDirectory::SubmissionUpload leaseUpload;
    ScarlettTranslatedPageDirectory::RecordingReferences* uavRecs[]{uavRefs.Get()};
    CHECK(uavDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, leaseUpload, nullptr, uavRecs) == S_OK);
    CHECK(leaseUpload.list && !leaseUpload.leaseHolders.empty());
    uavRefs.Reset();
    CHECK(!PageDirectoryTestAccess::UnmapArenaPage(uavDir, first + 2u));
    leaseUpload = {};
    CHECK(PageDirectoryTestAccess::UnmapArenaPage(uavDir, first + 2u));
    std::puts("PASS: refined builder classification, bounded ordinary UAV window, writtenAddressWindowBytes span, upload page leases, lock-free hits, and parallel out-of-lock sampling");
    return 0;
}

struct PageDirectoryOccHookState final {
    static constexpr size_t kPageBytes = PageDirectoryCoreFixture::kPageBytes;
    using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);

    ScarlettTranslatedPageDirectory* dir = nullptr;
    uint8_t* backing = nullptr;
    uint64_t baseAddr = 0ull;
    uint64_t targetPage = 0ull;
    std::atomic<uint32_t> readCalls{0u};
    std::atomic<bool> reentrant{false};
    enum class Mode { Normal, RaceOnceThenGood, ExhaustRetries, RemapMidRead } mode = Mode::Normal;
    uint32_t poisonWord = 0xBAD00001u;
    uint32_t goodWord = 0x600DF00Du;
    void* remapVa = nullptr;
    ULONG_PTR remapPfn = 0u;
    MapFn mapFn = nullptr;

    static bool ProbeHook(void* rawCtx, uint64_t titleVa, size_t bytes) noexcept
    {
        const auto* st = static_cast<const PageDirectoryOccHookState*>(rawCtx);
        return st && titleVa >= st->baseAddr && (titleVa - st->baseAddr) + bytes <= 4u * kPageBytes;
    }

    static bool ReadHook(void* rawCtx, uint64_t titleVa, void* dst, size_t bytes) noexcept
    {
        auto* st = static_cast<PageDirectoryOccHookState*>(rawCtx);
        if (!st || !dst || titleVa < st->baseAddr || (titleVa - st->baseAddr) + bytes > 4u * kPageBytes) {
            return false;
        }
        const size_t off = static_cast<size_t>(titleVa - st->baseAddr);
        if (st->mode == Mode::Normal || st->reentrant.load(std::memory_order_acquire)) {
            std::memcpy(dst, st->backing + off, bytes);
            return true;
        }
        const uint32_t callIdx = st->readCalls.fetch_add(1u, std::memory_order_acq_rel);
        if (st->mode == Mode::RaceOnceThenGood && callIdx == 0u) {
            std::memcpy(dst, st->backing + off, bytes);
            if (off == 0u && bytes >= sizeof(uint32_t)) {
                std::memcpy(dst, &st->poisonWord, sizeof(uint32_t));
            }
            std::memcpy(st->backing, &st->goodWord, sizeof(uint32_t));
            st->reentrant.store(true, std::memory_order_release);
            (void)PageDirectoryTestAccess::RefreshArenaPages(*st->dir, st->targetPage, st->targetPage + 1u, 100u + callIdx);
            st->reentrant.store(false, std::memory_order_release);
            return true;
        }
        if (st->mode == Mode::ExhaustRetries) {
            std::memcpy(dst, st->backing + off, bytes);
            if (off == 0u && bytes >= sizeof(uint32_t)) {
                std::memcpy(dst, &st->poisonWord, sizeof(uint32_t));
            }
            const uint32_t bumpWord = 0x11110000u + callIdx;
            std::memcpy(st->backing, &bumpWord, sizeof(uint32_t));
            st->reentrant.store(true, std::memory_order_release);
            (void)PageDirectoryTestAccess::RefreshArenaPages(*st->dir, st->targetPage, st->targetPage + 1u, 200u + callIdx);
            st->reentrant.store(false, std::memory_order_release);
            return true;
        }
        if (st->mode == Mode::RemapMidRead && callIdx == 0u && st->mapFn && st->remapVa) {
            std::memcpy(dst, st->backing + off, bytes);
            if (off == 0u && bytes >= sizeof(uint32_t)) {
                std::memcpy(dst, &st->poisonWord, sizeof(uint32_t));
            }
            ULONG_PTR pfn = st->remapPfn;
            (void)st->mapFn(st->remapVa, 1u, &pfn);
            return true;
        }
        std::memcpy(dst, st->backing + off, bytes);
        return true;
    }
};

// Decomposed from CheckPageDirectoryCorePipeline: OCC pre-mirror validation rejecting stale
// race poison bytes and failing closed with ERROR_PARTIAL_COPY on retry exhaustion.
static int CheckPageDirectoryOccRaceAndRetryExhaustion(ID3D12Device* device) {
    constexpr size_t pageBytes = PageDirectoryCoreFixture::kPageBytes;
    PageDirectoryCoreFixture fx;
    CHECK(fx.Initialize(device));

    test_fixtures::ScopedVirtualAlloc memory;
    CHECK(PageDirectoryCoreFixture::AllocWriteWatch4PagesCommitted(memory));
    const uint64_t address = memory.Address();
    const uint64_t first = address / pageBytes;
    auto ranges = std::make_shared<ScarlettAddressRangeTable>();

    PageDirectoryOccHookState hook{};
    hook.backing = memory.Bytes();
    hook.baseAddr = address;
    hook.targetPage = first;

    ScarlettTranslatedPageDirectory occDir;
    hook.dir = &occDir;
    auto occCfg = PageDirectoryCoreFixture::DefaultConfig();
    occCfg.probeReadable = &PageDirectoryOccHookState::ProbeHook;
    occCfg.readTitleBytes = &PageDirectoryOccHookState::ReadHook;
    occCfg.memoryHookContext = &hook;
    occCfg.useSharedWriteWatchJournal = false;
    CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(occDir, device, {}, ranges, nullptr, occCfg)));
    ComPtr<ID3D12DescriptorHeap> occHeap;
    CHECK(fx.CreateHeapAndRegister(occDir, occHeap));
    auto unregOcc = test_fixtures::MakeScopeExit([&]() noexcept {
        occDir.UnregisterHeap(occHeap.Get());
    });

    const uint32_t initWord = 0x10203040u;
    std::memcpy(memory.Bytes(), &initWord, sizeof(initWord));
    ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> occRefs;
    ScarlettTranslatedPageDirectory::DispatchPrepareRequest occReq{};
    occReq.cmdList = fx.qf.List();
    occReq.visibleHeap = occHeap.Get();
    occReq.frameIndex = 1u;
    occReq.rootAddresses = &address;
    occReq.rootAddressCount = 1u;
    occReq.recordingReferences = std::addressof(occRefs);
    CHECK(occDir.PrepareForDispatch(occReq).ready);
    PageDirectoryEntry occEntry{};
    CHECK(PageDirectoryTestAccess::LookupPageEntry(occDir, first, occEntry));

    // Case 1: Mid-read concurrent OCC commit rejects attempt 0's poison bytes before touching cpuMirror.
    hook.readCalls.store(0u, std::memory_order_relaxed);
    hook.mode = PageDirectoryOccHookState::Mode::RaceOnceThenGood;
    ScarlettTranslatedPageDirectory::SubmissionUpload occUpload;
    ScarlettTranslatedPageDirectory::RecordingReferences* occRecs[]{occRefs.Get()};
    CHECK(occDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, occUpload, nullptr, occRecs) == S_OK);
    CHECK(occUpload.list && hook.readCalls.load() >= 2u);
    CHECK(fx.SubmitList(occUpload.list.Get()));
    auto occArena = PageDirectoryTestAccess::ArenaResource(occDir, first);
    CHECK(occArena);
    uint32_t observedWord = 0u;
    CHECK(fx.CopyCommonBufferToReadbackAndRead(
        occArena.Get(), occEntry.byteOffsetInCopy, &observedWord, sizeof(observedWord)));
    CHECK(observedWord == hook.goodWord);
    CHECK(observedWord != hook.poisonWord);
    occUpload = {};

    // Case 2: Persistent OCC contention exhausting all 3 retries MUST fail closed with ERROR_PARTIAL_COPY.
    hook.readCalls.store(0u, std::memory_order_relaxed);
    hook.mode = PageDirectoryOccHookState::Mode::ExhaustRetries;
    CHECK(occDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, occUpload, nullptr, occRecs) ==
          HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY));
    CHECK(!occUpload.list && !occUpload.allocator);
    CHECK(hook.readCalls.load() == 3u);
    hook.mode = PageDirectoryOccHookState::Mode::Normal;
    occRefs.Reset();
    std::puts("PASS: OCC pre-mirror validation rejects stale race bytes and retry exhaustion fails closed");
    return 0;
}

// Decomposed from CheckPageDirectoryCorePipeline: real XMem mid-read PFN A->B remap + A-B-A cycle,
// and streaming unmap preserving Active GPU snapshots while hiding missing initial pages.
static int CheckPageDirectoryXmemMidreadRemapAndUnmap(const PageDirRunContext& ctx, std::string* outDetail) {
    constexpr size_t pageBytes = PageDirectoryCoreFixture::kPageBytes;
    const HMODULE xmemMod = TryLoadXMemDll(ctx.xmemPath);
    if (!xmemMod) {
        if (!ctx.xmemPath.empty()) {
            if (outDetail) *outDetail = "failed to load explicit xmem.dll";
            return kCaseFail;
        }
        if (outDetail) *outDetail = "xmem.dll unavailable";
        return kCaseSkip;
    }
    using VaFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
    using AllocFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    using FreeFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    const auto reserve = std::bit_cast<VaFn>(GetProcAddress(xmemMod, "XMemVirtualAlloc"));
    const auto alloc = std::bit_cast<AllocFn>(GetProcAddress(xmemMod, "XMemAllocatePhysicalPages"));
    const auto mapFn = std::bit_cast<MapFn>(GetProcAddress(xmemMod, "XMemMapPhysicalPages"));
    const auto freePages = std::bit_cast<FreeFn>(GetProcAddress(xmemMod, "XMemFreePhysicalPages"));
    if (!reserve || !alloc || !mapFn || !freePages) {
        if (outDetail) *outDetail = "XMem virtual/physical exports missing";
        return kCaseFail;
    }

    PageDirectoryCoreFixture fx;
    CHECK(fx.Initialize(ctx.device));

    // Case 3: Real XMem physical PFN A -> B mid-read remap and A-B-A reuse.
    {
        auto* abaVa = static_cast<uint8_t*>(
            reserve(nullptr, pageBytes, 0x20406000u, 0x27ull, 0x1004u));
        ULONG_PTR abaPfns[2]{};
        ULONG_PTR abaCount = 2u;
        CHECK(abaVa && alloc(0x280ull, &abaCount, abaPfns) && abaCount == 2u);
        auto abaCleanup = test_fixtures::MakeScopeExit([&]() noexcept {
            if (abaVa) {
                (void)mapFn(abaVa, 1u, nullptr);
                ::VirtualFree(abaVa, 0u, MEM_RELEASE);
            }
            (void)freePages(2u, abaPfns);
        });
        CHECK(mapFn(abaVa, 1u, &abaPfns[1]) == abaVa);
        const uint32_t wordB = 0xBEEF0002u;
        std::memcpy(abaVa, &wordB, sizeof(wordB));
        CHECK(mapFn(abaVa, 1u, &abaPfns[0]) == abaVa);
        const uint32_t wordA1 = 0xAAAA0001u;
        std::memcpy(abaVa, &wordA1, sizeof(wordA1));

        const uint64_t abaAddr = reinterpret_cast<uint64_t>(abaVa);
        const uint64_t abaPage = abaAddr / pageBytes;
        PageDirectoryOccHookState abaHook{};
        abaHook.backing = abaVa;
        abaHook.baseAddr = abaAddr;
        abaHook.targetPage = abaPage;
        abaHook.remapVa = abaVa;
        abaHook.remapPfn = abaPfns[1];
        abaHook.mapFn = mapFn;
        abaHook.poisonWord = 0xBAD0A001u;
        abaHook.goodWord = wordB;

        ScarlettTranslatedPageDirectory abaDir;
        abaHook.dir = &abaDir;
        auto abaCfg = PageDirectoryCoreFixture::DefaultConfig();
        abaCfg.minTitleAddress = 0x10000ull;
        abaCfg.probeReadable = &PageDirectoryOccHookState::ProbeHook;
        abaCfg.readTitleBytes = &PageDirectoryOccHookState::ReadHook;
        abaCfg.memoryHookContext = &abaHook;
        abaCfg.useSharedWriteWatchJournal = false;
        CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(abaDir, ctx.device, {}, nullptr, nullptr, abaCfg)));
        ComPtr<ID3D12DescriptorHeap> abaHeap;
        CHECK(fx.CreateHeapAndRegister(abaDir, abaHeap));
        auto unregAba = test_fixtures::MakeScopeExit([&]() noexcept {
            abaDir.UnregisterHeap(abaHeap.Get());
        });

        ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> abaRefs;
        ScarlettTranslatedPageDirectory::DispatchPrepareRequest abaReq{};
        abaReq.cmdList = fx.qf.List();
        abaReq.visibleHeap = abaHeap.Get();
        abaReq.frameIndex = 1u;
        abaReq.rootAddresses = &abaAddr;
        abaReq.rootAddressCount = 1u;
        abaReq.recordingReferences = std::addressof(abaRefs);
        CHECK(abaDir.PrepareForDispatch(abaReq).ready);
        PageDirectoryEntry abaEntry{};
        CHECK(PageDirectoryTestAccess::LookupPageEntry(abaDir, abaPage, abaEntry));

        abaHook.readCalls.store(0u, std::memory_order_relaxed);
        abaHook.mode = PageDirectoryOccHookState::Mode::RemapMidRead;
        ScarlettTranslatedPageDirectory::SubmissionUpload abaUpload;
        ScarlettTranslatedPageDirectory::RecordingReferences* abaRecs[]{abaRefs.Get()};
        CHECK(abaDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, abaUpload, nullptr, abaRecs) == S_OK);
        CHECK(abaUpload.list && abaHook.readCalls.load() >= 2u);
        CHECK(fx.SubmitList(abaUpload.list.Get()));
        auto abaArena = PageDirectoryTestAccess::ArenaResource(abaDir, abaPage);
        CHECK(abaArena);
        uint32_t abaOut = 0u;
        CHECK(fx.CopyCommonBufferToReadbackAndRead(abaArena.Get(), abaEntry.byteOffsetInCopy, &abaOut, sizeof(abaOut)));
        CHECK(abaOut == wordB);

        // Complete A-B-A cycle back to PFN A with updated contents and verify GPU sync.
        abaHook.mode = PageDirectoryOccHookState::Mode::Normal;
        CHECK(mapFn(abaVa, 1u, &abaPfns[0]) == abaVa);
        const uint32_t wordA2 = 0xAAAA0002u;
        std::memcpy(abaVa, &wordA2, sizeof(wordA2));
        abaUpload = {};
        CHECK(abaDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, abaUpload, nullptr, abaRecs) == S_OK);
        CHECK(abaUpload.list && fx.SubmitList(abaUpload.list.Get()));
        CHECK(fx.CopyCommonBufferToReadbackAndRead(abaArena.Get(), abaEntry.byteOffsetInCopy, &abaOut, sizeof(abaOut)));
        CHECK(abaOut == wordA2);

        // C02: destroy the whole reservation while the recording reference
        // acquired above is still held, recreate it at the same VA mapped to
        // a different physical page, then submit through the old reference.
        // The identity change must be detected at submission sampling: the
        // arena must publish the new page's sentinel bytes cleanly, never a
        // torn or stale merge of the destroyed page's contents.
        CHECK(mapFn(abaVa, 1u, nullptr) == abaVa);
        CHECK(VirtualFree(abaVa, 0u, MEM_RELEASE));
        auto* const abaVaRecreated = static_cast<uint8_t*>(
            reserve(abaVa, pageBytes, MEM_RESERVE | 0x20000000u, 0x21ull, PAGE_READWRITE));
        if (abaVaRecreated != abaVa) {
            std::printf("FAIL C02 same-VA realloc: expected %p got %p win32=%lu\n",
                static_cast<void*>(abaVa), static_cast<void*>(abaVaRecreated), GetLastError());
        }
        CHECK(abaVaRecreated == abaVa);
        CHECK(mapFn(abaVa, 1u, &abaPfns[1]) == abaVa);
        const uint32_t wordSentinel = 0x51E50001u;
        std::memcpy(abaVa, &wordSentinel, sizeof(wordSentinel));
        abaUpload = {};
        CHECK(abaDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, abaUpload, nullptr, abaRecs) == S_OK);
        if (abaUpload.list) {
            CHECK(fx.SubmitList(abaUpload.list.Get()));
        }
        CHECK(fx.CopyCommonBufferToReadbackAndRead(abaArena.Get(), abaEntry.byteOffsetInCopy, &abaOut, sizeof(abaOut)));
        CHECK(abaOut == wordSentinel);
        std::puts("PASS: C02 reservation destroy + same-VA realloc submits new identity cleanly through old recording reference");

        abaUpload = {};
        abaRefs.Reset();
        unregAba.Dismiss();
        abaDir.UnregisterHeap(abaHeap.Get());
        abaCleanup.Dismiss();
        CHECK(mapFn(abaVa, 1u, nullptr) == abaVa && VirtualFree(abaVa, 0u, MEM_RELEASE));
        CHECK(freePages(2u, abaPfns));
        std::puts("PASS: real XMem mid-read remap rejects torn bytes and completes A-B-A cycle cleanly");
    }

    // Case 4: Real XMem streaming unmap of an already-uploaded Active page preserves its last
    // committed GPU snapshot; a never-uploaded unmapped page is hidden and recovers after remap.
    {
        auto* activeVa = static_cast<uint8_t*>(
            reserve(nullptr, pageBytes, MEM_RESERVE | 0x20000000u, 0x21ull, PAGE_READWRITE));
        auto* activeSplitVa = static_cast<uint8_t*>(
            reserve(nullptr, pageBytes, 0x20406000u, 0x27ull, 0x1004u));
        auto* neverVa = static_cast<uint8_t*>(
            reserve(nullptr, pageBytes, MEM_RESERVE | 0x20000000u, 0x21ull, PAGE_READWRITE));
        ULONG_PTR unmapPfns[3]{};
        ULONG_PTR unmapPfnCount = 3u;
        CHECK(activeVa && activeSplitVa && neverVa &&
              alloc(0x280ull, &unmapPfnCount, unmapPfns) && unmapPfnCount == 3u);
        CHECK(mapFn(activeVa, 1u, &unmapPfns[0]) == activeVa);
        CHECK(mapFn(activeSplitVa, 1u, &unmapPfns[1]) == activeSplitVa);
        CHECK(mapFn(neverVa, 1u, &unmapPfns[2]) == neverVa);
        const uint32_t kActiveWord = 0x11223344u;
        const uint32_t kSplitWord = 0x33445566u;
        const uint32_t kNeverWord = 0x55667788u;
        std::memcpy(activeVa, &kActiveWord, sizeof(kActiveWord));
        std::memcpy(activeSplitVa, &kSplitWord, sizeof(kSplitWord));
        std::memcpy(neverVa, &kNeverWord, sizeof(kNeverWord));

        ScarlettTranslatedPageDirectory unmapDir;
        auto unmapCfg = PageDirectoryCoreFixture::DefaultConfig();
        unmapCfg.minTitleAddress = 0x10000ull;
        unmapCfg.defaultViewWindowBytes = pageBytes;
        unmapCfg.useSharedWriteWatchJournal = false;
        CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(unmapDir, ctx.device, {}, nullptr, nullptr, unmapCfg)));
        ComPtr<ID3D12DescriptorHeap> unmapHeap;
        CHECK(fx.CreateHeapAndRegister(unmapDir, unmapHeap));
        auto unregUnmap = test_fixtures::MakeScopeExit([&]() noexcept {
            unmapDir.UnregisterHeap(unmapHeap.Get());
        });

        const uint64_t activeAddr = reinterpret_cast<uint64_t>(activeVa);
        const uint64_t activePage = activeAddr / pageBytes;
        const uint64_t splitAddr = reinterpret_cast<uint64_t>(activeSplitVa);
        const uint64_t splitPage = splitAddr / pageBytes;
        const uint64_t activeAddrs[2]{activeAddr, splitAddr};
        ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> activeRefs;
        ScarlettTranslatedPageDirectory::DispatchPrepareRequest activeReq{};
        activeReq.cmdList = fx.qf.List();
        activeReq.visibleHeap = unmapHeap.Get();
        activeReq.frameIndex = 1u;
        activeReq.rootAddresses = activeAddrs;
        activeReq.rootAddressCount = 2u;
        activeReq.recordingReferences = std::addressof(activeRefs);
        CHECK(unmapDir.PrepareForDispatch(activeReq).ready);
        PageDirectoryEntry activeEntry{}, splitEntry{};
        CHECK(PageDirectoryTestAccess::LookupPageEntry(unmapDir, activePage, activeEntry));
        CHECK(PageDirectoryTestAccess::LookupPageEntry(unmapDir, splitPage, splitEntry));

        ScarlettTranslatedPageDirectory::SubmissionUpload unmapUpload;
        ScarlettTranslatedPageDirectory::RecordingReferences* activeRecs[]{activeRefs.Get()};
        CHECK(unmapDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, unmapUpload, nullptr, activeRecs) == S_OK);
        CHECK(unmapUpload.list && fx.SubmitList(unmapUpload.list.Get()));
        unmapUpload = {};

        CHECK(freePages(1u, &unmapPfns[0]));
        CHECK(mapFn(activeSplitVa, 1u, nullptr) == activeSplitVa);
        CHECK(mapped_identity::QueryPageIdentity(activeAddr, pageBytes).kind == -1);
        const auto beforeUnmapStats = unmapDir.SnapshotStats();
        const HRESULT activeUnmapHr = unmapDir.PrepareSubmissionUpload(
            PageDirectoryCoreFixture::kQueueType, unmapUpload, nullptr, activeRecs);
        CHECK(SUCCEEDED(activeUnmapHr) && !unmapUpload.list);
        const auto afterUnmapStats = unmapDir.SnapshotStats();
        CHECK(afterUnmapStats.arenaInvalidIdentitySkips >= beforeUnmapStats.arenaInvalidIdentitySkips + 2ull);
        CHECK(afterUnmapStats.gpuDirectorySynced);
        auto activeArena = PageDirectoryTestAccess::ArenaResource(unmapDir, activePage);
        CHECK(activeArena);
        uint32_t preservedWord = 0u;
        CHECK(fx.CopyCommonBufferToReadbackAndRead(
            activeArena.Get(), activeEntry.byteOffsetInCopy, &preservedWord, sizeof(preservedWord)));
        CHECK(preservedWord == kActiveWord);

        const uint64_t neverAddr = reinterpret_cast<uint64_t>(neverVa);
        const uint64_t neverPage = neverAddr / pageBytes;
        ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> neverRefs;
        ScarlettTranslatedPageDirectory::DispatchPrepareRequest neverReq{};
        neverReq.cmdList = fx.qf.List();
        neverReq.visibleHeap = unmapHeap.Get();
        neverReq.frameIndex = 2u;
        neverReq.rootAddresses = &neverAddr;
        neverReq.rootAddressCount = 1u;
        neverReq.recordingReferences = std::addressof(neverRefs);
        CHECK(unmapDir.PrepareForDispatch(neverReq).ready);
        CHECK(mapFn(neverVa, 1u, nullptr) == neverVa);
        ScarlettTranslatedPageDirectory::RecordingReferences* neverRecs[]{neverRefs.Get()};
        const HRESULT missingPageHr = unmapDir.PrepareSubmissionUpload(
            PageDirectoryCoreFixture::kQueueType, unmapUpload, nullptr, neverRecs);
        CHECK(SUCCEEDED(missingPageHr));
        if (unmapUpload.list) {
            CHECK(fx.SubmitList(unmapUpload.list.Get()));
        }
        PageDirectoryEntry missingEntry{};
        CHECK(!PageDirectoryTestAccess::LookupPageEntry(unmapDir, neverPage, missingEntry));

        CHECK(mapFn(neverVa, 1u, &unmapPfns[2]) == neverVa);
        std::memcpy(neverVa, &kNeverWord, sizeof(kNeverWord));
        CHECK(unmapDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, unmapUpload, nullptr, neverRecs) == S_OK);
        CHECK(unmapUpload.list && fx.SubmitList(unmapUpload.list.Get()));
        PageDirectoryEntry neverEntry{};
        CHECK(PageDirectoryTestAccess::LookupPageEntry(unmapDir, neverPage, neverEntry));
        auto neverArena = PageDirectoryTestAccess::ArenaResource(unmapDir, neverPage);
        CHECK(neverArena);
        uint32_t recoveredWord = 0u;
        CHECK(fx.CopyCommonBufferToReadbackAndRead(
            neverArena.Get(), neverEntry.byteOffsetInCopy, &recoveredWord, sizeof(recoveredWord)));
        CHECK(recoveredWord == kNeverWord);

        unmapUpload = {};
        activeRefs.Reset();
        neverRefs.Reset();
        unregUnmap.Dismiss();
        unmapDir.UnregisterHeap(unmapHeap.Get());
        CHECK(mapFn(activeVa, 1u, nullptr) == activeVa && VirtualFree(activeVa, 0u, MEM_RELEASE));
        CHECK(VirtualFree(activeSplitVa, 0u, MEM_RELEASE));
        CHECK(mapFn(neverVa, 1u, nullptr) == neverVa && VirtualFree(neverVa, 0u, MEM_RELEASE));
        CHECK(freePages(2u, &unmapPfns[1]));
        std::puts("PASS: real XMem unmap preserves Active snapshots, hides missing initial pages, and recovers after remap");
    }
    return 0;
}

// Decomposed from CheckPageDirectoryCorePipeline: standalone invocation of CheckArenaPressure.
static int CheckPageDirectoryArenaPressure(ID3D12Device* device) {
    PageDirectoryCoreFixture fx;
    CHECK(fx.Initialize(device));
    return CheckArenaPressure(device, fx.qf.List(), [&](ID3D12CommandList* command) {
        return fx.SubmitList(command);
    });
}

// Decomposed from CheckPageDirectoryCorePipeline: full-extent BVH pinning, >default builder span,
// mid-frame GPU fault drain, and unaligned/late-mapped TitleBuffer write permissions.
static int CheckPageDirectoryBvhPinSpanFaultAndTitlePerms(ID3D12Device* device) {
    constexpr size_t pageBytes = PageDirectoryCoreFixture::kPageBytes;
    PageDirectoryCoreFixture fx;
    CHECK(fx.Initialize(device));

    test_fixtures::ScopedVirtualAlloc bvhMem;
    CHECK(bvhMem.AllocateInTitleRange(0x1c00000000ull, 0x1d00000000ull, 0x1000000ull,
                                      7u * pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    const uint64_t bvhBase = bvhMem.Address();
    const uint64_t bvhFirst = bvhBase / pageBytes;

    ScarlettTranslatedPageDirectory::Config bvhCfg = PageDirectoryCoreFixture::DefaultConfig();
    bvhCfg.minTitleAddress = 0x10000ull;
    bvhCfg.arenaBytes = 6u * pageBytes;
    bvhCfg.maxArenaPages = 6u;
    bvhCfg.defaultWrittenWindowBytes = 2u * pageBytes;
    bvhCfg.defaultViewWindowBytes = pageBytes;
    bvhCfg.useSharedWriteWatchJournal = false;

    // (a) Full-extent BVH output pinning: all 3 pages stay pinned under eviction, not just page 0.
    {
        ScarlettTranslatedPageDirectory bvhDir;
        CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(bvhDir, device, {}, nullptr, nullptr, bvhCfg)));
        ComPtr<ID3D12DescriptorHeap> bvhHeap;
        CHECK(fx.CreateHeapAndRegister(bvhDir, bvhHeap));
        auto unregBvh = test_fixtures::MakeScopeExit([&]() noexcept {
            bvhDir.UnregisterHeap(bvhHeap.Get());
        });

        const uint64_t bvhSpanBytes = 3u * pageBytes;
        ScarlettTranslatedPageDirectory::BvhBuildCompletionTicket bvhTicket{};
        ScarlettTranslatedPageDirectory::DispatchPrepareRequest bvhReq{};
        bvhReq.cmdList = fx.qf.List();
        bvhReq.visibleHeap = bvhHeap.Get();
        bvhReq.frameIndex = 10ull;
        bvhReq.writtenAddresses = &bvhBase;
        bvhReq.writtenAddressCount = 1u;
        bvhReq.writtenAddressWindowBytes = &bvhSpanBytes;
        bvhReq.isBuilder = true;
        bvhReq.dispatchKind = SlotMemoryDispatchKind::StructureBuilder;
        bvhReq.bvhOutput = {bvhBase, 64u};
        bvhReq.bvhCompletion = &bvhTicket;
        CHECK(bvhDir.PrepareForDispatch(bvhReq).ready && bvhTicket.keepAlive);
        CHECK(PageDirectoryTestAccess::MapPage(bvhDir, bvhFirst + 3u));
        CHECK(PageDirectoryTestAccess::MapPage(bvhDir, bvhFirst + 4u));
        CHECK(PageDirectoryTestAccess::MapPage(bvhDir, bvhFirst + 5u));
        ScarlettTranslatedPageDirectory::SubmissionUpload bvhUp;
        CHECK(bvhDir.PrepareSubmissionUpload(PageDirectoryCoreFixture::kQueueType, bvhUp) == S_OK);
        CHECK(bvhUp.list && fx.SubmitList(bvhUp.list.Get()));
        bvhUp = {};
        ScarlettTranslatedPageDirectory::DispatchPrepareRequest advReq{};
        advReq.cmdList = fx.qf.List();
        advReq.visibleHeap = bvhHeap.Get();
        advReq.frameIndex = 12ull;
        CHECK(bvhDir.PrepareForDispatch(advReq).ready);
        CHECK(PageDirectoryTestAccess::MapPage(bvhDir, bvhFirst + 6u));
        PageDirectoryEntry e{};
        CHECK(PageDirectoryTestAccess::LookupPageEntry(bvhDir, bvhFirst + 0u, e));
        CHECK(PageDirectoryTestAccess::LookupPageEntry(bvhDir, bvhFirst + 1u, e));
        CHECK(PageDirectoryTestAccess::LookupPageEntry(bvhDir, bvhFirst + 2u, e));
        CHECK(PageDirectoryTestAccess::LookupPageEntry(bvhDir, bvhFirst + 6u, e));
        std::puts("PASS: full-extent BVH output pins pages 0..N-1 against eviction");
    }

    // (b) StructureBuilder lifts defaultWrittenWindowBytes cap & (c) mid-frame GPU fault drain.
    {
        ScarlettTranslatedPageDirectory spanDir;
        auto spanCfg = bvhCfg;
        spanCfg.arenaBytes = 8u * pageBytes;
        spanCfg.maxArenaPages = 8u;
        spanCfg.defaultWrittenWindowBytes = 2u * pageBytes;
        CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(spanDir, device, {}, nullptr, nullptr, spanCfg)));
        ComPtr<ID3D12DescriptorHeap> spanHeap;
        CHECK(fx.CreateHeapAndRegister(spanDir, spanHeap));
        auto unregSpan = test_fixtures::MakeScopeExit([&]() noexcept {
            spanDir.UnregisterHeap(spanHeap.Get());
        });

        const uint64_t largeSpan = 6u * pageBytes;
        ScarlettTranslatedPageDirectory::DispatchPrepareRequest spanReq{};
        spanReq.cmdList = fx.qf.List();
        spanReq.visibleHeap = spanHeap.Get();
        spanReq.frameIndex = 1ull;
        spanReq.writtenAddresses = &bvhBase;
        spanReq.writtenAddressCount = 1u;
        spanReq.writtenAddressWindowBytes = &largeSpan;
        spanReq.isBuilder = true;
        spanReq.dispatchKind = SlotMemoryDispatchKind::StructureBuilder;
        CHECK(spanDir.PrepareForDispatch(spanReq).ready);
        PageDirectoryEntry e{};
        for (uint64_t p = 0u; p < 6u; ++p) {
            CHECK(PageDirectoryTestAccess::LookupPageEntry(spanDir, bvhFirst + p, e));
        }
        CHECK(!PageDirectoryTestAccess::LookupPageEntry(spanDir, bvhFirst + 6u, e));

        if (spanDir.SnapshotStats().faultBufferCpuMapped) {
            ID3D12Resource* faultRes = spanDir.FaultResource();
            CHECK(faultRes != nullptr);
            void* mappedFault = nullptr;
            CHECK(SUCCEEDED(faultRes->Map(0u, nullptr, &mappedFault)) && mappedFault);
            auto* faultWords = static_cast<uint32_t*>(mappedFault);
            faultWords[1] = static_cast<uint32_t>(bvhFirst + 6u);
            faultRes->Unmap(0u, nullptr);
            ScarlettTranslatedPageDirectory::DispatchPrepareRequest sameFrameReq{};
            sameFrameReq.cmdList = fx.qf.List();
            sameFrameReq.visibleHeap = spanHeap.Get();
            sameFrameReq.frameIndex = 1ull;
            CHECK(spanDir.PrepareForDispatch(sameFrameReq).ready);
            CHECK(PageDirectoryTestAccess::LookupPageEntry(spanDir, bvhFirst + 6u, e));
            CHECK(spanDir.SnapshotStats().faultsDrained >= 1ull);
            std::puts("PASS: mid-frame GPU fault drain maps faulted page without waiting for next frame");
        }
        std::puts("PASS: StructureBuilder maps authoritative written spans exceeding defaultWrittenWindowBytes");
    }

    // (d) Unaligned head projection, late-mapped native page, and cached read-then-write suffix opening.
    {
        auto tbReg = ScarlettResourceAddressRegistry::Create();
        CHECK(tbReg != nullptr);
        ComPtr<ID3D12Resource> tbRes;
        CHECK(SUCCEEDED(test_fixtures::CreateCommittedBuffer(
            device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
            4u * pageBytes, tbRes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)));
        const uint64_t unalignedVa = bvhBase + 4096ull;
        const uint64_t tbSpan = 3u * pageBytes;
        auto tbRegHandle = tbReg->RegisterProjectedBuffer(unalignedVa, tbSpan, tbRes.Get(), pageBytes);
        CHECK(tbRegHandle.Valid());

        ScarlettTranslatedPageDirectory tbDir;
        auto tbCfg = bvhCfg;
        tbCfg.arenaBytes = 4u * pageBytes;
        tbCfg.maxArenaPages = 4u;
        tbCfg.defaultViewWindowBytes = 2u * pageBytes;
        CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(tbDir, device, tbReg, nullptr, nullptr, tbCfg)));
        ComPtr<ID3D12DescriptorHeap> tbHeap;
        CHECK(fx.CreateHeapAndRegister(tbDir, tbHeap));
        auto unregTb = test_fixtures::MakeScopeExit([&]() noexcept {
            tbDir.UnregisterHeap(tbHeap.Get());
        });

        PageDirectoryEntry e{};
        CHECK(!PageDirectoryTestAccess::LookupPageEntry(tbDir, bvhFirst + 1u, e));
        CHECK(tbDir.SnapshotStats().titleBuffersOpenedForWrite == 0ull);
        ScarlettTranslatedPageDirectory::DispatchPrepareRequest tbReq{};
        tbReq.cmdList = fx.qf.List();
        tbReq.visibleHeap = tbHeap.Get();
        tbReq.frameIndex = 1ull;
        tbReq.writtenAddresses = &unalignedVa;
        tbReq.writtenAddressCount = 1u;
        tbReq.writtenAddressWindowBytes = &tbSpan;
        tbReq.dispatchKind = SlotMemoryDispatchKind::OrdinaryUavWriter;
        CHECK(tbDir.PrepareForDispatch(tbReq).ready);
        CHECK(tbDir.SnapshotStats().titleBuffersOpenedForWrite >= 1ull);
        CHECK(PageDirectoryTestAccess::LookupPageEntry(tbDir, bvhFirst + 1u, e) &&
              !pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
        CHECK(PageDirectoryTestAccess::LookupPageEntry(tbDir, bvhFirst + 2u, e) &&
              !pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
        CHECK(tbDir.IsWritableTitleBufferRange(
            bvhBase + pageBytes, pageBytes, tbRes.Get(), 2u * pageBytes - 4096ull));

        const D3D12_RESOURCE_DESC singlePageDesc =
            test_fixtures::BufferDesc(pageBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ComPtr<ID3D12Resource> singlePageBuffer;
        CHECK(SUCCEEDED(test_fixtures::CreateCommittedBuffer(
            device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
            pageBytes, singlePageBuffer, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)));
        const uint64_t lateWriteVa = bvhBase + 3u * pageBytes;
        const uint64_t twoPages = 2u * pageBytes;
        auto lateRegistration = tbReg->Register(
            lateWriteVa + pageBytes, pageBytes, singlePageBuffer.Get(), &singlePageDesc);
        CHECK(lateRegistration.Valid());
        CHECK(PageDirectoryTestAccess::MapPage(tbDir, bvhFirst + 3u));
        CHECK(!PageDirectoryTestAccess::LookupPageEntry(tbDir, bvhFirst + 4u, e));
        tbReq.writtenAddresses = &lateWriteVa;
        tbReq.writtenAddressWindowBytes = &twoPages;
        CHECK(tbDir.PrepareForDispatch(tbReq).ready);
        CHECK(PageDirectoryTestAccess::LookupPageEntry(tbDir, bvhFirst + 4u, e) &&
              !pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));

        const uint64_t sharedVa = bvhBase + 5u * pageBytes;
        auto suffixRegistration = tbReg->Register(
            sharedVa + pageBytes, pageBytes, singlePageBuffer.Get(), &singlePageDesc);
        CHECK(suffixRegistration.Valid());
        CHECK(!PageDirectoryTestAccess::LookupPageEntry(tbDir, bvhFirst + 6u, e));
        ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> tbRefs;
        auto readReq = tbReq;
        readReq.writtenAddresses = nullptr;
        readReq.writtenAddressCount = 0u;
        readReq.writtenAddressWindowBytes = nullptr;
        readReq.rootAddresses = &sharedVa;
        readReq.rootAddressCount = 1u;
        readReq.dispatchKind = SlotMemoryDispatchKind::StructureBuilder;
        readReq.recordingReferences = std::addressof(tbRefs);
        CHECK(tbDir.PrepareForDispatch(readReq).ready);
        CHECK(PageDirectoryTestAccess::LookupPageEntry(tbDir, bvhFirst + 6u, e) &&
              pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
        const auto readWindow = tbRefs->preparedArenaWindows.find(bvhFirst + 5u);
        CHECK(readWindow != tbRefs->preparedArenaWindows.end() &&
              readWindow->second.endPage == bvhFirst + 7u && !readWindow->second.writableOpened);
        const uint64_t onePage = pageBytes;
        tbReq.writtenAddresses = &sharedVa;
        tbReq.writtenAddressWindowBytes = &onePage;
        tbReq.recordingReferences = std::addressof(tbRefs);
        CHECK(tbDir.PrepareForDispatch(tbReq).ready);
        CHECK(PageDirectoryTestAccess::LookupPageEntry(tbDir, bvhFirst + 6u, e) &&
              pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
        tbReq.writtenAddressWindowBytes = &twoPages;
        CHECK(tbDir.PrepareForDispatch(tbReq).ready);
        CHECK(PageDirectoryTestAccess::LookupPageEntry(tbDir, bvhFirst + 6u, e) &&
              !pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
        tbRegHandle.Reset();
        CHECK(tbDir.UnregisterTitleBufferBinding(tbRes.Get(), unalignedVa));
        std::puts("PASS: TitleBuffer write permissions cover unaligned and late-mapped pages without widening cached writes");
    }
    return 0;
}

static int CheckRegistryVaMutationAndBudget(ID3D12Device* device) {
    {
        // Verify registry VA mutation callbacks fire on Register, RegisterLazy,
        // AttachNative, Unregister, and Clear, and stop cleanly once cleared.
        auto reg = ScarlettResourceAddressRegistry::Create();
        CHECK(reg != nullptr);
        struct MutationLog {
            UINT64 lastBase = 0ull;
            UINT64 lastSpan = 0ull;
            bool lastClear = false;
            uint32_t calls = 0u;
        } log{};
        reg->SetVaMutationCallback(
            [](void* ctx, UINT64 base, UINT64 span, bool isClear) noexcept {
                auto* m = static_cast<MutationLog*>(ctx);
                m->lastBase = base;
                m->lastSpan = span;
                m->lastClear = isClear;
                ++m->calls;
            },
            &log);
        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bufDesc{};
        bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufDesc.Width = 65536ull;
        bufDesc.Height = 1u;
        bufDesc.DepthOrArraySize = 1u;
        bufDesc.MipLevels = 1u;
        bufDesc.Format = DXGI_FORMAT_UNKNOWN;
        bufDesc.SampleDesc.Count = 1u;
        bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> bufA;
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufA.GetAddressOf()))));
        constexpr UINT64 kVaA = 0x500000000ull;
        constexpr UINT64 kVaB = 0x500100000ull;
        {
            auto r1 = reg->Register(kVaA, 65536ull, bufA.Get(), &bufDesc);
            CHECK(r1.Valid() && log.calls == 1u && log.lastBase == kVaA && log.lastSpan == 65536ull && !log.lastClear);
            auto r2 = reg->RegisterLazy(kVaB, 65536ull, bufA.Get(), bufDesc, &bufDesc);
            CHECK(r2.Valid() && log.calls == 2u && log.lastBase == kVaB && !log.lastClear);
            CHECK(r2.AttachNative(bufA.Get(), &bufDesc));
            CHECK(log.calls == 3u && log.lastBase == kVaB && !log.lastClear);
            r2.Reset();
            CHECK(log.calls == 4u && log.lastBase == kVaB && !log.lastClear);
        }
        CHECK(log.calls == 5u && log.lastBase == kVaA && !log.lastClear);
        reg->Clear();
        CHECK(log.calls == 6u && log.lastClear);
        reg->SetVaMutationCallback(nullptr, nullptr);
        {
            auto r3 = reg->Register(kVaA, 65536ull, bufA.Get(), &bufDesc);
            CHECK(r3.Valid() && log.calls == 6u);
        }
        CHECK(log.calls == 6u);
        std::puts("PASS: resource registry VA mutation callback linearizes Register/Lazy/Attach/Unregister/Clear");

        // A native texture may be registered under multiple explicit VAs.
        // Removing one VA must leave the other and its coherency record live.
        D3D12_RESOURCE_DESC textureDesc = bufDesc;
        textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        textureDesc.Width = 64;
        textureDesc.Height = 64;
        textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        textureDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        ComPtr<ID3D12Resource> texture;
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &textureDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(texture.GetAddressOf()))));
        static unsigned textureUnregisters = 0;
        static ID3D12Resource* lastTexture = nullptr;
        textureUnregisters = 0;
        lastTexture = nullptr;
        const auto priorHook = ScarlettResourceAddressRegistry::GetNativeUnregisterHook();
        ScarlettResourceAddressRegistry::SetNativeUnregisterHook(
            [](ID3D12Resource* native) noexcept { ++textureUnregisters; lastTexture = native; });
        auto backingBudget = std::make_shared<PhysicalMemoryAccount>();
        const UINT64 allocationBytes =
            device->GetResourceAllocationInfo(0u, 1u, &textureDesc).SizeInBytes;
        CHECK(allocationBytes && allocationBytes != UINT64_MAX);
        CHECK(ScarlettBackingBudgetTag::Attach(texture.Get(), backingBudget, allocationBytes, true) == S_OK);
        CHECK(ScarlettBackingBudgetTag::Attach(texture.Get(), backingBudget, allocationBytes, true) == S_FALSE);
        CHECK(ScarlettBackingBudgetTag::Attach(texture.Get(), backingBudget, allocationBytes, false) == E_INVALIDARG);
        CHECK(backingBudget->SnapshotStats().liveUmaL1Bytes == allocationBytes);
        auto a = reg->Register(kVaA, 65536ull, texture.Get(), &textureDesc);
        auto b = reg->Register(kVaB, 65536ull, texture.Get(), &textureDesc);
        CHECK(a.Valid() && b.Valid());
        ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
        CHECK(reg->ResolveByNative(texture.Get(), resolved) && resolved.baseAddress == kVaB);
        b.Reset();
        CHECK(textureUnregisters == 0);
        CHECK(!reg->ResolveAny(kVaB, resolved));
        CHECK(reg->ResolveByNative(texture.Get(), resolved) && resolved.baseAddress == kVaA);
        CHECK(reg->ResolveAny(kVaA, resolved) && resolved.native.Get() == texture.Get());
        // Hold a real native COM reference across removal of the final VA.
        auto retained = resolved.native;
        a.Reset();
        CHECK(textureUnregisters == 1 && lastTexture == texture.Get());
        CHECK(!reg->ResolveByNative(texture.Get(), resolved));
        CHECK(retained->GetDesc().Width == 64);
        b.Reset();
        a.Reset();
        CHECK(textureUnregisters == 1);
        texture.Reset();
        CHECK(backingBudget->SnapshotStats().liveUmaL1Bytes == allocationBytes);
        retained.Reset();
        CHECK(backingBudget->SnapshotStats().liveUmaL1Bytes == 0);
        CHECK(backingBudget->SnapshotStats().liveUmaL0Bytes == 0);
        ScarlettResourceAddressRegistry::SetNativeUnregisterHook(priorHook);
        std::puts("PASS: shared native texture survives alias unregister; native budget charged once until last COM release");
    }
    return 0;
}

// Phase 6B SW-BVH correctness:
//  (2a) TLAS builder upload-buffer scan pre-maps 256B-aligned 40-bit BLAS root pages.
//  (2b) Packed dehydrated BVH VA reuse forces full 64 KiB re-upload in the same arena slot.
static int CheckSwBvhTlasAndVaReuse(ID3D12Device* device) {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(SUCCEEDED(device->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateCommandList(
        0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
        IID_PPV_ARGS(list.GetAddressOf()))));
    {
        struct SwBvhMem {
            uint8_t* ptr = nullptr;
            ~SwBvhMem() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
        } bvhMem;
        constexpr uint64_t kBvhPage = ScarlettTranslatedPageDirectory::kPageBytes;
        constexpr uint64_t kBvhSpan = 4ull * kBvhPage;
        // Allocate within [4 GiB, 128 GiB) so pointers satisfy 40-bit title VA rules.
        for (uintptr_t va = 0x1400000000ull; va < 0x1E00000000ull && !bvhMem.ptr; va += 0x1000000ull) {
            bvhMem.ptr = static_cast<uint8_t*>(VirtualAlloc(
                reinterpret_cast<void*>(va), static_cast<SIZE_T>(kBvhSpan),
                MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
        }
        CHECK(bvhMem.ptr != nullptr);
        std::memset(bvhMem.ptr, 0, static_cast<size_t>(kBvhSpan));
        const uint64_t uploadVa = reinterpret_cast<uint64_t>(bvhMem.ptr);
        const uint64_t blasVa = uploadVa + 2ull * kBvhPage;
        const uint64_t packedVa = uploadVa + 3ull * kBvhPage;
        const uint64_t blasPageIdx = blasVa >> ScarlettTranslatedPageDirectory::kPageShift;
        const uint64_t packedPageIdx = packedVa >> ScarlettTranslatedPageDirectory::kPageShift;

        // Place a 64-byte instance record containing blasVa at offset 56 in upload page 0.
        std::memcpy(bvhMem.ptr + 56u, &blasVa, sizeof(blasVa));
        bvhMem.ptr[2u * kBvhPage] = 0x55u;

        // Place a valid packed Scarlett BLAS header (version 6 + flags 0x8100, 100 nodes) at packedVa.
        auto writePackedHeader = [&](uint32_t nodeCount) {
            const uint32_t w0 = 0x81000006u;
            std::memcpy(bvhMem.ptr + 3u * kBvhPage, &w0, sizeof(w0));
            std::memcpy(bvhMem.ptr + 3u * kBvhPage + 4u, &nodeCount, sizeof(nodeCount));
        };
        writePackedHeader(100u);

        auto bvhRanges = std::make_shared<ScarlettAddressRangeTable>();
        HANDLE bvhRangeHandle = nullptr;
        CHECK(SUCCEEDED(bvhRanges->Register(uploadVa, 4u, &bvhRangeHandle)));
        ScarlettTranslatedPageDirectory::Config bvhCfg{};
        bvhCfg.arenaBytes = 16ull * kBvhPage;
        bvhCfg.maxArenaPages = 32u;
        bvhCfg.useSharedWriteWatchJournal = false;
        ScarlettTranslatedPageDirectory bvhDir;
        ScarlettWriteWatchJournal bvhJournal;
        CHECK(SUCCEEDED(PageDirectoryTestAccess::Initialize(bvhDir, device, {}, bvhRanges, &bvhJournal, bvhCfg)));

        D3D12_DESCRIPTOR_HEAP_DESC bvhHd{};
        bvhHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        bvhHd.NumDescriptors = 64u;
        bvhHd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ComPtr<ID3D12DescriptorHeap> bvhHeap;
        CHECK(SUCCEEDED(device->CreateDescriptorHeap(&bvhHd, IID_PPV_ARGS(bvhHeap.GetAddressOf()))));
        ScarlettTranslatedPageDirectory::HeapRunAllocation bvhRun{};
        bvhRun.visibleHeap = bvhHeap.Get();
        bvhRun.cpuStart = bvhHeap->GetCPUDescriptorHandleForHeapStart();
        bvhRun.descriptorIncrement = device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        bvhRun.baseSlot = 0u;
        bvhRun.slotCount = 64u;
        CHECK(SUCCEEDED(bvhDir.RegisterHeapRun(bvhRun)));

        // (2a) Builder dispatch referencing uploadVa must pre-map blasPageIdx.
        ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> bvhRefs;
        const uint64_t rootVas[2] = {uploadVa, packedVa};
        ScarlettTranslatedPageDirectory::DispatchPrepareRequest bvhReq{};
        bvhReq.cmdList = list.Get();
        bvhReq.visibleHeap = bvhHeap.Get();
        bvhReq.frameIndex = 1ull;
        bvhReq.rootAddresses = rootVas;
        bvhReq.rootAddressCount = 2u;
        bvhReq.isBuilder = true;
        bvhReq.dispatchKind = SlotMemoryDispatchKind::StructureBuilder;
        bvhReq.recordingReferences = std::addressof(bvhRefs);
        CHECK(bvhDir.PrepareForDispatch(bvhReq).ready);
        PageDirectoryEntry blasEntry{};
        CHECK(PageDirectoryTestAccess::LookupPageEntry(bvhDir, blasPageIdx, blasEntry));
        CHECK(translated_shader_cache::DecodePageDirectoryCopyIndex(blasEntry.copyIndexAndFlags) != 0u);

        // (2b) First submission uploads packedVa; record its arena slot.
        PageDirectoryEntry packedBefore{};
        CHECK(PageDirectoryTestAccess::LookupPageEntry(bvhDir, packedPageIdx, packedBefore));
        CHECK(translated_shader_cache::DecodePageDirectoryCopyIndex(packedBefore.copyIndexAndFlags) != 0u);
        const auto statsBefore1 = bvhDir.SnapshotStats();
        ScarlettTranslatedPageDirectory::SubmissionUpload bvhUpload{};
        ScarlettTranslatedPageDirectory::RecordingReferences* recPtr = bvhRefs.Get();
        CHECK(bvhDir.PrepareSubmissionUpload(
                  D3D12_COMMAND_LIST_TYPE_DIRECT, bvhUpload, nullptr, {&recPtr, 1u}, true) == S_OK);
        const auto statsAfter1 = bvhDir.SnapshotStats();
        CHECK(bvhUpload.list != nullptr && statsAfter1.arenaPageUploads > statsBefore1.arenaPageUploads);
        bvhUpload = {};

        // Simulate VA reuse with a new packed header at packedVa (same VA, different nodeCount):
        // must preserve the exact same arena slot AND force a full initial-snapshot 64 KiB re-upload!
        writePackedHeader(240u);
        CHECK(bvhDir.PrepareSubmissionUpload(
                  D3D12_COMMAND_LIST_TYPE_DIRECT, bvhUpload, nullptr, {&recPtr, 1u}, true) == S_OK);
        const auto statsAfter2 = bvhDir.SnapshotStats();
        PageDirectoryEntry packedAfter{};
        CHECK(PageDirectoryTestAccess::LookupPageEntry(bvhDir, packedPageIdx, packedAfter));
        CHECK(packedAfter.copyIndexAndFlags == packedBefore.copyIndexAndFlags &&
              packedAfter.byteOffsetInCopy == packedBefore.byteOffsetInCopy);
        CHECK(bvhUpload.list != nullptr &&
              statsAfter2.arenaPageUploads > statsAfter1.arenaPageUploads &&
              statsAfter2.arenaSubmitInitialRefreshPages > statsAfter1.arenaSubmitInitialRefreshPages);
        bvhUpload = {};
        bvhDir.Shutdown();
        std::puts("PASS: Phase 6B SW-BVH TLAS upload-memory BLAS scan and packed BVH VA reuse full re-upload");
    }
    return 0;
}

// Phase 10.5A: Startup RegisterTitleBuffer backfill on lazily-configured page directory.
static int CheckConfigureLazyBackfill(ID3D12Device* device) {
    {
        constexpr uint64_t kLazyPage = ScarlettTranslatedPageDirectory::kPageBytes;
        D3D12_HEAP_PROPERTIES lazyDefHeap{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC lazyBufDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kLazyPage, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        ComPtr<ID3D12Resource> bufKeep;
        ComPtr<ID3D12Resource> bufDrop;
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &lazyDefHeap, D3D12_HEAP_FLAG_NONE, &lazyBufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufKeep.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &lazyDefHeap, D3D12_HEAP_FLAG_NONE, &lazyBufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufDrop.GetAddressOf()))));

        ScarlettTranslatedPageDirectory::Config lazyCfg{};
        lazyCfg.arenaBytes = 16ull * kLazyPage;
        lazyCfg.maxArenaPages = 32u;
        lazyCfg.useSharedWriteWatchJournal = false;
        ScarlettTranslatedPageDirectory lazyDir;
        ScarlettWriteWatchJournal lazyJournal;
        auto lazyRanges = std::make_shared<ScarlettAddressRangeTable>();

        // Unconfigured directory must still reject RegisterTitleBuffer.
        constexpr uint64_t kKeepVa = 0x1C00000000ull;
        constexpr uint64_t kDropVa = 0x1C00020000ull;
        CHECK(!lazyDir.RegisterTitleBuffer(bufKeep.Get(), kKeepVa, kLazyPage, true));

        // Lazily configured directory buffers startup UAV registrations and honors pre-materialize unregisters.
        CHECK(SUCCEEDED(lazyDir.ConfigureLazy(device, {}, lazyRanges, &lazyJournal, lazyCfg)));
        CHECK(!lazyDir.IsInitialized());
        CHECK(lazyDir.RegisterTitleBuffer(bufKeep.Get(), kKeepVa, kLazyPage, false));
        CHECK(lazyDir.RegisterTitleBuffer(bufKeep.Get(), kKeepVa, kLazyPage, true)); // upgrades writable
        CHECK(lazyDir.RegisterTitleBuffer(bufDrop.Get(), kDropVa, kLazyPage, true));
        CHECK(lazyDir.UnregisterTitleBuffer(bufDrop.Get()));
        CHECK(!lazyDir.IsInitialized());

        // Trigger MaterializeLocked() via RegisterHeapRun and verify exact backfill of surviving buffer only.
        D3D12_DESCRIPTOR_HEAP_DESC lazyHd{};
        lazyHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        lazyHd.NumDescriptors = 64u;
        lazyHd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ComPtr<ID3D12DescriptorHeap> lazyHeap;
        CHECK(SUCCEEDED(device->CreateDescriptorHeap(&lazyHd, IID_PPV_ARGS(lazyHeap.GetAddressOf()))));
        ScarlettTranslatedPageDirectory::HeapRunAllocation lazyRun{};
        lazyRun.visibleHeap = lazyHeap.Get();
        lazyRun.cpuStart = lazyHeap->GetCPUDescriptorHandleForHeapStart();
        lazyRun.descriptorIncrement = device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        lazyRun.baseSlot = 0u;
        lazyRun.slotCount = 64u;
        CHECK(SUCCEEDED(lazyDir.RegisterHeapRun(lazyRun)));
        CHECK(lazyDir.IsInitialized());

        const auto lazyStats = lazyDir.SnapshotStats();
        CHECK(lazyStats.titleBufferCopyCount == 1u);
        PageDirectoryEntry keepEntry{};
        CHECK(PageDirectoryTestAccess::LookupPageEntry(lazyDir, kKeepVa >> ScarlettTranslatedPageDirectory::kPageShift, keepEntry));
        CHECK(translated_shader_cache::DecodePageDirectoryCopyIndex(keepEntry.copyIndexAndFlags) != 0u);
        CHECK(lazyDir.IsWritableTitleBufferRange(kKeepVa, 4096u, bufKeep.Get(), 0u));
        PageDirectoryEntry dropEntry{};
        CHECK(!PageDirectoryTestAccess::LookupPageEntry(lazyDir, kDropVa >> ScarlettTranslatedPageDirectory::kPageShift, dropEntry) ||
              translated_shader_cache::DecodePageDirectoryCopyIndex(dropEntry.copyIndexAndFlags) == 0u);
        lazyDir.Shutdown();
        std::puts("PASS: Phase 10.5A ConfigureLazy buffers startup RegisterTitleBuffer calls and backfills on MaterializeLocked");
    }
    return 0;
}

// Phase 11A: Single-pass SSE4.1/SSE2 differential PlacedBufferReadback::Publish()
// across unaligned DWORD offsets, >64B clean runs, multi-run updates, and zero-change fast path.
static int CheckReadbackSseDifferential(ID3D12Device* device) {
    {
        constexpr UINT kSpanBytes = 4096u;
        constexpr UINT kSpanWords = kSpanBytes / 4u;
        Allocation sseTitle;
        sseTitle.ptr = static_cast<uint8_t*>(VirtualAlloc(
            nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        CHECK(sseTitle.ptr != nullptr);
        const uint64_t sseTitleVa = reinterpret_cast<uint64_t>(sseTitle.ptr);

        D3D12_HEAP_PROPERTIES sseDefHeap{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_HEAP_PROPERTIES sseRbHeap{
            D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC sseDefDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 65536u, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        D3D12_RESOURCE_DESC sseRbDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 2u * kSpanBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> sseNative;
        ComPtr<ID3D12Resource> sseReadback;
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &sseDefHeap, D3D12_HEAP_FLAG_NONE, &sseDefDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(sseNative.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &sseRbHeap, D3D12_HEAP_FLAG_NONE, &sseRbDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(sseReadback.GetAddressOf()))));

        auto sseRegistry = ScarlettResourceAddressRegistry::Create();
        CHECK(sseRegistry != nullptr);
        ComPtr<ID3D12Resource> sseProxy;
        CHECK(SUCCEEDED(ScarlettResource::Wrap(
            sseNative.Get(), sseTitleVa, 65536u, true,
            IID_PPV_ARGS(sseProxy.GetAddressOf()), sseRegistry)));

        // Populate pre/post readback snapshots in CPU memory (valid readback buffer contents):
        // mutate specific unaligned DWORD indices separated by >64B clean runs.
        std::vector<uint32_t> beforeWords(kSpanWords);
        std::vector<uint32_t> afterWords(kSpanWords);
        for (UINT i = 0u; i < kSpanWords; ++i) {
            beforeWords[i] = 0x10000000u + i;
            afterWords[i] = beforeWords[i];
        }
        const UINT dirtyIndices[] = {1u, 3u, 5u, 17u, 18u, 19u, 63u, 255u, 513u, kSpanWords - 1u};
        for (UINT idx : dirtyIndices) {
            afterWords[idx] = 0xCAFE0000u | idx;
        }
        // Put distinct CPU-modified sentinel words in clean slots that MUST survive differential Publish.
        std::vector<uint32_t> hostWords = beforeWords;
        hostWords[0u] = 0xBEEF0000u;
        hostWords[2u] = 0xBEEF0002u;
        hostWords[16u] = 0xBEEF0010u;
        hostWords[20u] = 0xBEEF0014u;
        hostWords[128u] = 0xBEEF0080u;
        hostWords[kSpanWords - 2u] = 0xBEEF03FEu;
        std::memcpy(sseTitle.ptr, hostWords.data(), kSpanBytes);

        // Pass preMappedReadbackBase directly (just like BatchSlabMapper in production!).
        std::vector<uint32_t> combinedSlab(2u * kSpanWords);
        std::memcpy(combinedSlab.data(), beforeWords.data(), kSpanBytes);
        std::memcpy(combinedSlab.data() + kSpanWords, afterWords.data(), kSpanBytes);

        PlacedBufferReadback sseRb{};
        sseRb.source = sseRb.destination = sseNative;
        sseRb.titleBuffer = sseProxy;
        sseRb.titleBacking = sseTitle.ptr;
        sseRb.destinationOffset = 0ull;
        sseRb.titlePitch = sseRb.rowBytes = kSpanBytes;
        sseRb.hostFootprint = {kSpanBytes, {DXGI_FORMAT_UNKNOWN, kSpanBytes, 1u, 1u, kSpanBytes}};
        sseRb.readback = sseReadback;
        sseRb.compareBeforeOffset = 0ull;
        CHECK(sseRb.CaptureMappingGeneration());

        const auto statsBefore = SnapshotPlacedBufferReadbackStats();
        CHECK(sseRb.Publish(nullptr, nullptr, nullptr,
                            reinterpret_cast<const std::byte*>(combinedSlab.data())) == S_OK);
        const auto statsAfter = SnapshotPlacedBufferReadbackStats();
        CHECK(statsAfter.publishedBytes == statsBefore.publishedBytes + sizeof(dirtyIndices));

        std::vector<uint32_t> actualWords(kSpanWords);
        std::memcpy(actualWords.data(), sseTitle.ptr, kSpanBytes);
        for (UINT idx : dirtyIndices) {
            CHECK(actualWords[idx] == (0xCAFE0000u | idx));
        }
        CHECK(actualWords[0u] == 0xBEEF0000u &&
              actualWords[2u] == 0xBEEF0002u &&
              actualWords[16u] == 0xBEEF0010u &&
              actualWords[20u] == 0xBEEF0014u &&
              actualWords[128u] == 0xBEEF0080u &&
              actualWords[kSpanWords - 2u] == 0xBEEF03FEu);

        // Zero-change fast path: identical pre/post publishes 0 bytes cleanly.
        std::memcpy(combinedSlab.data() + kSpanWords, beforeWords.data(), kSpanBytes);
        const auto zeroBefore = SnapshotPlacedBufferReadbackStats();
        CHECK(sseRb.Publish(nullptr, nullptr, nullptr,
                            reinterpret_cast<const std::byte*>(combinedSlab.data())) == S_OK);
        const auto zeroAfter = SnapshotPlacedBufferReadbackStats();
        CHECK(zeroAfter.publishedBytes == zeroBefore.publishedBytes &&
              zeroAfter.published == zeroBefore.published + 1ull);
        std::puts("PASS: Phase 11A single-pass SSE differential PlacedBufferReadback::Publish and zero-change fast path");
    }
    return 0;
}

// Phase 12A + Phase 13A: Differential PlacedBufferReadback::Publish verifies ONLY distinct
// touched 64 KiB pages (skipping untouched gap pages) and zero-VirtualQuery MEM_PRIVATE guard.
static int CheckReadbackTouchedPagesAndGuard(ID3D12Device* device) {
    {
        constexpr UINT kGapPages = 3u;
        constexpr UINT kGapSpanBytes = kGapPages * 65536u;
        constexpr UINT kGapWords = kGapSpanBytes / 4u;
        Allocation gapTitle;
        gapTitle.ptr = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, kGapSpanBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        CHECK(gapTitle.ptr != nullptr);
        const uint64_t gapTitleVa = reinterpret_cast<uint64_t>(gapTitle.ptr);

        D3D12_RESOURCE_DESC gapBufDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kGapSpanBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_NONE};
        D3D12_RESOURCE_DESC gapRbDesc = gapBufDesc;
        gapRbDesc.Width = 2ull * kGapSpanBytes;
        D3D12_HEAP_PROPERTIES gapDefHeap{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_HEAP_PROPERTIES gapRbHeap{
            D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        ComPtr<ID3D12Resource> gapNative, gapReadback;
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &gapDefHeap, D3D12_HEAP_FLAG_NONE, &gapBufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(gapNative.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &gapRbHeap, D3D12_HEAP_FLAG_NONE, &gapRbDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(gapReadback.GetAddressOf()))));
        auto gapRegistry = ScarlettResourceAddressRegistry::Create();
        CHECK(gapRegistry != nullptr);
        ComPtr<ID3D12Resource> gapProxy;
        CHECK(SUCCEEDED(ScarlettResource::Wrap(
            gapNative.Get(), gapTitleVa, kGapSpanBytes, true,
            IID_PPV_ARGS(gapProxy.GetAddressOf()), gapRegistry)));

        std::vector<uint32_t> gapSlab(2u * kGapWords, 0x11111111u);
        // Mutate ONLY page 0 (index 0) and page 2 (index 2 * 16384); page 1 is untouched.
        gapSlab[kGapWords + 0u] = 0xAA000001u;
        gapSlab[kGapWords + (2u * 16384u)] = 0xAA000002u;
        std::memset(gapTitle.ptr, 0, kGapSpanBytes);

        PlacedBufferReadback gapRb{};
        gapRb.source = gapRb.destination = gapNative;
        gapRb.titleBuffer = gapProxy;
        gapRb.titleBacking = gapTitle.ptr;
        gapRb.destinationOffset = 0ull;
        gapRb.titlePitch = gapRb.rowBytes = kGapSpanBytes;
        gapRb.hostFootprint = {kGapSpanBytes, {DXGI_FORMAT_UNKNOWN, kGapSpanBytes, 1u, 1u, kGapSpanBytes}};
        gapRb.readback = gapReadback;
        gapRb.compareBeforeOffset = 0ull;
        CHECK(gapRb.CaptureMappingGeneration());

        // Mark untouched middle page 1 PAGE_NOACCESS: Publish() must still succeed because
        // differential verification inspects ONLY touched pages 0 and 2, skipping gap page 1.
        DWORD oldProt = 0u;
        CHECK(VirtualProtect(gapTitle.ptr + 65536u, 65536u, PAGE_NOACCESS, &oldProt));
        CHECK(gapRb.Publish(nullptr, nullptr, nullptr,
                            reinterpret_cast<const std::byte*>(gapSlab.data())) == S_OK);
        CHECK(VirtualProtect(gapTitle.ptr + 65536u, 65536u, oldProt, &oldProt));

        uint32_t gotP0 = 0u;
        uint32_t gotP2 = 0u;
        std::memcpy(&gotP0, gapTitle.ptr, sizeof(gotP0));
        std::memcpy(&gotP2, gapTitle.ptr + 2u * 65536u, sizeof(gotP2));
        CHECK(gotP0 == 0xAA000001u && gotP2 == 0xAA000002u);
        const auto profTicks = SnapshotPlacedBufferReadbackProfTicks();
        CHECK(profTicks.verifyDisarmTicks <= profTicks.verifyTicks + 1000000ull &&
              profTicks.verifyIdentityTicks <= profTicks.verifyTicks + 1000000ull &&
              profTicks.verifyVqTicks <= profTicks.verifyTicks + 1000000ull);
        std::puts("PASS: Phase 12A differential PlacedBufferReadback::Publish verifies only touched pages (skips untouched gap pages)");

        // Phase 13A: Zero-VirtualQuery ProbeWritablePages4kGuarded on MEM_PRIVATE targets:
        // (1) Capturing while RO-guard armed (PAGE_READONLY) disarms and publishes cleanly.
        // (2) Non-RO-guard PAGE_READONLY on 2nd 4 KiB subpage rejects full writeback cleanly.
        if (ScarlettReadOnlyPageGuard::IsEnabled()) {
            Allocation roPool;
            constexpr SIZE_T kRoPoolPages = 16u;
            roPool.ptr = static_cast<uint8_t*>(
                VirtualAlloc(nullptr, kRoPoolPages * 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            CHECK(roPool.ptr != nullptr);
            auto& roGuard13a = ScarlettReadOnlyPageGuard::SharedInstance();
            uint8_t* roPtr = roPool.ptr;
            for (SIZE_T pg = 0u; pg < kRoPoolPages; ++pg) {
                uint8_t* const cand = roPool.ptr + pg * 65536u;
                const auto st = roGuard13a.QueryPageState(reinterpret_cast<uint64_t>(cand));
                if (st.faultCount == 0u && !st.armed && !st.backedOff && !st.faultCooldownActive) {
                    roPtr = cand;
                    break;
                }
            }
            const uint64_t roTitleVa = reinterpret_cast<uint64_t>(roPtr);
            uint64_t armedEp = 0ull;
            CHECK(roGuard13a.TryArmPage(roTitleVa, 0ull, ScarlettReadOnlyPageGuard::kUnknownPfnSlot, armedEp));
            auto roRegistry = ScarlettResourceAddressRegistry::Create();
            CHECK(roRegistry != nullptr);
            ComPtr<ID3D12Resource> roProxy;
            CHECK(SUCCEEDED(ScarlettResource::Wrap(
                gapNative.Get(), roTitleVa, 65536u, true,
                IID_PPV_ARGS(roProxy.GetAddressOf()), roRegistry)));
            PlacedBufferReadback roRb = gapRb;
            roRb.titleBuffer = roProxy;
            roRb.titleBacking = roPtr;
            roRb.destinationOffset = 0ull;
            roRb.titlePitch = roRb.rowBytes = 12u;
            roRb.hostFootprint = {12u, {DXGI_FORMAT_UNKNOWN, 12u, 1u, 1u, 12u}};
            uint32_t roSlab[6] = {0u, 0u, 0u, 0x13A00001u, 0u, 0x13A00002u};
            CHECK(roRb.CaptureMappingGeneration());
            CHECK(roRb.Publish(nullptr, nullptr, nullptr,
                               reinterpret_cast<const std::byte*>(roSlab)) == S_OK);
            uint32_t roGot[3]{};
            std::memcpy(roGot, roPtr, sizeof(roGot));
            CHECK(roGot[0] == 0x13A00001u && roGot[1] == 0u && roGot[2] == 0x13A00002u);
            roGuard13a.DisarmRange(roTitleVa, 65536u);
        }
        gapRb.destinationOffset = 4096ull - 4ull;
        gapRb.titlePitch = gapRb.rowBytes = 12u;
        gapRb.hostFootprint = {12u, {DXGI_FORMAT_UNKNOWN, 12u, 1u, 1u, 12u}};
        uint32_t subBefore[3] = {0x10u, 0x20u, 0x30u};
        uint32_t subSlab[6] = {0x10u, 0x20u, 0x30u, 0x99u, 0x20u, 0x88u};
        std::memcpy(gapTitle.ptr + 4092u, subBefore, sizeof(subBefore));
        CHECK(gapRb.CaptureMappingGeneration());
        CHECK(VirtualProtect(gapTitle.ptr + 4096u, 4096u, PAGE_READONLY, &oldProt));
        CHECK(gapRb.Publish(nullptr, nullptr, nullptr,
                            reinterpret_cast<const std::byte*>(subSlab)) == S_FALSE);
        uint32_t subAfter[3]{};
        std::memcpy(subAfter, gapTitle.ptr + 4092u, sizeof(subAfter));
        CHECK(subAfter[0] == 0x10u && subAfter[1] == 0x20u && subAfter[2] == 0x30u);
        CHECK(VirtualProtect(gapTitle.ptr + 4096u, 4096u, oldProt, &oldProt));
        CHECK(gapRb.Publish(nullptr, nullptr, nullptr,
                            reinterpret_cast<const std::byte*>(subSlab)) == S_OK);
        std::memcpy(subAfter, gapTitle.ptr + 4092u, sizeof(subAfter));
        CHECK(subAfter[0] == 0x99u && subAfter[1] == 0x20u && subAfter[2] == 0x88u);
        std::puts("PASS: Phase 13A zero-VirtualQuery MEM_PRIVATE ProbeWritablePages4kGuarded verified");
    }
    return 0;
}

// Phase 15 Part 1: MEM_PRIVATE placed mirror heap cold-page RO-guard contract.
static int CheckPhase15RoGuardPrivate(std::string* outDetail) {
    if (!ScarlettReadOnlyPageGuard::IsEnabled()) {
        if (outDetail) *outDetail = "ScarlettReadOnlyPageGuard disabled";
        return kCaseSkip;
    }
    auto& roGuard15 = ScarlettReadOnlyPageGuard::SharedInstance();
    constexpr size_t kMirrorPages = 4u;
    constexpr size_t kMirrorBytes = kMirrorPages * 65536u;
    const uint8_t tokA[32]{
        0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u,
        0x99u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xFFu, 0x10u,
        0x21u, 0x32u, 0x43u, 0x54u, 0x65u, 0x76u, 0x87u, 0x98u,
        0xA9u, 0xBAu, 0xCBu, 0xDCu, 0xEDu, 0xFEu, 0x0Fu, 0x1Eu};
    const uint8_t tokB[32]{
        0xFEu, 0xEDu, 0xFAu, 0xCEu, 0xCAu, 0xFEu, 0xBAu, 0xBEu,
        0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u,
        0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u, 0x80u,
        0x90u, 0xA0u, 0xB0u, 0xC0u, 0xD0u, 0xE0u, 0xF0u, 0xFFu};

    // Part 1: MEM_PRIVATE 4 x 64 KiB contiguous placed mirror heap.
    {
            Allocation privMirror;
            for (uintptr_t va = 0x1d00000000ull; va < 0x1d3f000000ull && !privMirror.ptr; va += 0x1000000ull) {
                bool virgin = true;
                for (size_t i = 0u; i < kMirrorPages; ++i) {
                    const auto st = roGuard15.QueryPageState(static_cast<uint64_t>(va) + i * 65536ull);
                    if (st.armed || st.backedOff || st.faultCooldownActive || st.faultCount != 0u) {
                        virgin = false;
                        break;
                    }
                }
                if (!virgin) continue;
                privMirror.ptr = static_cast<uint8_t*>(VirtualAlloc(
                    reinterpret_cast<void*>(va), kMirrorBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            }
            if (!privMirror.ptr) {
                privMirror.ptr = static_cast<uint8_t*>(
                    VirtualAlloc(nullptr, kMirrorBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            }
            CHECK(privMirror.ptr != nullptr);
            const uint64_t baseVa = reinterpret_cast<uint64_t>(privMirror.ptr);
            CHECK((baseVa & 0xFFFFull) == 0ull);
            std::memcpy(privMirror.ptr, tokA, sizeof(tokA));
            std::memcpy(privMirror.ptr + 2u * 65536u, tokA, sizeof(tokA));

            uint64_t allocBase = 0ull;
            uint64_t armedEp = 0ull;
            const size_t batched = roGuard15.TryArmContiguousPrivateRun(
                baseVa, kMirrorPages, allocBase, armedEp);
            CHECK(batched == kMirrorPages && allocBase == baseVa && armedEp != 0ull);
            for (size_t i = 0u; i < kMirrorPages; ++i) {
                const uint64_t pg = baseVa + i * 65536ull;
                MEMORY_BASIC_INFORMATION mbi{};
                CHECK(VirtualQuery(reinterpret_cast<const void*>(pg), &mbi, sizeof(mbi)) != 0u);
                CHECK((mbi.Protect & 0xFFu) == PAGE_READONLY);
                CHECK(roGuard15.QueryPageState(pg).armed);
                CHECK(roGuard15.IsPrivatePageStillClean(pg, allocBase, armedEp));
            }

            // O(1) clean check reports no fault overlap.
            const uint64_t lastSeq = roGuard15.CurrentFaultLogSeq();
            uint64_t obsSeq = 0ull;
            CHECK(!roGuard15.HasFaultOverlapRangesSince(
                lastSeq, baseVa, baseVa + (kMirrorPages - 1u) * 65536ull, 0ull, 0ull, &obsSeq));

            // Reading armed cold block 2 (StoreLastSyncedTokenSig(slot,0) rescan) succeeds without fault.
            uint8_t readCold[32]{};
            std::memcpy(readCold, privMirror.ptr + 2u * 65536u, sizeof(readCold));
            CHECK(std::memcmp(readCold, tokA, sizeof(tokA)) == 0);
            CHECK(roGuard15.IsPrivatePageStillClean(baseVa + 2u * 65536ull, allocBase, armedEp));

            // Raw title memcpy into slot 0 (block 0) triggers VEH cleanly; blocks 1..3 remain RO.
            std::memcpy(privMirror.ptr, tokB, sizeof(tokB));
            CHECK(roGuard15.HasFaultOverlapRangesSince(
                lastSeq, baseVa, baseVa + (kMirrorPages - 1u) * 65536ull, 0ull, 0ull, &obsSeq));
            CHECK(roGuard15.CurrentFaultLogSeq() > lastSeq);
            CHECK(!roGuard15.IsPrivatePageStillClean(baseVa, allocBase, armedEp));
            MEMORY_BASIC_INFORMATION mbi0{};
            CHECK(VirtualQuery(privMirror.ptr, &mbi0, sizeof(mbi0)) != 0u &&
                  (mbi0.Protect & 0xFFu) == PAGE_READWRITE);
            CHECK(std::memcmp(privMirror.ptr, tokB, sizeof(tokB)) == 0);
            for (size_t i = 1u; i < kMirrorPages; ++i) {
                const uint64_t pg = baseVa + i * 65536ull;
                CHECK(roGuard15.IsPrivatePageStillClean(pg, allocBase, armedEp));
            }

            // Hot-page cooldown: repeated writes to block 0 incur 0 additional VEH faults.
            const uint32_t faultsAfterFirst = roGuard15.QueryPageState(baseVa).faultCount;
            for (int rep = 0; rep < 4; ++rep) {
                std::memcpy(privMirror.ptr, (rep & 1) ? tokB : tokA, sizeof(tokA));
            }
            CHECK(roGuard15.QueryPageState(baseVa).faultCount == faultsAfterFirst);

            // Teardown disarm (Heap::~Heap() contract): all 4 pages restored to RW before free.
            roGuard15.DisarmRange(baseVa, kMirrorBytes);
            for (size_t i = 0u; i < kMirrorPages; ++i) {
                const uint64_t pg = baseVa + i * 65536ull;
                MEMORY_BASIC_INFORMATION mbi{};
                CHECK(VirtualQuery(reinterpret_cast<const void*>(pg), &mbi, sizeof(mbi)) != 0u);
                CHECK((mbi.Protect & 0xFFu) == PAGE_READWRITE);
                CHECK(!roGuard15.QueryPageState(pg).armed);
            }
            std::puts("PASS: Phase 15 MEM_PRIVATE placed mirror RO-guard arm, VEH write, cooldown, and teardown disarm");
        }
    return 0;
}

// Phase 15 Part 2: XMem MEM_MAPPED 4 x 64 KiB contiguous placed mirror heap RO-guard contract.
static int CheckPhase15RoGuardXmem(const PageDirRunContext& ctx, std::string* outDetail) {
    if (!ScarlettReadOnlyPageGuard::IsEnabled()) {
        if (outDetail) *outDetail = "ScarlettReadOnlyPageGuard disabled";
        return kCaseSkip;
    }
    const HMODULE xmem15 = TryLoadXMemDll(ctx.xmemPath);
    if (!xmem15) {
        if (!ctx.xmemPath.empty() || ctx.requireXmem || ctx.explicitTarget) {
            if (outDetail) *outDetail = "xmem.dll unavailable (pass --xmem <path>)";
            return kCaseFail;
        }
        std::puts("SKIP: Phase 15 XMem MEM_MAPPED mirror RO-guard test (xmem.dll unavailable)");
        if (outDetail) *outDetail = "xmem.dll not found (pass --xmem <path> or --require-xmem)";
        return kCaseSkip;
    }
    auto& roGuard15 = ScarlettReadOnlyPageGuard::SharedInstance();
    constexpr size_t kMirrorPages = 4u;
    constexpr size_t kMirrorBytes = kMirrorPages * 65536u;
    const uint8_t tokA[32]{
        0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u,
        0x99u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xFFu, 0x10u,
        0x21u, 0x32u, 0x43u, 0x54u, 0x65u, 0x76u, 0x87u, 0x98u,
        0xA9u, 0xBAu, 0xCBu, 0xDCu, 0xEDu, 0xFEu, 0x0Fu, 0x1Eu};
    const uint8_t tokB[32]{
        0xFEu, 0xEDu, 0xFAu, 0xCEu, 0xCAu, 0xFEu, 0xBAu, 0xBEu,
        0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u,
        0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u, 0x80u,
        0x90u, 0xA0u, 0xB0u, 0xC0u, 0xD0u, 0xE0u, 0xF0u, 0xFFu};
    {
        if (xmem15) {
            using VaFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
            using AllocFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
            using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
            using FreeFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
            const auto reserve = std::bit_cast<VaFn>(GetProcAddress(xmem15, "XMemVirtualAlloc"));
            const auto alloc = std::bit_cast<AllocFn>(GetProcAddress(xmem15, "XMemAllocatePhysicalPages"));
            const auto map = std::bit_cast<MapFn>(GetProcAddress(xmem15, "XMemMapPhysicalPages"));
            const auto freePages = std::bit_cast<FreeFn>(GetProcAddress(xmem15, "XMemFreePhysicalPages"));
            if (reserve && alloc && map && freePages) {
                constexpr DWORD mem64k = 0x20400000u;
                ULONG_PTR pfns[kMirrorPages + 1u]{};
                ULONG_PTR pfnCount = kMirrorPages + 1u;
                CHECK(alloc(0x180ull, &pfnCount, pfns) && pfnCount == kMirrorPages + 1u);
                uint8_t* xmemMirror = nullptr;
                for (uintptr_t va = 0x1d40000000ull; va < 0x1e40000000ull && !xmemMirror; va += 0x1000000ull) {
                    xmemMirror = static_cast<uint8_t*>(reserve(
                        reinterpret_cast<void*>(va), kMirrorBytes,
                        MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
                }
                CHECK(xmemMirror != nullptr);
                CHECK(map(xmemMirror, kMirrorPages, pfns) == xmemMirror);
                const uint64_t baseVa = reinterpret_cast<uint64_t>(xmemMirror);
                std::memset(xmemMirror, 0, kMirrorBytes);
                std::memcpy(xmemMirror, tokA, sizeof(tokA));
                std::memcpy(xmemMirror + 2u * 65536u, tokA, sizeof(tokA));

                std::array<ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof, kMirrorPages> proofs{};
                uint64_t armedEp = 0ull;
                const size_t batched = roGuard15.TryArmContiguousXmemSingleAliasRun(
                    baseVa, kMirrorPages, proofs, armedEp);
                CHECK(batched == kMirrorPages && armedEp != 0ull);
                for (size_t i = 0u; i < kMirrorPages; ++i) {
                    CHECK(proofs[i].primaryPage == baseVa + i * 65536ull);
                    MEMORY_BASIC_INFORMATION mbi{};
                    CHECK(VirtualQuery(xmemMirror + i * 65536u, &mbi, sizeof(mbi)) != 0u);
                    CHECK((mbi.Protect & 0xFFu) == PAGE_READONLY);
                    CHECK(roGuard15.QueryPageState(proofs[i].primaryPage).armed);
                }

                // O(1) clean check + batched XMem verification.
                const uint64_t lastSeq = roGuard15.CurrentFaultLogSeq();
                uint64_t obsSeq = 0ull;
                CHECK(!roGuard15.HasFaultOverlapRangesSince(
                    lastSeq, baseVa, baseVa + (kMirrorPages - 1u) * 65536ull, 0ull, 0ull, &obsSeq));
                std::array<ScarlettReadOnlyPageGuard::ContiguousXmemCheckBlock, kMirrorPages> chk{};
                std::array<uint8_t, kMirrorPages> stillClean{};
                std::array<uint64_t, kMirrorPages> newGen{};
                for (size_t i = 0u; i < kMirrorPages; ++i) {
                    chk[i].primaryPage = proofs[i].primaryPage;
                    chk[i].pfnSlot = proofs[i].pfnSlot;
                    chk[i].roEpoch = armedEp;
                    chk[i].physicalId = proofs[i].physicalId;
                    chk[i].sectionMapEpoch = proofs[i].sectionMapEpoch;
                    chk[i].aliasSetHash = proofs[i].aliasSetHash;
                    chk[i].observedGlobalMapGen = proofs[i].observedGlobalMapGen;
                    chk[i].peerPage = proofs[i].peerPage;
                    chk[i].aliasCount = proofs[i].writableAliasCount;
                }
                const uint64_t curGen = mapped_identity::MappingGeneration();
                CHECK(roGuard15.VerifyContiguousXmemSingleAliasRunClean(
                    chk, curGen, stillClean, newGen) == kMirrorPages);
                for (size_t i = 0u; i < kMirrorPages; ++i) {
                    CHECK(stillClean[i] != 0u);
                }

                // Raw memcpy into block 0 triggers VEH cleanly; blocks 1..3 remain RO.
                std::memcpy(xmemMirror, tokB, sizeof(tokB));
                CHECK(roGuard15.HasFaultOverlapRangesSince(
                    lastSeq, baseVa, baseVa + (kMirrorPages - 1u) * 65536ull, 0ull, 0ull, &obsSeq));
                CHECK(roGuard15.CurrentFaultLogSeq() > lastSeq);
                CHECK(!roGuard15.IsPageStillClean(proofs[0].primaryPage, proofs[0].pfnSlot, armedEp));
                CHECK(std::memcmp(xmemMirror, tokB, sizeof(tokB)) == 0);
                for (size_t i = 1u; i < kMirrorPages; ++i) {
                    CHECK(roGuard15.IsPageStillClean(proofs[i].primaryPage, proofs[i].pfnSlot, armedEp));
                }

                // Hot-page cooldown prevents fault storm on repeated writes to block 0.
                const uint32_t faultsAfterFirst = roGuard15.QueryPageState(baseVa).faultCount;
                for (int rep = 0; rep < 4; ++rep) {
                    std::memcpy(xmemMirror, (rep & 1) ? tokB : tokA, sizeof(tokA));
                }
                CHECK(roGuard15.QueryPageState(baseVa).faultCount == faultsAfterFirst);

                // Remapping block 2 to a new PFN invalidates block 2 (and any sibling in the
                // same split OS view whose sectionMapEpoch advanced when Windows replaced the
                // contiguous 4-page view, resetting its protection to RW).
                CHECK(map(xmemMirror + 2u * 65536u, 1u, nullptr) &&
                      map(xmemMirror + 2u * 65536u, 1u, pfns + kMirrorPages));
                const uint64_t remapGen = mapped_identity::MappingGeneration();
                CHECK(remapGen > curGen);
                std::array<uint8_t, kMirrorPages> postRemapClean{};
                std::array<uint64_t, kMirrorPages> postRemapGen{};
                CHECK(roGuard15.VerifyContiguousXmemSingleAliasRunClean(
                    chk, remapGen, postRemapClean, postRemapGen) == kMirrorPages);
                CHECK(postRemapClean[0] == 0u && postRemapClean[2] == 0u);

                // Clean teardown disarm restores all pages to RW before unmap/free.
                roGuard15.DisarmRange(baseVa, kMirrorBytes);
                for (size_t i = 0u; i < kMirrorPages; ++i) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    CHECK(VirtualQuery(xmemMirror + i * 65536u, &mbi, sizeof(mbi)) != 0u);
                    CHECK((mbi.Protect & 0xFFu) == PAGE_READWRITE);
                    CHECK(!roGuard15.QueryPageState(baseVa + i * 65536ull).armed);
                }
                CHECK(map(xmemMirror, kMirrorPages, nullptr) &&
                      VirtualFree(xmemMirror, 0, MEM_RELEASE) &&
                      freePages(kMirrorPages + 1u, pfns));
                std::puts("PASS: Phase 15 XMem MEM_MAPPED placed mirror RO-guard arm, VEH write, cooldown, remap check, and teardown disarm");
            } else {
                if (outDetail) *outDetail = "XMem virtual/physical exports missing";
                return kCaseFail;
            }
        }
    }
    return 0;
}

namespace {

pc_compat::test_runner::CaseResult ToCaseResult(int rc, const std::string& detail) {
    using pc_compat::test_runner::CaseResult;
    if (rc == kCasePass) return CaseResult::Pass(detail);
    if (rc == kCaseSkip) return CaseResult::Skip(detail);
    return CaseResult::Fail(detail.empty() ? std::string("assertion failed") : detail);
}

PageDirRunContext MakePageDirCtx(const pc_compat::test_runner::CaseContext& ctx, ID3D12Device* device) {
    PageDirRunContext pd{};
    pd.device = device;
    if (ctx.options) {
        pd.xmemPath = pc_compat::test_runner::Utf8ToWide(ctx.options->xmemPath);
        pd.explicitTarget = ctx.options->explicitCaseSelection;
    }
    pd.requireXmem = ctx.requireXmem;
    pd.requireInPlaceHw = ctx.requireHwOpt;
    return pd;
}

} // namespace

int main(int argc, char** argv) {
    using namespace pc_compat::test_runner;

    test_fixtures::NativeDeviceFixture deviceFixture;
    RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_page_directory_refresh_test";
    cfg.acceptXmemFlag = true;
    cfg.acceptRequireInPlaceHw = true;
    cfg.legacyFlags = {
        {"--writable-buffer-alias-layout", "writable_buffer_alias_layout", nullptr,
         false, false, false, false, "Run writable buffer alias scatter layout checks"},
        {"--writable-buffer-alias-family", "writable_buffer_alias_family", nullptr,
         true, true, false, false, "Run writable physical alias family test"},
        {"--cold-writable-buffer-family", "cold_writable_buffer_family", nullptr,
         true, true, false, false, "Run cold writable alias family publication test"},
        {"--physical-alias-stress", "physical_alias_stress", nullptr,
         true, true, false, false, "Run physical alias A-B-A remap stress test"},
    };
    cfg.beforeRun = [&](const RunOptions&, uint32_t selectedDepsMask, const std::vector<size_t>&) -> CaseResult {
        if ((selectedDepsMask & kDepGpu) != 0u) {
            if (FAILED(deviceFixture.Initialize(D3D_FEATURE_LEVEL_11_0, /*keepDllPinned=*/true))) {
                return CaseResult::Blocked("failed to create D3D12 device");
            }
        }
        return CaseResult::Pass();
    };
    cfg.afterRun = [&](const RunOptions&) -> CaseResult {
        deviceFixture.Reset();
        return CaseResult::Pass();
    };

    const std::vector<CaseSpec> cases = {
        {"writable_buffer_alias_layout", "alias", nullptr, kDepCpu, true, false, false,
         "Writable buffer alias scatter layout and conflicting variants",
         [&](const CaseContext&) {
             return ToCaseResult(CheckWritableBufferAliasLayout(), {});
         }},
        {"writable_buffer_alias_family", "alias", nullptr, kDepGpu | kDepXmem, true, false, false,
         "Writable physical alias family discovery and seed spans",
         [&](const CaseContext& ctx) {
             std::string detail;
             return ToCaseResult(CheckWritableBufferAliasFamily(MakePageDirCtx(ctx, deviceFixture.Device()), false, &detail), detail);
         }},
        {"cold_writable_buffer_family", "alias", nullptr, kDepGpu | kDepXmem, true, false, false,
         "Cold writable alias family publication and stale attach rejection",
         [&](const CaseContext& ctx) {
             std::string detail;
             return ToCaseResult(CheckWritableBufferAliasFamily(MakePageDirCtx(ctx, deviceFixture.Device()), true, &detail), detail);
         }},
        {"physical_alias_stress", "alias", nullptr, kDepGpu | kDepXmem, true, false, false,
         "Physical alias 8 MiB A-B-A remap stress with GPU readback",
         [&](const CaseContext& ctx) {
             std::string detail;
             return ToCaseResult(CheckPhysicalAliasArenaStress(MakePageDirCtx(ctx, deviceFixture.Device()), &detail), detail);
         }},
        {"static_graphics_native_heap", "inplace", nullptr, kDepGpu | kDepXmem, true, false, false,
         "Native static graphics in-place heap import and live reads",
         [&](const CaseContext& ctx) {
             std::string detail;
             return ToCaseResult(CheckStaticGraphicsNativeHeap(MakePageDirCtx(ctx, deviceFixture.Device()), &detail), detail);
         }},
        {"inplace_heap_capability_matrix", "inplace", nullptr, kDepGpu, true, false, false,
         "Three-API in-place heap capability matrix and telemetry",
         [&](const CaseContext& ctx) {
             return ToCaseResult(CheckInPlaceHeapCapabilityMatrix(MakePageDirCtx(ctx, deviceFixture.Device())), {});
         }},
        {"page_directory_hole_and_late_upload", "directory", "page_directory_core_pipeline", kDepGpu, true, false, false,
         "WriteWatch hole traversal, address ranges, journal sync, B-before-A upload & partial-read reject",
         [&](const CaseContext&) {
             return ToCaseResult(CheckPageDirectoryHoleAndLateUpload(deviceFixture.Device()), {});
         }},
        {"page_directory_delta_replay_and_bvh_pin", "directory", "page_directory_core_pipeline", kDepGpu, true, false, false,
         "GPU dword preservation across CPU delta, coalesced replay & pinned BVH sweep survival",
         [&](const CaseContext&) {
             return ToCaseResult(CheckPageDirectoryDeltaReplayAndBvhPin(deviceFixture.Device()), {});
         }},
        {"page_directory_tracker_diff_publish_and_aliases", "readback", "directory,page_directory_core_pipeline", kDepGpu, true, false, false,
         "1024 GPU-written ranges, differential writeback across boundaries, VA aliases & projected canaries",
         [&](const CaseContext&) {
             return ToCaseResult(CheckPageDirectoryTrackerDiffPublishAndAliases(deviceFixture.Device()), {});
         }},
        {"page_directory_xmem_aba_ro_guard_publish", "xmem", "directory,ro_guard,readback,page_directory_core_pipeline", kDepGpu | kDepXmem, true, false, false,
         "XMem A-B-A remap stale readback reject, single-alias RO-guard & batched differential publish",
         [&](const CaseContext& ctx) {
             std::string detail;
             return ToCaseResult(CheckPageDirectoryXmemAbaRoGuardPublish(MakePageDirCtx(ctx, deviceFixture.Device()), &detail), detail);
         }},
        {"page_directory_raw_arena_readback_and_ro_guard", "ro_guard", "directory,readback,page_directory_core_pipeline", kDepGpu, true, false, false,
         "Raw slot-memory delta readback, untracked backoff, private RO-guard & write-combine preservation",
         [&](const CaseContext&) {
             return ToCaseResult(CheckPageDirectoryRawArenaReadbackAndRoGuard(deviceFixture.Device()), {});
         }},
        {"page_directory_concurrency_tail_and_packed_bvh", "directory", "page_directory_core_pipeline", kDepGpu, true, false, false,
         "Concurrent first-touch arena sharing, partial tail reclamation & packed BVH late mapping",
         [&](const CaseContext&) {
             return ToCaseResult(CheckPageDirectoryConcurrencyTailAndPackedBvh(deviceFixture.Device()), {});
         }},
        {"page_directory_dispatch_classification_and_uav_windows", "directory", "page_directory_core_pipeline", kDepGpu, true, false, false,
         "Dispatch classification, bounded UAV windows, lock-free recording hits & upload page leases",
         [&](const CaseContext&) {
             return ToCaseResult(CheckPageDirectoryDispatchClassificationAndUavWindows(deviceFixture.Device()), {});
         }},
        {"page_directory_occ_race_and_retry_exhaustion", "directory", "page_directory_core_pipeline", kDepGpu, true, false, false,
         "OCC pre-mirror race rejection & retry-exhaustion fail-closed semantics",
         [&](const CaseContext&) {
             return ToCaseResult(CheckPageDirectoryOccRaceAndRetryExhaustion(deviceFixture.Device()), {});
         }},
        {"page_directory_xmem_midread_remap_and_unmap", "xmem", "directory,page_directory_core_pipeline", kDepGpu | kDepXmem, true, false, false,
         "Real XMem mid-read PFN remap A-B-A cycle & streaming unmap Active snapshot preservation",
         [&](const CaseContext& ctx) {
             std::string detail;
             return ToCaseResult(CheckPageDirectoryXmemMidreadRemapAndUnmap(MakePageDirCtx(ctx, deviceFixture.Device()), &detail), detail);
         }},
        {"page_directory_arena_pressure", "directory", "page_directory_core_pipeline", kDepGpu, true, false, false,
         "Arena eviction tier preservation and late packed header pressure",
         [&](const CaseContext&) {
             return ToCaseResult(CheckPageDirectoryArenaPressure(deviceFixture.Device()), {});
         }},
        {"page_directory_bvh_pin_builder_span_fault_and_title_perms", "directory", "page_directory_core_pipeline", kDepGpu, true, false, false,
         "Full-extent BVH pinning, oversized builder span, mid-frame fault drain & TitleBuffer perms",
         [&](const CaseContext&) {
             return ToCaseResult(CheckPageDirectoryBvhPinSpanFaultAndTitlePerms(deviceFixture.Device()), {});
         }},
        {"registry_va_mutation_and_budget", "registry", nullptr, kDepGpu, true, false, false,
         "Registry VA mutation callbacks and shared native texture budget",
         [&](const CaseContext&) {
             return ToCaseResult(CheckRegistryVaMutationAndBudget(deviceFixture.Device()), {});
         }},
        {"sw_bvh_tlas_and_va_reuse", "bvh", nullptr, kDepGpu, true, false, false,
         "Phase 6B SW-BVH TLAS upload scan and packed BVH VA reuse",
         [&](const CaseContext&) {
             return ToCaseResult(CheckSwBvhTlasAndVaReuse(deviceFixture.Device()), {});
         }},
        {"configure_lazy_backfill", "directory", nullptr, kDepGpu, true, false, false,
         "Phase 10.5A ConfigureLazy startup TitleBuffer backfill",
         [&](const CaseContext&) {
             return ToCaseResult(CheckConfigureLazyBackfill(deviceFixture.Device()), {});
         }},
        {"readback_sse_differential", "readback", nullptr, kDepGpu, true, false, false,
         "Phase 11A single-pass SSE differential PlacedBufferReadback::Publish",
         [&](const CaseContext&) {
             return ToCaseResult(CheckReadbackSseDifferential(deviceFixture.Device()), {});
         }},
        {"readback_touched_pages_and_guard", "readback", nullptr, kDepGpu, true, false, false,
         "Phase 12A touched-page publish and Phase 13A MEM_PRIVATE RO-guard",
         [&](const CaseContext&) {
             return ToCaseResult(CheckReadbackTouchedPagesAndGuard(deviceFixture.Device()), {});
         }},
        {"phase15_ro_guard_private", "ro_guard", nullptr, kDepCpu, true, false, false,
         "Phase 15 MEM_PRIVATE placed mirror RO-guard arm, VEH, cooldown, disarm",
         [&](const CaseContext&) {
             std::string detail;
             return ToCaseResult(CheckPhase15RoGuardPrivate(&detail), detail);
         }},
        {"phase15_ro_guard_xmem", "ro_guard", nullptr, kDepXmem, true, false, false,
         "Phase 15 XMem MEM_MAPPED placed mirror RO-guard arm, VEH, remap, disarm",
         [&](const CaseContext& ctx) {
             std::string detail;
             return ToCaseResult(CheckPhase15RoGuardXmem(MakePageDirCtx(ctx, deviceFixture.Device()), &detail), detail);
         }},
    };

    return RunSuite(cfg, cases, argc, argv);
}
