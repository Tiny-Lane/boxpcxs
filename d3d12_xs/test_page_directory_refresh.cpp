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

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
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
    if (!explicitPath.empty()) {
        return ::LoadLibraryW(explicitPath.c_str());
    }
    if (HMODULE existing = ::GetModuleHandleW(L"xmem.dll")) {
        return existing;
    }
    std::vector<std::wstring> candidates;
    wchar_t exeBuf[MAX_PATH]{};
    const DWORD exeLen = ::GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (exeLen > 0u && exeLen < MAX_PATH) {
        std::wstring exeDir(exeBuf, exeLen);
        const size_t slash = exeDir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            exeDir.resize(slash + 1u);
            candidates.push_back(exeDir + L"xmem.dll");
            candidates.push_back(exeDir + L"..\\bin\\xmem.dll");
            candidates.push_back(exeDir + L"..\\..\\bin\\xmem.dll");
            candidates.push_back(exeDir + L"..\\..\\xmem\\build\\xmem.dll");
            candidates.push_back(exeDir + L"..\\..\\..\\xmem\\build\\xmem.dll");
        }
    }
    candidates.push_back(L"..\\..\\xmem\\build\\xmem.dll");
    candidates.push_back(L"xmem.dll");
    candidates.push_back(L"..\\bin\\xmem.dll");
    candidates.push_back(L"..\\..\\bin\\xmem.dll");
    candidates.push_back(L"boxpcxs\\bin\\xmem.dll");
    candidates.push_back(L"boxpcxs\\xmem\\build\\xmem.dll");
    for (const auto& candidate : candidates) {
        if (HMODULE mod = ::LoadLibraryW(candidate.c_str())) {
            return mod;
        }
    }
    return nullptr;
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
    SetScarlettInPlaceHeapModeOverride(ScarlettInPlaceHeapMode::ForceOn);
    ScarlettZeroCopyBufferBinding binding;
    const HRESULT opened = TryOpenScarlettInPlaceBuffer(*device, title, desc, &binding,
        nullptr, false, {}, L"static graphics test", true);
    ClearScarlettInPlaceHeapModeOverride();
    if (SUCCEEDED(opened)) {
        CHECK(binding.Resource() && binding.ByteOffsetInResource() == 0);
        CHECK(binding.FailureReason() == ScarlettInPlaceHeapFailureReason::None);
        CHECK(binding.IsCpuReadbackSafe() == !binding.IsWriteCombined());
        const ScarlettInPlaceHeapSource openedSource = binding.Source();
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
        const ULONGLONG start = GetTickCount64();
        while (fence->GetCompletedValue() < 1 && GetTickCount64() - start < 10000) Sleep(1);
        CHECK(fence->GetCompletedValue() == 1 && SUCCEEDED(device->GetDeviceRemovedReason()));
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
        CHECK(binding.FailureReason() != ScarlettInPlaceHeapFailureReason::None);
        std::printf(
            "SKIP: native static graphics heap declined by host (hr=0x%08lX reason=%s openHr=0x%08lX cpuPage=%s wc=%d)\n",
            static_cast<unsigned long>(opened),
            ScarlettInPlaceHeapFailureReasonName(binding.FailureReason()),
            static_cast<unsigned long>(binding.Diagnostics().openHr),
            ScarlettInPlaceHeapCpuPagePropertyName(binding.Diagnostics().cpuPageProperty),
            binding.IsWriteCombined() ? 1 : 0);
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
    struct ModeOverrideGuard {
        ~ModeOverrideGuard() { ClearScarlettInPlaceHeapModeOverride(); }
    } modeGuard;
    struct VirtualAllocGuard {
        void* ptr = nullptr;
        ~VirtualAllocGuard() {
            if (ptr) {
                VirtualFree(ptr, 0, MEM_RELEASE);
            }
        }
    };
    struct HandleGuard {
        HANDLE handle = nullptr;
        ~HandleGuard() {
            if (handle && handle != INVALID_HANDLE_VALUE) {
                CloseHandle(handle);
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

    HandleGuard section;
    section.handle = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u, static_cast<DWORD>(2u * kPage), nullptr);
    CHECK(section.handle != nullptr);
    ViewGuard sectionView;
    sectionView.view = MapViewOfFile(section.handle, FILE_MAP_ALL_ACCESS, 0u, 0u, 2u * kPage);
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
        const ULONGLONG start = GetTickCount64();
        while (fence->GetCompletedValue() < val && GetTickCount64() - start < 10000ull) {
            Sleep(1u);
        }
        return fence->GetCompletedValue() >= val && SUCCEEDED(device->GetDeviceRemovedReason());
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
        SetScarlettInPlaceHeapModeOverride(ScarlettInPlaceHeapMode::Disabled);
        ScarlettInPlaceHeap disabledAddr;
        CHECK(disabledAddr.OpenFromAddress(device, rwSpan.ptr, kPage) == DXGI_ERROR_UNSUPPORTED);
        CHECK(disabledAddr.LastDiagnostics().failureReason == ScarlettInPlaceHeapFailureReason::ModeDisabled);
        CHECK(!disabledAddr.LastDiagnostics().IsHardwareUnsupported());

        ScarlettInPlaceHeap disabledMap;
        CHECK(disabledMap.OpenFromFileMapping(device, section.handle, kPage, sectionView.view) ==
              DXGI_ERROR_UNSUPPORTED);
        CHECK(disabledMap.LastDiagnostics().failureReason == ScarlettInPlaceHeapFailureReason::ModeDisabled);
        CHECK(!disabledMap.LastDiagnostics().IsHardwareUnsupported());
    }
    {
        SetScarlettInPlaceHeapModeOverride(ScarlettInPlaceHeapMode::ForceOn);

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
        HandleGuard reserveSection;
        reserveSection.handle = CreateFileMappingW(
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
            0u, static_cast<DWORD>(2u * kPage), nullptr);
        CHECK(reserveSection.handle != nullptr);
        {
            ScarlettInPlaceHeap secReserveHeap;
            CHECK(secReserveHeap.OpenFromFileMapping(device, reserveSection.handle, kPage, nullptr) ==
                  E_INVALIDARG);
            CHECK(secReserveHeap.LastDiagnostics().failureReason ==
                  ScarlettInPlaceHeapFailureReason::SectionNotCommitted);
        }
        {
            ViewGuard reserveView;
            reserveView.view = MapViewOfFile(reserveSection.handle, FILE_MAP_ALL_ACCESS, 0u, 0u, 2u * kPage);
            CHECK(reserveView.view != nullptr);
            CHECK(VirtualAlloc(reserveView.view, kPage, MEM_COMMIT, PAGE_READWRITE) == reserveView.view);
            ScarlettInPlaceHeap secPartialHeap;
            CHECK(secPartialHeap.OpenFromFileMapping(device, reserveSection.handle, kPage, reserveView.view) ==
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
        CHECK(bridgeBinding.FailureReason() == ScarlettInPlaceHeapFailureReason::UnsupportedResourceDesc);

        const auto rtDesc = makeBufferDesc(kPage, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        CHECK(TryOpenScarlettInPlaceBuffer(*device, rwSpan.ptr, rtDesc, &bridgeBinding) == DXGI_ERROR_UNSUPPORTED);
        CHECK(bridgeBinding.FailureReason() == ScarlettInPlaceHeapFailureReason::UnsupportedResourceFlags);

        const auto uavDesc = makeBufferDesc(kPage, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        CHECK(TryOpenScarlettInPlaceBuffer(
                  *device, rwSpan.ptr, uavDesc, &bridgeBinding, nullptr, false, {}, nullptr, true) ==
              DXGI_ERROR_UNSUPPORTED);
        CHECK(bridgeBinding.FailureReason() == ScarlettInPlaceHeapFailureReason::StaticGraphicsPolicyRejected);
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
    SetScarlettInPlaceHeapModeOverride(ScarlettInPlaceHeapMode::Auto);
    {
        ScarlettZeroCopyBufferBinding addrBinding;
        const auto fullDesc = makeBufferDesc(2u * kPage);
        const auto beforeLive = ScarlettInPlaceHeapTelemetry::Instance().Snapshot();
        const HRESULT addrHr = TryOpenScarlettInPlaceBuffer(
            *device, rwSpan.ptr, fullDesc, &addrBinding, nullptr, false, {}, L"inplace addr test", false);
        if (caps.SupportsAddressZeroCopy()) {
            CHECK(SUCCEEDED(addrHr));
            CHECK(addrBinding.Resource() != nullptr && addrBinding.ByteOffsetInResource() == 0u);
            CHECK(addrBinding.FailureReason() == ScarlettInPlaceHeapFailureReason::None);
            const ScarlettInPlaceHeapSource expectedSource = caps.address1.supported
                ? ScarlettInPlaceHeapSource::Address1
                : ScarlettInPlaceHeapSource::Address;
            CHECK(addrBinding.Source() == expectedSource);
            CHECK(addrBinding.IsCpuReadbackSafe() == !addrBinding.IsWriteCombined());
            CHECK(!addrBinding.HasUav());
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
                ScarlettInPlaceHeapSourceName(addrBinding.Source()),
                ScarlettInPlaceHeapCpuPagePropertyName(addrBinding.Diagnostics().cpuPageProperty),
                addrBinding.IsWriteCombined() ? 1 : 0,
                addrBinding.IsCpuReadbackSafe() ? 1 : 0);
            addrBinding.Reset();
            CHECK(ScarlettInPlaceHeapTelemetry::Instance().Snapshot().inPlaceHeapLiveCount ==
                  beforeLive.inPlaceHeapLiveCount);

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
                CHECK(SUCCEEDED(uavHr) && uavBinding.HasUav() && SUCCEEDED(uavBinding.Diagnostics().uavHr));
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
                CHECK(uavBinding.FailureReason() == ScarlettInPlaceHeapFailureReason::PlacedBufferUavUnsupported);
                CHECK(uavBinding.IsUnsupportedHardware() && FAILED(uavBinding.Diagnostics().uavHr));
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
                CHECK(rbBinding.FailureReason() ==
                      ScarlettInPlaceHeapFailureReason::CpuReadbackUnsafeWriteCombined);
                CHECK(rbBinding.IsWriteCombined() && !rbBinding.IsCpuReadbackSafe());
                std::puts("PASS: WC in-place address heap rejected when CPU readback safety is required");
            } else {
                CHECK(SUCCEEDED(rbHr) && rbBinding.IsCpuReadbackSafe() && !rbBinding.IsWriteCombined());
                std::puts("PASS: readback-safe in-place address heap succeeded");
            }
        } else {
            CHECK(addrHr == DXGI_ERROR_UNSUPPORTED);
            CHECK(addrBinding.IsUnsupportedHardware());
            CHECK(addrBinding.FailureReason() == ScarlettInPlaceHeapFailureReason::HardwareUnsupported ||
                  addrBinding.FailureReason() == ScarlettInPlaceHeapFailureReason::InterfaceUnavailable);
            std::printf(
                "SKIP: in-place address heap unsupported by host (reason=%s openHr=0x%08lX)\n",
                ScarlettInPlaceHeapFailureReasonName(addrBinding.FailureReason()),
                static_cast<unsigned long>(addrBinding.Diagnostics().openHr));
            CHECK(!requireHw);
        }
    }

    {
        ScarlettZeroCopyBufferBinding mapBinding;
        const auto mapDesc = makeBufferDesc(kPage);
        const HRESULT mapHr = TryOpenScarlettInPlaceBuffer(
            *device, sectionView.view, mapDesc, &mapBinding, section.handle, false, {}, L"inplace map test", false);
        if (caps.supportsOpenFromFileMapping) {
            CHECK(SUCCEEDED(mapHr));
            CHECK(mapBinding.Resource() != nullptr && mapBinding.Source() == ScarlettInPlaceHeapSource::FileMapping);
            CHECK(mapBinding.FailureReason() == ScarlettInPlaceHeapFailureReason::None);
            CHECK(mapBinding.IsCpuReadbackSafe() == !mapBinding.IsWriteCombined());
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
                mapBinding.IsWriteCombined() ? 1 : 0,
                mapBinding.IsCpuReadbackSafe() ? 1 : 0);
            mapBinding.Reset();

            ScarlettZeroCopyBufferBinding mapUavBinding;
            const auto mapUavDesc = makeBufferDesc(kPage, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            const HRESULT mapUavHr = TryOpenScarlettInPlaceBuffer(
                *device, sectionView.view, mapUavDesc, &mapUavBinding, section.handle, false, {},
                L"inplace map uav", false);
            if (caps.fileMapping.placedBufferUavSupported) {
                CHECK(SUCCEEDED(mapUavHr) && mapUavBinding.HasUav() && SUCCEEDED(mapUavBinding.Diagnostics().uavHr));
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
                CHECK(mapUavBinding.FailureReason() == ScarlettInPlaceHeapFailureReason::PlacedBufferUavUnsupported);
                CHECK(mapUavBinding.IsUnsupportedHardware() && FAILED(mapUavBinding.Diagnostics().uavHr));
                std::printf(
                    "SKIP: in-place file-mapping L0 UAV unsupported by host (uavHr=0x%08lX)\n",
                    static_cast<unsigned long>(mapUavBinding.Diagnostics().uavHr));
            }

            ScarlettZeroCopyBufferBinding mapRbBinding;
            const HRESULT mapRbHr = TryOpenScarlettInPlaceBuffer(
                *device, sectionView.view, mapDesc, &mapRbBinding, section.handle, true, {},
                L"inplace map rb", false);
            if (caps.fileMappingHeapIsWriteCombined) {
                CHECK(mapRbHr == DXGI_ERROR_UNSUPPORTED);
                CHECK(mapRbBinding.FailureReason() ==
                      ScarlettInPlaceHeapFailureReason::CpuReadbackUnsafeWriteCombined);
                std::puts("PASS: WC in-place file-mapping heap rejected when CPU readback safety is required");
            } else {
                CHECK(SUCCEEDED(mapRbHr) && mapRbBinding.IsCpuReadbackSafe() && !mapRbBinding.IsWriteCombined());
                std::puts("PASS: readback-safe in-place file-mapping heap succeeded");
            }
        } else {
            CHECK(mapHr == DXGI_ERROR_UNSUPPORTED);
            CHECK(mapBinding.IsUnsupportedHardware());
            CHECK(mapBinding.FailureReason() == ScarlettInPlaceHeapFailureReason::HardwareUnsupported ||
                  mapBinding.FailureReason() == ScarlettInPlaceHeapFailureReason::InterfaceUnavailable);
            std::printf(
                "SKIP: in-place file-mapping heap unsupported by host (reason=%s openHr=0x%08lX)\n",
                ScarlettInPlaceHeapFailureReasonName(mapBinding.FailureReason()),
                static_cast<unsigned long>(mapBinding.Diagnostics().openHr));
            CHECK(!requireHw);
        }
    }

    {
        VirtualAllocGuard shmPage;
        shmPage.ptr = VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(shmPage.ptr != nullptr);
        const auto beforeShm = ScarlettInPlaceHeapTelemetry::Instance().Snapshot();
        {
            ScarlettGpuSharedMemory shm;
            CHECK(SUCCEEDED(shm.Open(device, shmPage.ptr)));
            const auto& diagnostics = shm.LastNativeDiagnostics();
            if (!shm.IsCpuFallback()) {
                CHECK(diagnostics.Succeeded());
                CHECK(diagnostics.cpuReadbackSafe == !diagnostics.heapIsWriteCombined);
                std::printf(
                    "PASS: ScarlettGpuSharedMemory opened native heap (cpuPage=%s wc=%d readbackSafe=%d)\n",
                    ScarlettInPlaceHeapCpuPagePropertyName(diagnostics.cpuPageProperty),
                    diagnostics.heapIsWriteCombined ? 1 : 0,
                    diagnostics.cpuReadbackSafe ? 1 : 0);
            } else {
                CHECK(FAILED(diagnostics.hr) &&
                      diagnostics.failureReason != ScarlettInPlaceHeapFailureReason::None);
                std::printf(
                    "SKIP: ScarlettGpuSharedMemory fell back to CPU (hr=0x%08lX reason=%s)\n",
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
        return SUCCEEDED(directory.Initialize(device, {}, nullptr, nullptr, config)) &&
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
            CHECK(directory.MapPage(first + slot));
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

        CHECK(directory.MapPage(first + 1ull));
        CHECK(directory.PrepareSubmissionUpload(type, upload) == S_OK);
        CHECK(submitAndWait(upload.list.Get()));
        CHECK(!directory.UnmapArenaPage(first + 1ull));
        memory.bytes[2u * pageBytes] = 0x7eu;
        CHECK(directory.RefreshArenaPages(first + 2ull, first + 3ull, 11ull) == 1u);
        CHECK(directory.MapPage(first + 5ull)); // First upload is still pending.
        CHECK(directory.PrepareForDispatch(makeRequest(12ull)).ready);
        CHECK(directory.SnapshotStats().arenaPageCount == 6u);
        CHECK(directory.MapPage(first + 6ull));

        PageDirectoryEntry entry{};
        CHECK(!directory.LookupPageEntry(first + 3ull, entry));
        for (const uint64_t slot : {0ull, 1ull, 2ull, 4ull, 5ull, 6ull}) {
            CHECK(directory.LookupPageEntry(first + slot, entry));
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
        CHECK(directory.MapPage(first));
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
        CHECK(!directory.LookupPageEntry(first, entry));
        CHECK(directory.LookupPageEntry(first + 1ull, entry));
        CHECK(directory.LookupPageEntry(first + 2ull, entry));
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
    CHECK(SUCCEEDED(dir.Initialize(device, {}, {}, nullptr, config)));
    std::unordered_set<uint64_t> refs;
    for (const auto va : {vaA, vaB}) {
        for (ULONG_PTR i = 0; i < pages; ++i) {
            const UINT64 index = va / page + i;
            CHECK(dir.MapPage(index));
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
        const auto start = GetTickCount64();
        while (fence->GetCompletedValue() < fenceValue && GetTickCount64() - start < 10000) Sleep(1);
        return fence->GetCompletedValue() == fenceValue && SUCCEEDED(device->GetDeviceRemovedReason());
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
                if (!native || !dir.LookupPageEntry(index, entry)) return false;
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
        CHECK(arena && dir.LookupPageEntry(pageA, entry));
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
    for (ULONG_PTR i = 0; i < pages; ++i) CHECK(dir.UnmapArenaPage(vaA / page + i));
    CHECK(dir.SnapshotStats().arenaMirrorCommittedBytes == bytes);
    for (ULONG_PTR i = 0; i < pages; ++i) CHECK(dir.UnmapArenaPage(vaB / page + i));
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

static int CheckPageDirectoryCorePipeline(const PageDirRunContext& ctx) {
    ID3D12Device* const devicePtr = ctx.device;
    ComPtr<ID3D12Device> device(devicePtr);
    constexpr size_t pageBytes = ScarlettTranslatedPageDirectory::kPageBytes;

    // Reserve a real title-range WriteWatch allocation with an unmapped hole.
    Allocation memory;
    for (uintptr_t va = 0x1800000000ull; va < 0x1a00000000ull && !memory.ptr; va += 0x1000000ull) {
        memory.ptr = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(va), 4 * pageBytes,
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
    }
    CHECK(memory.ptr);
    CHECK(VirtualFree(memory.ptr + pageBytes, pageBytes, MEM_DECOMMIT));
    memory.ptr[0] = 1;
    memory.ptr[2 * pageBytes] = 2;
    memory.ptr[3 * pageBytes] = 3;
    const uint64_t address = reinterpret_cast<uint64_t>(memory.ptr);
    const uint64_t first = address / pageBytes;

    ScarlettWriteWatchJournal journal(true);
    ScarlettTranslatedPageDirectory directory;
    ScarlettTranslatedPageDirectory::Config config{};
    config.arenaBytes = 4 * pageBytes;
    config.maxArenaPages = 4;
    config.defaultViewWindowBytes = 4 * pageBytes;
    auto ranges = std::make_shared<ScarlettAddressRangeTable>();
    auto registry = ScarlettResourceAddressRegistry::Create();
    CHECK(registry);
    CHECK(SUCCEEDED(directory.Initialize(device.Get(), registry, ranges, &journal, config)));

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hd.NumDescriptors = 16;
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.GetAddressOf()))));
    ScarlettTranslatedPageDirectory::HeapRunAllocation run{};
    run.visibleHeap = heap.Get();
    run.cpuStart = heap->GetCPUDescriptorHandleForHeapStart();
    run.descriptorIncrement = device->GetDescriptorHandleIncrementSize(hd.Type);
    run.slotCount = hd.NumDescriptors;
    CHECK(SUCCEEDED(directory.RegisterHeapRun(run)));

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        allocator.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))));
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    ScarlettTranslatedPageDirectory::DispatchPrepareRequest req{};
    req.cmdList = list.Get();
    req.visibleHeap = heap.Get();
    req.frameIndex = 1;
    req.rootAddresses = &address;
    req.rootAddressCount = 1;
    req.isBuilder = true;
    CHECK(directory.PrepareForDispatch(req).ready);
    PageDirectoryEntry entries[4]{};
    CHECK(directory.LookupPageEntry(first, entries[0]));
    CHECK(!directory.LookupPageEntry(first + 1, entries[1]));
    // Heuristic windows must not consume unrelated readable pages after a hole.
    CHECK(!directory.LookupPageEntry(first + 2, entries[2]));
    CHECK(!directory.LookupPageEntry(first + 3, entries[3]));
    HANDLE pool = nullptr;
    CHECK(SUCCEEDED(ranges->Register(address + 2 * pageBytes, 2, &pool)));
    HANDLE duplicate = nullptr, overlap = nullptr;
    CHECK(SUCCEEDED(ranges->Register(address + 2 * pageBytes, 2, &duplicate)));
    CHECK(SUCCEEDED(ranges->Register(address + pageBytes, 2, &overlap)));
    CHECK(pool && duplicate && overlap && pool != duplicate && pool != overlap);
    CHECK(ranges->Contains(address + pageBytes, 3 * pageBytes));
    CHECK(SUCCEEDED(ranges->Unregister(duplicate)));
    CHECK(ranges->Unregister(duplicate) == E_INVALIDARG);
    CHECK(SUCCEEDED(ranges->Unregister(overlap)));
    CHECK(!ranges->Contains(address + pageBytes));
    CHECK(ranges->Contains(address + 2 * pageBytes, 2 * pageBytes));
    CHECK(ranges->SnapshotStats().registeredRanges == 1);
    // A traversal-only dispatch may name an address through constants and
    // have no root descriptors. This must bypass the steady-state fast path.
    const uint64_t traversalAddress = address + 2 * pageBytes + 256;
    const uint32_t constants[]{static_cast<uint32_t>(traversalAddress),
        static_cast<uint32_t>(traversalAddress >> 32)};
    req.isBuilder = false;
    req.rootAddresses = nullptr;
    req.rootAddressCount = 0;
    req.rootConstants = constants;
    req.rootConstantCount = 2;
    CHECK(directory.PrepareForDispatch(req).ready);
    CHECK(directory.LookupPageEntry(first + 2, entries[2]));
    CHECK(!directory.LookupPageEntry(first + 3, entries[3]));
    req.isBuilder = true;
    req.rootAddresses = &address;
    req.rootAddressCount = 1;
    req.rootConstants = nullptr;
    req.rootConstantCount = 0;
    CHECK(directory.PrepareForDispatch(req).ready);
    CHECK(directory.LookupPageEntry(first + 3, entries[3]));
    CHECK(directory.SnapshotStats().arenaPageCount == 3);
    CHECK(SUCCEEDED(directory.RecordSync(list.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, nullptr, &state)));

    // A second consumer publishes a write in the same frame as the initial
    // upload, and again after the next frame's journal sample.
    std::vector<ScarlettWriteWatchJournal::DirtyRange> dirty;
    uint64_t observed = 0;
    for (uint64_t frame : {1ull, 2ull}) {
        req.frameIndex = frame;
        CHECK(directory.PrepareForDispatch(req).ready);
        CHECK(SUCCEEDED(directory.RecordSync(list.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, nullptr, &state)));
        const auto before = directory.SnapshotStats();
        memory.ptr[2 * pageBytes + 4096] = static_cast<uint8_t>(0x50u + frame);
        CHECK(journal.QueryDirtySubPages(memory.ptr + 2 * pageBytes, pageBytes,
            journal.CurrentEpoch(), dirty, observed));
        CHECK(!dirty.empty());
        CHECK(directory.PrepareForDispatch(req).ready);
        CHECK(SUCCEEDED(directory.RecordSync(list.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, nullptr, &state)));
        const auto after = directory.SnapshotStats();
        CHECK(after.arenaDwordsMerged > before.arenaDwordsMerged);
        CHECK(after.arenaPageUploads > before.arenaPageUploads);
    }

    // Submit the real recorded copies and verify the four directory entries.
    D3D12_HEAP_PROPERTIES readHeap{};
    readHeap.Type = D3D12_HEAP_TYPE_READBACK;
    readHeap.CreationNodeMask = readHeap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = sizeof(entries);
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    CHECK(SUCCEEDED(device->CreateCommittedResource(&readHeap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.GetAddressOf()))));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = directory.DirectoryGpuResource();
    barrier.Transition.StateBefore = state;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(readback.Get(), 0, barrier.Transition.pResource, first * sizeof(PageDirectoryEntry), sizeof(entries));
    CHECK(SUCCEEDED(list->Close()));
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
    ID3D12CommandList* submitted[]{list.Get()};
    queue->ExecuteCommandLists(1, submitted);
    CHECK(SUCCEEDED(queue->Signal(fence.Get(), 1)));
    const ULONGLONG start = GetTickCount64();
    while (fence->GetCompletedValue() < 1 && GetTickCount64() - start < 10000) Sleep(1);
    CHECK(fence->GetCompletedValue() == 1 && SUCCEEDED(device->GetDeviceRemovedReason()));
    void* ptr = nullptr;
    CHECK(SUCCEEDED(readback->Map(0, nullptr, &ptr)) && ptr);
    const bool equal = std::memcmp(ptr, entries, sizeof(entries)) == 0;
    const D3D12_RANGE noWrite{0, 0};
    readback->Unmap(0, &noWrite);
    CHECK(equal);
    {
        // The missing page has never been published. Prepare it while recording
        // A, then use the production submission prologue to execute B first.
        CHECK(VirtualAlloc(memory.ptr + pageBytes, pageBytes, MEM_COMMIT, PAGE_READWRITE));
        memory.ptr[pageBytes] = 0x7c;
        CHECK(SUCCEEDED(allocator->Reset()));
        CHECK(SUCCEEDED(list->Reset(allocator.Get(), nullptr)));
        state = D3D12_RESOURCE_STATE_COMMON;
        const uint64_t newAddress = address + pageBytes;
        req.frameIndex = 3;
        req.isBuilder = false;
        req.rootAddresses = &newAddress;
        CHECK(directory.PrepareForDispatch(req).ready);
        PageDirectoryEntry expected{};
        CHECK(directory.LookupPageEntry(first + 1, expected));
        CHECK(SUCCEEDED(list->Close()));

        ComPtr<ID3D12CommandAllocator> allocatorB;
        ComPtr<ID3D12GraphicsCommandList> listB;
        CHECK(SUCCEEDED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(allocatorB.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommandList(0, qd.Type, allocatorB.Get(), nullptr,
            IID_PPV_ARGS(listB.GetAddressOf()))));
        D3D12_RESOURCE_STATES stateB = D3D12_RESOURCE_STATE_COMMON;
        req.cmdList = listB.Get();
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
        memory.ptr[pageBytes] = 0x7d;
        CHECK(journal.QueryDirtySubPages(memory.ptr + pageBytes, pageBytes,
            journal.CurrentEpoch(), dirty, observed));
        CHECK(directory.PrepareForDispatch(req).ready);
        CHECK(directory.SnapshotStats().arenaDwordsMerged > pendingAfter.arenaDwordsMerged);
        barrier.Transition.StateBefore = stateB;
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(readback.Get(), 0, barrier.Transition.pResource,
            (first + 1) * sizeof(PageDirectoryEntry), sizeof(PageDirectoryEntry));
        auto arena = PageDirectoryTestAccess::ArenaResource(directory, first + 1);
        CHECK(arena);
        // No intervening journal sample: the streaming write arrives after
        // recording B, but before its upload prologue is prepared.
        memory.ptr[pageBytes] = 0x9e;
        barrier.Transition.pResource = arena.Get();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(readback.Get(), sizeof(PageDirectoryEntry),
            arena.Get(), expected.byteOffsetInCopy, sizeof(uint32_t));
        CHECK(SUCCEEDED(listB->Close()));
        auto submitWait = [&](ID3D12CommandList* cmd, UINT64 value) {
            queue->ExecuteCommandLists(1, &cmd);
            if (FAILED(queue->Signal(fence.Get(), value))) return false;
            const auto begin = GetTickCount64();
            while (fence->GetCompletedValue() < value && GetTickCount64() - begin < 10000) Sleep(1);
            return fence->GetCompletedValue() == value && SUCCEEDED(device->GetDeviceRemovedReason());
        };
        auto readEntry = [&](PageDirectoryEntry& entry) {
            void* data = nullptr;
            if (FAILED(readback->Map(0, nullptr, &data)) || !data) return false;
            std::memcpy(&entry, data, sizeof(entry));
            readback->Unmap(0, &noWrite);
            return true;
        };
        PageDirectoryEntry beforeUpload{}, afterUpload{};
        ScarlettTranslatedPageDirectory::SubmissionUpload upload;
        // A first publication may not expose a partially refreshed snapshot.
        // Protect one CPU subpage after recording, then restore it and retry.
        DWORD oldProtection = 0;
        CHECK(VirtualProtect(memory.ptr + pageBytes + 4096, 4096, PAGE_NOACCESS, &oldProtection));
        const auto beforeFailedSubmit = directory.SnapshotStats();
        CHECK(directory.PrepareSubmissionUpload(qd.Type, upload) == HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY));
        CHECK(!upload.list && !upload.allocator);
        CHECK(directory.SnapshotStats().arenaPageUploads == beforeFailedSubmit.arenaPageUploads);
        CHECK(directory.SnapshotStats().arenaSubmitRefreshFailures > beforeFailedSubmit.arenaSubmitRefreshFailures);
        // An unrelated submission must not publish or fail on that incomplete
        // page. It stays pending and inaccessible until its own complete read.
        const std::unordered_set<uint64_t> unrelated{first};
        const std::unordered_set<uint64_t> required{first + 1};
        CHECK(directory.PrepareSubmissionUpload(qd.Type, upload, &unrelated) == S_OK && upload.list);
        PageDirectoryEntry hidden{};
        CHECK(!directory.LookupPageEntry(first + 1, hidden));
        CHECK(directory.SnapshotStats().arenaPageUploads == beforeFailedSubmit.arenaPageUploads);
        ComPtr<ID3D12Fence> deferredFence;
        CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(deferredFence.GetAddressOf()))));
        ID3D12CommandList* deferred[]{upload.list.Get()};
        queue->ExecuteCommandLists(1, deferred);
        CHECK(SUCCEEDED(queue->Signal(deferredFence.Get(), 1)));
        const auto deferredStart = GetTickCount64();
        while (deferredFence->GetCompletedValue() < 1 && GetTickCount64() - deferredStart < 10000) Sleep(1);
        CHECK(deferredFence->GetCompletedValue() == 1);
        CHECK(directory.PrepareSubmissionUpload(qd.Type, upload, &required) == HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY));
        CHECK(!upload.list);
        const auto failedCount = directory.SnapshotStats().arenaSubmitRefreshFailures;
        CHECK(VirtualProtect(memory.ptr + pageBytes + 4096, 4096, oldProtection, &oldProtection));
        std::puts("PASS: pinned fresh BVH page rejects partial initial reads; unrelated incomplete page deferred");
        const auto beforeRetry = directory.SnapshotStats();
        CHECK(directory.PrepareSubmissionUpload(qd.Type, upload) == S_OK && upload.list);
        const auto afterRetry = directory.SnapshotStats();
        CHECK(afterRetry.arenaRefreshPiecesRead == beforeRetry.arenaRefreshPiecesRead + 16u);
        CHECK(afterRetry.arenaRefreshInitialPiecesRead == beforeRetry.arenaRefreshInitialPiecesRead + 16u);
        CHECK(afterRetry.arenaRefreshReadCalls == beforeRetry.arenaRefreshReadCalls + 1u);
        CHECK(afterRetry.arenaSubmitInitialRefreshPages == beforeRetry.arenaSubmitInitialRefreshPages + 1u);
        // A late upload and its consumer share one native submission, with
        // no implicit state decay between the two lists.
        ID3D12CommandList* lateUploadAndConsumer[]{upload.list.Get(), listB.Get()};
        queue->ExecuteCommandLists(static_cast<UINT>(std::size(lateUploadAndConsumer)), lateUploadAndConsumer);
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), 3)));
        const auto combinedStart = GetTickCount64();
        while (fence->GetCompletedValue() < 3 && GetTickCount64() - combinedStart < 10000) Sleep(1);
        CHECK(fence->GetCompletedValue() == 3 && SUCCEEDED(device->GetDeviceRemovedReason()));
        CHECK(readEntry(beforeUpload));
        CHECK(directory.SnapshotStats().arenaSubmitRefreshPages > 0u);
        CHECK(directory.SnapshotStats().arenaSubmitRefreshFailures == failedCount);
        void* arenaData = nullptr;
        CHECK(SUCCEEDED(readback->Map(0, nullptr, &arenaData)) && arenaData);
        uint32_t lateWord = 0;
        std::memcpy(&lateWord, static_cast<uint8_t*>(arenaData) + sizeof(PageDirectoryEntry), sizeof(lateWord));
        readback->Unmap(0, &noWrite);
        CHECK(lateWord == 0x9eu);
        std::printf("PASS: late streaming write reached GPU before consumer: %08X\n", lateWord);
        CHECK(directory.PrepareSubmissionUpload(qd.Type, upload) == S_FALSE && !upload.list);
        CHECK(submitWait(list.Get(), 4));
        CHECK(submitWait(listB.Get(), 5));
        CHECK(readEntry(afterUpload));
        CHECK(std::memcmp(&afterUpload, &expected, sizeof(expected)) == 0);
        const bool stale = std::memcmp(&beforeUpload, &expected, sizeof(expected)) != 0;
        std::printf("Submission order diagnostic: expected=%08X/%08X B-before-A=%08X/%08X B-after-A=%08X/%08X stale=%u\n",
            expected.copyIndexAndFlags, expected.byteOffsetInCopy,
            beforeUpload.copyIndexAndFlags, beforeUpload.byteOffsetInCopy,
            afterUpload.copyIndexAndFlags, afterUpload.byteOffsetInCopy, stale ? 1u : 0u);
        CHECK(!stale);
        // Unreadable CPU pages must not trigger sixteen failed reads per
        // dispatch indefinitely. A failed page remains retryable.
        CHECK(VirtualFree(memory.ptr + pageBytes, pageBytes, MEM_DECOMMIT));
        const auto failBefore = directory.SnapshotStats();
        (void)directory.RefreshArenaPages(first + 1, first + 2, 4);
        const auto failOnce = directory.SnapshotStats();
        CHECK(failOnce.arenaRefreshReadFailures > failBefore.arenaRefreshReadFailures);
        (void)directory.RefreshArenaPages(first + 1, first + 2, 4);
        const auto failTwice = directory.SnapshotStats();
        CHECK(failTwice.arenaReadRetrySuppressed == failOnce.arenaReadRetrySuppressed + 1);
        CHECK(failTwice.arenaRefreshReadFailures == failOnce.arenaRefreshReadFailures);
        CHECK(VirtualAlloc(memory.ptr + pageBytes, pageBytes, MEM_COMMIT, PAGE_READWRITE));
        memory.ptr[pageBytes] = 0x61;
        (void)directory.RefreshArenaPages(first + 1, first + 2, 5);
        CHECK(directory.SnapshotStats().arenaDwordsMerged > failTwice.arenaDwordsMerged);
        std::puts("PASS: failed page read is throttled and recovers on recommit");

        // A GPU-owned BVH output remains live even if its CPU alias becomes
        // inaccessible. Exercise the rotating automatic reclamation path.
        CHECK(directory.PrepareSubmissionUpload(qd.Type, upload) == S_OK);
        CHECK(submitWait(upload.list.Get(), 6));

        // GPU changes a dword in the arena; CPU subsequently changes an
        // adjacent dword in its stale mirror. The differential prologue
        // must not restore the GPU-written dword from the CPU snapshot.
        D3D12_HEAP_PROPERTIES uploadHeap{};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        uploadHeap.CreationNodeMask = uploadHeap.VisibleNodeMask = 1;
        ComPtr<ID3D12Resource> gpuWriteSource;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(gpuWriteSource.GetAddressOf()))));
        void* sourceData = nullptr;
        CHECK(SUCCEEDED(gpuWriteSource->Map(0, &noWrite, &sourceData)) && sourceData);
        const uint32_t gpuWord = 0xdeadbeefu;
        std::memcpy(sourceData, &gpuWord, sizeof(gpuWord));
        gpuWriteSource->Unmap(0, nullptr);
        CHECK(SUCCEEDED(allocatorB->Reset()));
        CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
        barrier.Transition.pResource = arena.Get();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(arena.Get(), expected.byteOffsetInCopy + 4, gpuWriteSource.Get(), 0, 4);
        CHECK(SUCCEEDED(listB->Close()));
        CHECK(submitWait(listB.Get(), 7));

        memory.ptr[pageBytes] = 0x32;
        (void)directory.RefreshArenaPages(first + 1, first + 2, 6);
        // A second CPU write arrives after recording the first delta.
        memory.ptr[pageBytes + 8] = 0x44;
        CHECK(directory.PrepareSubmissionUpload(qd.Type, upload) == S_OK);
        CHECK(submitWait(upload.list.Get(), 8));
        CHECK(SUCCEEDED(allocatorB->Reset()));
        CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(readback.Get(), 0, arena.Get(), expected.byteOffsetInCopy, 12);
        CHECK(SUCCEEDED(listB->Close()));
        CHECK(submitWait(listB.Get(), 9));
        uint32_t words[3]{};
        void* mixedData = nullptr;
        CHECK(SUCCEEDED(readback->Map(0, nullptr, &mixedData)) && mixedData);
        std::memcpy(words, mixedData, sizeof(words));
        readback->Unmap(0, &noWrite);
        CHECK(words[0] == 0x32u && words[1] == gpuWord && words[2] == 0x44u);
        std::printf("PASS: CPU delta and late write preserve GPU-owned dword: %08X/%08X/%08X\n", words[0], words[1], words[2]);

        // Record a reference while the page is clean, then write after recording.
        // Submission must not take the no-dirty-work fast path.
        ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> recordingRefs;
        req.recordingReferences = std::addressof(recordingRefs);
        req.rootAddresses = &newAddress;
        CHECK(directory.PrepareForDispatch(req).ready);
        CHECK(recordingRefs && recordingRefs->pages.contains(first + 1));
        const auto beforeRepeatPrepare = directory.SnapshotStats();
        for (unsigned i = 0; i < 32; ++i) {
            CHECK(directory.PrepareForDispatch(req).ready);
        }
        const auto afterRepeatPrepare = directory.SnapshotStats();
        CHECK(afterRepeatPrepare.arenaRecordingWindowHits >= beforeRepeatPrepare.arenaRecordingWindowHits + 32u);
        CHECK(afterRepeatPrepare.arenaRecordingWindowPagesAvoided >= beforeRepeatPrepare.arenaRecordingWindowPagesAvoided + 32u);
        CHECK(afterRepeatPrepare.arenaRefreshReadCalls == beforeRepeatPrepare.arenaRefreshReadCalls);
        // Verify the single-recording submit path uses the pinned-page map
        // directly, including late CPU writes, without a temporary union.
        ScarlettTranslatedPageDirectory::RecordingReferences* recordedLists[]{recordingRefs.Get()};
        CHECK(!directory.UnmapArenaPage(first + 1));
        // A fence batch holds the same object after a recording is reset.
        ComPtr<IUnknown> fenceHold = recordingRefs;
        CHECK(directory.PrepareSubmissionUpload(qd.Type, upload, nullptr, recordedLists) == S_FALSE);
        const auto beforeLateSubmitWrite = directory.SnapshotStats();
        memory.ptr[pageBytes + 8] = 0x55;
        memory.ptr[pageBytes + 4096] = 0x66;
        // Adjacent dirty subpages must use one read, without rescanning
        // the remaining clean pieces or overwriting GPU-owned DWORDs.
        CHECK(directory.PrepareSubmissionUpload(qd.Type, upload, nullptr, recordedLists) == S_OK);
        const auto afterLateSubmitWrite = directory.SnapshotStats();
        CHECK(afterLateSubmitWrite.arenaRefreshPiecesRead == beforeLateSubmitWrite.arenaRefreshPiecesRead + 2u);
        CHECK(afterLateSubmitWrite.arenaRefreshReadCalls == beforeLateSubmitWrite.arenaRefreshReadCalls + 1u);
        CHECK(afterLateSubmitWrite.arenaReadCallsCoalesced == beforeLateSubmitWrite.arenaReadCallsCoalesced + 1u);
        CHECK(afterLateSubmitWrite.arenaSubmitJournalQuerySuccesses == beforeLateSubmitWrite.arenaSubmitJournalQuerySuccesses + 1u);
        CHECK(afterLateSubmitWrite.arenaSubmitJournalQueryFailures == beforeLateSubmitWrite.arenaSubmitJournalQueryFailures);
        CHECK(submitWait(upload.list.Get(), 10));
        CHECK(submitWait(listB.Get(), 11));
        CHECK(SUCCEEDED(readback->Map(0, nullptr, &mixedData)) && mixedData);
        std::memcpy(words, mixedData, sizeof(words));
        readback->Unmap(0, &noWrite);
        CHECK(words[0] == 0x32u && words[1] == gpuWord && words[2] == 0x55u);
        const auto beforeCleanReplay = directory.SnapshotStats();
        CHECK(directory.PrepareSubmissionUpload(qd.Type, upload, nullptr, recordedLists) == S_FALSE);
        const auto afterCleanReplay = directory.SnapshotStats();
        CHECK(afterCleanReplay.arenaRefreshInitialPiecesRead == beforeCleanReplay.arenaRefreshInitialPiecesRead);
        CHECK(afterCleanReplay.arenaSubmitInitialRefreshPages == beforeCleanReplay.arenaSubmitInitialRefreshPages);
        CHECK(afterCleanReplay.arenaRefreshReadCalls == beforeCleanReplay.arenaRefreshReadCalls);
        CHECK(afterCleanReplay.arenaRefreshPiecesRead == beforeCleanReplay.arenaRefreshPiecesRead);
        CHECK(afterCleanReplay.arenaSubmitJournalQuerySuccesses == beforeCleanReplay.arenaSubmitJournalQuerySuccesses + 1u);
        CHECK(afterCleanReplay.arenaSubmitJournalCleanPages == beforeCleanReplay.arenaSubmitJournalCleanPages + 1u);
        req.recordingReferences = nullptr;
        recordingRefs.Reset();
        CHECK(!directory.UnmapArenaPage(first + 1));
        fenceHold.Reset();
        std::puts("PASS: repeated recording windows reused; late CPU delta survives GPU submission and replay; recording and retirement references prevent reuse");

        ScarlettTranslatedPageDirectory::BvhBuildCompletionTicket ticket{};
        req.frameIndex = 6;
        req.writtenAddresses = &newAddress;
        req.writtenAddressCount = 1;
        req.bvhOutput = {newAddress, 64u};
        req.bvhCompletion = &ticket;
        CHECK(directory.PrepareForDispatch(req).ready);
        CHECK(ticket.keepAlive && ticket.address != 0);
        req.writtenAddresses = nullptr;
        req.writtenAddressCount = 0;
        req.bvhCompletion = nullptr;
        req.rootAddresses = &address;
        CHECK(VirtualFree(memory.ptr + pageBytes, pageBytes, MEM_DECOMMIT));
        (void)directory.RefreshArenaPages(first + 1, first + 2, 7);
        for (uint64_t frame = 7; frame < 21; ++frame) {
            req.frameIndex = frame;
            CHECK(directory.PrepareForDispatch(req).ready);
        }
        PageDirectoryEntry retained{};
        CHECK(directory.LookupPageEntry(first + 1, retained));
        CHECK(std::memcmp(&retained, &expected, sizeof(expected)) == 0);
        std::puts("PASS: automatic sweep preserves pinned BVH output across CPU decommit");

        // Exercise the production differential publication on actual GPU copies.
        // The result straddles a title page boundary; the CPU modifies the
        // untouched DWORD before GPU completion, which must survive publication.
        Allocation title;
        for (uintptr_t va = 0x1a00000000ull; va < 0x1b00000000ull && !title.ptr; va += 0x1000000ull) {
            title.ptr = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(va), 2 * pageBytes,
                MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        }
        CHECK(title.ptr);
        const uint64_t titleVa = reinterpret_cast<uint64_t>(title.ptr);
        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        defaultHeap.CreationNodeMask = defaultHeap.VisibleNodeMask = 1;
        auto nativeDesc = desc;
        nativeDesc.Width = 2 * pageBytes;
        nativeDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> native;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
            &nativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(native.GetAddressOf()))));
        // Shared buffers can accumulate hundreds of independent GPU-written
        // suballocations. Their intervening CPU-owned bytes must stay visible.
        auto& tracker = GpuWrittenResourceTracker::Instance();
        constexpr UINT64 rangeCount = 1024u;
        for (UINT64 i = rangeCount; i > 0; --i) {
            const UINT64 begin = (i - 1) * 64u;
            tracker.MarkWritten(native.Get(), begin, begin + 16u);
        }
        std::vector<GpuWrittenResourceTracker::ByteRange> written;
        bool whole = false;
        CHECK(tracker.GetRangeSnapshot(native.Get(), written, whole) == S_OK);
        CHECK(!whole && written.size() == rangeCount);
        for (UINT64 i = 0; i < rangeCount; ++i) {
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
        CHECK(SUCCEEDED(ScarlettResource::Wrap(native.Get(), titleVa, nativeDesc.Width, true,
            IID_PPV_ARGS(proxy.GetAddressOf()), registry)));
        ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
        CHECK(registry->ResolveAny(titleVa, resolved) && resolved.native.Get() == native.Get() &&
            resolved.proxy.Get() == proxy.Get());
        CHECK(directory.RegisterTitleBuffer(native.Get(), titleVa, nativeDesc.Width, true));
        constexpr uint64_t offset = pageBytes - 4;
        CHECK(directory.IsWritableTitleBufferRange(titleVa + offset, 12, native.Get(), offset));
        CHECK(!directory.IsWritableTitleBufferRange(titleVa + offset, 12, arena.Get(), offset));
        CHECK(!directory.IsWritableTitleBufferRange(titleVa + offset, 12, native.Get(), offset + 4));
        CHECK(!directory.IsWritableTitleBufferRange(titleVa + offset, pageBytes + 8, native.Get(), offset));
        const uint32_t snapshots[]{0x11111111u, 0x22222222u, 0x33333333u,
            0xabcdef01u, 0x22222222u, 0xabcdef03u};
        CHECK(SUCCEEDED(gpuWriteSource->Map(0, &noWrite, &sourceData)) && sourceData);
        std::memcpy(sourceData, snapshots, sizeof(snapshots));
        gpuWriteSource->Unmap(0, nullptr);
        std::memcpy(title.ptr + offset, snapshots, 12);
        PlacedBufferReadback delta{};
        delta.source = delta.destination = native;
        delta.titleBuffer = proxy;
        delta.titleBacking = title.ptr;
        delta.destinationOffset = offset;
        delta.titlePitch = delta.rowBytes = 12;
        delta.hostFootprint = {12, {DXGI_FORMAT_UNKNOWN, 12, 1, 1, 12}};
        delta.readback = readback;
        delta.compareBeforeOffset = 0;
        CHECK(delta.CaptureMappingGeneration());
        CHECK(SUCCEEDED(allocatorB->Reset()));
        CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
        barrier.Transition.pResource = native.Get();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(native.Get(), offset, gpuWriteSource.Get(), 0, 12);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(readback.Get(), 0, native.Get(), offset, 12);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(native.Get(), offset, gpuWriteSource.Get(), 12, 12);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(readback.Get(), 12, native.Get(), offset, 12);
        CHECK(SUCCEEDED(listB->Close()));
        const uint32_t cpuWord = 0xaabbccddu;
        std::memcpy(title.ptr + offset + 4, &cpuWord, 4);
        CHECK(submitWait(listB.Get(), 12));
        const auto readbackStats = SnapshotPlacedBufferReadbackStats();
        CHECK(delta.Publish() == S_OK);
        std::memcpy(words, title.ptr + offset, sizeof(words));
        CHECK(words[0] == snapshots[3] && words[1] == cpuWord && words[2] == snapshots[5]);
        CHECK(SnapshotPlacedBufferReadbackStats().publishedBytes == readbackStats.publishedBytes + 8);
        std::puts("PASS: differential GPU writeback preserves neighboring CPU DWORD across a page boundary");
        // The first page alone is not enough to validate a queued writeback.
        CHECK(delta.CaptureMappingGeneration());
        std::memcpy(title.ptr + offset, &cpuWord, 4);
        DWORD protection = 0;
        CHECK(VirtualProtect(title.ptr + pageBytes, pageBytes, PAGE_NOACCESS, &protection));
        CHECK(delta.Publish() == S_FALSE);
        std::memcpy(words, title.ptr + offset, 4);
        CHECK(words[0] == cpuWord);
        CHECK(VirtualProtect(title.ptr + pageBytes, pageBytes, protection, &protection));
        std::puts("PASS: invalid second page rejects the entire queued writeback");
        // Both DWORD runs lie in one 64 KiB title page, but in two Windows
        // pages. A read-only second subpage must prevent even the first write.
        delta.destinationOffset = 4096 - 4;
        std::memcpy(title.ptr + delta.destinationOffset, snapshots, 12);
        CHECK(delta.CaptureMappingGeneration());
        CHECK(VirtualProtect(title.ptr + 4096, 4096, PAGE_READONLY, &protection));
        CHECK(delta.Publish() == S_FALSE);
        std::memcpy(words, title.ptr + delta.destinationOffset, sizeof(words));
        CHECK(words[0] == snapshots[0] && words[1] == snapshots[1] && words[2] == snapshots[2]);
        CHECK(VirtualProtect(title.ptr + 4096, 4096, protection, &protection));
        CHECK(delta.Publish() == S_OK);
        std::puts("PASS: protected 4 KiB subpage rejects the entire queued writeback");

        // Explicit subrange aliases of the same native buffer share its raw
        // UAV slot, while keeping separate virtual extents and permissions.
        Allocation alias;
        for (uintptr_t va = 0x1a80000000ull; va < 0x1b00000000ull && !alias.ptr; va += 0x1000000ull) {
            alias.ptr = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(va), pageBytes,
                MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        }
        CHECK(alias.ptr);
        const uint64_t aliasVa = reinterpret_cast<uint64_t>(alias.ptr);
        const auto copiesBeforeAlias = directory.SnapshotStats().titleBufferCopyCount;
        PageDirectoryEntry primaryEntry{}, aliasEntry{};
        CHECK(directory.LookupPageEntry((titleVa + pageBytes) / pageBytes, primaryEntry));
        CHECK(directory.RegisterTitleBuffer(native.Get(), aliasVa, pageBytes, false, pageBytes));
        CHECK(directory.LookupPageEntry(aliasVa / pageBytes, aliasEntry));
        CHECK(translated_shader_cache::DecodePageDirectoryCopyIndex(aliasEntry.copyIndexAndFlags) ==
              translated_shader_cache::DecodePageDirectoryCopyIndex(primaryEntry.copyIndexAndFlags));
        CHECK(aliasEntry.byteOffsetInCopy == pageBytes &&
              aliasEntry.byteOffsetInCopy == primaryEntry.byteOffsetInCopy);
        CHECK(directory.SnapshotStats().titleBufferCopyCount == copiesBeforeAlias);
        CHECK(!directory.IsWritableTitleBufferRange(aliasVa, 4, native.Get(), pageBytes));
        CHECK(directory.IsWritableTitleBufferRange(titleVa + pageBytes, 4, native.Get(), pageBytes));
        CHECK(!directory.RegisterTitleBuffer(native.Get(), aliasVa, pageBytes, true, 0u));
        CHECK(directory.RegisterTitleBuffer(native.Get(), aliasVa, pageBytes, true, pageBytes));
        CHECK(directory.IsWritableTitleBufferRange(aliasVa, 4, native.Get(), pageBytes));
        CHECK(!directory.IsWritableTitleBufferRange(aliasVa, 4, native.Get(), 0u));
        CHECK(!directory.IsWritableTitleBufferRange(aliasVa, pageBytes + 4, native.Get(), pageBytes));

        CHECK(directory.UnregisterTitleBufferBinding(native.Get(), titleVa));
        CHECK(!directory.IsWritableTitleBufferRange(titleVa + pageBytes, 4, native.Get(), pageBytes));
        CHECK(directory.IsWritableTitleBufferRange(aliasVa, 4, native.Get(), pageBytes));
        CHECK(directory.SnapshotStats().titleBufferCopyCount == copiesBeforeAlias);

        // Verify the alias and removed VA in the actual GPU directory, not
        // just the CPU shadow. Read the data at the alias's native offset too.
        CHECK(directory.LookupPageEntry(aliasVa / pageBytes, aliasEntry));
        const std::unordered_set<uint64_t> noArenaPages;
        ScarlettTranslatedPageDirectory::SubmissionUpload aliasUpload;
        CHECK(directory.PrepareSubmissionUpload(qd.Type, aliasUpload, &noArenaPages) == S_OK);
        ComPtr<ID3D12Fence> aliasFence;
        CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&aliasFence))));
        UINT64 aliasFenceValue = 0ull;
        const auto waitAlias = [&](ID3D12CommandList* cmd) {
            const UINT64 value = ++aliasFenceValue;
            queue->ExecuteCommandLists(1, &cmd);
            if (FAILED(queue->Signal(aliasFence.Get(), value))) return false;
            const auto start = GetTickCount64();
            while (aliasFence->GetCompletedValue() < value && GetTickCount64() - start < 10000) Sleep(1);
            return aliasFence->GetCompletedValue() == value && SUCCEEDED(device->GetDeviceRemovedReason());
        };
        CHECK(aliasUpload.list && waitAlias(aliasUpload.list.Get()));
        CHECK(SUCCEEDED(allocatorB->Reset()));
        CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
        barrier.Transition.pResource = directory.DirectoryGpuResource();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(readback.Get(), 0, barrier.Transition.pResource,
            (titleVa + pageBytes) / pageBytes * sizeof(PageDirectoryEntry), sizeof(PageDirectoryEntry));
        listB->CopyBufferRegion(readback.Get(), sizeof(PageDirectoryEntry), barrier.Transition.pResource,
            aliasVa / pageBytes * sizeof(PageDirectoryEntry), sizeof(PageDirectoryEntry));
        barrier.Transition.pResource = native.Get();
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(readback.Get(), 2 * sizeof(PageDirectoryEntry),
            native.Get(), aliasEntry.byteOffsetInCopy, 2 * sizeof(uint32_t));
        CHECK(SUCCEEDED(listB->Close()) && waitAlias(listB.Get()));
        void* aliasData = nullptr;
        CHECK(SUCCEEDED(readback->Map(0, nullptr, &aliasData)) && aliasData);
        PageDirectoryEntry gpuEntries[2]{};
        uint32_t gpuWords[2]{};
        std::memcpy(gpuEntries, aliasData, sizeof(gpuEntries));
        std::memcpy(gpuWords, static_cast<const uint8_t*>(aliasData) + sizeof(gpuEntries), sizeof(gpuWords));
        readback->Unmap(0, &noWrite);
        CHECK(gpuEntries[0].copyIndexAndFlags == 0 && gpuEntries[0].byteOffsetInCopy == 0);
        CHECK(std::memcmp(&gpuEntries[1], &aliasEntry, sizeof(aliasEntry)) == 0);
        CHECK(gpuWords[0] == snapshots[4] && gpuWords[1] == snapshots[5]);
        CHECK(directory.UnregisterTitleBufferBinding(native.Get(), aliasVa));
        CHECK(!directory.IsWritableTitleBufferRange(aliasVa, 4, native.Get(), pageBytes));
        CHECK(directory.SnapshotStats().titleBufferCopyCount + 1 == copiesBeforeAlias);
        CHECK(!directory.UnregisterTitleBuffer(native.Get()));
        std::puts("PASS: explicit VA subrange aliases share one native raw UAV; GPU directory and native data readback exact");

        // Resolve an interior title page through the registry while leaving the
        // neighboring native pages outside the registered title extent.
        Allocation projectedTitle;
        for (uintptr_t va = 0x1b10000000ull; va < 0x1b20000000ull && !projectedTitle.ptr; va += 0x1000000ull) {
            projectedTitle.ptr = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(va),
                3 * pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        }
        CHECK(projectedTitle.ptr);
        const uint64_t projectedVa = reinterpret_cast<uint64_t>(projectedTitle.ptr);
        const uint64_t projectedPage = projectedVa / pageBytes;
        auto projectedDesc = nativeDesc;
        projectedDesc.Width = 4 * pageBytes;
        ComPtr<ID3D12Resource> projectedNative;
        CHECK(SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
            &projectedDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&projectedNative))));
        auto projection = registry->RegisterProjectedBuffer(
            projectedVa, 2 * pageBytes, projectedNative.Get(), pageBytes);
        CHECK(projection.Valid());
        CHECK(directory.MapPage(projectedPage + 1, false));
        CHECK(!directory.MapPage(projectedPage + 2, false));
        PageDirectoryEntry projectedEntry{};
        CHECK(directory.LookupPageEntry(projectedPage + 1, projectedEntry));
        CHECK(projectedEntry.byteOffsetInCopy == 2 * pageBytes);
        CHECK(translated_shader_cache::IsPageDirectoryEntryReadOnly(projectedEntry.copyIndexAndFlags));

        ScarlettTranslatedPageDirectory::SubmissionUpload projectedUpload;
        CHECK(directory.PrepareSubmissionUpload(qd.Type, projectedUpload, &noArenaPages) == S_OK);
        CHECK(projectedUpload.list && waitAlias(projectedUpload.list.Get()));
        const UINT64 nativeWriteOffsets[]{pageBytes - sizeof(uint32_t), 2 * pageBytes, 3 * pageBytes};
        CHECK(SUCCEEDED(allocatorB->Reset()));
        CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
        barrier.Transition.pResource = projectedNative.Get();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        listB->ResourceBarrier(1, &barrier);
        for (UINT i = 0u; i < std::size(nativeWriteOffsets); ++i) {
            listB->CopyBufferRegion(projectedNative.Get(), nativeWriteOffsets[i], gpuWriteSource.Get(),
                i * sizeof(uint32_t), sizeof(uint32_t));
        }
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        listB->ResourceBarrier(1, &barrier);
        barrier.Transition.pResource = directory.DirectoryGpuResource();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(readback.Get(), 0, barrier.Transition.pResource,
            (projectedPage + 1) * sizeof(PageDirectoryEntry), sizeof(gpuEntries));
        const UINT64 nativeReadOffsets[]{
            nativeWriteOffsets[0], projectedEntry.byteOffsetInCopy, nativeWriteOffsets[2]};
        for (UINT i = 0u; i < std::size(nativeReadOffsets); ++i) {
            listB->CopyBufferRegion(readback.Get(), sizeof(gpuEntries) + i * sizeof(uint32_t),
                projectedNative.Get(), nativeReadOffsets[i], sizeof(uint32_t));
        }
        CHECK(SUCCEEDED(listB->Close()) && waitAlias(listB.Get()));
        CHECK(SUCCEEDED(readback->Map(0, nullptr, &aliasData)) && aliasData);
        uint32_t projectedReadback[std::size(nativeWriteOffsets)]{};
        std::memcpy(gpuEntries, aliasData, sizeof(gpuEntries));
        std::memcpy(projectedReadback, static_cast<const uint8_t*>(aliasData) + sizeof(gpuEntries),
            sizeof(projectedReadback));
        readback->Unmap(0, &noWrite);
        CHECK(std::memcmp(&gpuEntries[0], &projectedEntry, sizeof(projectedEntry)) == 0);
        CHECK(gpuEntries[1].copyIndexAndFlags == 0u && gpuEntries[1].byteOffsetInCopy == 0u);
        CHECK(std::memcmp(projectedReadback, snapshots, sizeof(projectedReadback)) == 0);
        projection.Reset();
        CHECK(directory.UnregisterTitleBufferBinding(projectedNative.Get(), projectedVa));
        CHECK(!directory.MapPage(projectedPage + 1, false));
        std::puts("PASS: registry projection preserves the second page GPU address and both neighboring canaries");

        // Optional cross-DLL regression; fails closed when --require/--require-xmem is set.
        if (const HMODULE xmem = TryLoadXMemDll(ctx.xmemPath)) {
            using AllocFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
            using FreeFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
            using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
            using VaFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
            const auto alloc = std::bit_cast<AllocFn>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"));
            const auto free = std::bit_cast<FreeFn>(GetProcAddress(xmem, "XMemFreePhysicalPages"));
            const auto map = std::bit_cast<MapFn>(GetProcAddress(xmem, "XMemMapPhysicalPages"));
            const auto reserve = std::bit_cast<VaFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
            CHECK(alloc && free && map && reserve);
            ULONG_PTR pfns[2]{}, count = 2;
            constexpr DWORD mem64k = 0x20400000u;
            CHECK(alloc(0x180ull, &count, pfns) && count == 2);
            auto* raw = static_cast<uint8_t*>(reserve(reinterpret_cast<void*>(0x1b00000000ull),
                pageBytes, MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
            CHECK(raw && map(raw, 1, pfns));
            std::memset(raw, 0, pageBytes);
            const uint64_t rawVa = reinterpret_cast<uint64_t>(raw);
            const uint64_t rawPage = rawVa / pageBytes;
            ScarlettTranslatedPageDirectory fresh;
            CHECK(SUCCEEDED(fresh.Initialize(device.Get(), {}, ranges, &journal, config)));
            CHECK(fresh.MapPage(rawPage));
            CHECK(fresh.PrepareSubmissionUpload(qd.Type, upload) == S_OK);
            CHECK(submitWait(upload.list.Get(), 13));
            PageDirectoryEntry rawEntry{};
            CHECK(fresh.LookupPageEntry(rawPage, rawEntry));
            auto rawArena = PageDirectoryTestAccess::ArenaResource(fresh, rawPage);
            CHECK(rawArena);
            ScarlettTranslatedPageDirectory::ArenaReadbackBatch staleBatch;
            CHECK(fresh.PrepareArenaReadback(qd.Type, {rawPage}, staleBatch) == S_OK);
            CHECK(staleBatch.records.size() == 1);
            CHECK(submitWait(staleBatch.before.list.Get(), 14));
            CHECK(SUCCEEDED(allocatorB->Reset()));
            CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
            barrier.Transition.pResource = rawArena.Get();
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            listB->ResourceBarrier(1, &barrier);
            listB->CopyBufferRegion(rawArena.Get(), rawEntry.byteOffsetInCopy, gpuWriteSource.Get(), 0, 4);
            CHECK(SUCCEEDED(listB->Close()));
            CHECK(submitWait(listB.Get(), 15));
            CHECK(submitWait(staleBatch.after.list.Get(), 16));

            // A pending CPU publication must not survive the PFN replacement.
            ComPtr<ID3D12Resource> rawProxy;
            CHECK(SUCCEEDED(ScarlettResource::Wrap(native.Get(), rawVa, pageBytes, true,
                IID_PPV_ARGS(rawProxy.GetAddressOf()))));
            auto oldReadback = delta;
            oldReadback.titleBuffer = rawProxy;
            oldReadback.titleBacking = raw;
            oldReadback.destinationOffset = 0;
            CHECK(oldReadback.CaptureMappingGeneration());
            CHECK(map(raw, 1, nullptr) && map(raw, 1, pfns + 1));
            std::memset(raw, 0, pageBytes);
            CHECK(oldReadback.Publish() == S_FALSE);
            CHECK(*reinterpret_cast<uint32_t*>(raw) == 0u);
            std::unordered_set<uint64_t> rawReferences{rawPage};
            CHECK(fresh.PrepareSubmissionUpload(qd.Type, upload, &rawReferences) == S_OK);
            CHECK(submitWait(upload.list.Get(), 17));
            CHECK(SUCCEEDED(allocatorB->Reset()));
            CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            listB->ResourceBarrier(1, &barrier);
            listB->CopyBufferRegion(readback.Get(), 0, rawArena.Get(), rawEntry.byteOffsetInCopy, 4);
            CHECK(SUCCEEDED(listB->Close()));
            CHECK(submitWait(listB.Get(), 18));
            CHECK(SUCCEEDED(readback->Map(0, nullptr, &mixedData)) && mixedData);
            std::memcpy(words, mixedData, 4);
            readback->Unmap(0, &noWrite);
            CHECK(words[0] == 0u);
            // Returning the VA to its original PFN makes the destination
            // valid again, but the arena mirror now belongs to the second PFN.
            CHECK(map(raw, 1, nullptr) && map(raw, 1, pfns));
            CHECK(*reinterpret_cast<uint32_t*>(raw) == 0u);
            const auto staleStats = SnapshotPlacedBufferReadbackStats();
            CHECK(fresh.PublishArenaReadback(staleBatch.records[0]) == S_FALSE);
            CHECK(*reinterpret_cast<uint32_t*>(raw) == 0u);
            CHECK(SnapshotPlacedBufferReadbackStats().droppedRemap == staleStats.droppedRemap + 1);
            CHECK(!fresh.UnmapArenaPage(rawPage)); // rejection must not release the GPU lease

            // Capture a new submission before its upload prologue, as the
            // queue does. Republish A, then the old A record must still fail.
            ScarlettTranslatedPageDirectory::ArenaReadbackBatch newBatch;
            CHECK(fresh.PrepareArenaReadback(qd.Type, rawReferences, newBatch) == S_OK);
            CHECK(newBatch.records.size() == 1);
            CHECK(fresh.PrepareSubmissionUpload(qd.Type, upload, &rawReferences) == S_OK);
            CHECK(submitWait(upload.list.Get(), 19));
            CHECK(fresh.PublishArenaReadback(staleBatch.records[0]) == S_FALSE);
            CHECK(*reinterpret_cast<uint32_t*>(raw) == 0u);
            CHECK(SnapshotPlacedBufferReadbackStats().droppedRemap == staleStats.droppedRemap + 2);
            CHECK(submitWait(newBatch.before.list.Get(), 20));
            CHECK(SUCCEEDED(allocatorB->Reset()));
            CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            listB->ResourceBarrier(1, &barrier);
            listB->CopyBufferRegion(rawArena.Get(), rawEntry.byteOffsetInCopy, gpuWriteSource.Get(), 0, 4);
            CHECK(SUCCEEDED(listB->Close()));
            CHECK(submitWait(listB.Get(), 21));
            CHECK(submitWait(newBatch.after.list.Get(), 22));
            CHECK(fresh.PublishArenaReadback(newBatch.records[0]) == S_OK);
            CHECK(*reinterpret_cast<uint32_t*>(raw) == snapshots[0]);
            CHECK(!fresh.UnmapArenaPage(rawPage));
            // A certified single-alias XMem MEM_MAPPED page arms RO-guard safely
            // via XMemCompatQueryPageGuardInfo (<=2 aliases certified; >2 aliases
            // fail closed), skips unchanged re-reads, and catches CPU writes via VEH.
            if (ScarlettReadOnlyPageGuard::IsEnabled()) {
                ComPtr<ID3D12Fence> roFence;
                CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(roFence.GetAddressOf()))));
                auto submitWaitRo = [&](ID3D12CommandList* cmd, UINT64 value) {
                    queue->ExecuteCommandLists(1, &cmd);
                    if (FAILED(queue->Signal(roFence.Get(), value))) return false;
                    const auto begin = GetTickCount64();
                    while (roFence->GetCompletedValue() < value && GetTickCount64() - begin < 10000) Sleep(1);
                    return roFence->GetCompletedValue() == value && SUCCEEDED(device->GetDeviceRemovedReason());
                };
                const auto roInit = fresh.SnapshotStats();
                CHECK(roInit.arenaGuardPreArms >= 1u);
                CHECK(roInit.arenaGuardNonStreamArms >= 1u);
                // PublishArenaReadback disarms via DisarmRangeForReadback (0ms cooldown,
                // no kRoStateBackedOff escalation) so GPU-written pages re-arm immediately
                // on the next submission without per-submit WB content re-hashing.
                const auto rbGuardState =
                    ScarlettReadOnlyPageGuard::SharedInstance().QueryPageState(rawVa);
                CHECK(!rbGuardState.armed && !rbGuardState.backedOff &&
                      !rbGuardState.faultCooldownActive);
                CHECK(SUCCEEDED(fresh.PrepareSubmissionUpload(qd.Type, upload, &rawReferences)));
                if (upload.list) CHECK(submitWaitRo(upload.list.Get(), 1));
                const auto beforeFast = fresh.SnapshotStats();
                CHECK(fresh.PrepareSubmissionUpload(qd.Type, upload, &rawReferences) == S_FALSE);
                const auto afterFast = fresh.SnapshotStats();
                CHECK(afterFast.arenaGuardFastGenSkips > beforeFast.arenaGuardFastGenSkips);
                CHECK(afterFast.arenaRefreshReadCalls == beforeFast.arenaRefreshReadCalls);
                // Direct CPU write faults the armed single-alias XMem guard and uploads to GPU.
                constexpr uint32_t cpuGuardWord = 0xCAFEBABEu;
                std::memcpy(raw + 8u, &cpuGuardWord, sizeof(cpuGuardWord));
                CHECK(fresh.PrepareSubmissionUpload(qd.Type, upload, &rawReferences) == S_OK);
                CHECK(submitWaitRo(upload.list.Get(), 2));
                CHECK(SUCCEEDED(allocatorB->Reset()));
                CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
                barrier.Transition.pResource = rawArena.Get();
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                listB->ResourceBarrier(1, &barrier);
                listB->CopyBufferRegion(readback.Get(), 0, rawArena.Get(), rawEntry.byteOffsetInCopy + 8u, 4);
                CHECK(SUCCEEDED(listB->Close()));
                CHECK(submitWaitRo(listB.Get(), 3));
                CHECK(SUCCEEDED(readback->Map(0, nullptr, &mixedData)) && mixedData);
                std::memcpy(words, mixedData, 4);
                readback->Unmap(0, &noWrite);
                CHECK(words[0] == cpuGuardWord);
                std::puts("PASS: certified single-alias xmem mapped page arms RO-guard, fast-skips unchanged reads, and uploads CPU writes on VEH fault");
            }
            // Phase 10A: Multi-run differential Publish() on an XMem physical page exercises
            // single-lock batched XMemCompatWriteMappedCheckedRuns while preserving gap DWORDs.
            {
                ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(rawVa, pageBytes);
                D3D12_HEAP_PROPERTIES multiRbHeap{
                    D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                    D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                auto multiRbDesc = desc;
                multiRbDesc.Width = sizeof(snapshots);
                ComPtr<ID3D12Resource> multiRb;
                CHECK(SUCCEEDED(device->CreateCommittedResource(
                    &multiRbHeap, D3D12_HEAP_FLAG_NONE, &multiRbDesc,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(multiRb.GetAddressOf()))));
                CHECK(SUCCEEDED(allocatorB->Reset()));
                CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
                listB->CopyBufferRegion(multiRb.Get(), 0u, gpuWriteSource.Get(), 0u, sizeof(snapshots));
                CHECK(SUCCEEDED(listB->Close()) && waitAlias(listB.Get()));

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
            CHECK(map(raw, 1, nullptr) && VirtualFree(raw, 0, MEM_RELEASE) && free(2, pfns));
            std::puts("PASS: xmem A-B-A republish rejects old GPU snapshots and accepts the new submission");
        } else {
            CHECK(!ctx.requireXmem && ctx.xmemPath.empty());
            std::puts("SKIP: xmem build not available for physical remap integration test");
        }

        // Raw slot-memory output has no resource proxy. Verify the actual
        // before/after GPU snapshots, lease, and neighboring CPU writes.
        ScarlettTranslatedPageDirectory rawDirectory;
        CHECK(SUCCEEDED(rawDirectory.Initialize(device.Get(), {}, ranges, &journal, config)));
        const uint32_t initialRaw[]{0x11112222u, 0x33334444u};
        std::memcpy(memory.ptr, initialRaw, sizeof(initialRaw));
        CHECK(rawDirectory.MapPage(first));
        CHECK(rawDirectory.MapPage(first + 2));
        CHECK(rawDirectory.PrepareSubmissionUpload(qd.Type, upload) == S_OK);
        CHECK(submitWait(upload.list.Get(), 23));
        PageDirectoryEntry rawOutputEntry{};
        CHECK(rawDirectory.LookupPageEntry(first, rawOutputEntry));
        ScarlettTranslatedPageDirectory::ArenaReadbackBatch rawBatch;
        CHECK(rawDirectory.PrepareArenaReadback(qd.Type, {first, first + 2}, rawBatch) == S_OK);
        CHECK(rawBatch.records.size() == 2);
        if (rawBatch.records[0].titleBacking != memory.ptr) {
            std::swap(rawBatch.records[0], rawBatch.records[1]);
        }
        CHECK(rawBatch.records[0].titleBacking == memory.ptr && !rawBatch.records[0].titleBuffer);
        CHECK(rawBatch.records[1].titleBacking == memory.ptr + 2 * pageBytes);
        CHECK(rawBatch.records[0].readback.Get() == rawBatch.records[1].readback.Get());
        CHECK(rawBatch.records[0].compareBeforeOffset != rawBatch.records[1].compareBeforeOffset);
        CHECK(rawBatch.records[0].readback->GetDesc().Width == 4 * pageBytes);
        CHECK(!rawDirectory.UnmapArenaPage(first)); // slot leased by pending readback
        CHECK(SUCCEEDED(allocatorB->Reset()));
        CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
        barrier.Transition.pResource = rawBatch.records[0].source.Get();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(barrier.Transition.pResource, rawOutputEntry.byteOffsetInCopy,
            gpuWriteSource.Get(), 0, sizeof(uint32_t));
        CHECK(SUCCEEDED(listB->Close()));
        ID3D12CommandList* snapshotAndConsumer[]{rawBatch.before.list.Get(), listB.Get()};
        queue->ExecuteCommandLists(static_cast<UINT>(std::size(snapshotAndConsumer)), snapshotAndConsumer);
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), 25)));
        const auto snapshotStart = GetTickCount64();
        while (fence->GetCompletedValue() < 25 && GetTickCount64() - snapshotStart < 10000) Sleep(1);
        CHECK(fence->GetCompletedValue() == 25 && SUCCEEDED(device->GetDeviceRemovedReason()));
        std::memcpy(memory.ptr + sizeof(uint32_t), &cpuWord, sizeof(cpuWord));
        CHECK(submitWait(rawBatch.after.list.Get(), 26));
        const auto rawStats = SnapshotPlacedBufferReadbackStats();
        CHECK(rawDirectory.PublishArenaReadback(rawBatch.records[0]) == S_OK);
        CHECK(rawDirectory.PublishArenaReadback(rawBatch.records[1]) == S_OK);
        std::memcpy(words, memory.ptr, sizeof(initialRaw));
        CHECK(words[0] == snapshots[0] && words[1] == cpuWord);
        CHECK(SnapshotPlacedBufferReadbackStats().publishedBytes == rawStats.publishedBytes + 4);
        const auto mirrorStats = rawDirectory.SnapshotStats();
        std::unordered_set<uint64_t> rawOutputReferences{first};
        CHECK(rawDirectory.PrepareSubmissionUpload(qd.Type, upload, &rawOutputReferences) == S_OK);
        CHECK(rawDirectory.SnapshotStats().arenaDwordsMerged == mirrorStats.arenaDwordsMerged + 1);
        CHECK(submitWait(upload.list.Get(), 27));
        CHECK(rawDirectory.PrepareSubmissionUpload(qd.Type, upload, &rawOutputReferences) == S_FALSE);
        CHECK(!rawDirectory.UnmapArenaPage(first));
        rawBatch = {};
        CHECK(rawDirectory.UnmapArenaPage(first));
        std::puts("PASS: raw arena GPU delta publishes without a proxy and preserves adjacent CPU DWORD");

        // Non-WriteWatch private memory must still upload late CPU deltas
        // during the short failed-query backoff. Use a separate fence so
        // this regression does not disturb the main submission timeline.
        {
            ScarlettTranslatedPageDirectory untracked;
            CHECK(SUCCEEDED(untracked.Initialize(device.Get(), {}, ranges, &journal, config)));
            const uint64_t untrackedPage = titleVa / pageBytes;
            CHECK(untracked.MapPage(untrackedPage));
            const std::unordered_set<uint64_t> refs{untrackedPage};
            ComPtr<ID3D12Fence> testFence;
            CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(testFence.GetAddressOf()))));
            auto submitUntracked = [&](UINT64 value) {
                ID3D12CommandList* submitted[]{upload.list.Get()};
                queue->ExecuteCommandLists(1, submitted);
                if (FAILED(queue->Signal(testFence.Get(), value))) return false;
                const auto start = GetTickCount64();
                while (testFence->GetCompletedValue() < value && GetTickCount64() - start < 10000) Sleep(1);
                return testFence->GetCompletedValue() == value && SUCCEEDED(device->GetDeviceRemovedReason());
            };
            CHECK(untracked.PrepareSubmissionUpload(qd.Type, upload, &refs) == S_OK);
            CHECK(submitUntracked(1));
            const auto beforeProbe = untracked.SnapshotStats();
            CHECK(untracked.PrepareSubmissionUpload(qd.Type, upload, &refs) == S_FALSE);
            const auto afterProbe = untracked.SnapshotStats();
            CHECK(afterProbe.arenaJournalQueryFailures == beforeProbe.arenaJournalQueryFailures + 1u);
            title.ptr[64] ^= 0x5au;
            CHECK(untracked.PrepareSubmissionUpload(qd.Type, upload, &refs) == S_OK);
            const auto afterWrite = untracked.SnapshotStats();
            CHECK(afterWrite.arenaSubmitJournalRetrySuppressed == afterProbe.arenaSubmitJournalRetrySuppressed + 1u);
            CHECK(afterWrite.arenaRefreshPiecesRead == afterProbe.arenaRefreshPiecesRead + 16u);
            CHECK(afterWrite.arenaDwordsMerged == afterProbe.arenaDwordsMerged + 1u);
            CHECK(submitUntracked(2));
            std::puts("PASS: failed WriteWatch probes back off without suppressing late CPU deltas");
        }

        // Non-WriteWatch private memory (kind==0) arms private RO-guard after
        // WriteWatch fails, skips clean 64 KiB reads, catches CPU writes via VEH,
        // and catches external VirtualFree/VirtualAlloc decommit-recommit A-B-A.
        if (ScarlettReadOnlyPageGuard::IsEnabled()) {
            struct PrivAlloc {
                uint8_t* ptr = nullptr;
                ~PrivAlloc() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
            } priv;
            for (uintptr_t va = 0x1c00000000ull; va < 0x1d00000000ull && !priv.ptr; va += 0x1000000ull) {
                priv.ptr = static_cast<uint8_t*>(VirtualAlloc(
                    reinterpret_cast<void*>(va), pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            }
            CHECK(priv.ptr);
            priv.ptr[0] = 0x11u;
            const uint64_t privAddr = reinterpret_cast<uint64_t>(priv.ptr);
            const uint64_t privPage = privAddr / pageBytes;
            ScarlettTranslatedPageDirectory privDir;
            CHECK(SUCCEEDED(privDir.Initialize(device.Get(), {}, ranges, &journal, config)));
            CHECK(privDir.MapPage(privPage));
            const std::unordered_set<uint64_t> privRefs{privPage};
            ComPtr<ID3D12Fence> privFence;
            CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(privFence.GetAddressOf()))));
            auto submitPriv = [&](UINT64 val) {
                ID3D12CommandList* l[]{upload.list.Get()};
                queue->ExecuteCommandLists(1, l);
                if (FAILED(queue->Signal(privFence.Get(), val))) return false;
                const auto s = GetTickCount64();
                while (privFence->GetCompletedValue() < val && GetTickCount64() - s < 10000) Sleep(1);
                return privFence->GetCompletedValue() == val && SUCCEEDED(device->GetDeviceRemovedReason());
            };
            // Initial upload, then first post-upload probe fails WriteWatch and arms private RO-guard.
            CHECK(privDir.PrepareSubmissionUpload(qd.Type, upload, &privRefs) == S_OK);
            CHECK(submitPriv(1));
            upload = {};
            CHECK(privDir.PrepareSubmissionUpload(qd.Type, upload, &privRefs) == S_FALSE);
            const auto afterArm = privDir.SnapshotStats();
            CHECK(afterArm.arenaGuardArms >= 1u);
            // Second clean submit MUST skip via private RO-guard with ZERO reads and ZERO journal failures.
            CHECK(privDir.PrepareSubmissionUpload(qd.Type, upload, &privRefs) == S_FALSE);
            const auto afterSkip = privDir.SnapshotStats();
            CHECK(afterSkip.arenaGuardCleanSkips == afterArm.arenaGuardCleanSkips + 1u);
            CHECK(afterSkip.arenaRefreshReadCalls == afterArm.arenaRefreshReadCalls);
            CHECK(afterSkip.arenaJournalQueryFailures == afterArm.arenaJournalQueryFailures);
            // Direct CPU write must trigger VEH and upload the delta.
            priv.ptr[16] = 0x99u;
            CHECK(privDir.PrepareSubmissionUpload(qd.Type, upload, &privRefs) == S_OK);
            CHECK(privDir.SnapshotStats().arenaDwordsMerged == afterSkip.arenaDwordsMerged + 1u);
            CHECK(submitPriv(2));
            upload = {};
            // External VirtualProtect(RW) + write without VEH must still be detected by IsPrivatePageStillClean.
            Sleep(static_cast<DWORD>(ScarlettReadOnlyPageGuard::kReArmCooldownMs + 50ull));
            // Force a clean probe to re-arm after cooldown.
            CHECK(privDir.PrepareSubmissionUpload(qd.Type, upload, &privRefs) == S_FALSE);
            const auto afterRearm = privDir.SnapshotStats();
            DWORD prevProt = 0u;
            CHECK(VirtualProtect(priv.ptr, pageBytes, PAGE_READWRITE, &prevProt));
            priv.ptr[32] = 0xCCu;
            CHECK(privDir.PrepareSubmissionUpload(qd.Type, upload, &privRefs) == S_OK);
            CHECK(privDir.SnapshotStats().arenaDwordsMerged == afterRearm.arenaDwordsMerged + 1u);
            CHECK(submitPriv(3));
            upload = {};
            std::puts("PASS: kind==0 private RO-guard skips clean reads, catches VEH writes, and detects external VirtualProtect");

            // PAGE_READWRITE | PAGE_WRITECOMBINE private pages must preserve
            // PAGE_WRITECOMBINE across RO-guard arming, VEH fault recovery,
            // and QueryPrivateGuardableAllocationBase on already-armed pages.
            struct WcPrivAlloc {
                uint8_t* ptr = nullptr;
                ~WcPrivAlloc() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
            } wcPriv;
            wcPriv.ptr = static_cast<uint8_t*>(VirtualAlloc(
                nullptr, pageBytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH,
                PAGE_READWRITE | PAGE_WRITECOMBINE));
            CHECK(wcPriv.ptr);
            wcPriv.ptr[0] = 0x2Au;
            const uint64_t wcAddr = reinterpret_cast<uint64_t>(wcPriv.ptr);
            auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
            const uint64_t wcAllocBase =
                ScarlettReadOnlyPageGuard::QueryPrivateWritableAllocationBase(wcAddr);
            CHECK(wcAllocBase == wcAddr);
            uint64_t wcEpoch = 0ull;
            CHECK(roGuard.TryArmPage(wcAddr, 0ull, ScarlettReadOnlyPageGuard::kUnknownPfnSlot, wcEpoch));
            CHECK(roGuard.IsPrivatePageStillClean(wcAddr, wcAllocBase, wcEpoch));
            CHECK(ScarlettReadOnlyPageGuard::QueryPrivateGuardableAllocationBase(wcAddr) == wcAllocBase);
            MEMORY_BASIC_INFORMATION wcArmedMbi{};
            CHECK(VirtualQuery(wcPriv.ptr, &wcArmedMbi, sizeof(wcArmedMbi)) != 0u &&
                  wcArmedMbi.Protect == (PAGE_READONLY | PAGE_WRITECOMBINE));
            // Trigger VEH write fault and verify PAGE_WRITECOMBINE is preserved.
            wcPriv.ptr[8] = 0x7Bu;
            CHECK(!roGuard.IsPrivatePageStillClean(wcAddr, wcAllocBase, wcEpoch));
            MEMORY_BASIC_INFORMATION wcFaultMbi{};
            CHECK(VirtualQuery(wcPriv.ptr, &wcFaultMbi, sizeof(wcFaultMbi)) != 0u &&
                  wcFaultMbi.Protect == (PAGE_READWRITE | PAGE_WRITECOMBINE) &&
                  wcPriv.ptr[8] == 0x7Bu);
            std::puts("PASS: PAGE_WRITECOMBINE RO-guard preserves WC attributes across arm and VEH restore");
        }

        // Concurrent first-touch must grow only one GPU arena for four pages.
        {
            auto parallelConfig = config;
            parallelConfig.arenaBytes = 16 * pageBytes;
            parallelConfig.maxArenaPages = 64;
            ScarlettTranslatedPageDirectory parallelDirectory;
            CHECK(SUCCEEDED(parallelDirectory.Initialize(device.Get(), {}, ranges, &journal, parallelConfig)));
            CHECK(VirtualAlloc(memory.ptr + pageBytes, pageBytes, MEM_COMMIT, PAGE_READWRITE));
            std::atomic<unsigned> ready{0};
            std::atomic<bool> go{false}, ok{true};
            std::array<std::thread, 4> threads;
            for (unsigned i = 0; i < threads.size(); ++i) {
                threads[i] = std::thread([&, i] {
                    ready.fetch_add(1);
                    while (!go.load()) std::this_thread::yield();
                    if (!parallelDirectory.MapPage(first + i)) ok.store(false);
                });
            }
            while (ready.load() != threads.size()) std::this_thread::yield();
            go.store(true);
            for (auto& thread : threads) thread.join();
            CHECK(ok.load());
            const auto stats = parallelDirectory.SnapshotStats();
            CHECK(stats.arenaCount == 1 && stats.arenaPageCount == 4);
            CHECK(PageDirectoryTestAccess::ArenaResource(parallelDirectory, first)->GetDesc().Width == 16 * pageBytes);
            std::puts("PASS: concurrent first-touch shares one committed GPU arena");
        }

        // A non-multiple budget must not allocate an unused tail of GPU
        // memory or CPU mirror. Repeated explicit remaps before submission
        // must also retain only one dirty entry per live slot.
        auto tailConfig = config;
        tailConfig.arenaBytes = 2 * pageBytes;
        tailConfig.maxArenaPages = 3;
        ComPtr<ID3D12DescriptorHeap> tailHeap;
        ScarlettTranslatedPageDirectory tailDirectory;
        CHECK(SUCCEEDED(tailDirectory.Initialize(device.Get(), {}, ranges, &journal, tailConfig)));
        CHECK(tailDirectory.MapPage(first));
        const auto initialMirror = tailDirectory.SnapshotStats();
        CHECK(initialMirror.arenaMirrorReservedBytes == 2 * pageBytes);
        CHECK(initialMirror.arenaMirrorCommittedBytes == pageBytes);
        {
            CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(tailHeap.GetAddressOf()))));
            auto tailRun = run;
            tailRun.visibleHeap = tailHeap.Get();
            tailRun.cpuStart = tailHeap->GetCPUDescriptorHandleForHeapStart();
            CHECK(SUCCEEDED(tailDirectory.RegisterHeapRun(tailRun)));
            ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> tailRefs;
            ScarlettTranslatedPageDirectory::DispatchPrepareRequest tailReq{};
            tailReq.cmdList = list.Get();
            tailReq.visibleHeap = tailHeap.Get();
            tailReq.frameIndex = 1;
            tailReq.rootAddresses = &address;
            tailReq.rootAddressCount = 1;
            tailReq.recordingReferences = std::addressof(tailRefs);
            CHECK(tailDirectory.PrepareForDispatch(tailReq).ready);
            const auto beforeAdd = tailDirectory.SnapshotStats();
            CHECK(tailDirectory.MapPage(first + 2));
            CHECK(tailDirectory.PrepareForDispatch(tailReq).ready);
            CHECK(tailDirectory.SnapshotStats().arenaRecordingWindowHits == beforeAdd.arenaRecordingWindowHits + 1u);
            CHECK(tailDirectory.UnmapArenaPage(first + 2));
            const auto beforeRemove = tailDirectory.SnapshotStats();
            CHECK(tailDirectory.PrepareForDispatch(tailReq).ready);
            CHECK(tailDirectory.SnapshotStats().arenaRecordingWindowHits == beforeRemove.arenaRecordingWindowHits);
            std::puts("PASS: unrelated additions preserve prepared windows; removals invalidate them");
        }
        CHECK(tailDirectory.MapPage(first + 2));
        CHECK(tailDirectory.MapPage(first + 3));
        CHECK(tailDirectory.SnapshotStats().arenaCount == 2);
        CHECK(PageDirectoryTestAccess::ArenaResource(tailDirectory, first)->GetDesc().Width == 2 * pageBytes);
        CHECK(PageDirectoryTestAccess::ArenaResource(tailDirectory, first + 3)->GetDesc().Width == pageBytes);
        for (unsigned i = 0; i < 64; ++i) {
            CHECK(tailDirectory.UnmapArenaPage(first));
            CHECK(tailDirectory.MapPage(first));
            CHECK(tailDirectory.UnmapArenaPage(first + 2));
            CHECK(tailDirectory.MapPage(first + 2));
        }
        const auto tailStats = tailDirectory.SnapshotStats();
        CHECK(tailStats.arenaPageCount == 3 && tailStats.arenaCount == 2);
        CHECK(tailStats.arenaMirrorReservedBytes == 3 * pageBytes);
        CHECK(tailStats.arenaMirrorCommittedBytes == 3 * pageBytes);
        CHECK(tailDirectory.PrepareSubmissionUpload(qd.Type, upload) == S_OK);
        CHECK(tailDirectory.SnapshotStats().arenaSubmitRefreshPages == tailStats.arenaSubmitRefreshPages + 3);
        CHECK(tailDirectory.SnapshotStats().arenaPageUploads == tailStats.arenaPageUploads + 3);
        CHECK(submitWait(upload.list.Get(), 28));
        CHECK(tailDirectory.PrepareSubmissionUpload(qd.Type, upload) == S_FALSE);
        CHECK(tailDirectory.UnmapArenaPage(first + 3));
        CHECK(tailDirectory.UnmapArenaPage(first));
        CHECK(tailDirectory.UnmapArenaPage(first + 2));
        const auto emptyMirror = tailDirectory.SnapshotStats();
        CHECK(emptyMirror.arenaPageCount == 0);
        CHECK(emptyMirror.arenaMirrorReservedBytes == 3 * pageBytes);
        CHECK(emptyMirror.arenaMirrorCommittedBytes == 0);
        CHECK(tailDirectory.MapPage(first + 3) && tailDirectory.MapPage(first) && tailDirectory.MapPage(first + 2));
        const auto recommittedMirror = tailDirectory.SnapshotStats();
        CHECK(recommittedMirror.arenaCount == 2);
        CHECK(recommittedMirror.arenaMirrorCommittedBytes == 3 * pageBytes);
        std::puts("PASS: partial arena budget and repeated slot reclamation preserve exact live dirty work");

        // Two packed sources: one valid header with an unmapped second
        // page, one whose header arrives only after recording. Force one
        // page per arena so late mapping must publish fresh copy indices.
        auto packedConfig = config;
        packedConfig.arenaBytes = pageBytes;
        packedConfig.defaultViewWindowBytes = pageBytes;
        ScarlettTranslatedPageDirectory packedDirectory;
        CHECK(SUCCEEDED(packedDirectory.Initialize(device.Get(), {}, ranges, &journal, packedConfig)));
        ComPtr<ID3D12DescriptorHeap> packedHeap;
        CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(packedHeap.GetAddressOf()))));
        auto packedRun = run;
        packedRun.visibleHeap = packedHeap.Get();
        packedRun.cpuStart = packedHeap->GetCPUDescriptorHandleForHeapStart();
        CHECK(SUCCEEDED(packedDirectory.RegisterHeapRun(packedRun)));
        CHECK(VirtualFree(memory.ptr + pageBytes, pageBytes, MEM_DECOMMIT));
        const uint32_t packedHeader[]{0x81020006u, 2u * pageBytes / 64u - 1u};
        std::memcpy(memory.ptr, packedHeader, sizeof(packedHeader));
        std::memset(memory.ptr + 2 * pageBytes, 0, sizeof(packedHeader));
        const uint64_t packedAddresses[]{address, address + 2 * pageBytes};
        ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> packedRefs;
        ScarlettTranslatedPageDirectory::DispatchPrepareRequest packedReq{};
        packedReq.cmdList = list.Get();
        packedReq.visibleHeap = packedHeap.Get();
        packedReq.frameIndex = 1;
        packedReq.rootAddresses = packedAddresses;
        packedReq.rootAddressCount = std::size(packedAddresses);
        packedReq.isBuilder = true;
        packedReq.recordingReferences = std::addressof(packedRefs);
        CHECK(packedDirectory.PrepareForDispatch(packedReq).ready);
        CHECK(packedRefs && packedRefs->packedSourceCandidates.at(address));
        CHECK(!packedRefs->packedSourceCandidates.at(packedAddresses[1]));
        CHECK(!packedDirectory.LookupPageEntry(first + 1, hidden));
        CHECK(!packedDirectory.LookupPageEntry(first + 3, hidden));
        CHECK(VirtualAlloc(memory.ptr + pageBytes, pageBytes, MEM_COMMIT, PAGE_READWRITE));
        std::memcpy(memory.ptr + 2 * pageBytes, packedHeader, sizeof(packedHeader));
        constexpr uint32_t latePackedWord = 0x5ABCD123u;
        std::memcpy(memory.ptr + 3 * pageBytes, &latePackedWord, sizeof(latePackedWord));
        ScarlettTranslatedPageDirectory::RecordingReferences* packedRecordings[]{packedRefs.Get()};
        CHECK(packedDirectory.PrepareSubmissionUpload(qd.Type, upload, nullptr, packedRecordings) == S_OK);
        CHECK(packedRefs->pages.size() == 4u);
        CHECK(packedDirectory.LookupPageEntry(first + 1, hidden));
        PageDirectoryEntry latePackedEntry{};
        CHECK(packedDirectory.LookupPageEntry(first + 3, latePackedEntry));
        CHECK(packedDirectory.BuildBindingForHeap(packedHeap.Get()).populatedCopyCount == 4u);
        CHECK(submitWait(upload.list.Get(), 29));
        CHECK(SUCCEEDED(allocatorB->Reset()));
        CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
        auto packedArena = PageDirectoryTestAccess::ArenaResource(packedDirectory, first + 3);
        CHECK(packedArena);
        barrier.Transition.pResource = packedArena.Get();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        listB->ResourceBarrier(1, &barrier);
        listB->CopyBufferRegion(readback.Get(), 0, packedArena.Get(), latePackedEntry.byteOffsetInCopy, sizeof(uint32_t));
        CHECK(SUCCEEDED(listB->Close()));
        CHECK(submitWait(listB.Get(), 30));
        void* packedData = nullptr;
        CHECK(SUCCEEDED(readback->Map(0, nullptr, &packedData)) && packedData);
        uint32_t packedWord = 0;
        std::memcpy(&packedWord, packedData, sizeof(packedWord));
        readback->Unmap(0, &noWrite);
        CHECK(packedWord == latePackedWord);
        CHECK(!packedDirectory.UnmapArenaPage(first + 3));
        packedRefs.Reset();
        CHECK(!packedDirectory.UnmapArenaPage(first + 3));
        upload = {};
        CHECK(packedDirectory.UnmapArenaPage(first + 3));
        packedDirectory.UnregisterHeap(packedHeap.Get());
        std::puts("PASS: packed BVH late header and same-frame missing page map at submission; GPU data exact and slots retained");

        // Verify refined builder classification and bounded ordinary UAV windows:
        // ordinary shaders with descriptor tables or view-address UAVs must never
        // classify as StructureBuilder or map oversized 4 MiB written windows.
        {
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

            // OrdinaryUavWriter with a written address on a 4-page allocation must
            // map ONLY 1 page (64 KiB), NOT the 4 MiB builder window, and must NOT
            // scan shifted 256-byte constants or probe packed BLAS headers.
            auto uavConfig = config;
            uavConfig.defaultWrittenWindowBytes = 4 * pageBytes;
            uavConfig.defaultViewWindowBytes = 4 * pageBytes;
            ScarlettTranslatedPageDirectory uavDir;
            CHECK(SUCCEEDED(uavDir.Initialize(device.Get(), {}, ranges, &journal, uavConfig)));
            ComPtr<ID3D12DescriptorHeap> uavHeap;
            CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(uavHeap.GetAddressOf()))));
            auto uavRun = run;
            uavRun.visibleHeap = uavHeap.Get();
            uavRun.cpuStart = uavHeap->GetCPUDescriptorHandleForHeapStart();
            CHECK(SUCCEEDED(uavDir.RegisterHeapRun(uavRun)));
            ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> uavRefs;
            const uint32_t shiftedConst = static_cast<uint32_t>((address + 2 * pageBytes) >> 8u);
            ScarlettTranslatedPageDirectory::DispatchPrepareRequest uavReq{};
            uavReq.cmdList = list.Get();
            uavReq.visibleHeap = uavHeap.Get();
            uavReq.frameIndex = 1;
            uavReq.writtenAddresses = &address;
            uavReq.writtenAddressCount = 1;
            uavReq.rootConstants = &shiftedConst;
            uavReq.rootConstantCount = 1;
            uavReq.isBuilder = false;
            uavReq.dispatchKind = SlotMemoryDispatchKind::OrdinaryUavWriter;
            uavReq.recordingReferences = std::addressof(uavRefs);
            CHECK(uavDir.PrepareForDispatch(uavReq).ready);
            PageDirectoryEntry uavEntry{};
            CHECK(uavDir.LookupPageEntry(first, uavEntry));
            CHECK(!uavDir.LookupPageEntry(first + 1, uavEntry));
            CHECK(!uavDir.LookupPageEntry(first + 2, uavEntry));
            CHECK(uavDir.SnapshotStats().arenaPageCount == 1u);

            // Repeated prepare with non-address root constants still hits the lock-free recording window path.
            const uint32_t nonAddrConsts[]{0x3F800000u, 0x40000000u, 42u, 0u};
            uavReq.rootConstants = nonAddrConsts;
            uavReq.rootConstantCount = static_cast<size_t>(std::size(nonAddrConsts));
            const auto beforeLf = uavDir.SnapshotStats();
            for (unsigned i = 0; i < 8; ++i) {
                CHECK(uavDir.PrepareForDispatch(uavReq).ready);
            }
            const auto afterLf = uavDir.SnapshotStats();
            CHECK(afterLf.arenaLockFreeWindowHits >= beforeLf.arenaLockFreeWindowHits + 8u);
            CHECK(afterLf.arenaRecordingWindowHits >= beforeLf.arenaRecordingWindowHits + 8u);

            // Multi-recording submission deduplicates overlapping arena pages in O(1),
            // and fresh command lists in the same frame hit the cross-list frame cache lock-free
            // while still pinning arena page leases into uavRefs2->pages.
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
            (void)uavDir.PrepareSubmissionUpload(qd.Type, dedupUpload, nullptr, dupRecs);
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
                    for (uint64_t iter = 0; iter < 16; ++iter) {
                        (void)uavDir.RefreshArenaPages(first, first + 1, 2u + iter + static_cast<uint64_t>(t));
                        PageDirectoryEntry e{};
                        if (!uavDir.LookupPageEntry(first, e)) {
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

            // A short, unaligned view ending exactly at the page boundary
            // must leave the following committed page unmapped.
            const uint64_t shortWindow = sizeof(uint32_t);
            const uint64_t shortAddress = address + pageBytes - shortWindow;
            uavReq.writtenAddresses = &shortAddress;
            uavReq.writtenAddressWindowBytes = &shortWindow;
            uavReq.frameIndex = 19ull;
            CHECK(uavDir.PrepareForDispatch(uavReq).ready);
            CHECK(uavDir.LookupPageEntry(first, uavEntry));
            CHECK(!uavDir.LookupPageEntry(first + 1, uavEntry));

            // Passing real writtenAddressWindowBytes maps the exact bounded span
            // (3 pages for 192 KiB) without over-mapping the 4th page.
            const uint64_t exactWindow = 3ull * pageBytes;
            uavReq.writtenAddresses = &address;
            uavReq.writtenAddressWindowBytes = &exactWindow;
            uavReq.frameIndex = 20;
            uavReq.recordingReferences = std::addressof(uavRefs);
            CHECK(uavDir.PrepareForDispatch(uavReq).ready);
            CHECK(uavDir.LookupPageEntry(first, uavEntry));
            CHECK(uavDir.LookupPageEntry(first + 1, uavEntry));
            CHECK(uavDir.LookupPageEntry(first + 2, uavEntry));
            CHECK(!uavDir.LookupPageEntry(first + 3, uavEntry));

            // PendingUploadSnapshot page leases must pin snapshotted arena pages
            // through upload retirement even after RecordingReferences is released.
            memory.ptr[2 * pageBytes] = 0xABu;
            ScarlettTranslatedPageDirectory::SubmissionUpload leaseUpload;
            ScarlettTranslatedPageDirectory::RecordingReferences* uavRecs[]{uavRefs.Get()};
            CHECK(uavDir.PrepareSubmissionUpload(qd.Type, leaseUpload, nullptr, uavRecs) == S_OK);
            CHECK(leaseUpload.list && !leaseUpload.leaseHolders.empty());
            uavRefs.Reset();
            CHECK(!uavDir.UnmapArenaPage(first + 2));
            leaseUpload = {};
            CHECK(uavDir.UnmapArenaPage(first + 2));
            uavDir.UnregisterHeap(uavHeap.Get());
            std::puts("PASS: refined builder classification, bounded ordinary UAV window, writtenAddressWindowBytes span, upload page leases, lock-free hits, and parallel out-of-lock sampling");
        }

        // Verify OCC pre-mirror validation, concurrent commit retry, retry
        // exhaustion fail-closed semantics, and real XMem A-B-A mid-read remaps.
        {
            struct HookState {
                ScarlettTranslatedPageDirectory* dir = nullptr;
                uint8_t* backing = nullptr;
                uint64_t baseAddr = 0ull;
                uint64_t targetPage = 0ull;
                std::atomic<uint32_t> readCalls{0u};
                std::atomic<bool> reentrant{false};
                enum class Mode { Normal, RaceOnceThenGood, ExhaustRetries, RemapMidRead } mode = Mode::Normal;
                uint32_t poisonWord = 0xBAD00001u;
                uint32_t goodWord = 0x600DF00Du;
                // Optional XMem remap callback state.
                void* remapVa = nullptr;
                ULONG_PTR remapPfn = 0u;
                using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
                MapFn mapFn = nullptr;
            };

            auto probeHook = [](void* rawCtx, uint64_t titleVa, size_t bytes) noexcept -> bool {
                const auto* st = static_cast<const HookState*>(rawCtx);
                return st && titleVa >= st->baseAddr &&
                       (titleVa - st->baseAddr) + bytes <= 4u * pageBytes;
            };
            auto readHook = [](void* rawCtx, uint64_t titleVa, void* dst, size_t bytes) noexcept -> bool {
                auto* st = static_cast<HookState*>(rawCtx);
                if (!st || !dst || titleVa < st->baseAddr ||
                    (titleVa - st->baseAddr) + bytes > 4u * pageBytes) {
                    return false;
                }
                const size_t off = static_cast<size_t>(titleVa - st->baseAddr);
                if (st->mode == HookState::Mode::Normal || st->reentrant.load(std::memory_order_acquire)) {
                    std::memcpy(dst, st->backing + off, bytes);
                    return true;
                }
                const uint32_t callIdx = st->readCalls.fetch_add(1u, std::memory_order_acq_rel);
                if (st->mode == HookState::Mode::RaceOnceThenGood && callIdx == 0u) {
                    // Return stale poison bytes for attempt 0 while a concurrent
                    // refresh commits a newer value and bumps sampleCommitSeq.
                    std::memcpy(dst, st->backing + off, bytes);
                    if (off == 0u && bytes >= sizeof(uint32_t)) {
                        std::memcpy(dst, &st->poisonWord, sizeof(uint32_t));
                    }
                    std::memcpy(st->backing, &st->goodWord, sizeof(uint32_t));
                    st->reentrant.store(true, std::memory_order_release);
                    (void)st->dir->RefreshArenaPages(st->targetPage, st->targetPage + 1u, 100u + callIdx);
                    st->reentrant.store(false, std::memory_order_release);
                    return true;
                }
                if (st->mode == HookState::Mode::ExhaustRetries) {
                    // Advance sampleCommitSeq on every attempt to exhaust all 3 retries.
                    std::memcpy(dst, st->backing + off, bytes);
                    if (off == 0u && bytes >= sizeof(uint32_t)) {
                        std::memcpy(dst, &st->poisonWord, sizeof(uint32_t));
                    }
                    const uint32_t bumpWord = 0x11110000u + callIdx;
                    std::memcpy(st->backing, &bumpWord, sizeof(uint32_t));
                    st->reentrant.store(true, std::memory_order_release);
                    (void)st->dir->RefreshArenaPages(st->targetPage, st->targetPage + 1u, 200u + callIdx);
                    st->reentrant.store(false, std::memory_order_release);
                    return true;
                }
                if (st->mode == HookState::Mode::RemapMidRead && callIdx == 0u && st->mapFn && st->remapVa) {
                    // Copy PFN A's poison bytes, then remap VA to PFN B before postIdentity runs.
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
            };

            HookState hook{};
            hook.backing = memory.ptr;
            hook.baseAddr = address;
            hook.targetPage = first;

            ScarlettTranslatedPageDirectory occDir;
            hook.dir = &occDir;
            auto occCfg = config;
            occCfg.probeReadable = probeHook;
            occCfg.readTitleBytes = readHook;
            occCfg.memoryHookContext = &hook;
            occCfg.useSharedWriteWatchJournal = false;
            CHECK(SUCCEEDED(occDir.Initialize(device.Get(), {}, ranges, nullptr, occCfg)));
            ComPtr<ID3D12DescriptorHeap> occHeap;
            CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(occHeap.GetAddressOf()))));
            auto occRun = run;
            occRun.visibleHeap = occHeap.Get();
            occRun.cpuStart = occHeap->GetCPUDescriptorHandleForHeapStart();
            CHECK(SUCCEEDED(occDir.RegisterHeapRun(occRun)));

            const uint32_t initWord = 0x10203040u;
            std::memcpy(memory.ptr, &initWord, sizeof(initWord));
            ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> occRefs;
            ScarlettTranslatedPageDirectory::DispatchPrepareRequest occReq{};
            occReq.cmdList = list.Get();
            occReq.visibleHeap = occHeap.Get();
            occReq.frameIndex = 1;
            occReq.rootAddresses = &address;
            occReq.rootAddressCount = 1;
            occReq.recordingReferences = std::addressof(occRefs);
            CHECK(occDir.PrepareForDispatch(occReq).ready);
            PageDirectoryEntry occEntry{};
            CHECK(occDir.LookupPageEntry(first, occEntry));

            // Case 1: Mid-read concurrent OCC commit rejects attempt 0's poison bytes
            // before touching cpuMirror, retries on attempt 1, and uploads goodWord.
            hook.readCalls.store(0u, std::memory_order_relaxed);
            hook.mode = HookState::Mode::RaceOnceThenGood;
            ScarlettTranslatedPageDirectory::SubmissionUpload occUpload;
            ScarlettTranslatedPageDirectory::RecordingReferences* occRecs[]{occRefs.Get()};
            CHECK(occDir.PrepareSubmissionUpload(qd.Type, occUpload, nullptr, occRecs) == S_OK);
            CHECK(occUpload.list && hook.readCalls.load() >= 2u);
            CHECK(submitWait(occUpload.list.Get(), 31));
            CHECK(SUCCEEDED(allocatorB->Reset()));
            CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
            auto occArena = PageDirectoryTestAccess::ArenaResource(occDir, first);
            CHECK(occArena);
            barrier.Transition.pResource = occArena.Get();
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            listB->ResourceBarrier(1, &barrier);
            listB->CopyBufferRegion(readback.Get(), 0, occArena.Get(), occEntry.byteOffsetInCopy, sizeof(uint32_t));
            CHECK(SUCCEEDED(listB->Close()));
            CHECK(submitWait(listB.Get(), 32));
            void* occData = nullptr;
            CHECK(SUCCEEDED(readback->Map(0, nullptr, &occData)) && occData);
            uint32_t observedWord = 0u;
            std::memcpy(&observedWord, occData, sizeof(observedWord));
            readback->Unmap(0, &noWrite);
            CHECK(observedWord == hook.goodWord);
            CHECK(observedWord != hook.poisonWord);
            occUpload = {};

            // Case 2: Persistent OCC contention exhausting all 3 retries MUST fail closed
            // with ERROR_PARTIAL_COPY instead of silently continuing submission.
            hook.readCalls.store(0u, std::memory_order_relaxed);
            hook.mode = HookState::Mode::ExhaustRetries;
            CHECK(occDir.PrepareSubmissionUpload(qd.Type, occUpload, nullptr, occRecs) ==
                  HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY));
            CHECK(!occUpload.list && !occUpload.allocator);
            CHECK(hook.readCalls.load() == 3u);
            hook.mode = HookState::Mode::Normal;
            occRefs.Reset();
            occDir.UnregisterHeap(occHeap.Get());
            std::puts("PASS: OCC pre-mirror validation rejects stale race bytes and retry exhaustion fails closed");

            // Case 3: Real XMem physical PFN A -> B mid-read remap and A-B-A reuse.
            if (const HMODULE xmemMod = TryLoadXMemDll(ctx.xmemPath)) {
                using VaFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
                using AllocFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
                using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
                using FreeFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
                const auto reserve = std::bit_cast<VaFn>(GetProcAddress(xmemMod, "XMemVirtualAlloc"));
                const auto alloc = std::bit_cast<AllocFn>(GetProcAddress(xmemMod, "XMemAllocatePhysicalPages"));
                const auto mapFn = std::bit_cast<MapFn>(GetProcAddress(xmemMod, "XMemMapPhysicalPages"));
                const auto freePages = std::bit_cast<FreeFn>(GetProcAddress(xmemMod, "XMemFreePhysicalPages"));
                if (reserve && alloc && mapFn && freePages) {
                    auto* abaVa = static_cast<uint8_t*>(
                        reserve(nullptr, pageBytes, 0x20406000u, 0x27ull, 0x1004u));
                    ULONG_PTR abaPfns[2]{};
                    ULONG_PTR abaCount = 2u;
                    CHECK(abaVa && alloc(0x280ull, &abaCount, abaPfns) && abaCount == 2u);
                    // Pre-populate PFN B with goodWord, then map PFN A initially.
                    CHECK(mapFn(abaVa, 1u, &abaPfns[1]) == abaVa);
                    const uint32_t wordB = 0xBEEF0002u;
                    std::memcpy(abaVa, &wordB, sizeof(wordB));
                    CHECK(mapFn(abaVa, 1u, &abaPfns[0]) == abaVa);
                    const uint32_t wordA1 = 0xAAAA0001u;
                    std::memcpy(abaVa, &wordA1, sizeof(wordA1));

                    const uint64_t abaAddr = reinterpret_cast<uint64_t>(abaVa);
                    const uint64_t abaPage = abaAddr / pageBytes;
                    HookState abaHook{};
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
                    auto abaCfg = config;
                    abaCfg.minTitleAddress = 0x10000ull;
                    abaCfg.probeReadable = probeHook;
                    abaCfg.readTitleBytes = readHook;
                    abaCfg.memoryHookContext = &abaHook;
                    abaCfg.useSharedWriteWatchJournal = false;
                    CHECK(SUCCEEDED(abaDir.Initialize(device.Get(), {}, nullptr, nullptr, abaCfg)));
                    ComPtr<ID3D12DescriptorHeap> abaHeap;
                    CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(abaHeap.GetAddressOf()))));
                    auto abaRun = run;
                    abaRun.visibleHeap = abaHeap.Get();
                    abaRun.cpuStart = abaHeap->GetCPUDescriptorHandleForHeapStart();
                    CHECK(SUCCEEDED(abaDir.RegisterHeapRun(abaRun)));

                    ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> abaRefs;
                    ScarlettTranslatedPageDirectory::DispatchPrepareRequest abaReq{};
                    abaReq.cmdList = list.Get();
                    abaReq.visibleHeap = abaHeap.Get();
                    abaReq.frameIndex = 1;
                    abaReq.rootAddresses = &abaAddr;
                    abaReq.rootAddressCount = 1;
                    abaReq.recordingReferences = std::addressof(abaRefs);
                    CHECK(abaDir.PrepareForDispatch(abaReq).ready);
                    PageDirectoryEntry abaEntry{};
                    CHECK(abaDir.LookupPageEntry(abaPage, abaEntry));

                    // Remap PFN A -> PFN B mid-read during submission: attempt 0 sees
                    // postIdentityMismatch, rejects poisonWord before touching cpuMirror,
                    // and retries onto PFN B cleanly.
                    abaHook.readCalls.store(0u, std::memory_order_relaxed);
                    abaHook.mode = HookState::Mode::RemapMidRead;
                    ScarlettTranslatedPageDirectory::SubmissionUpload abaUpload;
                    ScarlettTranslatedPageDirectory::RecordingReferences* abaRecs[]{abaRefs.Get()};
                    CHECK(abaDir.PrepareSubmissionUpload(qd.Type, abaUpload, nullptr, abaRecs) == S_OK);
                    CHECK(abaUpload.list && abaHook.readCalls.load() >= 2u);
                    CHECK(submitWait(abaUpload.list.Get(), 33));
                    auto abaArena = PageDirectoryTestAccess::ArenaResource(abaDir, abaPage);
                    CHECK(abaArena);
                    auto readAbaWord = [&](UINT64 fenceVal, uint32_t& outWord) {
                        if (FAILED(allocatorB->Reset())) return false;
                        if (FAILED(listB->Reset(allocatorB.Get(), nullptr))) return false;
                        barrier.Transition.pResource = abaArena.Get();
                        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                        listB->ResourceBarrier(1, &barrier);
                        listB->CopyBufferRegion(readback.Get(), 0, abaArena.Get(), abaEntry.byteOffsetInCopy, sizeof(uint32_t));
                        if (FAILED(listB->Close())) return false;
                        if (!submitWait(listB.Get(), fenceVal)) return false;
                        void* d = nullptr;
                        if (FAILED(readback->Map(0, nullptr, &d)) || !d) return false;
                        std::memcpy(&outWord, d, sizeof(outWord));
                        readback->Unmap(0, &noWrite);
                        return true;
                    };
                    uint32_t abaOut = 0u;
                    CHECK(readAbaWord(34, abaOut) && abaOut == wordB);

                    // Complete A-B-A cycle back to PFN A with updated contents and verify GPU sync.
                    abaHook.mode = HookState::Mode::Normal;
                    CHECK(mapFn(abaVa, 1u, &abaPfns[0]) == abaVa);
                    const uint32_t wordA2 = 0xAAAA0002u;
                    std::memcpy(abaVa, &wordA2, sizeof(wordA2));
                    abaUpload = {};
                    CHECK(abaDir.PrepareSubmissionUpload(qd.Type, abaUpload, nullptr, abaRecs) == S_OK);
                    CHECK(abaUpload.list && submitWait(abaUpload.list.Get(), 35));
                    CHECK(readAbaWord(36, abaOut) && abaOut == wordA2);

                    abaUpload = {};
                    abaRefs.Reset();
                    abaDir.UnregisterHeap(abaHeap.Get());
                    CHECK(mapFn(abaVa, 1u, nullptr) == abaVa && VirtualFree(abaVa, 0, MEM_RELEASE));
                    CHECK(freePages(2u, abaPfns));
                    std::puts("PASS: real XMem mid-read remap rejects torn bytes and completes A-B-A cycle cleanly");

                    // Case 4: Real XMem streaming unmap of an already-uploaded Active page
                    // must preserve its last committed GPU snapshot. A required page unmapped
                    // before its first snapshot must be hidden until it can be remapped.
                    // Covers both mappable placeholder pools (kind == -1 InvalidIdentity) and
                    // replaced 64 KiB regions (kind == 0, pfn == 0, unreadable).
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
                        auto unmapCfg = config;
                        unmapCfg.minTitleAddress = 0x10000ull;
                        unmapCfg.defaultViewWindowBytes = pageBytes;
                        unmapCfg.useSharedWriteWatchJournal = false;
                        CHECK(SUCCEEDED(unmapDir.Initialize(device.Get(), {}, nullptr, nullptr, unmapCfg)));
                        ComPtr<ID3D12DescriptorHeap> unmapHeap;
                        CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(unmapHeap.GetAddressOf()))));
                        auto unmapRun = run;
                        unmapRun.visibleHeap = unmapHeap.Get();
                        unmapRun.cpuStart = unmapHeap->GetCPUDescriptorHandleForHeapStart();
                        CHECK(SUCCEEDED(unmapDir.RegisterHeapRun(unmapRun)));

                        const uint64_t activeAddr = reinterpret_cast<uint64_t>(activeVa);
                        const uint64_t activePage = activeAddr / pageBytes;
                        const uint64_t splitAddr = reinterpret_cast<uint64_t>(activeSplitVa);
                        const uint64_t splitPage = splitAddr / pageBytes;
                        const uint64_t activeAddrs[2]{activeAddr, splitAddr};
                        ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> activeRefs;
                        ScarlettTranslatedPageDirectory::DispatchPrepareRequest activeReq{};
                        activeReq.cmdList = list.Get();
                        activeReq.visibleHeap = unmapHeap.Get();
                        activeReq.frameIndex = 1;
                        activeReq.rootAddresses = activeAddrs;
                        activeReq.rootAddressCount = 2;
                        activeReq.recordingReferences = std::addressof(activeRefs);
                        CHECK(unmapDir.PrepareForDispatch(activeReq).ready);
                        PageDirectoryEntry activeEntry{}, splitEntry{};
                        CHECK(unmapDir.LookupPageEntry(activePage, activeEntry));
                        CHECK(unmapDir.LookupPageEntry(splitPage, splitEntry));

                        // Initial upload promotes activePage to Active on the GPU.
                        ScarlettTranslatedPageDirectory::SubmissionUpload unmapUpload;
                        ScarlettTranslatedPageDirectory::RecordingReferences* activeRecs[]{activeRefs.Get()};
                        CHECK(unmapDir.PrepareSubmissionUpload(qd.Type, unmapUpload, nullptr, activeRecs) == S_OK);
                        CHECK(unmapUpload.list && submitWait(unmapUpload.list.Get(), 37));
                        unmapUpload = {};

                        // Free activeVa's physical PFN while mapped (kind == -1 InvalidIdentity)
                        // and unmap activeSplitVa back to reserved (kind == 0, pfn == 0, unreadable).
                        CHECK(freePages(1u, &unmapPfns[0]));
                        CHECK(mapFn(activeSplitVa, 1u, nullptr) == activeSplitVa);
                        CHECK(mapped_identity::QueryPageIdentity(activeAddr, pageBytes).kind == -1);
                        const auto beforeUnmapStats = unmapDir.SnapshotStats();
                        const HRESULT activeUnmapHr = unmapDir.PrepareSubmissionUpload(
                            qd.Type, unmapUpload, nullptr, activeRecs);
                        CHECK(SUCCEEDED(activeUnmapHr) && !unmapUpload.list);
                        const auto afterUnmapStats = unmapDir.SnapshotStats();
                        CHECK(afterUnmapStats.arenaInvalidIdentitySkips >= beforeUnmapStats.arenaInvalidIdentitySkips + 2ull);
                        CHECK(afterUnmapStats.gpuDirectorySynced);
                        auto activeArena = PageDirectoryTestAccess::ArenaResource(unmapDir, activePage);
                        CHECK(activeArena);
                        CHECK(SUCCEEDED(allocatorB->Reset()));
                        CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
                        barrier.Transition.pResource = activeArena.Get();
                        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                        listB->ResourceBarrier(1, &barrier);
                        listB->CopyBufferRegion(readback.Get(), 0, activeArena.Get(), activeEntry.byteOffsetInCopy, sizeof(uint32_t));
                        CHECK(SUCCEEDED(listB->Close()));
                        CHECK(submitWait(listB.Get(), 38));
                        void* activeData = nullptr;
                        CHECK(SUCCEEDED(readback->Map(0, nullptr, &activeData)) && activeData);
                        uint32_t preservedWord = 0u;
                        std::memcpy(&preservedWord, activeData, sizeof(preservedWord));
                        readback->Unmap(0, &noWrite);
                        CHECK(preservedWord == kActiveWord);

                        // Prepare a never-uploaded page, unmap it via XMem before its first
                        // upload, and verify submission hides the missing directory entry.
                        const uint64_t neverAddr = reinterpret_cast<uint64_t>(neverVa);
                        const uint64_t neverPage = neverAddr / pageBytes;
                        ComPtr<ScarlettTranslatedPageDirectory::RecordingReferences> neverRefs;
                        ScarlettTranslatedPageDirectory::DispatchPrepareRequest neverReq{};
                        neverReq.cmdList = list.Get();
                        neverReq.visibleHeap = unmapHeap.Get();
                        neverReq.frameIndex = 2;
                        neverReq.rootAddresses = &neverAddr;
                        neverReq.rootAddressCount = 1;
                        neverReq.recordingReferences = std::addressof(neverRefs);
                        CHECK(unmapDir.PrepareForDispatch(neverReq).ready);
                        CHECK(mapFn(neverVa, 1u, nullptr) == neverVa);
                        ScarlettTranslatedPageDirectory::RecordingReferences* neverRecs[]{neverRefs.Get()};
                        const HRESULT missingPageHr = unmapDir.PrepareSubmissionUpload(
                            qd.Type, unmapUpload, nullptr, neverRecs);
                        CHECK(SUCCEEDED(missingPageHr));
                        uint64_t unmapFenceValue = 39ull;
                        if (unmapUpload.list) {
                            CHECK(submitWait(unmapUpload.list.Get(), unmapFenceValue++));
                        }
                        PageDirectoryEntry missingEntry{};
                        CHECK(!unmapDir.LookupPageEntry(neverPage, missingEntry));
                        // Remap and verify clean recovery.
                        CHECK(mapFn(neverVa, 1u, &unmapPfns[2]) == neverVa);
                        std::memcpy(neverVa, &kNeverWord, sizeof(kNeverWord));
                        CHECK(unmapDir.PrepareSubmissionUpload(qd.Type, unmapUpload, nullptr, neverRecs) == S_OK);
                        CHECK(unmapUpload.list && submitWait(unmapUpload.list.Get(), unmapFenceValue++));
                        PageDirectoryEntry neverEntry{};
                        CHECK(unmapDir.LookupPageEntry(neverPage, neverEntry));
                        auto neverArena = PageDirectoryTestAccess::ArenaResource(unmapDir, neverPage);
                        CHECK(neverArena);
                        CHECK(SUCCEEDED(allocatorB->Reset()));
                        CHECK(SUCCEEDED(listB->Reset(allocatorB.Get(), nullptr)));
                        barrier.Transition.pResource = neverArena.Get();
                        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                        listB->ResourceBarrier(1, &barrier);
                        listB->CopyBufferRegion(readback.Get(), 0, neverArena.Get(), neverEntry.byteOffsetInCopy, sizeof(uint32_t));
                        CHECK(SUCCEEDED(listB->Close()));
                        CHECK(submitWait(listB.Get(), unmapFenceValue++));
                        void* neverData = nullptr;
                        CHECK(SUCCEEDED(readback->Map(0, nullptr, &neverData)) && neverData);
                        uint32_t recoveredWord = 0u;
                        std::memcpy(&recoveredWord, neverData, sizeof(recoveredWord));
                        readback->Unmap(0, &noWrite);
                        CHECK(recoveredWord == kNeverWord);
                        unmapUpload = {};
                        activeRefs.Reset();
                        neverRefs.Reset();
                        unmapDir.UnregisterHeap(unmapHeap.Get());
                        CHECK(mapFn(activeVa, 1u, nullptr) == activeVa &&
                              VirtualFree(activeVa, 0, MEM_RELEASE));
                        CHECK(VirtualFree(activeSplitVa, 0, MEM_RELEASE));
                        CHECK(mapFn(neverVa, 1u, nullptr) == neverVa && VirtualFree(neverVa, 0, MEM_RELEASE));
                        CHECK(freePages(2u, &unmapPfns[1]));
                        std::puts("PASS: real XMem unmap preserves Active snapshots, hides missing initial pages, and recovers after remap");
                    }
                }
            } else {
                CHECK(!ctx.requireXmem && ctx.xmemPath.empty());
                std::puts("SKIP: real XMem mid-read remap and unmap tests (xmem.dll unavailable)");
            }
        }
        uint64_t pressureFence = 41ull;
        CHECK(CheckArenaPressure(device.Get(), list.Get(), [&](ID3D12CommandList* command) {
            return submitWait(command, ++pressureFence);
        }) == 0);

        // Regression tests for V2 BVH pinning, >4 MiB builder span, unaligned
        // TitleBuffer write opening, and mid-frame GPU fault draining.
        {
            // (a) Full-extent BVH output pinning: all 3 pages of a 3-page BVH
            //     output stay pinned under eviction, not just page 0.
            struct TestMem {
                uint8_t* ptr = nullptr;
                explicit TestMem(size_t bytes)
                {
                    for (uintptr_t va = 0x1c00000000ull;
                         va < 0x1d00000000ull && !ptr;
                         va += 0x1000000ull) {
                        ptr = static_cast<uint8_t*>(VirtualAlloc(
                            reinterpret_cast<void*>(va), bytes,
                            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                    }
                }
                ~TestMem() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
            };
            TestMem bvhMem(7u * pageBytes);
            CHECK(bvhMem.ptr);
            const uint64_t bvhBase = reinterpret_cast<uint64_t>(bvhMem.ptr);
            const uint64_t bvhFirst = bvhBase / pageBytes;
            ScarlettTranslatedPageDirectory::Config bvhCfg = config;
            bvhCfg.minTitleAddress = 0x10000ull;
            bvhCfg.arenaBytes = 6u * pageBytes;
            bvhCfg.maxArenaPages = 6u;
            bvhCfg.defaultWrittenWindowBytes = 2u * pageBytes;
            bvhCfg.defaultViewWindowBytes = pageBytes;
            bvhCfg.useSharedWriteWatchJournal = false;
            ScarlettTranslatedPageDirectory bvhDir;
            CHECK(SUCCEEDED(bvhDir.Initialize(device.Get(), {}, nullptr, nullptr, bvhCfg)));
            ComPtr<ID3D12DescriptorHeap> bvhHeap;
            CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(bvhHeap.GetAddressOf()))));
            auto bvhRun = run;
            bvhRun.visibleHeap = bvhHeap.Get();
            bvhRun.cpuStart = bvhHeap->GetCPUDescriptorHandleForHeapStart();
            CHECK(SUCCEEDED(bvhDir.RegisterHeapRun(bvhRun)));

            const uint64_t bvhSpanBytes = 3u * pageBytes;
            ScarlettTranslatedPageDirectory::BvhBuildCompletionTicket bvhTicket{};
            ScarlettTranslatedPageDirectory::DispatchPrepareRequest bvhReq{};
            bvhReq.cmdList = list.Get();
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
            // Fill the remaining 3 arena slots with non-BVH pages and upload all 6.
            CHECK(bvhDir.MapPage(bvhFirst + 3u));
            CHECK(bvhDir.MapPage(bvhFirst + 4u));
            CHECK(bvhDir.MapPage(bvhFirst + 5u));
            ScarlettTranslatedPageDirectory::SubmissionUpload bvhUp;
            CHECK(bvhDir.PrepareSubmissionUpload(qd.Type, bvhUp) == S_OK);
            CHECK(bvhUp.list && submitWait(bvhUp.list.Get(), ++pressureFence));
            bvhUp = {};
            // Advance frame so non-BVH pages are Tier-3 evictable, then map a 7th page.
            ScarlettTranslatedPageDirectory::DispatchPrepareRequest advReq{};
            advReq.cmdList = list.Get();
            advReq.visibleHeap = bvhHeap.Get();
            advReq.frameIndex = 12ull;
            CHECK(bvhDir.PrepareForDispatch(advReq).ready);
            CHECK(bvhDir.MapPage(bvhFirst + 6u));
            PageDirectoryEntry e{};
            CHECK(bvhDir.LookupPageEntry(bvhFirst + 0u, e));
            CHECK(bvhDir.LookupPageEntry(bvhFirst + 1u, e));
            CHECK(bvhDir.LookupPageEntry(bvhFirst + 2u, e));
            CHECK(bvhDir.LookupPageEntry(bvhFirst + 6u, e));
            bvhDir.UnregisterHeap(bvhHeap.Get());
            std::puts("PASS: full-extent BVH output pins pages 0..N-1 against eviction");

            // (b) StructureBuilder lifts defaultWrittenWindowBytes cap when authoritative
            //     writtenAddressWindowBytes exceeds defaultWrittenWindowBytes.
            ScarlettTranslatedPageDirectory spanDir;
            auto spanCfg = bvhCfg;
            spanCfg.arenaBytes = 8u * pageBytes;
            spanCfg.maxArenaPages = 8u;
            spanCfg.defaultWrittenWindowBytes = 2u * pageBytes;
            CHECK(SUCCEEDED(spanDir.Initialize(device.Get(), {}, nullptr, nullptr, spanCfg)));
            ComPtr<ID3D12DescriptorHeap> spanHeap;
            CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(spanHeap.GetAddressOf()))));
            auto spanRun = run;
            spanRun.visibleHeap = spanHeap.Get();
            spanRun.cpuStart = spanHeap->GetCPUDescriptorHandleForHeapStart();
            CHECK(SUCCEEDED(spanDir.RegisterHeapRun(spanRun)));
            const uint64_t largeSpan = 6u * pageBytes;
            ScarlettTranslatedPageDirectory::DispatchPrepareRequest spanReq{};
            spanReq.cmdList = list.Get();
            spanReq.visibleHeap = spanHeap.Get();
            spanReq.frameIndex = 1ull;
            spanReq.writtenAddresses = &bvhBase;
            spanReq.writtenAddressCount = 1u;
            spanReq.writtenAddressWindowBytes = &largeSpan;
            spanReq.isBuilder = true;
            spanReq.dispatchKind = SlotMemoryDispatchKind::StructureBuilder;
            CHECK(spanDir.PrepareForDispatch(spanReq).ready);
            for (uint64_t p = 0u; p < 6u; ++p) {
                CHECK(spanDir.LookupPageEntry(bvhFirst + p, e));
            }
            CHECK(!spanDir.LookupPageEntry(bvhFirst + 6u, e));

            // (c) Multi-point GPU fault drain within the same frameIndex.
            if (spanDir.SnapshotStats().faultBufferCpuMapped) {
                ID3D12Resource* faultRes = spanDir.FaultResource();
                CHECK(faultRes != nullptr);
                void* mappedFault = nullptr;
                CHECK(SUCCEEDED(faultRes->Map(0u, nullptr, &mappedFault)) && mappedFault);
                auto* faultWords = static_cast<uint32_t*>(mappedFault);
                faultWords[1] = static_cast<uint32_t>(bvhFirst + 6u);
                faultRes->Unmap(0u, nullptr);
                // Re-prepare with the EXACT SAME frameIndex (1ull) and verify fault drained.
                ScarlettTranslatedPageDirectory::DispatchPrepareRequest sameFrameReq{};
                sameFrameReq.cmdList = list.Get();
                sameFrameReq.visibleHeap = spanHeap.Get();
                sameFrameReq.frameIndex = 1ull;
                CHECK(spanDir.PrepareForDispatch(sameFrameReq).ready);
                CHECK(spanDir.LookupPageEntry(bvhFirst + 6u, e));
                CHECK(spanDir.SnapshotStats().faultsDrained >= 1ull);
                std::puts("PASS: mid-frame GPU fault drain maps faulted page without waiting for next frame");
            }
            spanDir.UnregisterHeap(spanHeap.Get());
            std::puts("PASS: StructureBuilder maps authoritative written spans exceeding defaultWrittenWindowBytes");

            // (d) A write into the unaligned head resolves the projection by byte
            //     address and opens its complete interior pages for GPU writes.
            auto tbReg = ScarlettResourceAddressRegistry::Create();
            CHECK(tbReg != nullptr);
            D3D12_HEAP_PROPERTIES tbHeapProps{};
            tbHeapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC tbDesc{};
            tbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            tbDesc.Width = 4u * pageBytes;
            tbDesc.Height = 1u;
            tbDesc.DepthOrArraySize = 1u;
            tbDesc.MipLevels = 1u;
            tbDesc.SampleDesc.Count = 1u;
            tbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            tbDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> tbRes;
            CHECK(SUCCEEDED(device->CreateCommittedResource(
                &tbHeapProps, D3D12_HEAP_FLAG_NONE, &tbDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(tbRes.GetAddressOf()))));
            const uint64_t unalignedVa = bvhBase + 4096ull;
            const uint64_t tbSpan = 3u * pageBytes;
            auto tbRegHandle = tbReg->RegisterProjectedBuffer(unalignedVa, tbSpan, tbRes.Get(), pageBytes);
            CHECK(tbRegHandle.Valid());
            ScarlettTranslatedPageDirectory tbDir;
            auto tbCfg = bvhCfg;
            tbCfg.arenaBytes = 4u * pageBytes;
            tbCfg.maxArenaPages = 4u;
            tbCfg.defaultViewWindowBytes = 2u * pageBytes;
            CHECK(SUCCEEDED(tbDir.Initialize(device.Get(), tbReg, nullptr, nullptr, tbCfg)));
            ComPtr<ID3D12DescriptorHeap> tbHeap;
            CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(tbHeap.GetAddressOf()))));
            auto tbRun = run;
            tbRun.visibleHeap = tbHeap.Get();
            tbRun.cpuStart = tbHeap->GetCPUDescriptorHandleForHeapStart();
            CHECK(SUCCEEDED(tbDir.RegisterHeapRun(tbRun)));
            CHECK(!tbDir.LookupPageEntry(bvhFirst + 1u, e));
            CHECK(tbDir.SnapshotStats().titleBuffersOpenedForWrite == 0ull);
            ScarlettTranslatedPageDirectory::DispatchPrepareRequest tbReq{};
            tbReq.cmdList = list.Get();
            tbReq.visibleHeap = tbHeap.Get();
            tbReq.frameIndex = 1ull;
            tbReq.writtenAddresses = &unalignedVa;
            tbReq.writtenAddressCount = 1u;
            tbReq.writtenAddressWindowBytes = &tbSpan;
            tbReq.dispatchKind = SlotMemoryDispatchKind::OrdinaryUavWriter;
            CHECK(tbDir.PrepareForDispatch(tbReq).ready);
            CHECK(tbDir.SnapshotStats().titleBuffersOpenedForWrite >= 1ull);
            CHECK(tbDir.LookupPageEntry(bvhFirst + 1u, e) &&
                  !pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
            CHECK(tbDir.LookupPageEntry(bvhFirst + 2u, e) &&
                  !pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
            CHECK(tbDir.IsWritableTitleBufferRange(
                bvhBase + pageBytes, pageBytes, tbRes.Get(), 2u * pageBytes - 4096ull));

            // A written span can start in the arena and discover a native
            // buffer on its second page. The new page must allow GPU stores.
            auto singlePageDesc = tbDesc;
            // The registry's address span is at least the native buffer width.
            singlePageDesc.Width = pageBytes;
            ComPtr<ID3D12Resource> singlePageBuffer;
            CHECK(SUCCEEDED(device->CreateCommittedResource(
                &tbHeapProps, D3D12_HEAP_FLAG_NONE, &singlePageDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(singlePageBuffer.GetAddressOf()))));
            const uint64_t lateWriteVa = bvhBase + 3u * pageBytes;
            const uint64_t twoPages = 2u * pageBytes;
            auto lateRegistration = tbReg->Register(
                lateWriteVa + pageBytes, pageBytes, singlePageBuffer.Get(), &singlePageDesc);
            CHECK(lateRegistration.Valid());
            CHECK(tbDir.MapPage(bvhFirst + 3u));
            CHECK(!tbDir.LookupPageEntry(bvhFirst + 4u, e));
            tbReq.writtenAddresses = &lateWriteVa;
            tbReq.writtenAddressWindowBytes = &twoPages;
            CHECK(tbDir.PrepareForDispatch(tbReq).ready);
            CHECK(tbDir.LookupPageEntry(bvhFirst + 4u, e) &&
                  !pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));

            // Cache a two-page read, then write only the first, arena-backed
            // page. A later two-page write must still open the native suffix.
            const uint64_t sharedVa = bvhBase + 5u * pageBytes;
            auto suffixRegistration = tbReg->Register(
                sharedVa + pageBytes, pageBytes, singlePageBuffer.Get(), &singlePageDesc);
            CHECK(suffixRegistration.Valid());
            CHECK(!tbDir.LookupPageEntry(bvhFirst + 6u, e));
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
            CHECK(tbDir.LookupPageEntry(bvhFirst + 6u, e) &&
                  pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
            const auto readWindow = tbRefs->preparedArenaWindows.find(bvhFirst + 5u);
            CHECK(readWindow != tbRefs->preparedArenaWindows.end() &&
                  readWindow->second.endPage == bvhFirst + 7u && !readWindow->second.writableOpened);
            const uint64_t onePage = pageBytes;
            tbReq.writtenAddresses = &sharedVa;
            tbReq.writtenAddressWindowBytes = &onePage;
            tbReq.recordingReferences = std::addressof(tbRefs);
            CHECK(tbDir.PrepareForDispatch(tbReq).ready);
            CHECK(tbDir.LookupPageEntry(bvhFirst + 6u, e) &&
                  pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
            tbReq.writtenAddressWindowBytes = &twoPages;
            CHECK(tbDir.PrepareForDispatch(tbReq).ready);
            CHECK(tbDir.LookupPageEntry(bvhFirst + 6u, e) &&
                  !pc_compat::translated_shader_cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
            tbRegHandle.Reset();
            CHECK(tbDir.UnregisterTitleBufferBinding(tbRes.Get(), unalignedVa));
            tbDir.UnregisterHeap(tbHeap.Get());
            std::puts("PASS: TitleBuffer write permissions cover unaligned and late-mapped pages without widening cached writes");
        }
    }
    directory.UnregisterHeap(heap.Get());
    std::puts("PASS: native GPU page directory crosses an unmapped hole and refreshes a same-frame journal write");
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
        auto backingBudget = std::make_shared<ScarlettVramBudget>();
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
        CHECK(SUCCEEDED(bvhDir.Initialize(device, {}, bvhRanges, &bvhJournal, bvhCfg)));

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
        CHECK(bvhDir.LookupPageEntry(blasPageIdx, blasEntry));
        CHECK(translated_shader_cache::DecodePageDirectoryCopyIndex(blasEntry.copyIndexAndFlags) != 0u);

        // (2b) First submission uploads packedVa; record its arena slot.
        PageDirectoryEntry packedBefore{};
        CHECK(bvhDir.LookupPageEntry(packedPageIdx, packedBefore));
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
        CHECK(bvhDir.LookupPageEntry(packedPageIdx, packedAfter));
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
        CHECK(lazyDir.LookupPageEntry(kKeepVa >> ScarlettTranslatedPageDirectory::kPageShift, keepEntry));
        CHECK(translated_shader_cache::DecodePageDirectoryCopyIndex(keepEntry.copyIndexAndFlags) != 0u);
        CHECK(lazyDir.IsWritableTitleBufferRange(kKeepVa, 4096u, bufKeep.Get(), 0u));
        PageDirectoryEntry dropEntry{};
        CHECK(!lazyDir.LookupPageEntry(kDropVa >> ScarlettTranslatedPageDirectory::kPageShift, dropEntry) ||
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

    ComPtr<ID3D12Device> device;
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
            const HMODULE d3d = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            const auto create = d3d ? std::bit_cast<decltype(&D3D12CreateDevice)>(
                GetProcAddress(d3d, "D3D12CreateDevice")) : nullptr;
            if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf())))) {
                return CaseResult::Blocked("failed to create D3D12 device");
            }
        }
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
             return ToCaseResult(CheckWritableBufferAliasFamily(MakePageDirCtx(ctx, device.Get()), false, &detail), detail);
         }},
        {"cold_writable_buffer_family", "alias", nullptr, kDepGpu | kDepXmem, true, false, false,
         "Cold writable alias family publication and stale attach rejection",
         [&](const CaseContext& ctx) {
             std::string detail;
             return ToCaseResult(CheckWritableBufferAliasFamily(MakePageDirCtx(ctx, device.Get()), true, &detail), detail);
         }},
        {"physical_alias_stress", "alias", nullptr, kDepGpu | kDepXmem, true, false, false,
         "Physical alias 8 MiB A-B-A remap stress with GPU readback",
         [&](const CaseContext& ctx) {
             std::string detail;
             return ToCaseResult(CheckPhysicalAliasArenaStress(MakePageDirCtx(ctx, device.Get()), &detail), detail);
         }},
        {"static_graphics_native_heap", "inplace", nullptr, kDepGpu | kDepXmem, true, false, false,
         "Native static graphics in-place heap import and live reads",
         [&](const CaseContext& ctx) {
             std::string detail;
             return ToCaseResult(CheckStaticGraphicsNativeHeap(MakePageDirCtx(ctx, device.Get()), &detail), detail);
         }},
        {"inplace_heap_capability_matrix", "inplace", nullptr, kDepGpu, true, false, false,
         "Three-API in-place heap capability matrix and telemetry",
         [&](const CaseContext& ctx) {
             return ToCaseResult(CheckInPlaceHeapCapabilityMatrix(MakePageDirCtx(ctx, device.Get())), {});
         }},
        {"page_directory_core_pipeline", "directory", nullptr, kDepGpu | kDepXmem, true, false, false,
         "Page directory refresh, BVH pinning, readback, OCC, XMem remap/unmap, pressure, TitleBuffer perms",
         [&](const CaseContext& ctx) {
             return ToCaseResult(CheckPageDirectoryCorePipeline(MakePageDirCtx(ctx, device.Get())), {});
         }},
        {"registry_va_mutation_and_budget", "registry", nullptr, kDepGpu, true, false, false,
         "Registry VA mutation callbacks and shared native texture budget",
         [&](const CaseContext&) {
             return ToCaseResult(CheckRegistryVaMutationAndBudget(device.Get()), {});
         }},
        {"sw_bvh_tlas_and_va_reuse", "bvh", nullptr, kDepGpu, true, false, false,
         "Phase 6B SW-BVH TLAS upload scan and packed BVH VA reuse",
         [&](const CaseContext&) {
             return ToCaseResult(CheckSwBvhTlasAndVaReuse(device.Get()), {});
         }},
        {"configure_lazy_backfill", "directory", nullptr, kDepGpu, true, false, false,
         "Phase 10.5A ConfigureLazy startup TitleBuffer backfill",
         [&](const CaseContext&) {
             return ToCaseResult(CheckConfigureLazyBackfill(device.Get()), {});
         }},
        {"readback_sse_differential", "readback", nullptr, kDepGpu, true, false, false,
         "Phase 11A single-pass SSE differential PlacedBufferReadback::Publish",
         [&](const CaseContext&) {
             return ToCaseResult(CheckReadbackSseDifferential(device.Get()), {});
         }},
        {"readback_touched_pages_and_guard", "readback", nullptr, kDepGpu, true, false, false,
         "Phase 12A touched-page publish and Phase 13A MEM_PRIVATE RO-guard",
         [&](const CaseContext&) {
             return ToCaseResult(CheckReadbackTouchedPagesAndGuard(device.Get()), {});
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
             return ToCaseResult(CheckPhase15RoGuardXmem(MakePageDirCtx(ctx, device.Get()), &detail), detail);
         }},
    };

    return RunSuite(cfg, cases, argc, argv);
}
