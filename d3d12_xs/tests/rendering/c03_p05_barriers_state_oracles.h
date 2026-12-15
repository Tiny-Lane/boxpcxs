#pragma once

// Self-contained C03 (Barrier Normalization, Split/Alias/Copy/RT/DS/UAV & External
// Pass State Contract), P04 (Duplicate Barrier Coalescing), and P05 (Fixed-Function
// State Deduplication & Clobber-Epoch Invalidation) CPU + Real GPU / D3D12 Debug
// Layer regression oracles.
//
// Header-only: include directly in any test TU linked against d3d12_xs inputs and
// register with RegisterC03P05BarriersStateOracleCases(cases).
// Requires zero extra static .lib dependencies.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "../../core/d3d12_xs_internal.h"
#include "../../core/binding/cmdlist_binding_internal.h"
#include "../../core/cmdlist/cmdlist_core_internal.h"
#include "../../core/cmdlist/cmdlist_barriers_state.h"
#include "../../core/queue_state/queue_state_internal.h"
#include "../../core/uma/uma_buffer_refresh.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../scarlett_resource_proxy.h"
#include "../../test_common_runner.h"
#include "../../../common/scarlett_native_unwrap.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pc_compat::tests::c03_p05_oracles {

namespace detail {

using Microsoft::WRL::ComPtr;
using pc_compat::d3d12_internal::ScarlettCommandList;
using pc_compat::test_runner::CaseContext;
using pc_compat::test_runner::CaseOutcome;
using pc_compat::test_runner::CaseResult;

inline constexpr UINT64 AlignUpU64(UINT64 value, UINT64 alignment) noexcept
{
    return (value + (alignment - 1ull)) & ~(alignment - 1ull);
}

inline bool ChannelNear(uint8_t actual, uint8_t expected, int tolerance = 2) noexcept
{
    const int diff = static_cast<int>(actual) - static_cast<int>(expected);
    return diff >= -tolerance && diff <= tolerance;
}

inline bool CompileTestHlsl(
    const char* src,
    const char* sourceName,
    const char* entryPoint,
    const char* profile,
    std::vector<uint8_t>& outBytecode,
    std::string& outErr)
{
    using D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR,
        UINT, UINT, ID3DBlob**, ID3DBlob**);
    static const D3DCompileFn s_compile = []() noexcept -> D3DCompileFn {
        HMODULE mod = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) {
            mod = LoadLibraryW(L"d3dcompiler_47.dll");
        }
        return mod ? reinterpret_cast<D3DCompileFn>(GetProcAddress(mod, "D3DCompile")) : nullptr;
    }();
    if (!s_compile) {
        outErr = "d3dcompiler_47.dll / D3DCompile unavailable";
        return false;
    }
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> err;
    const HRESULT hr = s_compile(
        src, std::strlen(src), sourceName, nullptr, nullptr,
        entryPoint, profile, 0u, 0u, code.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !code || code->GetBufferSize() == 0u) {
        if (err && err->GetBufferPointer() && err->GetBufferSize() > 0u) {
            outErr.assign(
                static_cast<const char*>(err->GetBufferPointer()),
                (std::min)(err->GetBufferSize(), static_cast<SIZE_T>(256u)));
        } else {
            char buf[64]{};
            std::snprintf(buf, sizeof(buf), "D3DCompile failed hr=0x%08lX", static_cast<DWORD>(hr));
            outErr = buf;
        }
        return false;
    }
    outBytecode.resize(code->GetBufferSize());
    std::memcpy(outBytecode.data(), code->GetBufferPointer(), code->GetBufferSize());
    return true;
}

struct ResourceCleanupGuard {
    std::vector<ID3D12Resource*> tracked;

    void Track(ID3D12Resource* res)
    {
        if (!res) {
            return;
        }
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(res);
        tracked.push_back(res);
    }

    ~ResourceCleanupGuard()
    {
        auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
        for (ID3D12Resource* res : tracked) {
            if (res) {
                tracker.ForgetResource(res);
            }
        }
    }
};

struct DebugGpuContext {
    using PfnGetDebug = HRESULT(WINAPI*)(REFIID, void**);
    using PfnCreateDevice = decltype(&D3D12CreateDevice);
    using PfnSerializeRoot = decltype(&D3D12SerializeRootSignature);
    using PfnCreateDxgiFactory1 = HRESULT(WINAPI*)(REFIID, void**);

    HMODULE d3d12Mod = nullptr;
    HMODULE dxgiMod = nullptr;
    PfnSerializeRoot serializeRoot = nullptr;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> infoQueue;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Fence> fence;
    UINT64 nextFenceValue = 1ull;
    bool pushedFilter = false;
    bool depthBoundsSupported = false;

    ~DebugGpuContext()
    {
        if (infoQueue && pushedFilter) {
            infoQueue->PopStorageFilter();
            pushedFilter = false;
        }
        if (device) {
            pc_compat::d3d12_internal::ForgetUmaBufferPrologueDevice(device.Get());
        }
        fence.Reset();
        allocator.Reset();
        queue.Reset();
        infoQueue.Reset();
        device.Reset();
        if (dxgiMod) {
            FreeLibrary(dxgiMod);
            dxgiMod = nullptr;
        }
        if (d3d12Mod) {
            FreeLibrary(d3d12Mod);
            d3d12Mod = nullptr;
        }
    }

    bool Init(std::string& outBlockReason, bool gpuValidation = false, bool allowWarp = true)
    {
        d3d12Mod = LoadLibraryW(L"d3d12.dll");
        if (!d3d12Mod) {
            outBlockReason = "d3d12.dll unavailable";
            return false;
        }
        const auto getDebug = std::bit_cast<PfnGetDebug>(
            GetProcAddress(d3d12Mod, "D3D12GetDebugInterface"));
        const auto createDevice = std::bit_cast<PfnCreateDevice>(
            GetProcAddress(d3d12Mod, "D3D12CreateDevice"));
        serializeRoot = std::bit_cast<PfnSerializeRoot>(
            GetProcAddress(d3d12Mod, "D3D12SerializeRootSignature"));
        if (!getDebug || !createDevice || !serializeRoot) {
            outBlockReason = "d3d12.dll exports incomplete";
            return false;
        }

        ComPtr<ID3D12Debug> debugController;
        if (FAILED(getDebug(IID_PPV_ARGS(debugController.GetAddressOf()))) || !debugController) {
            outBlockReason = "D3D12 Debug Layer (D3D12GetDebugInterface) unavailable";
            return false;
        }
        debugController->EnableDebugLayer();
        if (gpuValidation) {
            ComPtr<ID3D12Debug1> gpuDebug;
            if (FAILED(debugController.As(&gpuDebug)) || !gpuDebug) {
                outBlockReason = "D3D12 GPU-based validation unavailable";
                return false;
            }
            gpuDebug->SetEnableGPUBasedValidation(TRUE);
        }

        HRESULT hr = createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()));
        if (allowWarp && (FAILED(hr) || !device)) {
            dxgiMod = LoadLibraryW(L"dxgi.dll");
            const auto createFactory = dxgiMod
                ? std::bit_cast<PfnCreateDxgiFactory1>(GetProcAddress(dxgiMod, "CreateDXGIFactory1"))
                : nullptr;
            ComPtr<IDXGIFactory4> factory;
            ComPtr<IDXGIAdapter1> warp;
            if (createFactory &&
                SUCCEEDED(createFactory(IID_PPV_ARGS(factory.GetAddressOf()))) &&
                SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.GetAddressOf())))) {
                hr = createDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()));
            }
        }
        if (FAILED(hr) || !device) {
            outBlockReason = allowWarp ? "D3D12CreateDevice failed (default adapter and WARP)"
                                       : "D3D12CreateDevice failed (default hardware adapter)";
            return false;
        }

        if (FAILED(device.As(&infoQueue)) || !infoQueue) {
            outBlockReason = "ID3D12InfoQueue unavailable despite EnableDebugLayer";
            return false;
        }
        if (SUCCEEDED(infoQueue->PushEmptyStorageFilter())) {
            pushedFilter = true;
        }
        infoQueue->ClearStoredMessages();

        D3D12_FEATURE_DATA_D3D12_OPTIONS2 opts2{};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &opts2, sizeof(opts2)))) {
            depthBoundsSupported = (opts2.DepthBoundsTestSupported != FALSE);
        }

        const D3D12_COMMAND_QUEUE_DESC qDesc{};
        if (FAILED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue.GetAddressOf()))) ||
            FAILED(device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf()))) ||
            FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
            outBlockReason = "D3D12 queue/allocator/fence creation failed";
            return false;
        }
        return true;
    }

    using ScarlettListPtr = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>;

    ScarlettListPtr CreateScarlettList(
        ID3D12CommandAllocator* alloc = nullptr,
        bool graphicsBinding = true,
        bool computeBinding = true) const
    {
        ScarlettListPtr nullList(nullptr, &ScarlettCommandList::Release);
        ID3D12CommandAllocator* const targetAlloc = alloc ? alloc : allocator.Get();
        if (!device || !targetAlloc) {
            return nullList;
        }
        ComPtr<ID3D12GraphicsCommandList> native;
        if (FAILED(device->CreateCommandList(
                0u, D3D12_COMMAND_LIST_TYPE_DIRECT, targetAlloc, nullptr, IID_PPV_ARGS(native.GetAddressOf())))) {
            return nullList;
        }
        ScarlettListPtr list(
            new ScarlettCommandList(std::move(native), targetAlloc, false, nullptr),
            &ScarlettCommandList::Release);
        list->titleListType = D3D12_COMMAND_LIST_TYPE_DIRECT;
        const auto* const vtable =
            pc_compat::d3d12_internal::GetScarlettCommandListVTable(graphicsBinding, computeBinding, false);
        if (!list->stream.Initialize(vtable, 64u)) {
            return nullList;
        }
        return list;
    }

    HRESULT CreateBuffer(
        D3D12_HEAP_TYPE heapType,
        UINT64 bytes,
        D3D12_RESOURCE_STATES initialState,
        D3D12_RESOURCE_FLAGS flags,
        ComPtr<ID3D12Resource>& out,
        ResourceCleanupGuard& cleanup) const
    {
        const D3D12_HEAP_PROPERTIES props{
            heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC desc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0u, bytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
        const HRESULT hr = device->CreateCommittedResource(
            &props, D3D12_HEAP_FLAG_NONE, &desc, initialState, nullptr, IID_PPV_ARGS(out.GetAddressOf()));
        if (SUCCEEDED(hr) && out) {
            cleanup.Track(out.Get());
        }
        return hr;
    }

    HRESULT CreateTexture2D(
        UINT width,
        UINT height,
        DXGI_FORMAT format,
        D3D12_RESOURCE_STATES initialState,
        D3D12_RESOURCE_FLAGS flags,
        const D3D12_CLEAR_VALUE* clearValue,
        ComPtr<ID3D12Resource>& out,
        ResourceCleanupGuard& cleanup,
        bool markCommonRest = true) const
    {
        const D3D12_HEAP_PROPERTIES props{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC desc{
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, width, height, 1u, 1u,
            format, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
        const HRESULT hr = device->CreateCommittedResource(
            &props, D3D12_HEAP_FLAG_NONE, &desc, initialState, clearValue, IID_PPV_ARGS(out.GetAddressOf()));
        if (SUCCEEDED(hr) && out) {
            if (markCommonRest) {
                pc_compat::d3d12_internal::MarkScarlettClearResource(out.Get());
            }
            cleanup.Track(out.Get());
        }
        return hr;
    }

    bool SubmitAndWait(ID3D12CommandList* const* lists, UINT count, std::string& outErr)
    {
        if (!queue || !fence || !lists || count == 0u) {
            outErr = "invalid SubmitAndWait arguments";
            return false;
        }
        queue->ExecuteCommandLists(count, lists);
        const UINT64 target = nextFenceValue++;
        if (FAILED(queue->Signal(fence.Get(), target))) {
            outErr = "CommandQueue::Signal failed";
            return false;
        }
        const HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!evt) {
            outErr = "CreateEventW failed";
            return false;
        }
        const HRESULT setHr = fence->SetEventOnCompletion(target, evt);
        const DWORD waitRes = SUCCEEDED(setHr) ? WaitForSingleObject(evt, 10000u) : WAIT_FAILED;
        CloseHandle(evt);
        if (FAILED(setHr) || waitRes != WAIT_OBJECT_0) {
            outErr = "GPU fence wait timed out or failed";
            return false;
        }
        const HRESULT removed = device->GetDeviceRemovedReason();
        if (FAILED(removed)) {
            char buf[64]{};
            std::snprintf(buf, sizeof(buf), "DeviceRemoved hr=0x%08lX", static_cast<DWORD>(removed));
            outErr = buf;
            return false;
        }
        return true;
    }

    bool ReadbackBytes(ID3D12Resource* rb, SIZE_T offset, void* dst, SIZE_T size) const
    {
        if (!rb || !dst || size == 0u) {
            return false;
        }
        const D3D12_RANGE readRange{offset, offset + size};
        void* mapped = nullptr;
        if (FAILED(rb->Map(0u, &readRange, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(dst, static_cast<const uint8_t*>(mapped) + offset, size);
        const D3D12_RANGE noWrite{};
        rb->Unmap(0u, &noWrite);
        return true;
    }

    bool UploadBytes(ID3D12Resource* uploadBuf, SIZE_T offset, const void* src, SIZE_T size) const
    {
        if (!uploadBuf || !src || size == 0u) {
            return false;
        }
        const D3D12_RANGE noRead{};
        void* mapped = nullptr;
        if (FAILED(uploadBuf->Map(0u, &noRead, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(static_cast<uint8_t*>(mapped) + offset, src, size);
        const D3D12_RANGE written{offset, offset + size};
        uploadBuf->Unmap(0u, &written);
        return true;
    }

    bool CheckNoDebugErrors(std::string& outErrorSummary) const
    {
        if (!infoQueue) {
            return true;
        }
        UINT errorCount = 0u;
        const UINT64 numMsgs = infoQueue->GetNumStoredMessages();
        for (UINT64 i = 0ull; i < numMsgs; ++i) {
            SIZE_T len = 0u;
            if (FAILED(infoQueue->GetMessage(i, nullptr, &len)) || len == 0u) {
                continue;
            }
            std::vector<uint8_t> buf(len);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            if (FAILED(infoQueue->GetMessage(i, msg, &len))) {
                continue;
            }
            if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                ++errorCount;
                if (outErrorSummary.empty()) {
                    char head[96]{};
                    std::snprintf(
                        head, sizeof(head), "D3D12 debug error id=%d: ", static_cast<int>(msg->ID));
                    outErrorSummary = head;
                    if (msg->pDescription) {
                        outErrorSummary.append(msg->pDescription);
                    }
                }
            }
        }
        infoQueue->ClearStoredMessages();
        if (errorCount > 1u) {
            char tail[48]{};
            std::snprintf(tail, sizeof(tail), " (+%u more)", errorCount - 1u);
            outErrorSummary.append(tail);
        }
        return errorCount == 0u;
    }
};

inline D3D12_TEXTURE_COPY_LOCATION MakeFootprintCopyLoc(
    ID3D12Resource* res, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) noexcept
{
    D3D12_TEXTURE_COPY_LOCATION loc{};
    loc.pResource = res;
    loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    loc.PlacedFootprint = fp;
    return loc;
}

inline D3D12_TEXTURE_COPY_LOCATION MakeSubresourceCopyLoc(
    ID3D12Resource* res, UINT subresource = 0u) noexcept
{
    D3D12_TEXTURE_COPY_LOCATION loc{};
    loc.pResource = res;
    loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    loc.SubresourceIndex = subresource;
    return loc;
}

inline void EmitNativeTransition(
    ID3D12GraphicsCommandList* list,
    ID3D12Resource* res,
    UINT subresource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept
{
    if (!list || !res || before == after) {
        return;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition = {res, subresource, before, after};
    list->ResourceBarrier(1u, &b);
}

} // namespace detail

// ---------------------------------------------------------------------------
// Oracle 1 (CPU): Enhanced Barrier Normalization, P04 Coalescing & P05 Float Bits
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunC03EnhancedBarrierNormalizationCpu(
    const pc_compat::test_runner::CaseContext& ctx)
{
    static_cast<void>(ctx);
    using namespace pc_compat::d3d12_internal::barrier_contract;
    using namespace pc_compat::d3d12_internal::fixed_function_state;
    using pc_compat::test_runner::CaseResult;

    // 1. SYNC_ALL must remain solo (strip extra narrower stage bits).
    {
        const auto side = NormalizeEnhancedBarrierSide(
            D3D12_BARRIER_LAYOUT_COMMON,
            D3D12_BARRIER_ACCESS_SHADER_RESOURCE,
            static_cast<D3D12_BARRIER_SYNC>(D3D12_BARRIER_SYNC_ALL | D3D12_BARRIER_SYNC_COPY),
            /*isTexture=*/true, /*isDepthStencil=*/false);
        if (side.sync != D3D12_BARRIER_SYNC_ALL || !side.strippedExtraSyncAllBits || side.widenedSyncNone) {
            return CaseResult::Fail("SYNC_ALL | SYNC_COPY did not normalize to solo SYNC_ALL");
        }
    }

    // 2. SYNC_NONE + NO_ACCESS must remain SYNC_NONE (never widened).
    {
        const auto side = NormalizeEnhancedBarrierSide(
            D3D12_BARRIER_LAYOUT_UNDEFINED,
            D3D12_BARRIER_ACCESS_NO_ACCESS,
            D3D12_BARRIER_SYNC_NONE,
            /*isTexture=*/true, /*isDepthStencil=*/false);
        if (side.sync != D3D12_BARRIER_SYNC_NONE || side.access != D3D12_BARRIER_ACCESS_NO_ACCESS ||
            side.widenedSyncNone) {
            return CaseResult::Fail("SYNC_NONE + NO_ACCESS was unexpectedly modified");
        }
    }

    // 3. SYNC_NONE + active access must widen conservatively to SYNC_ALL.
    for (const D3D12_BARRIER_ACCESS activeAcc : {
             D3D12_BARRIER_ACCESS_SHADER_RESOURCE,
             D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
             D3D12_BARRIER_ACCESS_COPY_DEST,
             D3D12_BARRIER_ACCESS_COMMON}) {
        const auto side = NormalizeEnhancedBarrierSide(
            D3D12_BARRIER_LAYOUT_COMMON, activeAcc, D3D12_BARRIER_SYNC_NONE,
            /*isTexture=*/true, /*isDepthStencil=*/false);
        if (side.sync != D3D12_BARRIER_SYNC_ALL || !side.widenedSyncNone) {
            return CaseResult::Fail("SYNC_NONE + active access did not widen to SYNC_ALL");
        }
    }

    // 4. Mixed NO_ACCESS | active bit strips NO_ACCESS and widens SYNC_NONE.
    {
        const auto mixed = static_cast<D3D12_BARRIER_ACCESS>(
            static_cast<uint32_t>(D3D12_BARRIER_ACCESS_NO_ACCESS) |
            static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RENDER_TARGET));
        const auto side = NormalizeEnhancedBarrierSide(
            D3D12_BARRIER_LAYOUT_RENDER_TARGET, mixed, D3D12_BARRIER_SYNC_NONE,
            /*isTexture=*/true, /*isDepthStencil=*/false);
        if (!side.strippedMixedNoAccessBit || side.access != D3D12_BARRIER_ACCESS_RENDER_TARGET ||
            side.sync != D3D12_BARRIER_SYNC_ALL || !side.widenedSyncNone) {
            return CaseResult::Fail("mixed NO_ACCESS | RENDER_TARGET failed normalization");
        }
    }

    // 5. Explicit SYNC_SPLIT begin/end, end with SYNC_NONE, double-split, malformed split.
    {
        const auto beginPair = NormalizeEnhancedBarrierPair(
            D3D12_BARRIER_LAYOUT_RENDER_TARGET, D3D12_BARRIER_ACCESS_RENDER_TARGET, D3D12_BARRIER_SYNC_DRAW,
            D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_SYNC_SPLIT,
            true, false);
        if (beginPair.splitKind != EnhancedSplitKind::Begin ||
            beginPair.before.sync != D3D12_BARRIER_SYNC_DRAW ||
            beginPair.after.sync != D3D12_BARRIER_SYNC_SPLIT) {
            return CaseResult::Fail("SYNC_SPLIT begin pair misclassified");
        }

        const auto endNonePair = NormalizeEnhancedBarrierPair(
            D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_SYNC_SPLIT,
            D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_SYNC_NONE,
            true, false);
        if (endNonePair.splitKind != EnhancedSplitKind::End ||
            endNonePair.before.sync != D3D12_BARRIER_SYNC_SPLIT ||
            endNonePair.after.sync != D3D12_BARRIER_SYNC_NONE ||
            endNonePair.after.widenedSyncNone) {
            return CaseResult::Fail("SYNC_SPLIT end pair with SYNC_NONE/NO_ACCESS misclassified");
        }

        const auto dblSplit = NormalizeEnhancedBarrierPair(
            D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_SYNC_SPLIT,
            D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_SYNC_SPLIT,
            true, false);
        if (!dblSplit.collapsedDoubleSplit || dblSplit.splitKind != EnhancedSplitKind::None ||
            dblSplit.before.sync != D3D12_BARRIER_SYNC_ALL || dblSplit.after.sync != D3D12_BARRIER_SYNC_ALL) {
            return CaseResult::Fail("double SYNC_SPLIT did not collapse safely to SYNC_ALL");
        }

        const auto malformedSplit = NormalizeEnhancedBarrierSide(
            D3D12_BARRIER_LAYOUT_COMMON,
            D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
            static_cast<D3D12_BARRIER_SYNC>(D3D12_BARRIER_SYNC_SPLIT | D3D12_BARRIER_SYNC_COMPUTE_SHADING),
            false, false);
        if (!malformedSplit.strippedMalformedSplitBits || malformedSplit.sync != D3D12_BARRIER_SYNC_ALL) {
            return CaseResult::Fail("malformed SYNC_SPLIT | COMPUTE did not normalize to SYNC_ALL");
        }
    }

    // 6. Xbox display layout 31 and Depth-Twin UAV layouts.
    {
        const auto disp = NormalizeEnhancedBarrierSide(
            static_cast<D3D12_BARRIER_LAYOUT>(pc_compat::kScarlettBarrierLayoutPresent),
            D3D12_BARRIER_ACCESS_RENDER_TARGET,
            D3D12_BARRIER_SYNC_RENDER_TARGET,
            true, false);
        if (!disp.remappedDisplayLayout || disp.layout != D3D12_BARRIER_LAYOUT_COMMON ||
            disp.access != D3D12_BARRIER_ACCESS_COMMON || disp.sync != D3D12_BARRIER_SYNC_ALL) {
            return CaseResult::Fail("Xbox display layout 31 did not remap cleanly to COMMON");
        }

        for (const D3D12_BARRIER_LAYOUT uavLayout : {
                 D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                 D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS,
                 D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS}) {
            const auto dsActive = NormalizeEnhancedBarrierSide(
                uavLayout, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                true, /*isDepthStencil=*/true);
            if (!dsActive.remappedDepthUavLayout ||
                dsActive.layout != D3D12_BARRIER_LAYOUT_COMMON ||
                dsActive.access != D3D12_BARRIER_ACCESS_COMMON ||
                (static_cast<uint32_t>(dsActive.sync) & static_cast<uint32_t>(D3D12_BARRIER_SYNC_COPY)) == 0u) {
                return CaseResult::Fail("active Depth-Twin UAV layout did not remap to COMMON + SYNC_COPY");
            }

            const auto dsNoAcc = NormalizeEnhancedBarrierSide(
                uavLayout, D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_SYNC_NONE,
                true, /*isDepthStencil=*/true);
            if (!dsNoAcc.remappedDepthUavLayout ||
                dsNoAcc.layout != D3D12_BARRIER_LAYOUT_COMMON ||
                dsNoAcc.access != D3D12_BARRIER_ACCESS_NO_ACCESS ||
                dsNoAcc.sync != D3D12_BARRIER_SYNC_NONE) {
                return CaseResult::Fail("NO_ACCESS Depth-Twin UAV layout did not preserve SYNC_NONE/NO_ACCESS");
            }
        }

        const auto dsSan = SanitizeLegacyStateForResourceFlags(
            static_cast<D3D12_RESOURCE_STATES>(
                D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                D3D12_RESOURCE_STATE_RENDER_TARGET),
            /*isDepthStencil=*/true, /*allowsUav=*/false);
        if (dsSan != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
            return CaseResult::Fail("SanitizeLegacyStateForResourceFlags leaked UAV/RT on depth-stencil");
        }
    }

    // 7. P04 CoalesceNativeBarrierBatch hazard-safe coalescing contracts.
    {
        auto* const resA = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x1000u));
        auto* const resB = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x2000u));
        const auto mkUav = [](ID3D12Resource* r) noexcept {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = r;
            return b;
        };
        const auto mkTr = [](ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES before,
                             D3D12_RESOURCE_STATES after,
                             D3D12_RESOURCE_BARRIER_FLAGS flags = D3D12_RESOURCE_BARRIER_FLAG_NONE) noexcept {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Flags = flags;
            b.Transition = {r, sub, before, after};
            return b;
        };
        const auto mkAlias = [](ID3D12Resource* before, ID3D12Resource* after) noexcept {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            b.Aliasing = {before, after};
            return b;
        };

        // 7a. Global UAV subsumes contiguous trailing targeted UAV run + subsequent targeted UAV.
        std::array<D3D12_RESOURCE_BARRIER, 4u> uavBatch{
            mkUav(resA), mkUav(resB), mkUav(nullptr), mkUav(resA)};
        size_t coal = 0u;
        size_t n = CoalesceNativeBarrierBatch(uavBatch.data(), uavBatch.size(), &coal);
        if (n != 1u || coal != 3u || uavBatch[0].Type != D3D12_RESOURCE_BARRIER_TYPE_UAV ||
            uavBatch[0].UAV.pResource != nullptr) {
            return CaseResult::Fail("P04 global UAV did not coalesce trailing/subsequent targeted UAVs");
        }

        // 7b. Global UAV must NOT drop a targeted UAV separated by a transition on resA.
        std::array<D3D12_RESOURCE_BARRIER, 3u> uavSep{
            mkUav(resA),
            mkTr(resA, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            mkUav(nullptr)};
        n = CoalesceNativeBarrierBatch(uavSep.data(), uavSep.size(), &coal);
        if (n != 3u || coal != 0u) {
            return CaseResult::Fail("P04 global UAV wrongly removed pre-transition targeted UAV");
        }

        // 7c. Chain A->B + B->C => A->C.
        std::array<D3D12_RESOURCE_BARRIER, 2u> chain{
            mkTr(resA, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                 D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
            mkTr(resA, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                 D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
        n = CoalesceNativeBarrierBatch(chain.data(), chain.size(), &coal);
        if (n != 1u || coal != 1u ||
            chain[0].Transition.StateBefore != D3D12_RESOURCE_STATE_COMMON ||
            chain[0].Transition.StateAfter != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
            return CaseResult::Fail("P04 transition chaining A->B->C failed");
        }

        // 7d. Non-UAV round-trip A->B->A cancels to empty; UAV round-trip converts to UAV(resA).
        std::array<D3D12_RESOURCE_BARRIER, 2u> nonUavRt{
            mkTr(resA, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                 D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
            mkTr(resA, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                 D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON)};
        n = CoalesceNativeBarrierBatch(nonUavRt.data(), nonUavRt.size(), &coal);
        if (n != 0u || coal != 2u) {
            return CaseResult::Fail("P04 non-UAV round-trip did not cancel");
        }

        std::array<D3D12_RESOURCE_BARRIER, 2u> uavRt{
            mkTr(resA, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            mkTr(resA, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        n = CoalesceNativeBarrierBatch(uavRt.data(), uavRt.size(), &coal);
        if (n != 1u || coal != 1u || uavRt[0].Type != D3D12_RESOURCE_BARRIER_TYPE_UAV ||
            uavRt[0].UAV.pResource != resA) {
            return CaseResult::Fail("P04 UAV-involved round-trip dropped UAV ordering hazard");
        }

        // 7e. Back-to-back BEGIN_ONLY + END_ONLY collapses into NONE; duplicate aliasing dedups.
        std::array<D3D12_RESOURCE_BARRIER, 4u> splitAndAlias{
            mkTr(resA, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                 D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY),
            mkTr(resA, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                 D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_BARRIER_FLAG_END_ONLY),
            mkAlias(resA, resB),
            mkAlias(resA, resB)};
        n = CoalesceNativeBarrierBatch(splitAndAlias.data(), splitAndAlias.size(), &coal);
        if (n != 2u || coal != 2u ||
            splitAndAlias[0].Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE ||
            splitAndAlias[1].Type != D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            return CaseResult::Fail("P04 split collapse or duplicate aliasing dedup failed");
        }

        // 7f. Disjoint subresources remain independent while matching subresource chains.
        std::array<D3D12_RESOURCE_BARRIER, 3u> subs{
            mkTr(resA, 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
            mkTr(resA, 1u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
            mkTr(resA, 0u, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE)};
        n = CoalesceNativeBarrierBatch(subs.data(), subs.size(), &coal);
        if (n != 2u || coal != 1u ||
            subs[0].Transition.Subresource != 0u ||
            subs[0].Transition.StateAfter != D3D12_RESOURCE_STATE_COPY_SOURCE ||
            subs[1].Transition.Subresource != 1u ||
            subs[1].Transition.StateAfter != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            return CaseResult::Fail("P04 per-subresource transition chaining corrupted disjoint subresource");
        }
    }

    // 8. P05 bit-exact float comparators (-0.0f vs +0.0f).
    {
        if (FloatBitEqual(+0.0f, -0.0f) || !FloatBitEqual(-0.0f, -0.0f) || !FloatBitEqual(+0.0f, +0.0f)) {
            return CaseResult::Fail("FloatBitEqual failed signed-zero discrimination");
        }
        const D3D12_VIEWPORT vpPos{+0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f};
        const D3D12_VIEWPORT vpNeg{-0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f};
        if (ViewportBitEqual(vpPos, vpNeg)) {
            return CaseResult::Fail("ViewportBitEqual failed signed-zero discrimination");
        }
        const std::array<FLOAT, 4> bfPos{+0.0f, 1.0f, 1.0f, 1.0f};
        const std::array<FLOAT, 4> bfNeg{-0.0f, 1.0f, 1.0f, 1.0f};
        if (FloatArrayBitEqual(bfPos, bfNeg)) {
            return CaseResult::Fail("FloatArrayBitEqual failed signed-zero discrimination");
        }
    }

    return CaseResult::Pass("C03 normalization, P04 coalescing, and P05 bit-exact comparators verified");
}

// ---------------------------------------------------------------------------
// Oracle 2 (GPU + Debug Layer + Readback):
// RT/DS/UAV Transitions, Depth Twin Remap, P04 Coalescing, Split, Alias & Discard
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunC03BarriersRtDsUavAliasCopySplitGpu(
    const pc_compat::test_runner::CaseContext& ctx)
{
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::cmdlist_core_detail;
    using namespace pc_compat::d3d12_internal::barrier_contract;
    using namespace pc_compat::d3d12_internal::cmdlist_barrier_state;
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;

    detail::DebugGpuContext gpu;
    std::string reason;
    if (!gpu.Init(reason)) {
        return ctx.requireGpu ? CaseResult::Fail(reason) : CaseResult::Blocked(reason);
    }

    detail::ResourceCleanupGuard cleanup;
    auto list = gpu.CreateScarlettList();
    if (!list) {
        return CaseResult::Blocked("ScarlettCommandList creation failed");
    }

    // Create descriptor heaps for RTV/DSV.
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    const D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    const D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    if (FAILED(gpu.device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(rtvHeap.GetAddressOf()))) ||
        FAILED(gpu.device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(dsvHeap.GetAddressOf())))) {
        return CaseResult::Blocked("RTV/DSV descriptor heap creation failed");
    }
    const UINT rtvStride = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const auto rtvAt = [&](UINT idx) noexcept {
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(idx) * rtvStride;
        return h;
    };
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv0 = dsvHeap->GetCPUDescriptorHandleForHeapStart();

    // 1. Managed RT texture (4x4 R8G8B8A8_UNORM), Managed 2-plane DepthStencil (4x4 R24G8_TYPELESS),
    //    Stateful UAV buffer (256B), Stateful split-barrier texture (4x4 R8G8B8A8_UNORM).
    ComPtr<ID3D12Resource> rtTex;
    ComPtr<ID3D12Resource> dsTex;
    ComPtr<ID3D12Resource> uavBuf;
    ComPtr<ID3D12Resource> splitTex;
    ComPtr<ID3D12Resource> uploadBuf;
    ComPtr<ID3D12Resource> readbackBuf;

    D3D12_CLEAR_VALUE rtClear{};
    rtClear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtClear.Color[0] = 0.25f;
    rtClear.Color[1] = 0.50f;
    rtClear.Color[2] = 0.75f;
    rtClear.Color[3] = 1.0f;

    D3D12_CLEAR_VALUE dsClear{};
    dsClear.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsClear.DepthStencil.Depth = 0.5f;
    dsClear.DepthStencil.Stencil = 0x5Au;

    if (FAILED(gpu.CreateTexture2D(
            4u, 4u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, &rtClear, rtTex, cleanup, /*markCommonRest=*/true)) ||
        FAILED(gpu.CreateTexture2D(
            4u, 4u, DXGI_FORMAT_R24G8_TYPELESS, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, &dsClear, dsTex, cleanup, /*markCommonRest=*/true)) ||
        FAILED(gpu.CreateBuffer(
            D3D12_HEAP_TYPE_DEFAULT, 256u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, uavBuf, cleanup)) ||
        FAILED(gpu.CreateTexture2D(
            4u, 4u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_NONE, nullptr, splitTex, cleanup, /*markCommonRest=*/false)) ||
        FAILED(gpu.CreateBuffer(
            D3D12_HEAP_TYPE_UPLOAD, 4096u, D3D12_RESOURCE_STATE_GENERIC_READ,
            D3D12_RESOURCE_FLAG_NONE, uploadBuf, cleanup)) ||
        FAILED(gpu.CreateBuffer(
            D3D12_HEAP_TYPE_READBACK, 16384u, D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_FLAG_NONE, readbackBuf, cleanup))) {
        return CaseResult::Blocked("test resource allocation failed");
    }

    gpu.device->CreateRenderTargetView(rtTex.Get(), nullptr, rtvAt(0u));
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    gpu.device->CreateDepthStencilView(dsTex.Get(), &dsvDesc, dsv0);

    // Placed heap with two aliased RT textures (aliasA, aliasB) at offset 0.
    D3D12_RESOURCE_DESC aliasDesc{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, 4u, 4u, 1u, 1u,
        DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    const D3D12_RESOURCE_ALLOCATION_INFO allocInfo = gpu.device->GetResourceAllocationInfo(0u, 1u, &aliasDesc);
    D3D12_HEAP_DESC heapDesc{};
    heapDesc.SizeInBytes = (std::max)(allocInfo.SizeInBytes, static_cast<UINT64>(65536ull));
    heapDesc.Properties = {
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    heapDesc.Alignment = allocInfo.Alignment;
    heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;

    ComPtr<ID3D12Heap> aliasHeap;
    ComPtr<ID3D12Resource> aliasA;
    ComPtr<ID3D12Resource> aliasB;
    D3D12_CLEAR_VALUE aliasAClear{};
    aliasAClear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    aliasAClear.Color[0] = 1.0f;
    aliasAClear.Color[3] = 1.0f;
    D3D12_CLEAR_VALUE aliasBClear{};
    aliasBClear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    aliasBClear.Color[1] = 1.0f;
    aliasBClear.Color[3] = 1.0f;
    if (FAILED(gpu.device->CreateHeap(&heapDesc, IID_PPV_ARGS(aliasHeap.GetAddressOf()))) ||
        FAILED(gpu.device->CreatePlacedResource(
            aliasHeap.Get(), 0ull, &aliasDesc, D3D12_RESOURCE_STATE_COMMON,
            &aliasAClear, IID_PPV_ARGS(aliasA.GetAddressOf()))) ||
        FAILED(gpu.device->CreatePlacedResource(
            aliasHeap.Get(), 0ull, &aliasDesc, D3D12_RESOURCE_STATE_COMMON,
            &aliasBClear, IID_PPV_ARGS(aliasB.GetAddressOf())))) {
        return CaseResult::Blocked("placed alias heap/resource creation failed");
    }
    MarkScarlettClearResource(aliasA.Get());
    MarkScarlettClearResource(aliasB.Get());
    (void)pc_compat::ScarlettResource::MarkNativeAliasedPoolResource(aliasA.Get());
    (void)pc_compat::ScarlettResource::MarkNativeAliasedPoolResource(aliasB.Get());
    cleanup.Track(aliasA.Get());
    cleanup.Track(aliasB.Get());
    gpu.device->CreateRenderTargetView(aliasA.Get(), nullptr, rtvAt(1u));
    gpu.device->CreateRenderTargetView(aliasB.Get(), nullptr, rtvAt(2u));

    // Compile UAV compute shader (pass 0 writes two dwords, pass 1 reads & transforms them).
    static constexpr char kUavCs[] =
        "cbuffer Params : register(b0) { uint passIdx; };\n"
        "RWByteAddressBuffer buf : register(u0);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "  if (passIdx == 0) {\n"
        "    buf.Store(0, 0x11223344u);\n"
        "    buf.Store(4, 0x55667788u);\n"
        "  } else {\n"
        "    uint a = buf.Load(0);\n"
        "    uint b = buf.Load(4);\n"
        "    buf.Store(0, a ^ b);\n"
        "    buf.Store(4, a + 1u);\n"
        "  }\n"
        "}\n";
    std::vector<uint8_t> csBytecode;
    if (!detail::CompileTestHlsl(kUavCs, "c03_uav.hlsl", "main", "cs_5_0", csBytecode, reason)) {
        return ctx.requireGpu ? CaseResult::Fail(reason) : CaseResult::Blocked(reason);
    }
    std::array<D3D12_ROOT_PARAMETER, 2u> csParams{};
    csParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    csParams[0].Constants = {0u, 0u, 1u};
    csParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    csParams[1].Descriptor = {0u, 0u};
    D3D12_ROOT_SIGNATURE_DESC csRootDesc{
        static_cast<UINT>(csParams.size()), csParams.data(), 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> csRootBlob;
    ComPtr<ID3D12RootSignature> csRoot;
    ComPtr<ID3D12PipelineState> csPso;
    if (FAILED(gpu.serializeRoot(&csRootDesc, D3D_ROOT_SIGNATURE_VERSION_1_0,
                                 csRootBlob.GetAddressOf(), nullptr)) ||
        FAILED(gpu.device->CreateRootSignature(
            0u, csRootBlob->GetBufferPointer(), csRootBlob->GetBufferSize(),
            IID_PPV_ARGS(csRoot.GetAddressOf())))) {
        return CaseResult::Blocked("UAV compute root signature creation failed");
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{};
    csPsoDesc.pRootSignature = csRoot.Get();
    csPsoDesc.CS = {csBytecode.data(), csBytecode.size()};
    if (FAILED(gpu.device->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(csPso.GetAddressOf())))) {
        return CaseResult::Blocked("UAV compute PSO creation failed");
    }

    // Compute copyable footprints for readback slices.
    const D3D12_RESOURCE_DESC rgbaDesc = rtTex->GetDesc();
    const D3D12_RESOURCE_DESC dsDesc = dsTex->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpRt{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpDsStencil{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpSplitUpload{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpSplitReadback{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpAliasB{};
    UINT numRows = 0u;
    UINT64 rowBytes = 0ull;
    UINT64 totalBytes = 0ull;

    UINT64 rbCursor = 0ull;
    gpu.device->GetCopyableFootprints(&rgbaDesc, 0u, 1u, rbCursor, &fpRt, &numRows, &rowBytes, &totalBytes);
    rbCursor = detail::AlignUpU64(rbCursor + totalBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);

    gpu.device->GetCopyableFootprints(&dsDesc, 1u, 1u, rbCursor, &fpDsStencil, &numRows, &rowBytes, &totalBytes);
    rbCursor = detail::AlignUpU64(rbCursor + totalBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);

    const UINT64 uavRbOffset = rbCursor;
    rbCursor = detail::AlignUpU64(rbCursor + 256ull, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);

    gpu.device->GetCopyableFootprints(&rgbaDesc, 0u, 1u, rbCursor, &fpSplitReadback, &numRows, &rowBytes, &totalBytes);
    rbCursor = detail::AlignUpU64(rbCursor + totalBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);

    gpu.device->GetCopyableFootprints(&rgbaDesc, 0u, 1u, rbCursor, &fpAliasB, &numRows, &rowBytes, &totalBytes);

    gpu.device->GetCopyableFootprints(&rgbaDesc, 0u, 1u, 0ull, &fpSplitUpload, &numRows, &rowBytes, &totalBytes);
    std::vector<uint8_t> uploadPattern(static_cast<size_t>(totalBytes), 0u);
    for (UINT y = 0u; y < 4u; ++y) {
        for (UINT x = 0u; x < 4u; ++x) {
            const size_t off = static_cast<size_t>(y) * fpSplitUpload.Footprint.RowPitch + static_cast<size_t>(x) * 4u;
            uploadPattern[off + 0u] = 0xAAu;
            uploadPattern[off + 1u] = 0xBBu;
            uploadPattern[off + 2u] = 0xCCu;
            uploadPattern[off + 3u] = 0xDDu;
        }
    }
    if (!gpu.UploadBytes(uploadBuf.Get(), 0u, uploadPattern.data(), uploadPattern.size())) {
        return CaseResult::Blocked("upload buffer fill failed");
    }

    const auto statsBefore = SnapshotBarrierNormalizationTelemetry();

    // --- Phase A: Managed RT clear -> BarrierX (malformed SYNC_NONE + non-solo SYNC_ALL) -> Copy ---
    if (FAILED(list->textureStates.Ensure(
            *list->desktop.Get(), *gpu.device.Get(), *rtTex.Get(),
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET))) {
        return CaseResult::Fail("textureStates.Ensure(rtTex, RENDER_TARGET) failed");
    }
    list->desktop->ClearRenderTargetView(rtvAt(0u), rtClear.Color, 0u, nullptr);
    {
        const auto qRt = QueryResourceHostState(*list, rtTex.Get());
        if (!qRt.trackedInTextureStates || !qRt.managedCommonRest ||
            qRt.state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            return CaseResult::Fail("QueryResourceHostState did not report managed rtTex in RENDER_TARGET");
        }
    }
    {
        D3D12_TEXTURE_BARRIER tb{};
        tb.SyncBefore = D3D12_BARRIER_SYNC_NONE;
        tb.SyncAfter = static_cast<D3D12_BARRIER_SYNC>(D3D12_BARRIER_SYNC_ALL | D3D12_BARRIER_SYNC_COPY);
        tb.AccessBefore = D3D12_BARRIER_ACCESS_RENDER_TARGET;
        tb.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
        tb.LayoutBefore = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
        tb.LayoutAfter = D3D12_BARRIER_LAYOUT_COPY_SOURCE;
        tb.pResource = rtTex.Get();
        tb.Subresources.IndexOrFirstMipLevel = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        ScarlettCommandList::ScarlettBarrierGroup grp{D3D12_BARRIER_TYPE_TEXTURE, 1u, &tb};
        ScarlettCommandList::BarrierX(list.get(), 1u, &grp);
        if (FAILED(list->recordingStatus)) {
            return CaseResult::Fail("BarrierX failed on normalized RT transition");
        }
        if (list->textureStates.IsTracked(rtTex.Get())) {
            return CaseResult::Fail("BarrierX failed to restore tracked non-UAV rtTex out of RENDER_TARGET");
        }
        FlushPendingBarriersIfAny(list.get());
        detail::EmitNativeTransition(
            list->desktop.Get(), rtTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const D3D12_TEXTURE_COPY_LOCATION dst = detail::MakeFootprintCopyLoc(readbackBuf.Get(), fpRt);
        const D3D12_TEXTURE_COPY_LOCATION src = detail::MakeSubresourceCopyLoc(rtTex.Get(), 0u);
        list->desktop->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        detail::EmitNativeTransition(
            list->desktop.Get(), rtTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    }

    // --- Phase B: Managed DepthStencil clear -> Depth-Twin UAV BarrierX + legacy UAV sanitize -> Copy ---
    if (FAILED(list->textureStates.Ensure(
            *list->desktop.Get(), *gpu.device.Get(), *dsTex.Get(),
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE))) {
        return CaseResult::Fail("textureStates.Ensure(dsTex, DEPTH_WRITE) failed");
    }
    list->desktop->ClearDepthStencilView(
        dsv0, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
        dsClear.DepthStencil.Depth, dsClear.DepthStencil.Stencil, 0u, nullptr);
    {
        D3D12_TEXTURE_BARRIER tb{};
        tb.SyncBefore = D3D12_BARRIER_SYNC_DEPTH_STENCIL;
        tb.SyncAfter = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
        tb.AccessBefore = D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
        tb.AccessAfter = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
        tb.LayoutBefore = D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
        tb.LayoutAfter = D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS;
        tb.pResource = dsTex.Get();
        tb.Subresources.IndexOrFirstMipLevel = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        ScarlettCommandList::ScarlettBarrierGroup grp{D3D12_BARRIER_TYPE_TEXTURE, 1u, &tb};
        ScarlettCommandList::BarrierX(list.get(), 1u, &grp);
        if (FAILED(list->recordingStatus)) {
            return CaseResult::Fail("BarrierX failed on Depth-Twin UAV layout remap");
        }
        if (list->textureStates.IsTracked(dsTex.Get())) {
            return CaseResult::Fail("BarrierX failed to restore tracked dsTex out of DEPTH_WRITE");
        }
        // Also verify legacy ResourceBarrierX never emits illegal UNORDERED_ACCESS on dsTex.
        D3D12_RESOURCE_BARRIER dsLegacy{};
        dsLegacy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        dsLegacy.Transition = {
            dsTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &dsLegacy);
        if (FAILED(list->recordingStatus)) {
            return CaseResult::Fail("ResourceBarrierX failed on Depth-Twin legacy UAV barrier");
        }
        FlushPendingBarriersIfAny(list.get());
        detail::EmitNativeTransition(
            list->desktop.Get(), dsTex.Get(), 1u,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const D3D12_TEXTURE_COPY_LOCATION dst = detail::MakeFootprintCopyLoc(readbackBuf.Get(), fpDsStencil);
        const D3D12_TEXTURE_COPY_LOCATION src = detail::MakeSubresourceCopyLoc(dsTex.Get(), 1u);
        list->desktop->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        detail::EmitNativeTransition(
            list->desktop.Get(), dsTex.Get(), 1u,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    }

    // --- Phase C: Compute UAV write -> Duplicate Coalesced Barriers (P04) -> Dependent CS -> Copy ---
    {
        list->desktop->SetPipelineState(csPso.Get());
        list->desktop->SetComputeRootSignature(csRoot.Get());
        list->desktop->SetComputeRoot32BitConstant(0u, 0u, 0u);
        list->desktop->SetComputeRootUnorderedAccessView(1u, uavBuf->GetGPUVirtualAddress());
        list->desktop->Dispatch(1u, 1u, 1u);

        // Submit 3 duplicate targeted UAV barriers in one batch (P04 coalesces 2, preserves 1).
        std::array<D3D12_RESOURCE_BARRIER, 3u> dupUavs{};
        for (auto& b : dupUavs) {
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = uavBuf.Get();
        }
        ScarlettCommandList::ResourceBarrierX(
            list.get(), static_cast<UINT>(dupUavs.size()), dupUavs.data());
        FlushPendingBarriersIfAny(list.get());

        // Dependent pass reads the first pass's UAV stores and writes transformed dwords.
        list->desktop->SetComputeRoot32BitConstant(0u, 1u, 0u);
        list->desktop->Dispatch(1u, 1u, 1u);

        // Duplicate Enhanced buffer barriers (intra-BarrierX dedup).
        std::array<D3D12_BUFFER_BARRIER, 2u> bufBarriers{};
        for (auto& bb : bufBarriers) {
            bb.SyncBefore = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
            bb.SyncAfter = D3D12_BARRIER_SYNC_COPY;
            bb.AccessBefore = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
            bb.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
            bb.pResource = uavBuf.Get();
            bb.Offset = 0ull;
            bb.Size = UINT64_MAX;
        }
        ScarlettCommandList::ScarlettBarrierGroup bufGrp{
            D3D12_BARRIER_TYPE_BUFFER, static_cast<UINT32>(bufBarriers.size()), bufBarriers.data()};
        ScarlettCommandList::BarrierX(list.get(), 1u, &bufGrp);

        D3D12_RESOURCE_BARRIER toCopySrc{};
        toCopySrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopySrc.Transition = {
            uavBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &toCopySrc);
        FlushPendingBarriersIfAny(list.get());
        // ResourceBarrierX keeps buffers COMMON-invariant (converting legacy buffer
        // transitions into targeted UAV barriers), so explicitly transition the
        // UNORDERED_ACCESS-initial test buffer to COPY_SOURCE before native readback.
        detail::EmitNativeTransition(
            list->desktop.Get(), uavBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->desktop->CopyBufferRegion(readbackBuf.Get(), uavRbOffset, uavBuf.Get(), 0ull, 8ull);
        detail::EmitNativeTransition(
            list->desktop.Get(), uavBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    // --- Phase D: Stateful Split Barriers (Legacy BEGIN/END + Enhanced SYNC_SPLIT with SYNC_NONE) ---
    {
        D3D12_RESOURCE_BARRIER splitBegin{};
        splitBegin.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        splitBegin.Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
        splitBegin.Transition = {
            splitTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &splitBegin);
        const auto qMidLegacy = QueryResourceHostState(*list, splitTex.Get());
        if (!qMidLegacy.trackedStatefulTransition ||
            qMidLegacy.state != D3D12_RESOURCE_STATE_COPY_DEST ||
            !qMidLegacy.splitTransitionInFlight) {
            return CaseResult::Fail("Legacy BEGIN_ONLY split barrier not reflected in QueryResourceHostState");
        }

        D3D12_RESOURCE_BARRIER splitEnd = splitBegin;
        splitEnd.Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
        ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &splitEnd);
        const auto qDoneLegacy = QueryResourceHostState(*list, splitTex.Get());
        if (!qDoneLegacy.trackedStatefulTransition ||
            qDoneLegacy.state != D3D12_RESOURCE_STATE_COPY_DEST ||
            qDoneLegacy.splitTransitionInFlight) {
            return CaseResult::Fail("Legacy END_ONLY split barrier did not clear splitTransitionInFlight");
        }
        FlushPendingBarriersIfAny(list.get());
        const D3D12_TEXTURE_COPY_LOCATION dst = detail::MakeSubresourceCopyLoc(splitTex.Get(), 0u);
        const D3D12_TEXTURE_COPY_LOCATION src = detail::MakeFootprintCopyLoc(uploadBuf.Get(), fpSplitUpload);
        list->desktop->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);

        // Enhanced SYNC_SPLIT Begin -> flush -> End with SyncAfter == SYNC_NONE, AccessAfter == NO_ACCESS.
        D3D12_TEXTURE_BARRIER enhBegin{};
        enhBegin.SyncBefore = D3D12_BARRIER_SYNC_COPY;
        enhBegin.SyncAfter = D3D12_BARRIER_SYNC_SPLIT;
        enhBegin.AccessBefore = D3D12_BARRIER_ACCESS_COPY_DEST;
        enhBegin.AccessAfter = D3D12_BARRIER_ACCESS_NO_ACCESS;
        enhBegin.LayoutBefore = D3D12_BARRIER_LAYOUT_COPY_DEST;
        enhBegin.LayoutAfter = D3D12_BARRIER_LAYOUT_COPY_SOURCE;
        enhBegin.pResource = splitTex.Get();
        enhBegin.Subresources.IndexOrFirstMipLevel = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        ScarlettCommandList::ScarlettBarrierGroup gBegin{D3D12_BARRIER_TYPE_TEXTURE, 1u, &enhBegin};
        ScarlettCommandList::BarrierX(list.get(), 1u, &gBegin);
        FlushPendingBarriersIfAny(list.get());
        const auto qMidEnh = QueryResourceHostState(*list, splitTex.Get());
        if (!qMidEnh.trackedStatefulTransition ||
            qMidEnh.state != D3D12_RESOURCE_STATE_COPY_SOURCE ||
            !qMidEnh.splitTransitionInFlight) {
            return CaseResult::Fail("Enhanced SYNC_SPLIT Begin did not mark splitTransitionInFlight");
        }

        D3D12_TEXTURE_BARRIER enhEnd = enhBegin;
        enhEnd.SyncBefore = D3D12_BARRIER_SYNC_SPLIT;
        enhEnd.SyncAfter = D3D12_BARRIER_SYNC_NONE;
        enhEnd.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
        enhEnd.AccessAfter = D3D12_BARRIER_ACCESS_NO_ACCESS;
        ScarlettCommandList::ScarlettBarrierGroup gEnd{D3D12_BARRIER_TYPE_TEXTURE, 1u, &enhEnd};
        ScarlettCommandList::BarrierX(list.get(), 1u, &gEnd);
        const auto qDoneEnh = QueryResourceHostState(*list, splitTex.Get());
        if (!qDoneEnh.trackedStatefulTransition ||
            qDoneEnh.state != D3D12_RESOURCE_STATE_COPY_SOURCE ||
            qDoneEnh.splitTransitionInFlight) {
            return CaseResult::Fail("Enhanced SYNC_SPLIT End (with SyncAfter=NONE) did not finish split");
        }
        FlushPendingBarriersIfAny(list.get());
        const D3D12_TEXTURE_COPY_LOCATION rbDst = detail::MakeFootprintCopyLoc(readbackBuf.Get(), fpSplitReadback);
        const D3D12_TEXTURE_COPY_LOCATION rbSrc = detail::MakeSubresourceCopyLoc(splitTex.Get(), 0u);
        list->desktop->CopyTextureRegion(&rbDst, 0u, 0u, 0u, &rbSrc, nullptr);
    }

    // --- Phase E: Placed Heap Aliasing Barrier + DiscardResourceX + Clear + Readback ---
    {
        D3D12_RESOURCE_BARRIER aliasInit{};
        aliasInit.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        aliasInit.Aliasing = {nullptr, aliasA.Get()};
        ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &aliasInit);
        FlushPendingBarriersIfAny(list.get());

        if (FAILED(list->textureStates.Ensure(
                *list->desktop.Get(), *gpu.device.Get(), *aliasA.Get(),
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET))) {
            return CaseResult::Fail("textureStates.Ensure(aliasA, RENDER_TARGET) failed");
        }
        // Tracked-in-RENDER_TARGET DiscardResourceX forwarding path.
        VTableDiscardResourceX(list.get(), aliasA.Get(), nullptr);
        list->desktop->ClearRenderTargetView(rtvAt(1u), aliasAClear.Color, 0u, nullptr);
        list->textureStates.RestoreResource(*list->desktop.Get(), aliasA.Get());

        // Activate aliasB via Enhanced BarrierX DISCARD (emits ALIASING + metadata discard).
        D3D12_TEXTURE_BARRIER aliasAct{};
        aliasAct.SyncBefore = D3D12_BARRIER_SYNC_NONE;
        aliasAct.SyncAfter = D3D12_BARRIER_SYNC_RENDER_TARGET;
        aliasAct.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
        aliasAct.AccessAfter = D3D12_BARRIER_ACCESS_RENDER_TARGET;
        aliasAct.LayoutBefore = D3D12_BARRIER_LAYOUT_UNDEFINED;
        aliasAct.LayoutAfter = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
        aliasAct.pResource = aliasB.Get();
        aliasAct.Subresources.IndexOrFirstMipLevel = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        aliasAct.Flags = D3D12_TEXTURE_BARRIER_FLAG_DISCARD;
        ScarlettCommandList::ScarlettBarrierGroup gAlias{D3D12_BARRIER_TYPE_TEXTURE, 1u, &aliasAct};
        ScarlettCommandList::BarrierX(list.get(), 1u, &gAlias);
        FlushPendingBarriersIfAny(list.get());

        // Also exercise COMMON-bracketed DiscardResourceX on aliased-pool RT texture.
        VTableDiscardResourceX(list.get(), aliasB.Get(), nullptr);

        if (FAILED(list->textureStates.Ensure(
                *list->desktop.Get(), *gpu.device.Get(), *aliasB.Get(),
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET))) {
            return CaseResult::Fail("textureStates.Ensure(aliasB, RENDER_TARGET) failed");
        }
        list->desktop->ClearRenderTargetView(rtvAt(2u), aliasBClear.Color, 0u, nullptr);
        list->textureStates.RestoreResource(*list->desktop.Get(), aliasB.Get());

        detail::EmitNativeTransition(
            list->desktop.Get(), aliasB.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const D3D12_TEXTURE_COPY_LOCATION rbDst = detail::MakeFootprintCopyLoc(readbackBuf.Get(), fpAliasB);
        const D3D12_TEXTURE_COPY_LOCATION rbSrc = detail::MakeSubresourceCopyLoc(aliasB.Get(), 0u);
        list->desktop->CopyTextureRegion(&rbDst, 0u, 0u, 0u, &rbSrc, nullptr);
        detail::EmitNativeTransition(
            list->desktop.Get(), aliasB.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    }

    // A graphics SRV and a later vertex view alias different words in
    // one DEFAULT buffer. Refresh both words on the same direct list,
    // before any ExecuteCommandLists boundary could decay the read state.
    ComPtr<ID3D12Resource> sharedBuffer;
    alignas(256) std::array<UINT, 64> backing{};
    const auto va = reinterpret_cast<UINT64>(backing.data());
    list->resourceRegistry = pc_compat::ScarlettResourceAddressRegistry::Create();
    if (!list->resourceRegistry || FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, sizeof(backing),
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, sharedBuffer, cleanup))) {
        return CaseResult::Fail("shared SRV/VB allocation failed");
    }
    auto registration = list->resourceRegistry->Register(va, sizeof(backing), sharedBuffer.Get());
    if (!registration.Valid()) return CaseResult::Fail("shared SRV/VB registration failed");
    auto* const native = list->desktop.Get();
    auto& states = list->computeRecording;
    UmaBufferRefreshContext refresh{};
    refresh.cmdList = native;
    refresh.resourceRegistry = list->resourceRegistry.get();
    refresh.transferResources = &list->transferResources;
    refresh.writableBufferOwnership = &list->writableBufferOwnership;
    refresh.computeRecording = &states;
    const auto uploadPair = [&](UINT red, UINT green) {
        const std::array words{red, green};
        return RecordExplicitCpuBufferUpload(refresh, sharedBuffer.Get(), registration.Token(),
            va, 0ull, std::as_bytes(std::span(words))) == S_OK;
    };
    const UINT firstVertex = 47u;
    if (!uploadPair(21u, 90u) || !gpu.UploadBytes(uploadBuf.Get(), 2048u, &firstVertex, sizeof(firstVertex))) {
        return CaseResult::Fail("failed to initialize SRV/VB inputs");
    }
    const char source[] =
        "ByteAddressBuffer data : register(t0);"
        "struct V {float4 p:SV_Position; nointerpolation uint g:COLOR;};"
        "V vs(uint g:COLOR){V v;v.p=float4(0,0,0,1);v.g=g;return v;}"
        "float4 ps(V v):SV_Target{return float4(data.Load(0),v.g,0,255)/255.0;}";
    std::vector<uint8_t> vs, ps;
    if (!detail::CompileTestHlsl(source, "shared_buffer.hlsl", "vs", "vs_5_0", vs, reason) ||
        !detail::CompileTestHlsl(source, "shared_buffer.hlsl", "ps", "ps_5_0", ps, reason)) {
        return CaseResult::Fail(reason);
    }
    D3D12_ROOT_PARAMETER srv{};
    srv.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{1u, &srv, 0u, nullptr,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3D12RootSignature> root;
    if (FAILED(gpu.serializeRoot(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, nullptr)) ||
        FAILED(gpu.device->CreateRootSignature(0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
            IID_PPV_ARGS(&root)))) return CaseResult::Fail("shared SRV/VB root signature failed");
    const D3D12_INPUT_ELEMENT_DESC input{"COLOR", 0u, DXGI_FORMAT_R32_UINT, 0u, 0u,
        D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = root.Get();
    pso.VS = {vs.data(), vs.size()};
    pso.PS = {ps.data(), ps.size()};
    pso.InputLayout = {&input, 1u};
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    pso.NumRenderTargets = 1u;
    pso.RTVFormats[0] = rtClear.Format;
    pso.SampleDesc.Count = 1u;
    pso.SampleMask = UINT_MAX;
    ComPtr<ID3D12PipelineState> pipeline;
    if (FAILED(gpu.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline)))) {
        return CaseResult::Fail("shared SRV/VB pipeline failed");
    }
    constexpr auto all = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    detail::EmitNativeTransition(native, rtTex.Get(), all, D3D12_RESOURCE_STATE_COMMON,
                                 D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto target = rtvAt(0u);
    native->OMSetRenderTargets(1u, &target, FALSE, nullptr);
    native->SetPipelineState(pipeline.Get());
    native->SetGraphicsRootSignature(root.Get());
    native->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    const D3D12_RECT scissor{0, 0, 4, 4};
    native->RSSetScissorRects(1u, &scissor);
    const auto drawPoint = [&](float x, UINT64 vertex) {
        const D3D12_VIEWPORT viewport{x, 0.f, 1.f, 1.f, 0.f, 1.f};
        const D3D12_VERTEX_BUFFER_VIEW view{vertex, sizeof(UINT), sizeof(UINT)};
        native->RSSetViewports(1u, &viewport);
        native->IASetVertexBuffers(0u, 1u, &view);
        native->SetGraphicsRootShaderResourceView(0u, sharedBuffer->GetGPUVirtualAddress());
        native->DrawInstanced(1u, 1u, 0u, 0u);
    };
    const auto shaderRead = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    const auto vertexRead = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
    if (!states.PrepareNativeGraphicsRead(native, sharedBuffer.Get(), shaderRead)) {
        return CaseResult::Fail("failed to prepare graphics buffer SRV");
    }
    drawPoint(0.f, uploadBuf->GetGPUVirtualAddress() + 2048ull);
    if (!states.PrepareNativeGraphicsRead(native, sharedBuffer.Get(), vertexRead) ||
        states.UmaPoolStateBeforeCopy(sharedBuffer.Get()) != (shaderRead | vertexRead)) {
        return CaseResult::Fail("graphics buffer did not retain SRV state across vertex binding");
    }
    drawPoint(1.f, sharedBuffer->GetGPUVirtualAddress() + sizeof(UINT));
    if (!uploadPair(132u, 204u) ||
        states.UmaPoolStateBeforeCopy(sharedBuffer.Get()) != (shaderRead | vertexRead)) {
        return CaseResult::Fail("inline refresh failed to restore combined SRV/VB state");
    }
    drawPoint(2.f, sharedBuffer->GetGPUVirtualAddress() + sizeof(UINT));
    states.RestoreNativeGraphicsReads(native);
    if (states.UmaPoolStateBeforeCopy(sharedBuffer.Get()) != D3D12_RESOURCE_STATE_COMMON) {
        return CaseResult::Fail("graphics buffer read state leaked after restore");
    }
    detail::EmitNativeTransition(native, rtTex.Get(), all, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                 D3D12_RESOURCE_STATE_COPY_SOURCE);
    auto points = fpRt;
    points.Offset = 12288ull;
    const auto pointsDst = detail::MakeFootprintCopyLoc(readbackBuf.Get(), points);
    const auto pointsSrc = detail::MakeSubresourceCopyLoc(rtTex.Get(), 0u);
    native->CopyTextureRegion(&pointsDst, 0u, 0u, 0u, &pointsSrc, nullptr);
    detail::EmitNativeTransition(native, rtTex.Get(), all, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                 D3D12_RESOURCE_STATE_COMMON);

    const auto statsAfter = SnapshotBarrierNormalizationTelemetry();
    if (statsAfter.widenedSyncNone <= statsBefore.widenedSyncNone ||
        statsAfter.strippedExtraSyncAll <= statsBefore.strippedExtraSyncAll ||
        statsAfter.remappedDepthUavLayouts <= statsBefore.remappedDepthUavLayouts ||
        statsAfter.coalescedBarriers < statsBefore.coalescedBarriers + 2ull) {
        return CaseResult::Fail("Barrier normalization or P04 coalescing telemetry did not advance as expected");
    }

    if (FAILED(ScarlettCommandList::Close(list.get()))) {
        return CaseResult::Fail("ScarlettCommandList::Close failed");
    }
    ID3D12CommandList* const submitLists[] = {list->desktop.Get()};
    if (!gpu.SubmitAndWait(submitLists, 1u, reason)) {
        return CaseResult::Fail(reason);
    }
    if (!gpu.CheckNoDebugErrors(reason)) {
        return CaseResult::Fail(reason);
    }

    std::array<uint8_t, 12> pixels{};
    if (!gpu.ReadbackBytes(readbackBuf.Get(), points.Offset, pixels.data(), pixels.size()) ||
        pixels != std::array<uint8_t, 12>{21, 47, 0, 255, 21, 90, 0, 255, 132, 204, 0, 255}) {
        return CaseResult::Fail("shared SRV and vertex reads did not observe the expected upload versions");
    }
    std::array<uint8_t, 4u> rtPx{};
    if (!gpu.ReadbackBytes(readbackBuf.Get(), static_cast<SIZE_T>(fpRt.Offset), rtPx.data(), rtPx.size()) ||
        !detail::ChannelNear(rtPx[0], 64u) || !detail::ChannelNear(rtPx[1], 128u) ||
        !detail::ChannelNear(rtPx[2], 191u) || rtPx[3] != 255u) {
        return CaseResult::Fail("RT transition GPU readback pixel mismatch");
    }

    uint8_t stencilPx = 0u;
    if (!gpu.ReadbackBytes(readbackBuf.Get(), static_cast<SIZE_T>(fpDsStencil.Offset), &stencilPx, 1u) ||
        stencilPx != 0x5Au) {
        return CaseResult::Fail("DepthStencil plane-1 stencil readback mismatch");
    }

    std::array<uint32_t, 2u> uavWords{};
    if (!gpu.ReadbackBytes(readbackBuf.Get(), static_cast<SIZE_T>(uavRbOffset), uavWords.data(), sizeof(uavWords)) ||
        uavWords[0] != (0x11223344u ^ 0x55667788u) || uavWords[1] != 0x11223345u) {
        return CaseResult::Fail("Dependent compute UAV readback mismatch after P04 coalesced barriers");
    }

    std::array<uint8_t, 4u> splitPx{};
    if (!gpu.ReadbackBytes(readbackBuf.Get(), static_cast<SIZE_T>(fpSplitReadback.Offset),
                           splitPx.data(), splitPx.size()) ||
        splitPx != std::array<uint8_t, 4u>{0xAAu, 0xBBu, 0xCCu, 0xDDu}) {
        return CaseResult::Fail("Split-barrier copy GPU readback pixel mismatch");
    }

    std::array<uint8_t, 4u> aliasPx{};
    if (!gpu.ReadbackBytes(readbackBuf.Get(), static_cast<SIZE_T>(fpAliasB.Offset),
                           aliasPx.data(), aliasPx.size()) ||
        aliasPx != std::array<uint8_t, 4u>{0u, 255u, 0u, 255u}) {
        return CaseResult::Fail("Placed-heap aliased RT + DiscardResourceX GPU readback mismatch");
    }

    return CaseResult::Pass("RT/DS/UAV/Split/Alias/Discard and shared SRV/VB refresh GPU readback + 0 Debug Layer errors");
}

inline pc_compat::test_runner::CaseResult RunC03DiscardMixedSubresourcesGpu(
    const pc_compat::test_runner::CaseContext& ctx)
{
    using namespace pc_compat::d3d12_internal;
    using cmdlist_core_detail::VTableDiscardResourceX;
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;

    detail::DebugGpuContext gpu;
    std::string reason;
    if (!gpu.Init(reason)) {
        return ctx.requireGpu ? CaseResult::Fail(reason) : CaseResult::Blocked(reason);
    }
    detail::ResourceCleanupGuard cleanup;
    auto list = gpu.CreateScarlettList();
    if (!list) {
        return CaseResult::Fail("ScarlettCommandList creation failed");
    }

    const D3D12_RESOURCE_DESC rtDesc{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, 4u, 4u, 1u, 3u,
        DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    const auto alloc = gpu.device->GetResourceAllocationInfo(0u, 1u, &rtDesc);
    const D3D12_HEAP_DESC heapDesc{
        alloc.SizeInBytes,
        {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u},
        alloc.Alignment, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES};
    ComPtr<ID3D12Heap> heap;
    ComPtr<ID3D12Resource> rt;
    ComPtr<ID3D12Resource> ds;
    if (FAILED(gpu.device->CreateHeap(&heapDesc, IID_PPV_ARGS(heap.GetAddressOf()))) ||
        FAILED(gpu.device->CreatePlacedResource(
            heap.Get(), 0u, &rtDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(rt.GetAddressOf()))) ||
        FAILED(gpu.CreateTexture2D(
            4u, 4u, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, nullptr, ds, cleanup))) {
        return CaseResult::Fail("Mixed discard texture creation failed");
    }
    MarkScarlettClearResource(rt.Get());
    (void)pc_compat::ScarlettResource::MarkNativeAliasedPoolResource(rt.Get());
    cleanup.Track(rt.Get());

    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    const D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    if (FAILED(gpu.device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(rtvHeap.GetAddressOf())))) {
        return CaseResult::Fail("Mixed discard RTV heap creation failed");
    }
    const auto mip0Rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    gpu.device->CreateRenderTargetView(rt.Get(), nullptr, mip0Rtv);

    auto& native = *list->desktop.Get();
    D3D12_RESOURCE_BARRIER activate{};
    activate.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    activate.Aliasing = {nullptr, rt.Get()};
    native.ResourceBarrier(1u, &activate);
    VTableDiscardResourceX(list.get(), rt.Get(), nullptr);
    if (!std::exchange(list->hasUnrestoredDefaultWrite, false) ||
        FAILED(list->textureStates.Ensure(native, *gpu.device.Get(), *rt.Get(), 0u,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET))) {
        return CaseResult::Fail("Placed RT initialization failed");
    }
    constexpr FLOAT kColor[4]{0.0f, 1.0f, 0.0f, 1.0f};
    native.ClearRenderTargetView(mip0Rtv, kColor, 0u, nullptr);
    const CommandListTextureStates::StateRequest prepare[]{
        {rt.Get(), 0u, D3D12_RESOURCE_STATE_COMMON},
        {rt.Get(), 1u, D3D12_RESOURCE_STATE_RENDER_TARGET},
        {rt.Get(), 2u, D3D12_RESOURCE_STATE_RENDER_TARGET},
        {ds.Get(), 1u, D3D12_RESOURCE_STATE_DEPTH_WRITE}};
    if (FAILED(list->textureStates.EnsureBatch(native, *gpu.device.Get(), prepare)) ||
        !list->textureStates.HasMixedState(rt.Get()) || !list->textureStates.HasMixedState(ds.Get())) {
        return CaseResult::Fail("Failed to establish mixed mip and plane states");
    }

    const UINT64 stateEpoch = list->textureStates.Epoch();
    const D3D12_RECT rect{0, 0, 1, 1};
    const D3D12_DISCARD_REGION crossingMips{0u, nullptr, 0u, 3u};
    const D3D12_DISCARD_REGION outOfBounds{0u, nullptr, 2u, 2u};
    const D3D12_DISCARD_REGION mismatchedMipSizes{1u, &rect, 1u, 2u};
    VTableDiscardResourceX(list.get(), rt.Get(), nullptr);
    VTableDiscardResourceX(list.get(), rt.Get(), &crossingMips);
    VTableDiscardResourceX(list.get(), rt.Get(), &outOfBounds);
    VTableDiscardResourceX(list.get(), rt.Get(), &mismatchedMipSizes);
    if (list->hasUnrestoredDefaultWrite) {
        return CaseResult::Fail("Mixed discard recorded an invalid range");
    }

    const D3D12_DISCARD_REGION mip1{1u, &rect, 1u, 1u};
    VTableDiscardResourceX(list.get(), rt.Get(), &mip1);
    if (!std::exchange(list->hasUnrestoredDefaultWrite, false)) {
        return CaseResult::Fail("Discard of an RT-writable mip was skipped");
    }
    const D3D12_DISCARD_REGION mipsWithoutRect{0u, nullptr, 1u, 2u};
    VTableDiscardResourceX(list.get(), rt.Get(), &mipsWithoutRect);
    if (!std::exchange(list->hasUnrestoredDefaultWrite, false)) {
        return CaseResult::Fail("Rectangle-free discard of several writable mips was skipped");
    }
    const D3D12_DISCARD_REGION stencil{0u, nullptr, 1u, 1u};
    VTableDiscardResourceX(list.get(), ds.Get(), &stencil);
    if (!list->hasUnrestoredDefaultWrite || list->textureStates.Epoch() != stateEpoch) {
        return CaseResult::Fail("Stencil-only discard was skipped or changed tracked states");
    }

    // Discarded pixels are undefined. Read the neighboring mip that must survive.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes = 0u;
    gpu.device->GetCopyableFootprints(&rtDesc, 0u, 1u, 0u, &footprint, nullptr, nullptr, &bytes);
    ComPtr<ID3D12Resource> readback;
    if (FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_FLAG_NONE, readback, cleanup)) ||
        FAILED(list->textureStates.Ensure(native, *gpu.device.Get(), *rt.Get(), 0u,
                                          D3D12_RESOURCE_STATE_COPY_SOURCE))) {
        return CaseResult::Fail("Mixed discard readback setup failed");
    }
    const auto dst = detail::MakeFootprintCopyLoc(readback.Get(), footprint);
    const auto src = detail::MakeSubresourceCopyLoc(rt.Get(), 0u);
    native.CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
    if (FAILED(ScarlettCommandList::Close(list.get()))) {
        return CaseResult::Fail("Mixed discard command list close failed");
    }
    ID3D12CommandList* const submit[]{&native};
    if (!gpu.SubmitAndWait(submit, 1u, reason) || !gpu.CheckNoDebugErrors(reason)) {
        return CaseResult::Fail(reason);
    }
    std::array<uint8_t, 4u> pixel{};
    if (!gpu.ReadbackBytes(readback.Get(), static_cast<SIZE_T>(footprint.Offset), pixel.data(), pixel.size()) ||
        pixel != std::array<uint8_t, 4u>{0u, 255u, 0u, 255u}) {
        return CaseResult::Fail("Regional discard changed pixels in the neighboring mip");
    }
    return CaseResult::Pass("Mixed mip and stencil-plane discard with neighboring mip readback");
}

// Record single-barrier calls so the batch coalescer cannot hide a pending-queue regression.
inline pc_compat::test_runner::CaseResult RunC03CrossCallUavRoundTripRecording(
    const pc_compat::test_runner::CaseContext& ctx)
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;

    detail::DebugGpuContext gpu;
    std::string reason;
    if (!gpu.Init(reason)) {
        return ctx.requireGpu ? CaseResult::Fail(reason) : CaseResult::Blocked(reason);
    }
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    constexpr auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto common = D3D12_RESOURCE_STATE_COMMON;
    constexpr auto flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u,
        4u, 4u, 1u, 2u, DXGI_FORMAT_R32_UINT, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ComPtr<ID3D12Resource> tex, other, tagged, buffer;
    detail::ResourceCleanupGuard cleanup;
    auto list = gpu.CreateScarlettList();
    if (!list || FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
            &desc, uav, nullptr, IID_PPV_ARGS(tex.GetAddressOf()))) ||
        FAILED(gpu.CreateTexture2D(4u, 4u, desc.Format, srv, flags, nullptr, other, cleanup, false)) ||
        FAILED(gpu.CreateTexture2D(4u, 4u, desc.Format, common, flags, nullptr, tagged, cleanup, true)) ||
        FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, 256u, common, flags, buffer, cleanup))) {
        return CaseResult::Fail("UAV round-trip recording setup failed");
    }
    cleanup.Track(tex.Get());
    const auto transition = [&](ID3D12Resource* res, UINT sub,
                                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {res, sub, before, after};
        ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &b);
    };
    transition(tex.Get(), 0u, uav, srv);
    const auto* side = cmdlist_core_detail::FindSideState(list.get());
    if (!side || side->pendingBarrierCount != 1u ||
        side->pendingBarriers[0].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
        return CaseResult::Fail("untagged texture did not queue its first explicit transition");
    }
    const auto targeted = [&](ID3D12Resource* res) {
        const auto& b = side->pendingBarriers[0];
        return side->pendingRegistered && side->pendingBarrierCount == 1u &&
            b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && b.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE &&
            b.UAV.pResource == res;
    };
    transition(tex.Get(), 0u, srv, uav);
    if (!targeted(tex.Get())) {
        return CaseResult::Fail("cross-call UAV round-trip lost targeted ordering");
    }
    cmdlist_core_detail::FlushPendingBarriersIfAny(list.get());
    if (side->pendingBarrierCount || side->pendingRegistered) {
        return CaseResult::Fail("round-trip UAV did not drain at flush");
    }

    transition(tex.Get(), 1u, uav, srv);
    cmdlist_core_detail::FlushPendingBarriersIfAny(list.get());
    transition(tex.Get(), 1u, srv, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(tex.Get(), 1u, D3D12_RESOURCE_STATE_COPY_SOURCE, srv);
    if (side->pendingBarrierCount || side->pendingRegistered) {
        return CaseResult::Fail("non-UAV inverse retained a pending barrier");
    }
    transition(tex.Get(), 0u, uav, srv);
    transition(other.Get(), 0u, srv, uav);
    transition(tex.Get(), 1u, srv, uav);
    if (side->pendingBarrierCount != 3u ||
        side->pendingBarriers[0].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
        side->pendingBarriers[1].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
        side->pendingBarriers[2].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
        return CaseResult::Fail("opposite transitions merged across resources or mips");
    }
    cmdlist_core_detail::FlushPendingBarriersIfAny(list.get());

    // COMMON-managed resources convert at classification, never as explicit round-trips.
    for (auto* res : {tagged.Get(), buffer.Get()}) {
        transition(res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, common, uav);
        if (!targeted(res)) return CaseResult::Fail("COMMON resource lost immediate UAV conversion");
        transition(res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, uav, common);
        if (!targeted(res)) return CaseResult::Fail("COMMON resource lost targeted UAV deduplication");
        cmdlist_core_detail::FlushPendingBarriersIfAny(list.get());
    }
    if (FAILED(ScarlettCommandList::Close(list.get())) || !gpu.CheckNoDebugErrors(reason)) {
        return CaseResult::Fail(reason.empty() ? "UAV round-trip recording did not close" : reason);
    }
    return CaseResult::Pass("cross-call UAV ordering, cancellation and resource boundaries preserved");
}

// No shader or queue submission: observe the claimed mips in the native recording.
inline pc_compat::test_runner::CaseResult RunC03Texture3dConsecutiveUavMipsRecording(
    const pc_compat::test_runner::CaseContext& ctx)
{
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::cmdlist_binding_detail;
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;

    detail::DebugGpuContext gpu;
    std::string reason;
    if (!gpu.Init(reason)) {
        return ctx.requireGpu ? CaseResult::Fail(reason) : CaseResult::Blocked(reason);
    }
    auto list = gpu.CreateScarlettList();
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0u,
        8u, 4u, 2u, 2u, DXGI_FORMAT_R32_UINT, {1u, 0u},
        D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    constexpr auto common = D3D12_RESOURCE_STATE_COMMON;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> volume;
    if (!list || FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
            &desc, common, nullptr, IID_PPV_ARGS(volume.GetAddressOf())))) {
        return CaseResult::Blocked("two-mip volume recording setup failed");
    }

    // The title owns mip1; the immediately preceding ordinary mip0 UAV view
    // must not make translated Compute claim or restore mip1.
    D3D12_RESOURCE_BARRIER transition{};
    transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    transition.Transition = {volume.Get(), 1u, common, uav};
    ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &transition);
    cmdlist_core_detail::FlushPendingBarriersIfAny(list.get());
    const auto established = cmdlist_barrier_state::QueryResourceHostState(*list, volume.Get(), 1u);
    if (!established.trackedStatefulTransition || established.splitTransitionInFlight ||
        established.state != uav || list->textureStates.IsTracked(volume.Get())) {
        return CaseResult::Fail("title did not establish only an explicit mip1 UAV state");
    }

    const TextureViewAccess views[]{
        {volume, 0u, 1u, 0u, 1u, 0u, true},
        {volume, 1u, 1u, 0u, 1u, 0u, true}};
    const auto before = list->textureStates.Epoch();
    if (FAILED(PrepareComputeTextureViews(*list, views, {})) ||
        list->textureStates.Epoch() != before + 1u ||
        list->textureStates.Lookup(volume.Get(), 0u) != uav ||
        list->textureStates.Lookup(volume.Get(), 1u) != common) {
        return CaseResult::Fail("consecutive volume mips did not preserve title ownership of mip1");
    }

    list->RestoreTextureStates(); // only the temporary mip0
    std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
    ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &transition);
    if (FAILED(ScarlettCommandList::Close(list.get())) || !gpu.CheckNoDebugErrors(reason)) {
        return CaseResult::Fail(reason.empty() ? "legal volume recording did not close" : reason);
    }
    return CaseResult::Pass("consecutive volume UAV views retained the title's explicit mip");
}

// ---------------------------------------------------------------------------
// Oracle 3 (GPU + Debug Layer + Readback):
// C03 External-Pass Per-Resource State Query, Atomic Conflict Rollback,
// Mixed-Subresource Depth Preservation, Unrelated RT Isolation, Native State Clobber & Restore
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunC03ExternalPassStateClobberRestoreGpu(
    const pc_compat::test_runner::CaseContext& ctx)
{
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::cmdlist_core_detail;
    using namespace pc_compat::d3d12_internal::barrier_contract;
    using namespace pc_compat::d3d12_internal::cmdlist_barrier_state;
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;

    detail::DebugGpuContext gpu;
    std::string reason;
    if (!gpu.Init(reason)) {
        return ctx.requireGpu ? CaseResult::Fail(reason) : CaseResult::Blocked(reason);
    }

    detail::ResourceCleanupGuard cleanup;
    auto list = gpu.CreateScarlettList();
    if (!list) {
        return CaseResult::Blocked("ScarlettCommandList creation failed");
    }

    // Heaps: RTV (2), DSV (1), shader-visible CBV_SRV_UAV (4: t0=color, t1=depth, t2=stateful, u0=out).
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    ComPtr<ID3D12DescriptorHeap> viewHeap;
    const D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    const D3D12_DESCRIPTOR_HEAP_DESC dsvDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    const D3D12_DESCRIPTOR_HEAP_DESC viewDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    if (FAILED(gpu.device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(rtvHeap.GetAddressOf()))) ||
        FAILED(gpu.device->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(dsvHeap.GetAddressOf()))) ||
        FAILED(gpu.device->CreateDescriptorHeap(&viewDesc, IID_PPV_ARGS(viewHeap.GetAddressOf())))) {
        return CaseResult::Blocked("descriptor heap creation failed");
    }
    const UINT rtvStride = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const UINT viewStride = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto rtvAt = [&](UINT idx) noexcept {
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(idx) * rtvStride;
        return h;
    };
    const auto viewCpuAt = [&](UINT idx) noexcept {
        D3D12_CPU_DESCRIPTOR_HANDLE h = viewHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(idx) * viewStride;
        return h;
    };
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv0 = dsvHeap->GetCPUDescriptorHandleForHeapStart();

    // Resources (pOptimizedClearValue=nullptr so multiple clear colors emit 0 warnings).
    ComPtr<ID3D12Resource> colorRt;
    ComPtr<ID3D12Resource> unrelatedRt;
    ComPtr<ID3D12Resource> depthTex;
    ComPtr<ID3D12Resource> outputUav;
    ComPtr<ID3D12Resource> statefulInput;
    ComPtr<ID3D12Resource> statefulGuardTex;
    ComPtr<ID3D12Resource> uploadBuf;
    ComPtr<ID3D12Resource> readbackBuf;
    if (FAILED(gpu.CreateTexture2D(
            4u, 4u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, nullptr, colorRt, cleanup, true)) ||
        FAILED(gpu.CreateTexture2D(
            4u, 4u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, nullptr, unrelatedRt, cleanup, true)) ||
        FAILED(gpu.CreateTexture2D(
            4u, 4u, DXGI_FORMAT_R24G8_TYPELESS, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, nullptr, depthTex, cleanup, true)) ||
        FAILED(gpu.CreateTexture2D(
            4u, 4u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, nullptr, outputUav, cleanup, true)) ||
        FAILED(gpu.CreateTexture2D(
            4u, 4u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_NONE, nullptr, statefulInput, cleanup, false)) ||
        FAILED(gpu.CreateBuffer(
            D3D12_HEAP_TYPE_UPLOAD, 4096u, D3D12_RESOURCE_STATE_GENERIC_READ,
            D3D12_RESOURCE_FLAG_NONE, uploadBuf, cleanup)) ||
        FAILED(gpu.CreateBuffer(
            D3D12_HEAP_TYPE_READBACK, 16384u, D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_FLAG_NONE, readbackBuf, cleanup))) {
        return CaseResult::Blocked("external-pass test resources failed");
    }

    gpu.device->CreateRenderTargetView(colorRt.Get(), nullptr, rtvAt(0u));
    gpu.device->CreateRenderTargetView(unrelatedRt.Get(), nullptr, rtvAt(1u));
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvViewDesc{};
    dsvViewDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsvViewDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    gpu.device->CreateDepthStencilView(depthTex.Get(), &dsvViewDesc, dsv0);

    D3D12_SHADER_RESOURCE_VIEW_DESC srvRgba{};
    srvRgba.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvRgba.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvRgba.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvRgba.Texture2D.MipLevels = 1u;
    gpu.device->CreateShaderResourceView(colorRt.Get(), &srvRgba, viewCpuAt(0u));

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDepth{};
    srvDepth.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    srvDepth.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDepth.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDepth.Texture2D.MipLevels = 1u;
    srvDepth.Texture2D.PlaneSlice = 0u;
    gpu.device->CreateShaderResourceView(depthTex.Get(), &srvDepth, viewCpuAt(1u));

    gpu.device->CreateShaderResourceView(statefulInput.Get(), &srvRgba, viewCpuAt(2u));

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavOutDesc{};
    uavOutDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uavOutDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    gpu.device->CreateUnorderedAccessView(outputUav.Get(), nullptr, &uavOutDesc, viewCpuAt(3u));

    // External compute shader: reads colorRt, depthTex plane 0, statefulInput; writes outputUav.
    static constexpr char kExtCs[] =
        "Texture2D<float4> tColor : register(t0);\n"
        "Texture2D<float> tDepth : register(t1);\n"
        "Texture2D<float4> tStateful : register(t2);\n"
        "RWTexture2D<float4> uOut : register(u0);\n"
        "[numthreads(4,4,1)] void main(uint3 tid : SV_DispatchThreadID) {\n"
        "  float4 c = tColor.Load(int3(tid.xy, 0));\n"
        "  float d = tDepth.Load(int3(tid.xy, 0));\n"
        "  float4 s = tStateful.Load(int3(tid.xy, 0));\n"
        "  uOut[tid.xy] = float4(saturate(c.r + s.r), d, c.b, 1.0);\n"
        "}\n";
    std::vector<uint8_t> extCsBytecode;
    if (!detail::CompileTestHlsl(kExtCs, "c03_ext_pass.hlsl", "main", "cs_5_0", extCsBytecode, reason)) {
        return ctx.requireGpu ? CaseResult::Fail(reason) : CaseResult::Blocked(reason);
    }

    std::array<D3D12_DESCRIPTOR_RANGE, 2u> ranges{};
    ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3u, 0u, 0u, 0u};
    ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0u, 3u};
    D3D12_ROOT_PARAMETER tableParam{};
    tableParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    tableParam.DescriptorTable = {static_cast<UINT>(ranges.size()), ranges.data()};
    tableParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC extRootDesc{1u, &tableParam, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> extRootBlob;
    ComPtr<ID3D12RootSignature> extRoot;
    ComPtr<ID3D12PipelineState> extPso;
    if (FAILED(gpu.serializeRoot(&extRootDesc, D3D_ROOT_SIGNATURE_VERSION_1_0,
                                 extRootBlob.GetAddressOf(), nullptr)) ||
        FAILED(gpu.device->CreateRootSignature(
            0u, extRootBlob->GetBufferPointer(), extRootBlob->GetBufferSize(),
            IID_PPV_ARGS(extRoot.GetAddressOf())))) {
        return CaseResult::Blocked("external pass root signature failed");
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC extPsoDesc{};
    extPsoDesc.pRootSignature = extRoot.Get();
    extPsoDesc.CS = {extCsBytecode.data(), extCsBytecode.size()};
    if (FAILED(gpu.device->CreateComputePipelineState(&extPsoDesc, IID_PPV_ARGS(extPso.GetAddressOf())))) {
        return CaseResult::Blocked("external pass PSO failed");
    }

    // Prepare footprints & upload initial data for statefulInput ({0x10, 0x20, 0x30, 0xFF}).
    const D3D12_RESOURCE_DESC texDesc = colorRt->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpUpload{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpOut{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpColor{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpUnrel{};
    UINT rows = 0u;
    UINT64 rowBytes = 0ull;
    UINT64 totalBytes = 0ull;
    gpu.device->GetCopyableFootprints(&texDesc, 0u, 1u, 0ull, &fpUpload, &rows, &rowBytes, &totalBytes);
    std::vector<uint8_t> initBytes(static_cast<size_t>(totalBytes), 0u);
    for (UINT y = 0u; y < 4u; ++y) {
        for (UINT x = 0u; x < 4u; ++x) {
            const size_t off = static_cast<size_t>(y) * fpUpload.Footprint.RowPitch + static_cast<size_t>(x) * 4u;
            initBytes[off + 0u] = 0x10u;
            initBytes[off + 1u] = 0x20u;
            initBytes[off + 2u] = 0x30u;
            initBytes[off + 3u] = 0xFFu;
        }
    }
    if (!gpu.UploadBytes(uploadBuf.Get(), 0u, initBytes.data(), initBytes.size())) {
        return CaseResult::Blocked("statefulInput upload fill failed");
    }
    UINT64 rbCursor = 0ull;
    gpu.device->GetCopyableFootprints(&texDesc, 0u, 1u, rbCursor, &fpOut, &rows, &rowBytes, &totalBytes);
    rbCursor = detail::AlignUpU64(rbCursor + totalBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    gpu.device->GetCopyableFootprints(&texDesc, 0u, 1u, rbCursor, &fpColor, &rows, &rowBytes, &totalBytes);
    rbCursor = detail::AlignUpU64(rbCursor + totalBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    gpu.device->GetCopyableFootprints(&texDesc, 0u, 1u, rbCursor, &fpUnrel, &rows, &rowBytes, &totalBytes);

    // Populate statefulInput and transition it to PIXEL_SHADER_RESOURCE via ResourceBarrierX.
    {
        D3D12_RESOURCE_BARRIER toDst{};
        toDst.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toDst.Transition = {
            statefulInput.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &toDst);
        {
            ComPtr<pc_compat::IScarlettExternalPassNotifier> notifier;
            if (FAILED(ScarlettCommandList::QueryInterface(list.get(), pc_compat::kScarlettExternalPassNotifierIid,
                    reinterpret_cast<void**>(notifier.GetAddressOf()))) || !notifier) {
                return CaseResult::Fail("external pass notifier unavailable");
            }
            pc_compat::ScopedExternalNativeComputePass pass(notifier.Get());
            const auto* side = FindSideState(list.get());
            if (!side || side->pendingBarrierCount != 0u ||
                (side->dirtyFlags & (kDirtyCompute | kDirtyNativeSegmentWork)) !=
                    (kDirtyCompute | kDirtyNativeSegmentWork)) {
                return CaseResult::Fail("external pass entry failed to flush barriers or mark compute work");
            }
            const auto dst = detail::MakeSubresourceCopyLoc(statefulInput.Get(), 0u);
            const auto src = detail::MakeFootprintCopyLoc(uploadBuf.Get(), fpUpload);
            list->desktop->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }

        D3D12_RESOURCE_BARRIER toPsSrv{};
        toPsSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toPsSrv.Transition = {
            statefulInput.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &toPsSrv);
    }

    // Track colorRt & unrelatedRt in RENDER_TARGET, and depthTex in MIXED subresource state
    // (plane 0 = DEPTH_WRITE, plane 1 = COMMON).
    const FLOAT colorInit[4]{0.25f, 0.50f, 0.75f, 1.0f};
    const FLOAT unrelInit[4]{1.0f, 0.0f, 1.0f, 1.0f};
    if (FAILED(list->textureStates.Ensure(
            *list->desktop.Get(), *gpu.device.Get(), *colorRt.Get(),
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET)) ||
        FAILED(list->textureStates.Ensure(
            *list->desktop.Get(), *gpu.device.Get(), *unrelatedRt.Get(),
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET)) ||
        FAILED(list->textureStates.Ensure(
            *list->desktop.Get(), *gpu.device.Get(), *depthTex.Get(),
            /*subresource=*/0u, D3D12_RESOURCE_STATE_DEPTH_WRITE))) {
        return CaseResult::Fail("initial textureStates setup failed");
    }
    list->desktop->ClearRenderTargetView(rtvAt(0u), colorInit, 0u, nullptr);
    list->desktop->ClearRenderTargetView(rtvAt(1u), unrelInit, 0u, nullptr);
    list->desktop->ClearDepthStencilView(dsv0, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0u, 0u, nullptr);

    // Seed fixed-function P05 cache before external pass so we verify post-pass invalidation.
    const D3D12_VIEWPORT vpInit{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
    const D3D12_RECT scInit{0, 0, 4, 4};
    const FLOAT bfInit[4]{1.0f, 1.0f, 1.0f, 1.0f};
    ScarlettCommandList::SetStencilRefX(list.get(), 7u);
    ScarlettCommandList::SetBlendFactorX(list.get(), bfInit);
    ScarlettCommandList::SetViewportsX(list.get(), 1u, &vpInit);
    ScarlettCommandList::SetScissorRectsX(list.get(), 1u, &scInit);

    // Verify QueryResourceHostState across all 6 resource classes.
    {
        const auto qColor = QueryResourceHostState(*list, colorRt.Get());
        const auto qDepthAll = QueryResourceHostState(*list, depthTex.Get());
        const auto qDepth0 = QueryResourceHostState(*list, depthTex.Get(), 0u);
        const auto qDepth1 = QueryResourceHostState(*list, depthTex.Get(), 1u);
        const auto qOut = QueryResourceHostState(*list, outputUav.Get());
        const auto qStateful = QueryResourceHostState(*list, statefulInput.Get());
        const auto qUpload = QueryResourceHostState(*list, uploadBuf.Get());

        if (!qColor.trackedInTextureStates || qColor.hasMixedSubresourceStates ||
            qColor.state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            return CaseResult::Fail("QueryResourceHostState mismatch on colorRt");
        }
        if (!qDepthAll.trackedInTextureStates || !qDepthAll.hasMixedSubresourceStates ||
            qDepth0.state != D3D12_RESOURCE_STATE_DEPTH_WRITE ||
            qDepth1.state != D3D12_RESOURCE_STATE_COMMON) {
            return CaseResult::Fail("QueryResourceHostState mismatch on mixed-subresource depthTex");
        }
        if (qOut.trackedInTextureStates || !qOut.managedCommonRest ||
            qOut.state != D3D12_RESOURCE_STATE_COMMON) {
            return CaseResult::Fail("QueryResourceHostState mismatch on managed COMMON outputUav");
        }
        if (!qStateful.trackedStatefulTransition ||
            qStateful.state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
            return CaseResult::Fail("QueryResourceHostState mismatch on statefulInput");
        }
        if (!qUpload.fixedHeapState || qUpload.state != D3D12_RESOURCE_STATE_GENERIC_READ) {
            return CaseResult::Fail("QueryResourceHostState mismatch on fixed UPLOAD heap buffer");
        }
    }

    // Verify conflicting read+write request fails with E_INVALIDARG and rolls back atomically,
    // including multi-entry subresource widening (sub=0 SRV + sub=1 UAV + ALL SRV -> E_INVALIDARG).
    {
        const std::array<ExternalPassResourceRequest, 2u> conflictReqs{
            ExternalPassResourceRequest{
                colorRt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, false},
            ExternalPassResourceRequest{
                colorRt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, true}};
        ExternalPassStateScope badScope{};
        const HRESULT badHr = BeginExternalPassResources(*list, conflictReqs, badScope);
        if (badHr != E_INVALIDARG || badScope.active ||
            list->textureStates.Lookup(colorRt.Get()) != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            return CaseResult::Fail("BeginExternalPassResources failed conflict rejection / atomic rollback");
        }

        const std::array<ExternalPassResourceRequest, 3u> widenConflictReqs{
            ExternalPassResourceRequest{
                depthTex.Get(), 0u,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, false},
            ExternalPassResourceRequest{
                depthTex.Get(), 1u,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON, true},
            ExternalPassResourceRequest{
                depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, false}};
        ExternalPassStateScope badWidenScope{};
        if (BeginExternalPassResources(*list, widenConflictReqs, badWidenScope) != E_INVALIDARG ||
            badWidenScope.active) {
            return CaseResult::Fail("BeginExternalPassResources allowed multi-entry ALL widening across conflicting subresource");
        }
    }

    // Verify fail-closed rejection on stateful in-flight split barrier & mixed per-subresource ALL query.
    {
        if (FAILED(gpu.CreateTexture2D(
                4u, 4u, DXGI_FORMAT_R24G8_TYPELESS, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, nullptr, statefulGuardTex, cleanup, false))) {
            return CaseResult::Blocked("stateful guard texture creation failed");
        }
        // Record a per-subresource stateful transition on subresource 0 only.
        D3D12_RESOURCE_BARRIER sub0Tr{};
        sub0Tr.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        sub0Tr.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        sub0Tr.Transition = {
            statefulGuardTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE};
        ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &sub0Tr);
        const auto qMixedAll = QueryResourceHostState(*list, statefulGuardTex.Get());
        if (!qMixedAll.trackedStatefulTransition || !qMixedAll.hasMixedSubresourceStates) {
            return CaseResult::Fail("QueryResourceHostState did not detect mixed per-subresource stateful records on ALL query");
        }
        const ExternalPassResourceRequest mixedAllReq{
            statefulGuardTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, false};
        ExternalPassStateScope mixedScope{};
        if (BeginExternalPassResources(*list, std::span(&mixedAllReq, 1u), mixedScope) != E_INVALIDARG ||
            mixedScope.active) {
            return CaseResult::Fail("BeginExternalPassResources did not fail closed on mixed per-subresource stateful ALL request");
        }
        // Record an in-flight BEGIN_ONLY split barrier on subresource 0 and verify fail-closed rejection.
        D3D12_RESOURCE_BARRIER sub0Begin{};
        sub0Begin.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        sub0Begin.Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
        sub0Begin.Transition = {
            statefulGuardTex.Get(), 0u,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_DEPTH_READ};
        ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &sub0Begin);
        FlushPendingBarriersIfAny(list.get());
        const ExternalPassResourceRequest splitSubReq{
            statefulGuardTex.Get(), 0u,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, false};
        ExternalPassStateScope splitScope{};
        if (BeginExternalPassResources(*list, std::span(&splitSubReq, 1u), splitScope) != E_INVALIDARG ||
            splitScope.active) {
            return CaseResult::Fail("BeginExternalPassResources did not fail closed on in-flight split barrier");
        }
        D3D12_RESOURCE_BARRIER sub0End = sub0Begin;
        sub0End.Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
        ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &sub0End);
        FlushPendingBarriersIfAny(list.get());
    }

    // Begin valid external pass (includes duplicate aliased colorRt read request).
    const UINT64 epochBefore = QueryFixedFunctionClobberEpoch(*list);
    const auto normBefore = SnapshotBarrierNormalizationTelemetry();
    const std::array<ExternalPassResourceRequest, 5u> passReqs{
        ExternalPassResourceRequest{
            colorRt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, false},
        ExternalPassResourceRequest{
            colorRt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, false},
        ExternalPassResourceRequest{
            depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, false},
        ExternalPassResourceRequest{
            statefulInput.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, false},
        ExternalPassResourceRequest{
            outputUav.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, true}};

    ExternalPassStateScope scope{};
    if (FAILED(BeginExternalPassResources(*list, passReqs, scope)) || !scope.active) {
        return CaseResult::Fail("BeginExternalPassResources failed on valid external pass");
    }
    if (scope.resources.size() != 4u) {
        return CaseResult::Fail("BeginExternalPassResources did not deduplicate repeated colorRt request");
    }
    if (list->textureStates.Lookup(unrelatedRt.Get()) != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        return CaseResult::Fail("BeginExternalPassResources disturbed unrelated tracked RT");
    }

    // Execute real native external compute pass + deliberate native fixed-function clobber.
    {
        ID3D12DescriptorHeap* heaps[] = {viewHeap.Get()};
        list->desktop->SetDescriptorHeaps(1u, heaps);
        list->desktop->SetPipelineState(extPso.Get());
        list->desktop->SetComputeRootSignature(extRoot.Get());
        list->desktop->SetComputeRootDescriptorTable(0u, viewHeap->GetGPUDescriptorHandleForHeapStart());
        list->desktop->Dispatch(1u, 1u, 1u);

        // Simulate external middleware clobbering native RS/OM state directly.
        const D3D12_VIEWPORT clobberVp{1.0f, 1.0f, 2.0f, 2.0f, 0.0f, 1.0f};
        const D3D12_RECT clobberSc{1, 1, 2, 2};
        list->desktop->OMSetStencilRef(99u);
        list->desktop->RSSetViewports(1u, &clobberVp);
        list->desktop->RSSetScissorRects(1u, &clobberSc);
    }

    // End external pass -> restores exact pre-pass states & bumps clobber epoch.
    if (FAILED(EndExternalPassResources(scope)) || scope.active) {
        return CaseResult::Fail("EndExternalPassResources failed");
    }
    if (QueryFixedFunctionClobberEpoch(*list) != epochBefore + 1ull) {
        return CaseResult::Fail("EndExternalPassResources did not increment clobber epoch");
    }
    if (list->desktopGfxCache.viewportValid || list->desktopGfxCache.scissorValid ||
        list->desktopGfxCache.stencilValid || list->desktopGfxCache.blendFactorValid ||
        list->desktopGfxCache.depthBoundsValid) {
        return CaseResult::Fail("EndExternalPassResources did not invalidate fixed-function dedup cache");
    }
    const auto normAfter = SnapshotBarrierNormalizationTelemetry();
    if (normAfter.externalPassAcquires <= normBefore.externalPassAcquires ||
        normAfter.externalPassRestores <= normBefore.externalPassRestores) {
        return CaseResult::Fail("External-pass telemetry counters did not increment");
    }

    // Verify exact post-restore tracking on all 5 resources.
    if (list->textureStates.Lookup(colorRt.Get()) != D3D12_RESOURCE_STATE_RENDER_TARGET ||
        list->textureStates.Lookup(unrelatedRt.Get()) != D3D12_RESOURCE_STATE_RENDER_TARGET ||
        !list->textureStates.HasMixedState(depthTex.Get()) ||
        list->textureStates.Lookup(depthTex.Get(), 0u) != D3D12_RESOURCE_STATE_DEPTH_WRITE ||
        list->textureStates.Lookup(depthTex.Get(), 1u) != D3D12_RESOURCE_STATE_COMMON ||
        list->textureStates.IsTracked(outputUav.Get()) ||
        pc_compat::GpuWrittenResourceTracker::Instance().QueryWriteEpoch(outputUav.Get()) == 0ull ||
        QueryResourceHostState(*list, statefulInput.Get()).state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
        return CaseResult::Fail("Post-EndExternalPassResources state restoration mismatch");
    }

    // Post-external-pass GPU writes WITHOUT re-transitioning prove true native D3D12 state
    // (especially depth plane 0 in DEPTH_WRITE and colorRt in RENDER_TARGET).
    const FLOAT colorPost[4]{0.50f, 0.25f, 0.125f, 1.0f};
    list->desktop->ClearDepthStencilView(dsv0, D3D12_CLEAR_FLAG_DEPTH, 0.75f, 0u, 0u, nullptr);
    list->desktop->ClearRenderTargetView(rtvAt(0u), colorPost, 0u, nullptr);

    // Copy outputUav, colorRt, and unrelatedRt to readback.
    list->textureStates.RestoreResource(*list->desktop.Get(), colorRt.Get());
    list->textureStates.RestoreResource(*list->desktop.Get(), unrelatedRt.Get());
    const auto copyTexToRb = [&](ID3D12Resource* tex, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) {
        detail::EmitNativeTransition(
            list->desktop.Get(), tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const D3D12_TEXTURE_COPY_LOCATION d = detail::MakeFootprintCopyLoc(readbackBuf.Get(), fp);
        const D3D12_TEXTURE_COPY_LOCATION s = detail::MakeSubresourceCopyLoc(tex, 0u);
        list->desktop->CopyTextureRegion(&d, 0u, 0u, 0u, &s, nullptr);
        detail::EmitNativeTransition(
            list->desktop.Get(), tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    };
    copyTexToRb(outputUav.Get(), fpOut);
    copyTexToRb(colorRt.Get(), fpColor);
    copyTexToRb(unrelatedRt.Get(), fpUnrel);

    if (FAILED(ScarlettCommandList::Close(list.get()))) {
        return CaseResult::Fail("ScarlettCommandList::Close failed after external pass");
    }
    ID3D12CommandList* const submitLists[] = {list->desktop.Get()};
    if (!gpu.SubmitAndWait(submitLists, 1u, reason)) {
        return CaseResult::Fail(reason);
    }
    if (!gpu.CheckNoDebugErrors(reason)) {
        return CaseResult::Fail(reason);
    }

    // Verify GPU readback:
    // - outputUav: R ~= 0.25 + 16/255 (~80), G ~= 0.50 (128, depth plane 0!), B ~= 0.75 (191), A = 255
    // - colorRt: post-pass clear (128, 64, 32, 255)
    // - unrelatedRt: undisturbed (255, 0, 255, 255)
    std::array<uint8_t, 4u> outPx{};
    std::array<uint8_t, 4u> colorPx{};
    std::array<uint8_t, 4u> unrelPx{};
    if (!gpu.ReadbackBytes(readbackBuf.Get(), static_cast<SIZE_T>(fpOut.Offset), outPx.data(), 4u) ||
        !detail::ChannelNear(outPx[0], 80u, 3) || !detail::ChannelNear(outPx[1], 128u, 3) ||
        !detail::ChannelNear(outPx[2], 191u, 3) || outPx[3] != 255u) {
        return CaseResult::Fail("External compute pass outputUav readback mismatch");
    }
    if (!gpu.ReadbackBytes(readbackBuf.Get(), static_cast<SIZE_T>(fpColor.Offset), colorPx.data(), 4u) ||
        !detail::ChannelNear(colorPx[0], 128u) || !detail::ChannelNear(colorPx[1], 64u) ||
        !detail::ChannelNear(colorPx[2], 32u) || colorPx[3] != 255u) {
        return CaseResult::Fail("Post-external-pass colorRt clear readback mismatch");
    }
    if (!gpu.ReadbackBytes(readbackBuf.Get(), static_cast<SIZE_T>(fpUnrel.Offset), unrelPx.data(), 4u) ||
        unrelPx != std::array<uint8_t, 4u>{255u, 0u, 255u, 255u}) {
        return CaseResult::Fail("Unrelated RT readback mismatch");
    }

    return CaseResult::Pass("External pass per-resource acquire/restore, mixed depth, clobber invalidation + GPU readback verified");
}

// ---------------------------------------------------------------------------
// Oracle 4 (GPU + Debug Layer + Readback):
// P05 Fixed-Function Dedup, Boundary Inputs, Cached List1, Reset/ClearState/
// External-Unwrap/Clobber-Epoch Invalidation, and Live GPU Draw Readback
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunP05FixedFunctionDedupBoundaryReplayClobberGpu(
    const pc_compat::test_runner::CaseContext& ctx)
{
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::fixed_function_state;
    using namespace pc_compat::d3d12_internal::cmdlist_barrier_state;
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;

    detail::DebugGpuContext gpu;
    std::string reason;
    if (!gpu.Init(reason)) {
        return ctx.requireGpu ? CaseResult::Fail(reason) : CaseResult::Blocked(reason);
    }

    detail::ResourceCleanupGuard cleanup;
    auto list = gpu.CreateScarlettList();
    if (!list) {
        return CaseResult::Blocked("ScarlettCommandList creation failed");
    }
    const auto* const vtable = GetScarlettCommandListVTable(true, true, false);
    using ResetFn = HRESULT(STDMETHODCALLTYPE*)(ScarlettCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
    using ClearStateFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, ID3D12PipelineState*);
    const auto fnReset = std::bit_cast<ResetFn>(vtable[0x50u / sizeof(FARPROC)]);
    const auto fnClearState = std::bit_cast<ClearStateFn>(vtable[0x58u / sizeof(FARPROC)]);

    // --- Phase A: Dedup + Boundary Inputs (-0.0f/+0.0f, zero-count, pre-clamp, NaN, List1 cache) ---
    {
        const auto s0 = SnapshotFixedFunctionDedupTelemetry();
        ScarlettCommandList::SetStencilRefX(list.get(), 0x2Au);
        ScarlettCommandList::SetStencilRefX(list.get(), 0x2Au);
        ScarlettCommandList::SetStencilRefX(list.get(), 0x2Au);
        ScarlettCommandList::SetStencilRefX(list.get(), 0x7Fu);
        const auto s1 = SnapshotFixedFunctionDedupTelemetry();
        if ((s1.stencilEmitted - s0.stencilEmitted) != 2ull ||
            (s1.stencilDeduped - s0.stencilDeduped) != 2ull) {
            return CaseResult::Fail("P05 StencilRef dedup counts mismatch");
        }

        const FLOAT bfDefault[4]{1.0f, 1.0f, 1.0f, 1.0f};
        const FLOAT bfNan[4]{std::numeric_limits<FLOAT>::quiet_NaN(), 0.5f, 0.25f, 1.0f};
        const FLOAT bfPosZero[4]{+0.0f, 0.5f, 0.25f, 1.0f};
        const FLOAT bfNegZero[4]{-0.0f, 0.5f, 0.25f, 1.0f};
        const auto b0 = SnapshotFixedFunctionDedupTelemetry();
        ScarlettCommandList::SetBlendFactorX(list.get(), nullptr);
        ScarlettCommandList::SetBlendFactorX(list.get(), bfDefault);  // deduped
        ScarlettCommandList::SetBlendFactorX(list.get(), bfNan);      // emitted (+0.0f)
        ScarlettCommandList::SetBlendFactorX(list.get(), bfPosZero);  // deduped
        ScarlettCommandList::SetBlendFactorX(list.get(), bfNegZero);  // emitted (-0.0f != +0.0f!)
        ScarlettCommandList::SetBlendFactorX(list.get(), bfNegZero);  // deduped
        const auto b1 = SnapshotFixedFunctionDedupTelemetry();
        if ((b1.blendEmitted - b0.blendEmitted) != 3ull ||
            (b1.blendDeduped - b0.blendDeduped) != 3ull) {
            return CaseResult::Fail("P05 BlendFactor dedup/NaN/signed-zero counts mismatch");
        }

        const D3D12_VIEWPORT vp1{+0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f};
        const D3D12_VIEWPORT vpNeg{-0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f};
        const auto v0 = SnapshotFixedFunctionDedupTelemetry();
        ScarlettCommandList::SetViewportsX(list.get(), 0u, nullptr);  // emitted (first zero-count)
        ScarlettCommandList::SetViewportsX(list.get(), 0u, nullptr);  // deduped
        ScarlettCommandList::SetViewportsX(list.get(), 1u, &vp1);     // emitted
        ScarlettCommandList::SetViewportsX(list.get(), 1u, &vp1);     // deduped
        ScarlettCommandList::SetViewportsX(list.get(), 1u, &vpNeg);   // emitted (-0.0f)
        ScarlettCommandList::SetViewportsX(list.get(), 0u, nullptr);  // emitted (1 -> 0)
        const auto v1 = SnapshotFixedFunctionDedupTelemetry();
        if ((v1.viewportEmitted - v0.viewportEmitted) != 4ull ||
            (v1.viewportDeduped - v0.viewportDeduped) != 2ull) {
            return CaseResult::Fail("P05 Viewport dedup/zero-count/signed-zero counts mismatch");
        }

        const D3D12_RECT scRaw{-4, -2, 8, 8};
        const D3D12_RECT scClamped{0, 0, 8, 8};
        const D3D12_RECT scInv{8, 0, 4, 8};
        const D3D12_RECT scInvClamped{8, 0, 8, 8};
        const auto c0 = SnapshotFixedFunctionDedupTelemetry();
        ScarlettCommandList::SetScissorRectsX(list.get(), 0u, nullptr);      // emitted
        ScarlettCommandList::SetScissorRectsX(list.get(), 0u, nullptr);      // deduped
        ScarlettCommandList::SetScissorRectsX(list.get(), 1u, &scRaw);       // emitted (clamped to 0,0,8,8)
        ScarlettCommandList::SetScissorRectsX(list.get(), 1u, &scClamped);   // deduped (matches post-clamp)
        ScarlettCommandList::SetScissorRectsX(list.get(), 1u, &scInv);       // emitted (clamped to 8,0,8,8)
        ScarlettCommandList::SetScissorRectsX(list.get(), 1u, &scInvClamped);// deduped (matches post-clamp)
        const auto c1 = SnapshotFixedFunctionDedupTelemetry();
        if ((c1.scissorEmitted - c0.scissorEmitted) != 3ull ||
            (c1.scissorDeduped - c0.scissorDeduped) != 3ull) {
            return CaseResult::Fail("P05 Scissor dedup/pre-clamp counts mismatch");
        }

        if (gpu.depthBoundsSupported) {
            const auto d0 = SnapshotFixedFunctionDedupTelemetry();
            ScarlettCommandList::SetDepthBoundsX(list.get(), 0.1f, 0.9f);   // emitted
            ScarlettCommandList::SetDepthBoundsX(list.get(), 0.1f, 0.9f);   // deduped
            ScarlettCommandList::SetDepthBoundsX(list.get(), -0.0f, 1.0f);  // emitted
            ScarlettCommandList::SetDepthBoundsX(list.get(), +0.0f, 1.0f);  // emitted (-0.0f != +0.0f)
            const auto d1 = SnapshotFixedFunctionDedupTelemetry();
            if ((d1.depthBoundsEmitted - d0.depthBoundsEmitted) != 3ull ||
                (d1.depthBoundsDeduped - d0.depthBoundsDeduped) != 1ull ||
                (d1.depthBoundsList1CachedHits - d0.depthBoundsList1CachedHits) < 3ull ||
                !list->desktopList1Queried || !list->cachedDesktopList1) {
                return CaseResult::Fail("P05 DepthBounds dedup or cached List1 reuse mismatch");
            }
        }

        // 0x258 SetPixelShaderDepthForceZOrderX: legal BOOL values record
        // list state and must never fail recording (D3D-08 regression).
        ScarlettCommandList::SetGraphicsState258X(list.get(), 1u);
        if (!list->pixelShaderDepthForceZOrder || FAILED(list->recordingStatus)) {
            return CaseResult::Fail("P05 0x258 TRUE was rejected or not recorded as state");
        }
        ScarlettCommandList::SetGraphicsState258X(list.get(), 0u);
        ScarlettCommandList::SetGraphicsState258X(list.get(), 0xFFFFFFFFu);
        if (!list->pixelShaderDepthForceZOrder || FAILED(list->recordingStatus)) {
            return CaseResult::Fail("P05 0x258 FALSE/TRUE(-1) transitions mismatch");
        }
        ScarlettCommandList::SetGraphicsState258X(list.get(), 0u);
        if (list->pixelShaderDepthForceZOrder || FAILED(list->recordingStatus)) {
            return CaseResult::Fail("P05 0x258 FALSE was not recorded as state");
        }
    }

    // --- Phase B: Hardware fallback (!depthBoundsSupported) & Invalid Input Rejection ---
    {
        ComPtr<ID3D12CommandAllocator> scratchAlloc;
        if (FAILED(gpu.device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(scratchAlloc.GetAddressOf())))) {
            return CaseResult::Blocked("scratch allocator creation failed");
        }
        auto scratch = gpu.CreateScarlettList(scratchAlloc.Get());
        if (!scratch) {
            return CaseResult::Blocked("scratch command list creation failed");
        }
        scratch->cachedFeatures.initialized = true;
        scratch->cachedFeatures.depthBoundsSupported = false;
        const auto fb0 = SnapshotFixedFunctionDedupTelemetry();
        ScarlettCommandList::SetDepthBoundsX(scratch.get(), 0.0f, 1.0f);
        ScarlettCommandList::SetDepthBoundsX(scratch.get(), 0.0f, 1.0f);
        const auto fb1 = SnapshotFixedFunctionDedupTelemetry();
        if (FAILED(scratch->recordingStatus) ||
            (fb1.depthBoundsEmitted - fb0.depthBoundsEmitted) != 0ull) {
            return CaseResult::Fail("P05 !depthBoundsSupported [0,1] fallback failed");
        }
        ScarlettCommandList::SetDepthBoundsX(scratch.get(), 0.2f, 0.8f);
        if (scratch->recordingStatus != DXGI_ERROR_UNSUPPORTED) {
            return CaseResult::Fail("P05 !depthBoundsSupported non-default range did not return DXGI_ERROR_UNSUPPORTED");
        }
        (void)ScarlettCommandList::Close(scratch.get());
        scratch.reset();

        {
            auto invalidVpList = gpu.CreateScarlettList(scratchAlloc.Get());
            if (!invalidVpList) {
                return CaseResult::Blocked("invalid-viewport scratch list creation failed");
            }
            const D3D12_VIEWPORT dummyVp{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
            ScarlettCommandList::SetViewportsX(invalidVpList.get(), 17u, &dummyVp);
            if (invalidVpList->recordingStatus != E_INVALIDARG) {
                return CaseResult::Fail("P05 viewport count > 16 did not fail with E_INVALIDARG");
            }
            (void)ScarlettCommandList::Close(invalidVpList.get());
        }
        {
            auto invalidDbList = gpu.CreateScarlettList(scratchAlloc.Get());
            if (!invalidDbList) {
                return CaseResult::Blocked("invalid-depth-bounds scratch list creation failed");
            }
            ScarlettCommandList::SetDepthBoundsX(invalidDbList.get(), 0.8f, 0.2f);
            if (invalidDbList->recordingStatus != E_INVALIDARG) {
                return CaseResult::Fail("P05 DepthBounds min > max did not fail with E_INVALIDARG");
            }
            (void)ScarlettCommandList::Close(invalidDbList.get());
        }
    }

    // --- Phase C: Clobber Epoch, External Native Unwrap, Internal Blit, ClearState, Reset ---
    {
        const D3D12_VIEWPORT vp{0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, 8, 8};
        const FLOAT bf[4]{0.25f, 0.5f, 0.75f, 1.0f};
        ScarlettCommandList::SetStencilRefX(list.get(), 0x33u);
        ScarlettCommandList::SetBlendFactorX(list.get(), bf);
        ScarlettCommandList::SetViewportsX(list.get(), 1u, &vp);
        ScarlettCommandList::SetScissorRectsX(list.get(), 1u, &sc);

        // C1. Explicit clobber epoch invalidation.
        const UINT64 ep0 = QueryFixedFunctionClobberEpoch(*list);
        NotifyNativeFixedFunctionStateClobbered(*list);
        if (QueryFixedFunctionClobberEpoch(*list) != ep0 + 1ull) {
            return CaseResult::Fail("NotifyNativeFixedFunctionStateClobbered did not bump epoch");
        }
        const auto m0 = SnapshotFixedFunctionDedupTelemetry();
        ScarlettCommandList::SetStencilRefX(list.get(), 0x33u);
        ScarlettCommandList::SetBlendFactorX(list.get(), bf);
        ScarlettCommandList::SetViewportsX(list.get(), 1u, &vp);
        ScarlettCommandList::SetScissorRectsX(list.get(), 1u, &sc);
        const auto m1 = SnapshotFixedFunctionDedupTelemetry();
        if ((m1.stencilEmitted - m0.stencilEmitted) != 1ull ||
            (m1.blendEmitted - m0.blendEmitted) != 1ull ||
            (m1.viewportEmitted - m0.viewportEmitted) != 1ull ||
            (m1.scissorEmitted - m0.scissorEmitted) != 1ull) {
            return CaseResult::Fail("P05 clobber invalidation did not force re-emission of all 4 states");
        }

        // C2. External native unwrap bypasses dedup and invalidates cache.
        list->externalNativeUnwrapActive = true;
        const auto u0 = SnapshotFixedFunctionDedupTelemetry();
        ScarlettCommandList::SetStencilRefX(list.get(), 0x33u);
        list->externalNativeUnwrapActive = false;
        ScarlettCommandList::SetStencilRefX(list.get(), 0x33u); // re-emits after unwrap
        ScarlettCommandList::SetStencilRefX(list.get(), 0x33u); // deduped once re-cached
        const auto u1 = SnapshotFixedFunctionDedupTelemetry();
        if ((u1.stencilEmitted - u0.stencilEmitted) != 2ull ||
            (u1.stencilDeduped - u0.stencilDeduped) != 1ull) {
            return CaseResult::Fail("P05 externalNativeUnwrapActive bypass/re-cache failed");
        }

        // C3. RestoreDesktopGraphicsAndHeapsAfterInternalBlit invalidates cache.
        list->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
        const auto r0 = SnapshotFixedFunctionDedupTelemetry();
        ScarlettCommandList::SetViewportsX(list.get(), 1u, &vp);
        ScarlettCommandList::SetScissorRectsX(list.get(), 1u, &sc);
        const auto r1 = SnapshotFixedFunctionDedupTelemetry();
        if ((r1.viewportEmitted - r0.viewportEmitted) != 1ull ||
            (r1.scissorEmitted - r0.scissorEmitted) != 1ull) {
            return CaseResult::Fail("P05 RestoreDesktopGraphicsAndHeapsAfterInternalBlit did not invalidate dedup");
        }

        // C4. ClearState (vtable 0x58) invalidates cache and resets 0x258 state.
        ScarlettCommandList::SetGraphicsState258X(list.get(), 1u);
        if (!list->pixelShaderDepthForceZOrder) {
            return CaseResult::Fail("P05 0x258 state lost before ClearState check");
        }
        fnClearState(list.get(), nullptr);
        if (list->pixelShaderDepthForceZOrder) {
            return CaseResult::Fail("P05 ClearState did not reset 0x258 state");
        }
        const auto cl0 = SnapshotFixedFunctionDedupTelemetry();
        ScarlettCommandList::SetStencilRefX(list.get(), 0x33u);
        ScarlettCommandList::SetBlendFactorX(list.get(), bf);
        const auto cl1 = SnapshotFixedFunctionDedupTelemetry();
        if ((cl1.stencilEmitted - cl0.stencilEmitted) != 1ull ||
            (cl1.blendEmitted - cl0.blendEmitted) != 1ull) {
            return CaseResult::Fail("P05 ClearState did not invalidate fixed-function dedup");
        }

        // C5. Close + Reset (vtable 0x50) advances recordingGeneration and invalidates cache.
        ScarlettCommandList::SetGraphicsState258X(list.get(), 1u);
        const UINT64 gen0 = list->recordingGeneration;
        if (FAILED(ScarlettCommandList::Close(list.get())) ||
            FAILED(gpu.allocator->Reset()) ||
            FAILED(fnReset(list.get(), gpu.allocator.Get(), nullptr)) ||
            list->recordingGeneration <= gen0) {
            return CaseResult::Fail("P05 Close + Reset failed or did not advance recordingGeneration");
        }
        if (list->pixelShaderDepthForceZOrder) {
            return CaseResult::Fail("P05 Close + Reset did not reset 0x258 state");
        }
        const auto rs0 = SnapshotFixedFunctionDedupTelemetry();
        ScarlettCommandList::SetStencilRefX(list.get(), 0x33u);
        ScarlettCommandList::SetStencilRefX(list.get(), 0x33u);
        ScarlettCommandList::SetBlendFactorX(list.get(), bf);
        ScarlettCommandList::SetBlendFactorX(list.get(), bf);
        const auto rs1 = SnapshotFixedFunctionDedupTelemetry();
        if ((rs1.stencilEmitted - rs0.stencilEmitted) != 1ull ||
            (rs1.stencilDeduped - rs0.stencilDeduped) != 1ull ||
            (rs1.blendEmitted - rs0.blendEmitted) != 1ull ||
            (rs1.blendDeduped - rs0.blendDeduped) != 1ull) {
            return CaseResult::Fail("P05 post-Reset replay/dedup counts mismatch");
        }
    }

    // --- Phase D: Real GPU Graphics Draw proving Dedup + Clobber-Epoch Re-Emission ---
    {
        static constexpr char kVs[] =
            "struct VSOut { float4 pos : SV_Position; };\n"
            "VSOut main(uint id : SV_VertexID) {\n"
            "  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
            "  VSOut o; o.pos = float4(p, 0.5, 1.0); return o;\n"
            "}\n";
        static constexpr char kPs[] =
            "float4 main() : SV_Target { return float4(1.0, 1.0, 1.0, 1.0); }\n";
        // 0x258 oracle PS: writes SV_Depth explicitly; desktop late-Z is
        // mandated for SV_Depth output, matching ForceZOrder=TRUE semantics.
        static constexpr char kPsDepth[] =
            "struct PSOut { float4 color : SV_Target; float depth : SV_Depth; };\n"
            "PSOut main() { PSOut o; o.color = float4(0.0, 1.0, 0.0, 1.0); o.depth = 0.75; return o; }\n";
        std::vector<uint8_t> vsBc;
        std::vector<uint8_t> psBc;
        std::vector<uint8_t> psDepthBc;
        if (!detail::CompileTestHlsl(kVs, "p05_vs.hlsl", "main", "vs_5_0", vsBc, reason) ||
            !detail::CompileTestHlsl(kPs, "p05_ps.hlsl", "main", "ps_5_0", psBc, reason) ||
            !detail::CompileTestHlsl(kPsDepth, "p05_ps_depth.hlsl", "main", "ps_5_0", psDepthBc, reason)) {
            return ctx.requireGpu ? CaseResult::Fail(reason) : CaseResult::Blocked(reason);
        }

        D3D12_ROOT_SIGNATURE_DESC emptyRootDesc{0u, nullptr, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> rootBlob;
        ComPtr<ID3D12RootSignature> gfxRoot;
        ComPtr<ID3D12PipelineState> gfxPso;
        if (FAILED(gpu.serializeRoot(&emptyRootDesc, D3D_ROOT_SIGNATURE_VERSION_1_0,
                                     rootBlob.GetAddressOf(), nullptr)) ||
            FAILED(gpu.device->CreateRootSignature(
                0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
                IID_PPV_ARGS(gfxRoot.GetAddressOf())))) {
            return CaseResult::Blocked("P05 graphics root signature failed");
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = gfxRoot.Get();
        psoDesc.VS = {vsBc.data(), vsBc.size()};
        psoDesc.PS = {psBc.data(), psBc.size()};
        psoDesc.BlendState.RenderTarget[0].BlendEnable = TRUE;
        psoDesc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_BLEND_FACTOR;
        psoDesc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
        psoDesc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        psoDesc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        psoDesc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
        psoDesc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        psoDesc.SampleMask = UINT_MAX;
        psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        psoDesc.RasterizerState.DepthClipEnable = TRUE;
        psoDesc.DepthStencilState.DepthEnable = FALSE;
        psoDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        psoDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        psoDesc.DepthStencilState.StencilEnable = TRUE;
        psoDesc.DepthStencilState.StencilReadMask = 0xFFu;
        psoDesc.DepthStencilState.StencilWriteMask = 0x00u;
        psoDesc.DepthStencilState.FrontFace = {
            D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_EQUAL};
        psoDesc.DepthStencilState.BackFace = psoDesc.DepthStencilState.FrontFace;
        psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        psoDesc.NumRenderTargets = 1u;
        psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        psoDesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        psoDesc.SampleDesc = {1u, 0u};
        if (FAILED(gpu.device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(gfxPso.GetAddressOf())))) {
            return CaseResult::Blocked("P05 graphics PSO creation failed");
        }
        ComPtr<ID3D12PipelineState> depthPso;
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC depthDesc = psoDesc;
            depthDesc.PS = {psDepthBc.data(), psDepthBc.size()};
            depthDesc.DepthStencilState.DepthEnable = TRUE;
            depthDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            depthDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            depthDesc.DepthStencilState.StencilEnable = FALSE;
            if (FAILED(gpu.device->CreateGraphicsPipelineState(&depthDesc, IID_PPV_ARGS(depthPso.GetAddressOf())))) {
                return CaseResult::Blocked("P05 depth-writing PSO creation failed");
            }
        }

        ComPtr<ID3D12DescriptorHeap> rtvHeap;
        ComPtr<ID3D12DescriptorHeap> dsvHeap;
        const D3D12_DESCRIPTOR_HEAP_DESC rtvH{
            D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        const D3D12_DESCRIPTOR_HEAP_DESC dsvH{
            D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        ComPtr<ID3D12Resource> drawRt;
        ComPtr<ID3D12Resource> drawDs;
        ComPtr<ID3D12Resource> readbackBuf;
        ComPtr<ID3D12Resource> depthReadbackBuf;
        D3D12_CLEAR_VALUE rtClear{};
        rtClear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rtClear.Color[2] = 1.0f;
        rtClear.Color[3] = 1.0f;
        D3D12_CLEAR_VALUE dsClear{};
        dsClear.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsClear.DepthStencil.Depth = 1.0f;
        dsClear.DepthStencil.Stencil = 0x55u;

        if (FAILED(gpu.device->CreateDescriptorHeap(&rtvH, IID_PPV_ARGS(rtvHeap.GetAddressOf()))) ||
            FAILED(gpu.device->CreateDescriptorHeap(&dsvH, IID_PPV_ARGS(dsvHeap.GetAddressOf()))) ||
            FAILED(gpu.CreateTexture2D(
                8u, 8u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, &rtClear, drawRt, cleanup, true)) ||
            FAILED(gpu.CreateTexture2D(
                8u, 8u, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, &dsClear, drawDs, cleanup, true)) ||
            FAILED(gpu.CreateBuffer(
                D3D12_HEAP_TYPE_READBACK, 4096u, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, readbackBuf, cleanup)) ||
            FAILED(gpu.CreateBuffer(
                D3D12_HEAP_TYPE_READBACK, 4096u, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, depthReadbackBuf, cleanup))) {
            return CaseResult::Blocked("P05 GPU draw resource creation failed");
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv0 = dsvHeap->GetCPUDescriptorHandleForHeapStart();
        gpu.device->CreateRenderTargetView(drawRt.Get(), nullptr, rtv0);
        gpu.device->CreateDepthStencilView(drawDs.Get(), nullptr, dsv0);

        if (FAILED(list->textureStates.Ensure(
                *list->desktop.Get(), *gpu.device.Get(), *drawRt.Get(),
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET)) ||
            FAILED(list->textureStates.Ensure(
                *list->desktop.Get(), *gpu.device.Get(), *drawDs.Get(),
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE))) {
            return CaseResult::Fail("P05 GPU draw textureStates setup failed");
        }

        list->desktop->ClearRenderTargetView(rtv0, rtClear.Color, 0u, nullptr);
        list->desktop->ClearDepthStencilView(
            dsv0, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0x55u, 0u, nullptr);
        list->desktop->OMSetRenderTargets(1u, &rtv0, FALSE, &dsv0);
        list->desktop->SetGraphicsRootSignature(gfxRoot.Get());
        list->desktop->SetPipelineState(gfxPso.Get());
        list->desktop->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        // Draw 1: Left half (orange) using deduplicated Viewport, Scissor, StencilRef=0x55, BlendFactor.
        const D3D12_VIEWPORT vpDraw{0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f};
        const D3D12_RECT scLeft{0, 0, 4, 8};
        const FLOAT bfOrange[4]{1.0f, 0.5f, 0.0f, 1.0f};
        ScarlettCommandList::SetViewportsX(list.get(), 1u, &vpDraw);
        ScarlettCommandList::SetViewportsX(list.get(), 1u, &vpDraw); // deduped
        ScarlettCommandList::SetScissorRectsX(list.get(), 1u, &scLeft);
        ScarlettCommandList::SetScissorRectsX(list.get(), 1u, &scLeft); // deduped
        ScarlettCommandList::SetStencilRefX(list.get(), 0x55u);
        ScarlettCommandList::SetStencilRefX(list.get(), 0x55u); // deduped
        ScarlettCommandList::SetBlendFactorX(list.get(), bfOrange);
        ScarlettCommandList::SetBlendFactorX(list.get(), bfOrange); // deduped
        list->desktop->DrawInstanced(3u, 1u, 0u, 0u);

        // Clobber native stencil ref to mismatching 0x11u, then notify clobber epoch.
        // Re-issuing IDENTICAL SetStencilRefX(0x55u) MUST re-emit to native so Draw 2 passes stencil!
        list->desktop->OMSetStencilRef(0x11u);
        NotifyNativeFixedFunctionStateClobbered(*list);

        const D3D12_RECT scTopRight{4, 0, 8, 4};
        const FLOAT bfGreen[4]{0.0f, 1.0f, 0.0f, 1.0f};
        ScarlettCommandList::SetViewportsX(list.get(), 1u, &vpDraw);
        ScarlettCommandList::SetScissorRectsX(list.get(), 1u, &scTopRight);
        ScarlettCommandList::SetStencilRefX(list.get(), 0x55u); // identical to Draw 1, forced re-emit!
        ScarlettCommandList::SetBlendFactorX(list.get(), bfGreen);
        list->desktop->DrawInstanced(3u, 1u, 0u, 0u);

        // Draw 3 (0x258 oracle): SV_Depth-writing PS under ForceZOrder=TRUE
        // must record without failure and write depth 0.75 in the scissor rect.
        ScarlettCommandList::SetGraphicsState258X(list.get(), 1u);
        list->desktop->SetPipelineState(depthPso.Get());
        list->desktop->DrawInstanced(3u, 1u, 0u, 0u);
        ScarlettCommandList::SetGraphicsState258X(list.get(), 0u);
        if (list->pixelShaderDepthForceZOrder || FAILED(list->recordingStatus)) {
            return CaseResult::Fail("P05 0x258 TRUE around depth draw broke recording state");
        }

        list->textureStates.RestoreResource(*list->desktop.Get(), drawRt.Get());
        list->textureStates.RestoreResource(*list->desktop.Get(), drawDs.Get());

        const D3D12_RESOURCE_DESC rtDesc = drawRt->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpDraw{};
        UINT rows = 0u;
        UINT64 rowBytes = 0ull;
        UINT64 totalBytes = 0ull;
        gpu.device->GetCopyableFootprints(&rtDesc, 0u, 1u, 0ull, &fpDraw, &rows, &rowBytes, &totalBytes);
        detail::EmitNativeTransition(
            list->desktop.Get(), drawRt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const D3D12_TEXTURE_COPY_LOCATION dLoc = detail::MakeFootprintCopyLoc(readbackBuf.Get(), fpDraw);
        const D3D12_TEXTURE_COPY_LOCATION sLoc = detail::MakeSubresourceCopyLoc(drawRt.Get(), 0u);
        list->desktop->CopyTextureRegion(&dLoc, 0u, 0u, 0u, &sLoc, nullptr);
        detail::EmitNativeTransition(
            list->desktop.Get(), drawRt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);

        const D3D12_RESOURCE_DESC dsDesc = drawDs->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpDepth{};
        UINT dsRows = 0u;
        UINT64 dsRowBytes = 0ull;
        UINT64 dsTotalBytes = 0ull;
        gpu.device->GetCopyableFootprints(&dsDesc, 0u, 1u, 0ull, &fpDepth, &dsRows, &dsRowBytes, &dsTotalBytes);
        detail::EmitNativeTransition(
            list->desktop.Get(), drawDs.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const D3D12_TEXTURE_COPY_LOCATION dDepthLoc = detail::MakeFootprintCopyLoc(depthReadbackBuf.Get(), fpDepth);
        const D3D12_TEXTURE_COPY_LOCATION sDepthLoc = detail::MakeSubresourceCopyLoc(drawDs.Get(), 0u);
        list->desktop->CopyTextureRegion(&dDepthLoc, 0u, 0u, 0u, &sDepthLoc, nullptr);
        detail::EmitNativeTransition(
            list->desktop.Get(), drawDs.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);

        if (FAILED(ScarlettCommandList::Close(list.get()))) {
            return CaseResult::Fail("P05 GPU draw list Close failed");
        }
        ID3D12CommandList* const submitLists[] = {list->desktop.Get()};
        if (!gpu.SubmitAndWait(submitLists, 1u, reason)) {
            return CaseResult::Fail(reason);
        }
        if (!gpu.CheckNoDebugErrors(reason)) {
            return CaseResult::Fail(reason);
        }

        std::vector<uint8_t> pixels(static_cast<size_t>(totalBytes), 0u);
        if (!gpu.ReadbackBytes(readbackBuf.Get(), 0u, pixels.data(), pixels.size())) {
            return CaseResult::Fail("P05 GPU draw readback failed");
        }
        const auto pxAt = [&](UINT x, UINT y) noexcept {
            const size_t off = static_cast<size_t>(y) * fpDraw.Footprint.RowPitch + static_cast<size_t>(x) * 4u;
            return std::array<uint8_t, 4u>{pixels[off], pixels[off + 1u], pixels[off + 2u], pixels[off + 3u]};
        };
        const auto leftPx = pxAt(1u, 1u);
        const auto topRightPx = pxAt(5u, 1u);
        const auto botRightPx = pxAt(5u, 5u);
        if (leftPx[0] != 255u || !detail::ChannelNear(leftPx[1], 128u) ||
            leftPx[2] != 0u || leftPx[3] != 255u) {
            return CaseResult::Fail("P05 Draw 1 left-half pixel mismatch (dedup viewport/scissor/stencil/blend)");
        }
        if (topRightPx != std::array<uint8_t, 4u>{0u, 255u, 0u, 255u}) {
            return CaseResult::Fail("P05 Draw 2 top-right pixel mismatch (clobber-epoch StencilRef re-emit failed)");
        }
        if (botRightPx != std::array<uint8_t, 4u>{0u, 0u, 255u, 255u}) {
            return CaseResult::Fail("P05 bottom-right clipped pixel mismatch (scissor clipping failed)");
        }

        std::vector<uint8_t> depthBytes(static_cast<size_t>(dsTotalBytes), 0u);
        if (!gpu.ReadbackBytes(depthReadbackBuf.Get(), 0u, depthBytes.data(), depthBytes.size())) {
            return CaseResult::Fail("P05 0x258 depth readback failed");
        }
        {
            const size_t off = static_cast<size_t>(1u) * fpDepth.Footprint.RowPitch + static_cast<size_t>(5u) * 4u;
            uint32_t packed = 0u;
            std::memcpy(&packed, depthBytes.data() + off, sizeof(packed));
            const uint32_t depth24 = packed & 0xFFFFFFu;
            const uint32_t expected24 = static_cast<uint32_t>(0.75f * 16777215.0f);
            const uint32_t delta = depth24 > expected24 ? depth24 - expected24 : expected24 - depth24;
            if (delta > 2u) {
                char failMsg[160]{};
                std::snprintf(failMsg, sizeof(failMsg),
                    "P05 0x258 SV_Depth mismatch packed=0x%08X depth24=0x%06X expected=0x%06X",
                    packed, depth24, expected24);
                return CaseResult::Fail(failMsg);
            }
        }

        // Keep the attachments and PSO identical. Only the compatibility
        // address wait may split the wrapped DIRECT recording.
        ComPtr<ID3D12CommandAllocator> bundleAlloc;
        ComPtr<ID3D12GraphicsCommandList> nativeBundle;
        if (FAILED(gpu.device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&bundleAlloc))) ||
            FAILED(gpu.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_BUNDLE,
                bundleAlloc.Get(), nullptr, IID_PPV_ARGS(&nativeBundle)))) {
            return CaseResult::Blocked("P05 Bundle creation failed");
        }
        detail::DebugGpuContext::ScarlettListPtr bundle(
            new ScarlettCommandList(std::move(nativeBundle), bundleAlloc.Get(), false, nullptr),
            &ScarlettCommandList::Release);
        bundle->standardView = true;
        bundle->titleListType = D3D12_COMMAND_LIST_TYPE_BUNDLE;
        if (!bundle->stream.Initialize(GetScarlettCommandListVTable(false, false, true), 64u)) {
            return CaseResult::Fail("P05 wrapped Bundle initialization failed");
        }
        auto* const bundleApi = reinterpret_cast<ID3D12GraphicsCommandList*>(bundle.get());
        bundleApi->OMSetStencilRef(0x55u);
        bundleApi->OMSetBlendFactor(bfGreen);
        if (FAILED(bundleApi->Close())) return CaseResult::Fail("P05 Bundle Close failed");

        using ExecuteBundleFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, ID3D12GraphicsCommandList*);
        using Wait64Fn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, UINT_PTR, UINT, UINT64, UINT);
        const auto executeBundle = std::bit_cast<ExecuteBundleFn>(vtable[0xD8u / sizeof(FARPROC)]);
        const auto wait64 = std::bit_cast<Wait64Fn>(vtable[0x250u / sizeof(FARPROC)]);
        std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> titleQueue(
            new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u,
                D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.queue, {}}, &ScarlettCommandQueue::Release);
        alignas(8) const UINT64 ready = 7u;
        const FLOAT red[4]{1.0f, 0.0f, 0.0f, 1.0f};
        const FLOAT black[4]{0.0f, 0.0f, 0.0f, 1.0f};
        const D3D12_RECT fullScissor{0, 0, 8, 8};
        for (const bool split : {false, true}) {
            ComPtr<ID3D12GraphicsCommandList> nativeParent;
            if (FAILED(gpu.allocator->Reset()) ||
                FAILED(gpu.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
                    gpu.allocator.Get(), nullptr, IID_PPV_ARGS(&nativeParent)))) {
                return CaseResult::Fail("P05 Bundle Xbox DIRECT parent creation failed");
            }
            detail::DebugGpuContext::ScarlettListPtr parent(
                new ScarlettCommandList(std::move(nativeParent), gpu.allocator.Get(), true, nullptr),
                &ScarlettCommandList::Release);
            if (!parent->stream.Initialize(vtable, 64u)) {
                return CaseResult::Fail("P05 Bundle Xbox DIRECT parent initialization failed");
            }
            ScarlettCommandList::SetStencilRefX(parent.get(), 0x11u);
            ScarlettCommandList::SetBlendFactorX(parent.get(), red);
            executeBundle(parent.get(), bundleApi);
            if (split) {
                auto* const prefix = parent->desktop.Get();
                const UINT64 generation = parent->recordingGeneration;
                wait64(parent.get(), reinterpret_cast<UINT_PTR>(&ready), D3D12_COMPARISON_FUNC_EQUAL, ready, 0u);
                if (FAILED(parent->recordingStatus) || parent->recordingPrefixes.size() != 1u ||
                    parent->desktop.Get() == prefix || parent->recordingGeneration != generation) {
                    return CaseResult::Fail("P05 Bundle parent did not split at the address wait");
                }
            }
            auto* const tail = parent->desktop.Get();
            const auto transition = [tail](ID3D12Resource* resource, D3D12_RESOURCE_STATES from,
                                           D3D12_RESOURCE_STATES to) {
                detail::EmitNativeTransition(tail, resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to);
            };
            transition(drawRt.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
            transition(drawDs.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            tail->ClearRenderTargetView(rtv0, black, 0u, nullptr);
            tail->ClearDepthStencilView(dsv0, D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0x55u, 0u, nullptr);
            tail->OMSetRenderTargets(1u, &rtv0, FALSE, &dsv0);
            tail->SetGraphicsRootSignature(gfxRoot.Get());
            tail->SetPipelineState(gfxPso.Get());
            tail->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            tail->RSSetViewports(1u, &vpDraw);
            tail->RSSetScissorRects(1u, &fullScissor);
            tail->DrawInstanced(3u, 1u, 0u, 0u);
            transition(drawRt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            tail->CopyTextureRegion(&dLoc, 0u, 0u, 0u, &sLoc, nullptr);
            transition(drawRt.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            transition(drawDs.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
            if (FAILED(ScarlettCommandList::Close(parent.get()))) {
                return CaseResult::Fail("P05 Bundle parent Close failed");
            }
            const UINT64 signal = titleQueue->submission.LastSignaledValueSnapshot();
            void* const lists[]{parent.get()};
            ScarlettCommandQueue::ExecuteCommandListsX(titleQueue.get(), 1u, lists, 0ull, 0u);
            DrainOrderedAsyncSubmitLaneForGlobalSync();
            if (titleQueue->submission.LastSignaledValueSnapshot() <= signal ||
                FAILED(titleQueue->submission.Drain())) {
                return CaseResult::Fail("P05 Bundle parent submission did not retire");
            }
            if (!gpu.CheckNoDebugErrors(reason)) return CaseResult::Fail(reason);
            std::array<uint8_t, 4> pixel{};
            const SIZE_T offset = static_cast<SIZE_T>(fpDraw.Footprint.RowPitch) + 4u;
            if (!gpu.ReadbackBytes(readbackBuf.Get(), offset, pixel.data(), pixel.size()) ||
                pixel != std::array<uint8_t, 4>{0u, 255u, 0u, 255u}) {
                return CaseResult::Fail(split ? "P05 Bundle OM pixel after split is not green"
                                              : "P05 Bundle OM native control pixel is not green");
            }
        }
    }

    return CaseResult::Pass("P05 dedup, Reset/ClearState, clobber invalidation, and Bundle OM split pixels verified");
}

// ---------------------------------------------------------------------------
// Predicate changes must end an open indirect argument clamp batch.
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunPredicatedIndirectClampGpu(
    const pc_compat::test_runner::CaseContext&)
{
    using namespace pc_compat::d3d12_internal;
    using namespace detail;

    DebugGpuContext gpu;
    std::string error;
    if (!gpu.Init(error)) return CaseResult::Blocked(error);

    const char shader[] =
        "RWByteAddressBuffer g_out : register(u0);\n"
        "[numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) {\n"
        "  if (id.x < 8) g_out.Store(id.x * 4u, 0xC0DE0000u + id.x);\n"
        "}\n";
    std::vector<uint8_t> bytecode;
    if (!CompileTestHlsl(shader, "predicated_indirect_clamp.hlsl", "main", "cs_5_0",
                         bytecode, error)) {
        return CaseResult::Blocked(error);
    }

    // Translated root signatures reserve at least one user-data DWORD at
    // parameter zero, even when the shader has no title user data.
    D3D12_ROOT_PARAMETER rootParams[2]{};
    rootParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rootParams[0].Constants = {0u, 0u, 1u};
    rootParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rootParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rootParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{2u, rootParams, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12CommandSignature> signature;
    ComPtr<ID3D12DescriptorHeap> viewHeap;
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    D3D12_INDIRECT_ARGUMENT_DESC arg{};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    const D3D12_COMMAND_SIGNATURE_DESC sigDesc{sizeof(D3D12_DISPATCH_ARGUMENTS), 1u, &arg, 0u};
    const D3D12_DESCRIPTOR_HEAP_DESC viewDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    if (FAILED(gpu.serializeRoot(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) ||
        FAILED(gpu.device->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(),
                                               IID_PPV_ARGS(&root)))) {
        return CaseResult::Blocked("predicated indirect root signature creation failed");
    }
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};
    if (FAILED(gpu.device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pipeline))) ||
        FAILED(gpu.device->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(&signature))) ||
        FAILED(gpu.device->CreateDescriptorHeap(&viewDesc, IID_PPV_ARGS(&viewHeap)))) {
        return CaseResult::Blocked("predicated indirect pipeline creation failed");
    }
    RegisterCommandSignatureMeta(signature.Get(), sigDesc);

    auto rootEntry = std::make_shared<pc_compat::scarlett_compute::RootSignatureCatalog::Entry>();
    rootEntry->root = root;
    rootEntry->params.resize(2u);
    rootEntry->params[0].type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rootEntry->params[0].num32BitValues = 1u;
    rootEntry->params[1].type = D3D12_ROOT_PARAMETER_TYPE_UAV;
    auto plan = std::make_shared<pc_compat::translated_shader_cache::TranslatedComputePlan>();
    plan->rootDescriptors.push_back({1u, 1u, D3D12_ROOT_PARAMETER_TYPE_UAV, false});
    auto psoEntry = std::make_shared<pc_compat::scarlett_compute::ComputePipelineRegistry::Entry>();
    psoEntry->pipeline = pipeline;
    psoEntry->root = root;
    psoEntry->translatedRoot = root;
    psoEntry->translatedPlan = std::move(plan);

    constexpr std::array<D3D12_DISPATCH_ARGUMENTS, 2> records{{{5u, 1u, 1u}, {1u, 1u, 1u}}};
    constexpr std::array<UINT64, 2> predicates{0ull, 1ull};
    constexpr std::array<UINT32, 8> initial{};
    constexpr UINT64 predicatesOffset = 32ull;
    constexpr UINT64 initialOffset = 64ull;
    constexpr auto allSubresources = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    using SetPredicationFn = void(STDMETHODCALLTYPE*)(
        ScarlettCommandList*, ID3D12Resource*, UINT64, D3D12_PREDICATION_OP);
    const auto setPredication = std::bit_cast<SetPredicationFn>(
        GetScarlettCommandListVTable(false, true, false)[0xF8 / sizeof(FARPROC)]);

    // Exercise both a new predicate and an explicit clear after a skipped
    // indirect. The second dispatch uses one group, so the first cannot hide
    // behind a matching result if it mistakenly writes all five words.
    for (const bool rebind : {false, true}) {
        ComPtr<ID3D12Resource> upload, predicate, output, readback;
        ResourceCleanupGuard cleanup;
        if (FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, 256u, D3D12_RESOURCE_STATE_GENERIC_READ,
                                   D3D12_RESOURCE_FLAG_NONE, upload, cleanup)) ||
            FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, sizeof(predicates), D3D12_RESOURCE_STATE_COPY_DEST,
                                   D3D12_RESOURCE_FLAG_NONE, predicate, cleanup)) ||
            FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, 256u, D3D12_RESOURCE_STATE_COPY_DEST,
                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, output, cleanup)) ||
            FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_READBACK, sizeof(initial), D3D12_RESOURCE_STATE_COPY_DEST,
                                   D3D12_RESOURCE_FLAG_NONE, readback, cleanup)) ||
            !gpu.UploadBytes(upload.Get(), 0u, records.data(), sizeof(records)) ||
            !gpu.UploadBytes(upload.Get(), predicatesOffset, predicates.data(), sizeof(predicates)) ||
            !gpu.UploadBytes(upload.Get(), initialOffset, initial.data(), sizeof(initial))) {
            return CaseResult::Blocked("predicated indirect buffer setup failed");
        }

        auto list = gpu.CreateScarlettList(nullptr, false, true);
        if (!list) return CaseResult::Blocked("predicated indirect list creation failed");
        alignas(256) std::array<uint8_t, 256> outputBacking{};
        const auto outputVa = reinterpret_cast<UINT64>(outputBacking.data());
        list->resourceRegistry = pc_compat::ScarlettResourceAddressRegistry::Create();
        auto reg = list->resourceRegistry->Register(outputVa, outputBacking.size(), output.Get());
        if (!reg.Valid()) return CaseResult::Blocked("predicated indirect output registration failed");
        list->activeDesktopDescriptorHeaps[0] = viewHeap.Get();
        list->activeDesktopDescriptorHeapCount = 1u;
        list->computeRecording.BindComputeRootSignature(root.Get(), rootEntry);
        list->computeRecording.BindComputePipeline(psoEntry, pipeline.Get());
        list->computeRecording.StageRootUav(1u, outputVa);

        auto* const native = list->desktop.Get();
        native->CopyBufferRegion(predicate.Get(), 0ull, upload.Get(), predicatesOffset, sizeof(predicates));
        native->CopyBufferRegion(output.Get(), 0ull, upload.Get(), initialOffset, sizeof(initial));
        EmitNativeTransition(native, predicate.Get(), allSubresources,
                             D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PREDICATION);
        EmitNativeTransition(native, output.Get(), allSubresources,
                             D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);

        constexpr auto op = D3D12_PREDICATION_OP_EQUAL_ZERO;
        setPredication(list.get(), predicate.Get(), 0ull, op);
        if (!list->TryRecordTranslatedExecuteIndirect(signature.Get(), 1u, upload.Get(), 0ull, nullptr, 0ull) ||
            !list->indirectClampScratch || !list->indirectClampScratch->HasOpenLiveBatch() ||
            !list->indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly()) {
            return CaseResult::Fail("suppressed dispatch did not open the immutable-input clamp batch");
        }
        setPredication(list.get(), rebind ? predicate.Get() : nullptr, rebind ? sizeof(UINT64) : 0ull, op);
        // In the broken implementation do not execute a list that still
        // refers to the suppressed batch's argument bytes.
        if (list->indirectClampScratch->HasOpenLiveBatch()) {
            return CaseResult::Fail("SetPredicationX reused a clamp recorded under the previous predicate");
        }
        if (!list->TryRecordTranslatedExecuteIndirect(signature.Get(), 1u, upload.Get(),
                                                      sizeof(records[0]), nullptr, 0ull)) {
            return CaseResult::Fail("second indirect dispatch could not be recorded");
        }
        setPredication(list.get(), nullptr, 0ull, op);
        EmitNativeTransition(native, output.Get(), allSubresources,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        native->CopyBufferRegion(readback.Get(), 0ull, output.Get(), 0ull, sizeof(initial));
        if (FAILED(ScarlettCommandList::Close(list.get()))) return CaseResult::Fail("indirect list Close failed");
        ID3D12CommandList* const batch[]{native};
        if (!gpu.SubmitAndWait(batch, 1u, error) || !gpu.CheckNoDebugErrors(error)) {
            return CaseResult::Fail(error);
        }
        std::array<UINT32, initial.size()> actual{};
        auto expected = initial;
        expected[0] = 0xC0DE0000u;
        if (!gpu.ReadbackBytes(readback.Get(), 0u, actual.data(), sizeof(actual))) {
            return CaseResult::Fail("could not map the predicated indirect readback");
        }
        if (actual != expected) {
            std::printf("predicated indirect %s: output0=%08X output4=%08X\n",
                        rebind ? "rebind" : "clear", actual[0], actual[4]);
            return CaseResult::Fail("predicated indirect GPU readback changed the wrong words");
        }
    }

    return CaseResult::Pass("suppressed indirect stays suppressed and rebind/clear dispatch reads fresh arguments");
}

// ---------------------------------------------------------------------------
// Runner Registration & Standalone Convenience Entrypoint
// ---------------------------------------------------------------------------
inline void RegisterC03P05BarriersStateOracleCases(
    std::vector<pc_compat::test_runner::CaseSpec>& cases)
{
    using namespace pc_compat::test_runner;
    cases.push_back(CaseSpec{
        "c03_enhanced_barrier_normalization_cpu",
        "barriers",
        "c03,p04,p05,rendering",
        kDepCpu,
        true,
        true,
        false,
        "C03 Enhanced Barrier normalization, P04 coalescing, and P05 bit-exact float contracts",
        &RunC03EnhancedBarrierNormalizationCpu,
    });
    cases.push_back(CaseSpec{
        "c03_barriers_rt_ds_uav_alias_copy_split_gpu",
        "barriers",
        "c03,p04,rendering",
        kDepGpu,
        true,
        false,
        false,
        "C03/P04 GPU + Debug Layer readback for RT/DS/UAV/Depth-Twin/Split/Alias/Discard barriers",
        &RunC03BarriersRtDsUavAliasCopySplitGpu,
    });
    cases.push_back(CaseSpec{
        "c03_discard_mixed_subresources_gpu",
        "barriers",
        "c03,rendering",
        kDepGpu,
        true,
        false,
        false,
        "C03 GPU + Debug Layer regional discard of mixed-state mips and planes",
        &RunC03DiscardMixedSubresourcesGpu,
    });
    cases.push_back(CaseSpec{
        "c03_cross_call_uav_round_trip_recording",
        "barriers",
        "c03,p04,rendering",
        kDepGpu,
        true,
        false,
        false,
        "Native recording only: pending inverse transitions retain targeted UAV ordering across calls",
        &RunC03CrossCallUavRoundTripRecording,
    });
    cases.push_back(CaseSpec{
        "c03_texture3d_consecutive_uav_mips_recording",
        "barriers",
        "c03,rendering",
        kDepGpu,
        true,
        false,
        false,
        "Native recording only: consecutive Texture3D UAV mips preserve explicit title ownership",
        &RunC03Texture3dConsecutiveUavMipsRecording,
    });
    cases.push_back(CaseSpec{
        "c03_external_pass_state_clobber_restore_gpu",
        "barriers",
        "c03,rendering",
        kDepGpu,
        true,
        false,
        false,
        "C03 GPU + Debug Layer readback for external-pass per-resource state query, transition, clobber & restore",
        &RunC03ExternalPassStateClobberRestoreGpu,
    });
    cases.push_back(CaseSpec{
        "predicated_indirect_clamp_gpu",
        "rendering",
        "pso-indirect,predication",
        kDepGpu,
        true,
        false,
        false,
        "GPU ExecuteIndirect readback across explicit predicate clear and rebind",
        &RunPredicatedIndirectClampGpu,
    });
    cases.push_back(CaseSpec{
        "p05_fixed_function_dedup_boundary_replay_clobber_gpu",
        "barriers",
        "p05,rendering",
        kDepGpu,
        true,
        false,
        false,
        "P05 GPU + Debug Layer readback for fixed-function dedup, boundaries, Reset/ClearState/clobber-epoch replay",
        &RunP05FixedFunctionDedupBoundaryReplayClobberGpu,
    });
}

} // namespace pc_compat::tests::c03_p05_oracles
