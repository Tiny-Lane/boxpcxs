// Regression suite for UMA buffer refresh coherency (regular and smart
// with native and XMem WriteWatch + GPU dispatch readback), UMA span coalescing,
// and shared graphics descriptor-table scan reuse.
#include "core/binding/binding_internal.h"
#include "core/binding/cmdlist_binding_internal.h"
#include "core/cmdlist/cmdlist_core_internal.h"
#include "core/queue_state/queue_async_sync.h"
#include "core/queue_state/queue_state_internal.h"
#include "core/translated_gfx/translated_gfx_internal.h"
#include "core/uma/uma_buffer_refresh.h"
#include "core/uma/uma_buffer_refresh_internal.h"
#include "core/uma/uma_native_root_cbv.h"
#include "memory/scarlett_write_watch_journal.h"
#include "scarlett_resource_proxy.h"
#include "scarlett_resource_registry.h"
#include "scarlett_fence_wait.h"
#include "scarlett_gpu_written_tracker.h"
#include "memory/scarlett_backing_budget.h"
#include "memory/scarlett_resource_pool_core.h"
#include "memory/scarlett_texture_readback.h"
#include "memory/scarlett_writable_buffer_publication.h"
#include "scarlett_command_allocator.h"
#include "scarlett_srv_backing.h"
#include "translated/compute_resource_access.h"
#include "translated/translated_depth_plane_blit.h"
#include "translated/translated_runtime_helpers.h"
#include "uma_upload/uma_upload_memory.h"
#include "../common/scarlett_page_mapping_abi.h"
#if defined(_M_X64) || defined(__x86_64__)
#include <nmmintrin.h>
#endif
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dxgi1_4.h>
#include <memory>
#include <thread>
#include <vector>

using pc_compat::d3d12_internal::cmdlist_binding_detail::OptComputeListState;
using pc_compat::ScarlettWriteWatchJournal;

static HRESULT PrepareTestUmaPrologueForLists(
    ID3D12Device* device,
    D3D12_COMMAND_LIST_TYPE queueType,
    std::span<const pc_compat::d3d12_internal::UmaSubmittedListKey> submittedLists,
    pc_compat::d3d12_internal::UmaBufferPrologueUpload& outUpload) noexcept
{
    using namespace pc_compat::d3d12_internal;
    SyncDeferredUmaBuffersForLists(device, submittedLists);
    return PrepareUmaBufferPrologueUpload(device, queueType, outUpload);
}

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {
UINT64 TrimIdleCmdListStagingPools(UINT64 targetUploadBytes, UINT64 targetReadbackBytes) noexcept;
void ReleaseCmdListStagingPoolsForDevice(ID3D12Device* device) noexcept;
} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal

static bool CompileUmaCopyComputeShader(std::vector<uint8_t>& outBytecode)
{
    using D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR,
        UINT, UINT, ID3DBlob**, ID3DBlob**);
    HMODULE mod = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        return false;
    }
    const auto fnCompile = reinterpret_cast<D3DCompileFn>(GetProcAddress(mod, "D3DCompile"));
    if (!fnCompile) {
        return false;
    }
    static constexpr char kSrc[] =
        "ByteAddressBuffer srcBuf : register(t0);\n"
        "RWByteAddressBuffer dstBuf : register(u0);\n"
        "[numthreads(1,1,1)] void main() { dstBuf.Store2(0, uint2(srcBuf.Load(0), srcBuf.Load(4096))); }\n";
    Microsoft::WRL::ComPtr<ID3DBlob> code;
    Microsoft::WRL::ComPtr<ID3DBlob> err;
    const HRESULT hr = fnCompile(
        kSrc, sizeof(kSrc) - 1u, "uma_audit_cs.hlsl", nullptr, nullptr,
        "main", "cs_5_0", 0u, 0u, code.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !code || code->GetBufferSize() == 0u) {
        return false;
    }
    outBytecode.resize(code->GetBufferSize());
    std::memcpy(outBytecode.data(), code->GetBufferPointer(), code->GetBufferSize());
    return true;
}

using XMemVirtualAllocFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);

static int TestUmaMemo(XMemVirtualAllocFn allocateXmem = nullptr)
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::cmdlist_binding_detail;
    using namespace pc_compat::d3d12_internal::cmdlist_core_detail;
    using Microsoft::WRL::ComPtr;

    constexpr SIZE_T kCpuPageBytes = 4096u;
    constexpr DWORD kXbox64kPages = 0x20400000u;
    constexpr ULONGLONG kXboxGraphics40Bit = 0x7003ull;
    // The XMem buffer ends inside a 64 KiB page, so it cannot use the RO guard.
    const SIZE_T bytes = allocateXmem ? 8u * kCpuPageBytes : 65536u;
    auto* memory = static_cast<volatile uint32_t*>(allocateXmem
        ? allocateXmem(nullptr, bytes, MEM_RESERVE | MEM_COMMIT | kXbox64kPages,
                       kXboxGraphics40Bit, PAGE_READWRITE)
        : VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
    if (!memory) {
        std::puts("BLOCKED: UMA test backing allocation failed");
        return 2;
    }
    struct MemGuard {
        void* ptr = nullptr;
        ~MemGuard() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
    } memGuard{const_cast<uint32_t*>(memory)};

    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    const auto serializeRoot = dll ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(dll, "D3D12SerializeRootSignature")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || !serializeRoot ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        std::puts("UMA-01 BLOCKED: native D3D12 device unavailable");
        return 2;
    }

    std::vector<uint8_t> csBytecode;
    if (!CompileUmaCopyComputeShader(csBytecode)) {
        std::puts("UMA-01 BLOCKED: failed to compile minimal CS");
        return 2;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    struct EventGuard {
        HANDLE h = nullptr;
        ~EventGuard() { if (h) CloseHandle(h); }
    } eventGuard{fenceEvent};
    if (!fenceEvent ||
        FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                         IID_PPV_ARGS(&cmdList))) ||
        FAILED(cmdList->Close()) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        std::puts("UMA-01 BLOCKED: command submission setup failed");
        return 2;
    }

    // Root signature: single table containing t0 (SRV) and u0 (UAV) at slots 0 and 1.
    std::array<D3D12_DESCRIPTOR_RANGE, 2u> ranges{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1u;
    ranges[0].BaseShaderRegister = 0u;
    ranges[0].OffsetInDescriptorsFromTableStart = 0u;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1u;
    ranges[1].BaseShaderRegister = 0u;
    ranges[1].OffsetInDescriptorsFromTableStart = 1u;
    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable.NumDescriptorRanges = static_cast<UINT>(ranges.size());
    rp.DescriptorTable.pDescriptorRanges = ranges.data();
    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 1u;
    rsDesc.pParameters = &rp;
    ComPtr<ID3DBlob> rsBlob;
    ComPtr<ID3DBlob> rsErr;
    ComPtr<ID3D12RootSignature> rootSig;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(serializeRoot(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rsBlob, &rsErr)) ||
        FAILED(device->CreateRootSignature(0u, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                           IID_PPV_ARGS(&rootSig)))) {
        std::puts("UMA-01 BLOCKED: root signature creation failed");
        return 2;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = rootSig.Get();
    psoDesc.CS = {csBytecode.data(), csBytecode.size()};
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso)))) {
        std::puts("UMA-01 BLOCKED: compute PSO creation failed");
        return 2;
    }

    const auto createBuf = [&](D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_FLAGS flags,
                               D3D12_RESOURCE_STATES initState, ComPtr<ID3D12Resource>& out) -> bool {
        D3D12_HEAP_PROPERTIES hp{heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                 D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.Format = DXGI_FORMAT_UNKNOWN;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                         initState, nullptr, IID_PPV_ARGS(&out)));
    };
    ComPtr<ID3D12Resource> srcBuf;
    ComPtr<ID3D12Resource> ordinaryUpload;
    ComPtr<ID3D12Resource> dstBuf;
    ComPtr<ID3D12Resource> rbBuf;
    if (!createBuf(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, srcBuf) ||
        !createBuf(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                   D3D12_RESOURCE_STATE_GENERIC_READ, ordinaryUpload) ||
        !createBuf(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COMMON, dstBuf) ||
        !createBuf(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                   D3D12_RESOURCE_STATE_COPY_DEST, rbBuf)) {
        std::puts("UMA-01 BLOCKED: buffer creation failed");
        return 2;
    }
    struct UmaForgetGuard {
        ID3D12Resource* res = nullptr;
        ~UmaForgetGuard() { if (res) ForgetUmaRefreshedBuffer(res); }
    } forgetGuard{srcBuf.Get()};

    const UINT64 titleVa = reinterpret_cast<UINT64>(const_cast<uint32_t*>(memory));
    auto registry = ScarlettResourceAddressRegistry::Create();
    if (!registry) {
        std::puts("UMA-01 BLOCKED: registry creation failed");
        return 2;
    }

    using Bridge = ScarlettDescriptorBridge;
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (inc != sizeof(Bridge::CpuMirrorToken)) {
        std::puts("UMA-01 BLOCKED: incompatible mirror token stride");
        return 2;
    }
    // 1024-slot mirror table so both small-table and >512 smart-refresh paths can be tested.
    std::vector<Bridge::CpuMirrorToken> tokens(1024u);
    const UINT64 tableBase = reinterpret_cast<UINT64>(tokens.data());
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    Bridge::HeapOptions opts{};
    opts.xboxCpu = {tableBase, inc};
    opts.xboxGpu = {tableBase, inc};
    opts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1024u,
                                  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (FAILED(bridge.CreateHeap(hd, opts, heap)) || !heap || !heap->NativeVisibleHeap()) {
        std::puts("UMA-01 BLOCKED: descriptor bridge heap creation failed");
        return 2;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.FirstElement = 0ull;
    srv.Buffer.NumElements = static_cast<UINT>(bytes / 4u);
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.FirstElement = 0ull;
    uav.Buffer.NumElements = static_cast<UINT>(bytes / 4u);
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    if (FAILED(bridge.CreateShaderResourceView(srcBuf.Get(), &srv, {static_cast<SIZE_T>(tableBase)})) ||
        FAILED(bridge.CreateUnorderedAccessView(dstBuf.Get(), nullptr, &uav,
                                                {static_cast<SIZE_T>(tableBase + inc)})) ||
        FAILED(bridge.CreateShaderResourceView(ordinaryUpload.Get(), &srv,
                                               {static_cast<SIZE_T>(tableBase + 2u * inc)})) ||
        tokens[0].magic != Bridge::kCpuMirrorTokenMagic) {
        std::puts("UMA-01 BLOCKED: SRV/UAV creation failed");
        return 2;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE boundGpu{};
    ID3D12DescriptorHeap* boundHeap = nullptr;
    UINT boundIdx = 0u;
    if (FAILED(bridge.ResolveGpuSlot(tableBase, 2u, boundGpu, &boundHeap, &boundIdx, nullptr, true)) ||
        boundHeap != heap->NativeVisibleHeap()) {
        std::puts("UMA-01 BLOCKED: descriptor table resolution failed");
        return 2;
    }

    // XMem coverage must come from the XMem registration and query exports.
    ScarlettWriteWatchJournal journal(allocateXmem == nullptr);
    std::vector<ComPtr<ID3D12Resource>> transferKeepAlive;
    UINT64 fenceVal = 0ull;
    const auto makeCtx = [&](UINT64 listGen) {
        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.cmdList = cmdList.Get();
        ctx.transferResources = &transferKeepAlive;
        ctx.resourceRegistry = registry.get();
        ctx.writeWatchJournal = &journal;
        ctx.listKey = cmdList.Get();
        ctx.listGeneration = listGen;
        ctx.frameKey = 1ull;
        return ctx;
    };
    const auto recordReadback = [&](UINT64 offset) {
        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition = {dstBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmdList->ResourceBarrier(1u, &toCopy);
        cmdList->CopyBufferRegion(rbBuf.Get(), offset, dstBuf.Get(), 0ull, 2u * sizeof(uint32_t));
        D3D12_RESOURCE_BARRIER toCommon{};
        toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCommon.Transition = {dstBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
        cmdList->ResourceBarrier(1u, &toCommon);
    };
    const auto submitAndReadback = [&](std::span<uint32_t> values) -> bool {
        recordReadback(0ull);
        if (FAILED(cmdList->Close())) {
            return false;
        }
        ID3D12CommandList* lists[] = {cmdList.Get()};
        queue->ExecuteCommandLists(1u, lists);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvent)) ||
            WaitForSingleObject(fenceEvent, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        transferKeepAlive.clear();
        void* mapped = nullptr;
        const D3D12_RANGE readRange{0u, values.size_bytes()};
        const D3D12_RANGE noWrite{0u, 0u};
        if (FAILED(rbBuf->Map(0u, &readRange, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(values.data(), mapped, values.size_bytes());
        rbBuf->Unmap(0u, &noWrite);
        return true;
    };
    const auto beginAndBind = [&]() -> bool {
        if (FAILED(alloc->Reset()) || FAILED(cmdList->Reset(alloc.Get(), pso.Get()))) {
            return false;
        }
        ID3D12DescriptorHeap* heaps[] = {boundHeap};
        cmdList->SetDescriptorHeaps(1u, heaps);
        cmdList->SetComputeRootSignature(rootSig.Get());
        cmdList->SetComputeRootDescriptorTable(0u, boundGpu);
        return true;
    };

    if (!beginAndBind()) {
        std::puts("UMA-01 BLOCKED: command list reset failed (step 1)");
        return 2;
    }
    auto ctx1 = makeCtx(1ull);
    const auto refresh = [&]() {
        return RefreshTranslatedTableUmaBuffers(
            ctx1, &bridge, tableBase, 3u, std::span<const Bridge::CpuMirrorToken>(tokens.data(), 3u));
    };
    // Both SRVs are ordinary committed buffers at first. Leave the descriptors
    // and the command list unchanged when publishing UMA backing for the first.
    const auto beforeOrdinary = SnapshotUmaBufferRefreshStats();
    const UINT ordinaryFirst = refresh();
    const auto afterScan = SnapshotUmaBufferRefreshStats();
    const UINT ordinarySecond = refresh();
    const auto afterMemo = SnapshotUmaBufferRefreshStats();
    if (ordinaryFirst != 0u || ordinarySecond != 0u ||
        afterScan.tableBufferSrvsSeen != beforeOrdinary.tableBufferSrvsSeen + 2u ||
        afterScan.tableMemoHits != beforeOrdinary.tableMemoHits ||
        afterMemo.tableBufferSrvsSeen != afterScan.tableBufferSrvsSeen ||
        afterMemo.tableMemoHits != afterScan.tableMemoHits + 1u) {
        std::puts("FAIL: DEMO-PERF-01 ordinary SRV table memo");
        return 1;
    }
    std::array<Bridge::CpuMirrorToken, kMaxTableScanSlots> preScanned{};
    // A wide table resolved to its populated prefix must find the SRV just
    // beyond the original 256-slot UMA window.
    constexpr UINT kWideSlots = 1025u;
    constexpr UINT kTailSrvSlot = 256u;
    std::vector<Bridge::CpuMirrorToken> wideTokens(kWideSlots);
    wideTokens[kTailSrvSlot] = tokens[2u];
    const UINT64 wideBase = reinterpret_cast<UINT64>(wideTokens.data());
    const DescriptorTableScan wideScan = ScanDescriptorTableTokens(wideBase, kWideSlots, false, preScanned);
    const UINT resolvedWideCount = ComputeTableUmaBufferRefreshCount(&wideScan, kWideSlots);
    const auto beforeWide = SnapshotUmaBufferRefreshStats();
    (void)RefreshScannedTableUmaBuffers(
        ctx1, &bridge, wideBase, resolvedWideCount, &wideScan,
        std::span<const Bridge::CpuMirrorToken>(preScanned.data(), wideScan.prefixTokenCount));
    const auto afterWide = SnapshotUmaBufferRefreshStats();
    (void)RefreshTranslatedTableUmaBuffers(ctx1, &bridge, wideBase, resolvedWideCount);
    const auto afterWideMemo = SnapshotUmaBufferRefreshStats();
    if (resolvedWideCount != kTailSrvSlot + 1u ||
        afterWide.tableBufferSrvsSeen != beforeWide.tableBufferSrvsSeen + 1u ||
        afterWideMemo.tableMemoHits != afterWide.tableMemoHits + 1u ||
        afterWideMemo.tableBufferSrvsSeen != afterWide.tableBufferSrvsSeen) {
        std::puts("FAIL: DEMO-PERF-01 narrowed wide table dropped an SRV or disagreed with the direct scan");
        return 1;
    }
    std::puts("PASS: DEMO-PERF-01 narrowed wide table retains the tail SRV and shares the direct-scan memo");
    constexpr UINT kMediumTableCount = 257u;
    const DescriptorTableScan mediumScan = ScanDescriptorTableTokens(
        tableBase, kMediumTableCount, false, preScanned);
    if (!mediumScan.valid || mediumScan.prefixTokenCount != kMediumTableCount) {
        std::puts("FAIL: DEMO-PERF-01 medium UMA token prefix scan");
        return 1;
    }
    const auto refreshMediumPreScanned = [&]() {
        return RefreshTranslatedTableUmaBuffers(
            ctx1, &bridge, tableBase, kMediumTableCount,
            std::span<const Bridge::CpuMirrorToken>(preScanned.data(), mediumScan.prefixTokenCount));
    };
    const auto beforeMediumPrefix = SnapshotUmaBufferRefreshStats();
    const UINT mediumFirst = refreshMediumPreScanned();
    const auto afterMediumScan = SnapshotUmaBufferRefreshStats();
    const UINT mediumSecond = refreshMediumPreScanned();
    const auto afterMediumMemo = SnapshotUmaBufferRefreshStats();
    if (mediumFirst != 0u || mediumSecond != 0u ||
        afterMediumScan.tableBufferSrvsSeen != beforeMediumPrefix.tableBufferSrvsSeen + 2u ||
        afterMediumMemo.tableBufferSrvsSeen != afterMediumScan.tableBufferSrvsSeen ||
        afterMediumMemo.tableMemoHits != afterMediumScan.tableMemoHits + 1u) {
        std::puts("FAIL: DEMO-PERF-01 257-token pre-scan and UMA memo");
        return 1;
    }
    const DescriptorTableScan fullScan = ScanDescriptorTableTokens(
        tableBase, kMaxTableScanSlots, false, preScanned);
    if (!fullScan.valid || fullScan.prefixTokenCount != preScanned.size()) {
        std::puts("FAIL: DEMO-PERF-01 full UMA token prefix scan");
        return 1;
    }
    const auto refreshPreScanned = [&]() {
        return RefreshTranslatedTableUmaBuffers(
            ctx1, &bridge, tableBase, kMaxTableScanSlots,
            std::span<const Bridge::CpuMirrorToken>(preScanned.data(), fullScan.prefixTokenCount));
    };
    const auto beforePreScanned = SnapshotUmaBufferRefreshStats();
    const UINT preScannedFirst = refreshPreScanned();
    const auto afterPreScannedScan = SnapshotUmaBufferRefreshStats();
    const UINT preScannedSecond = refreshPreScanned();
    const auto afterPreScannedMemo = SnapshotUmaBufferRefreshStats();
    if (preScannedFirst != 0u || preScannedSecond != 0u ||
        afterPreScannedScan.tableBufferSrvsSeen != beforePreScanned.tableBufferSrvsSeen + 2u ||
        afterPreScannedScan.tableMemoHits != beforePreScanned.tableMemoHits ||
        afterPreScannedMemo.tableBufferSrvsSeen != afterPreScannedScan.tableBufferSrvsSeen ||
        afterPreScannedMemo.tableMemoHits != afterPreScannedScan.tableMemoHits + 1u) {
        std::puts("FAIL: DEMO-PERF-01 512-token pre-scan and UMA memo");
        return 1;
    }

    const UINT64 beforeRegister = registry->MutationEpoch();
    auto srcReg = registry->Register(titleVa, bytes, srcBuf.Get());
    if (!srcReg.Valid() || registry->MutationEpoch() != beforeRegister + 2u ||
        (beforeRegister & 1u) != 0u) {
        std::puts("FAIL: DEMO-PERF-01 registry did not publish a new even epoch");
        return 1;
    }
    constexpr uint32_t kInitial = 0x11223344u;
    constexpr uint32_t kStatic = 0x10203040u;
    memory[0] = kInitial;
    memory[kCpuPageBytes / sizeof(uint32_t)] = kStatic;
    const UINT synced1 = refresh();
    const auto afterRegister = SnapshotUmaBufferRefreshStats();
    if (synced1 != 1u || afterRegister.tableMemoHits != afterPreScannedMemo.tableMemoHits ||
        afterRegister.tableRefreshSpans != afterPreScannedMemo.tableRefreshSpans + 1u) {
        std::puts("FAIL: DEMO-PERF-01 registry mutation did not invalidate both SRV memos");
        return 1;
    }

    if (allocateXmem) {
        // Record both dispatches in one command list and preserve both outputs.
        // Explicitly restore the source to COMMON before recording the next upload.
        D3D12_RESOURCE_BARRIER srcBarrier{};
        srcBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        srcBarrier.Transition = {srcBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        cmdList->ResourceBarrier(1u, &srcBarrier);
        cmdList->Dispatch(1u, 1u, 1u);
        recordReadback(2u * sizeof(uint32_t));
        std::swap(srcBarrier.Transition.StateBefore, srcBarrier.Transition.StateAfter);
        cmdList->ResourceBarrier(1u, &srcBarrier);

        // Windows can report first reads of demand-zero pages as WriteWatch
        // events. Check that they do not upload, then measure steady-state refreshes.
        if (refresh() != 0u) {
            std::puts("FAIL: DEMO-PERF-01 unchanged XMem demand-zero pages uploaded");
            return 1;
        }
        const auto beforeClean = SnapshotUmaBufferRefreshStats();
        constexpr UINT kCleanRefreshes = 31u;
        for (UINT i = 0u; i < kCleanRefreshes; ++i) {
            if (refresh() != 0u) {
                std::puts("FAIL: DEMO-PERF-01 unchanged XMem buffer uploaded again");
                return 1;
            }
        }
        const auto afterClean = SnapshotUmaBufferRefreshStats();
        constexpr uint32_t kUpdated = 0x55667788u;
        memory[0] = kUpdated;
        const UINT dirtySyncs = refresh();
        const auto afterDirty = SnapshotUmaBufferRefreshStats();
        cmdList->Dispatch(1u, 1u, 1u);
        std::array<uint32_t, 4u> gpu{};
        if (!submitAndReadback(gpu)) {
            std::puts("FAIL: DEMO-PERF-01 XMem GPU readback failed");
            return 1;
        }
        const UINT64 cleanSkips = afterClean.writeWatchSkips - beforeClean.writeWatchSkips;
        const UINT64 cleanHashSkips = afterClean.hashSkips - beforeClean.hashSkips;
        const UINT64 dirtyBytes = afterDirty.defaultHeapBytes - afterClean.defaultHeapBytes;
        std::printf("DEMO-PERF-01 XMem: clean(ww=%llu hash=%llu) dirtyBytes=%llu GPU=(%08X %08X -> %08X %08X)\n",
                    static_cast<unsigned long long>(cleanSkips), static_cast<unsigned long long>(cleanHashSkips),
                    static_cast<unsigned long long>(dirtyBytes), gpu[2], gpu[3], gpu[0], gpu[1]);
        if (cleanSkips != kCleanRefreshes * (bytes / kCpuPageBytes) || cleanHashSkips != 0ull ||
            dirtySyncs != 1u || dirtyBytes != kCpuPageBytes ||
            afterDirty.writeWatchDirty != afterClean.writeWatchDirty + 1u ||
            gpu != std::array<uint32_t, 4u>{kUpdated, kStatic, kInitial, kStatic}) {
            std::puts("FAIL: DEMO-PERF-01 XMem WriteWatch or same-list GPU coherency");
            return 1;
        }
        std::puts("PASS: DEMO-PERF-01 XMem clean pages and same-list dynamic writes verified");
        return 0;
    }

    // 2. Unchanged memory must not re-upload on a repeated refresh.
    const UINT syncedClean = refresh();
    cmdList->Dispatch(1u, 1u, 1u);
    uint32_t gpuVal1 = 0u;
    if (!submitAndReadback(std::span(&gpuVal1, 1u))) {
        std::puts("UMA-01 BLOCKED: GPU readback failed (step 1)");
        return 2;
    }
    if (gpuVal1 != kInitial) {
        std::puts("FAIL: DEMO-PERF-01 newly registered CPU data did not reach the GPU");
        return 1;
    }
    std::printf("PASS: DEMO-PERF-01 ordinary table memo hits +1, registry epoch %llu -> %llu, GPU=0x%08X\n",
                static_cast<unsigned long long>(beforeRegister),
                static_cast<unsigned long long>(registry->MutationEpoch()), gpuVal1);

    // 3. Same listKey/listGeneration + unchanged descriptor + sampled WriteWatch dirty event.
    std::vector<ScarlettWriteWatchJournal::DirtyRange> dirty;
    uint64_t wwEpoch = 0ull;
    (void)journal.QueryDirtySubPages(const_cast<uint32_t*>(memory), bytes, 0ull, dirty, wwEpoch);
    const uint32_t stripe = journal.ComputeStripeMask(static_cast<uintptr_t>(titleVa), bytes);
    const uint64_t stripeBefore = journal.StripeDirtyEpochSum(stripe);
    memory[0] = 0x55667788u;
    uint64_t observed = wwEpoch;
    if (!journal.QueryDirtySubPages(const_cast<uint32_t*>(memory), bytes, wwEpoch, dirty, observed) ||
        dirty.empty() || journal.StripeDirtyEpochSum(stripe) == stripeBefore) {
        std::puts("UMA-01 BLOCKED: no new write-watch dirty event observed");
        return 2;
    }
    if (!beginAndBind()) {
        std::puts("UMA-01 BLOCKED: command list reset failed (step 3)");
        return 2;
    }
    auto ctxSameList = makeCtx(1ull);
    const UINT syncedSameList = RefreshTranslatedTableUmaBuffers(
        ctxSameList, &bridge, tableBase, 2u, std::span<const Bridge::CpuMirrorToken>(tokens.data(), 2u));
    cmdList->Dispatch(1u, 1u, 1u);
    uint32_t gpuVal2 = 0u;
    if (!submitAndReadback(std::span(&gpuVal2, 1u))) {
        std::puts("UMA-01 BLOCKED: GPU readback failed (step 3)");
        return 2;
    }

    // 4. Unchanged descriptor + large-table (>512) RefreshComputeTableUmaBuffersSmart without manual WW poll.
    memory[0] = 0x99AABBCCu;
    if (!beginAndBind()) {
        std::puts("UMA-01 BLOCKED: command list reset failed (step 4)");
        return 2;
    }
    auto ctxSmart = makeCtx(1ull);
    binding_detail::RefreshComputeTableUmaBuffersSmart(ctxSmart, &bridge, tableBase, 1024u);
    cmdList->Dispatch(1u, 1u, 1u);
    uint32_t gpuVal3 = 0u;
    if (!submitAndReadback(std::span(&gpuVal3, 1u))) {
        std::puts("UMA-01 BLOCKED: GPU readback failed (step 4)");
        return 2;
    }

    // 5. Reuse an unchanged descriptor table after another CPU mutation.
    // Exercise the common resource preparation path and real queued UAV barrier.
    memory[0] = 0xCAFEBABEu;
    if (!beginAndBind()) {
        std::puts("UMA-01 BLOCKED: command list reset failed (step 5)");
        return 2;
    }
    ComPtr<ID3D12GraphicsCommandList> cmdListCopy = cmdList;
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> fakeList(
        new ScarlettCommandList(std::move(cmdListCopy), alloc.Get(), false, nullptr),
        &ScarlettCommandList::Release);
    auto ctxRepeated = makeCtx(1ull);
    const UINT syncedRepeated = RefreshTranslatedTableUmaBuffers(
        ctxRepeated, &bridge, tableBase, 2u, std::span<const Bridge::CpuMirrorToken>(tokens.data(), 2u));
    cmdList->Dispatch(1u, 1u, 1u);
    ID3D12Resource* writer = dstBuf.Get();
    fakeList->EnqueuePostDispatchUavBarriers(std::span(&writer, 1u), false);
    const auto* const side = FindSideState(fakeList.get());
    if (!side || side->pendingBarrierCount != 1u ||
        side->pendingBarriers[0].Type != D3D12_RESOURCE_BARRIER_TYPE_UAV ||
        side->pendingBarriers[0].UAV.pResource != dstBuf.Get()) {
        std::puts("FAIL: UMA-01 targeted UAV barrier not queued");
        return 1;
    }
    PrepareWorkAndMarkDirty(fakeList.get(), kDirtyTransfers);
    if (side->pendingBarrierCount != 0u || side->pendingRegistered) {
        std::puts("FAIL: UMA-01 next work did not flush the UAV barrier");
        return 1;
    }
    uint32_t gpuVal4 = 0u;
    if (!submitAndReadback(std::span(&gpuVal4, 1u))) {
        std::puts("UMA-01 BLOCKED: GPU readback failed (step 5)");
        return 2;
    }

    std::printf(
        "UMA-01: synced(init=%u clean=%u sameList=%u repeated=%u) readback=(0x%08X 0x%08X 0x%08X 0x%08X)\n",
        synced1, syncedClean, syncedSameList, syncedRepeated,
        gpuVal1, gpuVal2, gpuVal3, gpuVal4);
    const bool ok =
        synced1 >= 1u && syncedClean == 0u && syncedSameList >= 1u && syncedRepeated >= 1u &&
        gpuVal1 == 0x11223344u && gpuVal2 == 0x55667788u &&
        gpuVal3 == 0x99AABBCCu && gpuVal4 == 0xCAFEBABEu;
    if (!ok) {
        std::puts("FAIL: UMA-01 coherency verification failed");
        return 1;
    }
    std::puts("PASS: UMA-01 real WriteWatch + Compute Dispatch + GPU Readback verified across regular, smart, and repeated table refresh");
    return 0;
}

static int TestUmaSpanCoalescing()
{
    using namespace pc_compat::d3d12_internal::uma_refresh_detail;
    using Span = ThreadLocalScratch::CoalescedBufferSpan;
    using Slot = ThreadLocalScratch::FastResAccumSlot;
    auto* const resA = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x1000u));
    auto* const resB = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x2000u));
    bool failed = false;

    // 1. Adjacent + contained + overlapping intervals coalesce in place without requiring sort.
    {
        std::vector<Span> spans;
        bool needsSort = false;
        Slot slotA{};
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotA, resA, 0x10000ull, 256ull, 256ull, 64ull, 128ull);
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotA, resA, 0x10000ull, 256ull, 256ull, 80ull, 112ull);
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotA, resA, 0x10000ull, 256ull, 256ull, 128ull, 192ull);
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotA, resA, 0x10000ull, 256ull, 256ull, 0ull, 64ull);
        // Empty interval must be ignored without flipping coversFullBuffer or needsSort.
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotA, resA, 0x10000ull, 256ull, 256ull, 192ull, 192ull);
        if (needsSort || slotA.coversFullBuffer != 0u || spans.size() != 1u) {
            std::puts("FAIL: UMA-03 in-place adjacent/overlap coalescing");
            failed = true;
        }
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotA, resA, 0x10000ull, 256ull, 256ull, 192ull, 256ull);
        const size_t n = CoalesceBufferSpansInPlace(spans, needsSort);
        if (needsSort || slotA.coversFullBuffer != 1u || n != 1u ||
            spans[0].res != resA || spans[0].begin != 0ull || spans[0].end != 256ull) {
            std::puts("FAIL: UMA-03 full-buffer coverage coalescing");
            failed = true;
        }
    }

    // 2. Disjoint, out-of-order, first/last bridge, multi-resource, and null-slot overflow paths.
    {
        std::vector<Span> spans;
        bool needsSort = false;
        Slot slotA{};
        Slot slotB{};
        // resA gets three disjoint pieces: [0,32), [128,160), [256,320), plus a bridge [32,128).
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotA, resA, 0x10000ull, 512ull, 512ull, 0ull, 32ull);
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotB, resB, 0x20000ull, 512ull, 512ull, 100ull, 200ull);
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotA, resA, 0x10000ull, 512ull, 512ull, 128ull, 160ull);
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotA, resA, 0x10000ull, 512ull, 512ull, 256ull, 320ull);
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotA, resA, 0x10000ull, 512ull, 512ull, 32ull, 128ull);
        // resB gets a disjoint piece [300,400) via slot and an overlapping piece [180,310) via null slot.
        AccumulateCoalescedBufferSpan(spans, needsSort, &slotB, resB, 0x20000ull, 512ull, 512ull, 300ull, 400ull);
        AccumulateCoalescedBufferSpan(spans, needsSort, nullptr, resB, 0x20000ull, 512ull, 512ull, 180ull, 310ull);
        // resA gets a strictly disjoint tail via null slot.
        AccumulateCoalescedBufferSpan(spans, needsSort, nullptr, resA, 0x10000ull, 512ull, 512ull, 400ull, 448ull);

        const size_t n = CoalesceBufferSpansInPlace(spans, needsSort);
        // Expect resA: [0,160), [256,320), [400,448); resB: [100,400).
        const bool ok = needsSort && n == 4u &&
            spans[0].res == resA && spans[0].begin == 0ull && spans[0].end == 160ull &&
            spans[1].res == resA && spans[1].begin == 256ull && spans[1].end == 320ull &&
            spans[2].res == resA && spans[2].begin == 400ull && spans[2].end == 448ull &&
            spans[3].res == resB && spans[3].begin == 100ull && spans[3].end == 400ull;
        if (!ok) {
            std::printf("FAIL: UMA-03 multi-resource coalesce n=%zu\n", n);
            failed = true;
        }
    }

    if (!failed) {
        std::puts("PASS: UMA-03 shared span accumulation and in-place coalescing verified");
    }
    return failed ? 1 : 0;
}

static int TestSparseMirrorRecordSlots()
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;
    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto create = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return 2;
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (inc != sizeof(Bridge::CpuMirrorToken)) return 2;
    constexpr UINT count = 2048u;
    std::vector<Bridge::CpuMirrorToken> tokens(count);
    const auto base = reinterpret_cast<UINT64>(tokens.data());
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    Bridge::HeapOptions opts{};
    opts.xboxCpu = {base, inc};
    opts.xboxGpu = {base, inc};
    opts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, count,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (FAILED(bridge.CreateHeap(hd, opts, heap)) || !heap) return 2;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 65536ull;
    rd.Height = 1u;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels = 1u;
    rd.SampleDesc.Count = 1u;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer)))) return 2;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_UINT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.NumElements = 4u;
    auto populate = [&]() {
        for (UINT i = 0; i < count; ++i) {
            srv.Buffer.FirstElement = i * 4u;
            if (FAILED(bridge.CreateShaderResourceView(buffer.Get(), &srv,
                {static_cast<SIZE_T>(base + UINT64{i} * inc)}))) return false;
        }
        return true;
    };
    auto check = [&](const auto& values, bool live) {
        for (UINT i = 0; i < count; ++i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC actual{};
            ComPtr<ID3D12Resource> found;
            bridge.InspectCpuMirrorSrv(values[i], actual, found);
            if (live ? (found.Get() != buffer.Get() || actual.Buffer.FirstElement != i * 4u ||
                actual.Buffer.NumElements != 4u) : static_cast<bool>(found)) return false;
        }
        return true;
    };
    if (!populate() || !check(tokens, true)) {
        std::puts("FAIL: sparse mirror growth/readback");
        return 1;
    }
    const auto old = tokens;
    // Four recording workers rewrite disjoint slots with the same immutable
    // SRV. All hits must resolve to the original record, not allocate copies.
    constexpr UINT workers = 4u;
    std::atomic<bool> writesOk{true};
    std::array<std::thread, workers> threads;
    for (UINT worker = 0; worker < workers; ++worker) {
        threads[worker] = std::thread([&, worker] {
            auto view = srv;
            view.Buffer.FirstElement = 0u;
            for (UINT i = worker; i < count; i += workers) {
                if (FAILED(bridge.CreateShaderResourceView(buffer.Get(), &view,
                    {static_cast<SIZE_T>(base + UINT64{i} * inc)}))) {
                    writesOk.store(false, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    if (!writesOk.load(std::memory_order_relaxed)) return 1;
    for (const auto& token : tokens) {
        if (std::memcmp(&token, &old[0], sizeof(token)) != 0) {
            std::puts("FAIL: concurrent mirror hit duplicated immutable record");
            return 1;
        }
    }
    const size_t capacity = bridge.CpuMirrorRecordSlotCapacity();
    if (capacity < count || capacity > count * 3u) {
        std::printf("FAIL: sparse mirror capacity=%zu for %u records\n", capacity, count);
        return 1;
    }
    bridge.ForgetMirroredResource(buffer.Get(), true, false);
    if (!check(old, false) || !populate() || !check(tokens, true) || !check(old, false) ||
        bridge.CpuMirrorRecordSlotCapacity() != capacity) {
        std::puts("FAIL: sparse mirror slot retirement/reuse or stale generation");
        return 1;
    }
    std::printf("PASS: sparse mirror records=%u capacity=%zu; recycled IDs reject stale tokens\n", count, capacity);
    return 0;
}

static int TestGfxSharedTableScan()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal::cmdlist_binding_detail;
    using Microsoft::WRL::ComPtr;

    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto create = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        std::puts("DESC-02 BLOCKED: native D3D12 device unavailable");
        return 2;
    }
    using Bridge = ScarlettDescriptorBridge;
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (inc != sizeof(Bridge::CpuMirrorToken)) {
        std::puts("DESC-02 BLOCKED: incompatible mirror token stride");
        return 2;
    }

    std::array<Bridge::CpuMirrorToken, 24u> tokens{};
    const auto base = reinterpret_cast<UINT64>(tokens.data());
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    Bridge::HeapOptions opts{};
    opts.xboxCpu = {base, inc};
    opts.xboxGpu = {base, inc};
    opts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 24u,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (FAILED(bridge.CreateHeap(hd, opts, heap)) || !heap) {
        std::puts("DESC-02 BLOCKED: bridge heap creation failed");
        return 2;
    }

    const auto createBuf = [&](D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& out) -> bool {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 256ull;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.Format = DXGI_FORMAT_UNKNOWN;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)));
    };
    ComPtr<ID3D12Resource> srvBuf;
    ComPtr<ID3D12Resource> uavBufA;
    ComPtr<ID3D12Resource> uavBufB;
    ComPtr<ID3D12Resource> uavBufTail;
    if (!createBuf(D3D12_RESOURCE_FLAG_NONE, srvBuf) ||
        !createBuf(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, uavBufA) ||
        !createBuf(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, uavBufB) ||
        !createBuf(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, uavBufTail)) {
        std::puts("DESC-02 BLOCKED: buffer creation failed");
        return 2;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.NumElements = 64u;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = 64u;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;

    // Populate slots: 0=SRV, 5=UAV_A, 10=UAV_B, 17=UAV_Tail (outside 16-slot scan).
    if (FAILED(bridge.CreateShaderResourceView(srvBuf.Get(), &srv, {static_cast<SIZE_T>(base + 0u * inc)})) ||
        FAILED(bridge.CreateUnorderedAccessView(uavBufA.Get(), nullptr, &uav, {static_cast<SIZE_T>(base + 5u * inc)})) ||
        FAILED(bridge.CreateUnorderedAccessView(uavBufB.Get(), nullptr, &uav, {static_cast<SIZE_T>(base + 10u * inc)})) ||
        FAILED(bridge.CreateUnorderedAccessView(uavBufTail.Get(), nullptr, &uav, {static_cast<SIZE_T>(base + 17u * inc)}))) {
        std::puts("DESC-02 BLOCKED: descriptor writes failed");
        return 2;
    }

    std::array<Bridge::CpuMirrorToken, 256u> prefix{};
    const auto gfxScan = ScanDescriptorTableTokens(base, 16u, false, prefix);
    const std::span<const Bridge::CpuMirrorToken> preScanned(prefix.data(), gfxScan.prefixTokenCount);
    bool failed = false;

    // Graphics need slot bounds without building separate SRV/UAV token lists.
    if (!gfxScan.valid || gfxScan.viewsCollected ||
        !gfxScan.srvTokens.empty() || !gfxScan.uavTokens.empty() ||
        gfxScan.prefixTokenCount != 16u || gfxScan.populatedEnd != 11u ||
        gfxScan.lastSrvOrLazySrvSlot != 1u || gfxScan.lastUavSlot != 11u) {
        std::puts("FAIL: DESC-02 graphics scan metadata mismatch");
        failed = true;
    }

    // UMA buffer refresh count must narrow 16 slots down to slot 0 (1 slot), and 0 when SRVs absent.
    const UINT umaCount = ComputeTableUmaBufferRefreshCount(&gfxScan, 16u);
    const DescriptorTableScan noSrvScan = ScanDescriptorTableTokens(base + inc, 15u, false);
    const UINT noSrvUmaCount = ComputeTableUmaBufferRefreshCount(&noSrvScan, 15u);
    if (umaCount != 1u || noSrvUmaCount != 0u) {
        std::printf("FAIL: DESC-02 UMA refresh narrowing umaCount=%u noSrv=%u\n", umaCount, noSrvUmaCount);
        failed = true;
    }

    // 1. Full scan parity and proof that ScanTableAliasAccess reuses preScanned without re-reading memory.
    const auto savedTokens = tokens;
    const auto baseFull = ScanTableAliasAccess(&bridge, base, 16u);
    tokens.fill({});
    const auto reusedFull = ScanTableAliasAccess(&bridge, base, 16u, &gfxScan, true, false, preScanned);
    if (reusedFull.complete != baseFull.complete ||
        reusedFull.cacheable != baseFull.cacheable ||
        reusedFull.writers != baseFull.writers ||
        reusedFull.writers.size() != 2u) {
        std::puts("FAIL: DESC-02 full-scan preScanned reuse mismatch");
        failed = true;
    }

    // 2. Partial scan truncating populated tail (8 < populatedEnd=11) must exclude slot 10 UAV_B.
    const auto reusedTrunc = ScanTableAliasAccess(&bridge, base, 8u, &gfxScan, true, false, preScanned);
    tokens = savedTokens;
    const auto baseTrunc = ScanTableAliasAccess(&bridge, base, 8u);
    if (reusedTrunc.complete != baseTrunc.complete ||
        reusedTrunc.cacheable != baseTrunc.cacheable ||
        reusedTrunc.writers != baseTrunc.writers ||
        reusedTrunc.writers.size() != 1u ||
        reusedTrunc.writers[0] != uavBufA.Get()) {
        std::puts("FAIL: DESC-02 truncated partial-scan parity mismatch");
        failed = true;
    }

    // 3. Partial scan dropping only empty tail (populatedEnd=11 <= 12 < 16) preserves both writers.
    const auto baseEmptyTrim = ScanTableAliasAccess(&bridge, base, 12u);
    const auto reusedEmptyTrim = ScanTableAliasAccess(&bridge, base, 12u, &gfxScan, true, false, preScanned);
    if (reusedEmptyTrim.complete != baseEmptyTrim.complete ||
        reusedEmptyTrim.cacheable != baseEmptyTrim.cacheable ||
        reusedEmptyTrim.writers != baseEmptyTrim.writers ||
        reusedEmptyTrim.writers.size() != 2u) {
        std::puts("FAIL: DESC-02 empty-tail partial-scan parity mismatch");
        failed = true;
    }

    // 4. Span larger than scannedCount (20 > 16) must fall back and discover slot 17 UAV_Tail.
    const auto baseOver = ScanTableAliasAccess(&bridge, base, 20u);
    const auto reusedOver = ScanTableAliasAccess(&bridge, base, 20u, &gfxScan, true, false, preScanned);
    if (reusedOver.complete != baseOver.complete ||
        reusedOver.cacheable != baseOver.cacheable ||
        reusedOver.writers != baseOver.writers ||
        reusedOver.writers.size() != 3u) {
        std::puts("FAIL: DESC-02 over-scan fallback parity mismatch");
        failed = true;
    }

    // Both structured views use offset zero. Only the second creation call
    // supplies a counter resource that the primary writer scan cannot cover.
    D3D12_UNORDERED_ACCESS_VIEW_DESC structured{};
    structured.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    structured.Buffer.NumElements = 16u;
    structured.Buffer.StructureByteStride = 16u;
    const UINT64 counterlessSlot = base + 20u * inc;
    const UINT64 counterSlot = base + 21u * inc;
    if (FAILED(bridge.CreateUnorderedAccessView(uavBufA.Get(), nullptr, &structured, {counterlessSlot})) ||
        FAILED(bridge.CreateUnorderedAccessView(uavBufA.Get(), uavBufB.Get(), &structured, {counterSlot}))) {
        std::puts("FAIL: DESC-02 structured UAV descriptor creation");
        return 1;
    }
    const auto counterless = ScanTableAliasAccess(&bridge, counterlessSlot, 1u);
    const auto counted = ScanTableAliasAccess(&bridge, counterSlot, 1u);
    if (!counterless.complete || counted.complete || counterless.writerBounds.size() != 1u ||
        counted.writerBounds.size() != 1u || counterless.writerBounds.front().resource != uavBufA.Get() ||
        counterless.writerBounds.front().end != 256ull) {
        std::puts("FAIL: DESC-02 UAV writer coverage confused structure stride with a counter resource");
        failed = true;
    }

    if (!failed) {
        std::puts("PASS: DESC-02 table scan reuse, span parity, and structured UAV counter coverage");
    }
    return failed ? 1 : 0;
}

static bool CompileTestHlsl(const char* src, const char* name, std::vector<uint8_t>& outBytecode,
                            const char* profile = "cs_5_0")
{
    using D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR,
        UINT, UINT, ID3DBlob**, ID3DBlob**);
    HMODULE mod = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        return false;
    }
    const auto fnCompile = reinterpret_cast<D3DCompileFn>(GetProcAddress(mod, "D3DCompile"));
    if (!fnCompile) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3DBlob> code;
    Microsoft::WRL::ComPtr<ID3DBlob> err;
    const HRESULT hr = fnCompile(
        src, std::strlen(src), name, nullptr, nullptr,
        "main", profile, 0u, 0u, code.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !code || code->GetBufferSize() == 0u) {
        return false;
    }
    outBytecode.resize(code->GetBufferSize());
    std::memcpy(outBytecode.data(), code->GetBufferPointer(), code->GetBufferSize());
    return true;
}

static int TestPostDispatchUavBarriers()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::cmdlist_core_detail;
    using Microsoft::WRL::ComPtr;
    using scarlett_compute::ComputePipelineRegistry;
    using scarlett_compute::RootSignatureCatalog;

    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    const auto serializeRoot = dll ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(dll, "D3D12SerializeRootSignature")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || !serializeRoot ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        std::puts("UAV-01 BLOCKED: native D3D12 device unavailable");
        return 2;
    }

    static constexpr char shader[] =
        "cbuffer Mode : register(b0) { uint phase; };\n"
        "RWByteAddressBuffer a : register(u0);\n"
        "RWByteAddressBuffer b : register(u1);\n"
        "RWByteAddressBuffer c : register(u2);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "  uint x = 13, y = 29, z = 47;\n"
        "  if (phase != 0) { x = b.Load(0) + 3; y = c.Load(0) + 5; z = a.Load(0) + 7; }\n"
        "  a.Store(0, x); b.Store(0, y); c.Store(0, z);\n"
        "}\n";
    std::vector<uint8_t> bytecode;
    std::array<D3D12_ROOT_PARAMETER, 4u> params{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 1u;
    for (UINT i = 1u; i < params.size(); ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[i].Descriptor.ShaderRegister = i - 1u;
    }
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = static_cast<UINT>(params.size());
    rootDesc.pParameters = params.data();
    ComPtr<ID3DBlob> rootBlob;
    auto root = std::make_shared<RootSignatureCatalog::Entry>();
    auto pso = std::make_shared<ComputePipelineRegistry::Entry>();
    if (!CompileTestHlsl(shader, "post_dispatch_uav_test.hlsl", bytecode) ||
        FAILED(serializeRoot(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rootBlob, nullptr)) ||
        FAILED(device->CreateRootSignature(0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
                                           IID_PPV_ARGS(&root->root)))) {
        std::puts("UAV-01 BLOCKED: compute shader or root signature setup failed");
        return 2;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root->root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso->pipeline)))) {
        std::puts("UAV-01 BLOCKED: compute PSO creation failed");
        return 2;
    }

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1u,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    ComPtr<ID3D12DescriptorHeap> viewHeap;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> native;
    ComPtr<ID3D12GraphicsCommandList> copy;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&viewHeap))) ||
        FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                         nullptr, IID_PPV_ARGS(&native))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        std::puts("UAV-01 BLOCKED: recording setup failed");
        return 2;
    }

    const auto createBuffer = [&](D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state,
                                  D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES properties{heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, 256u, 1u, 1u, 1u,
                                 DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
        return device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc,
                                                state, nullptr, IID_PPV_ARGS(&out));
    };
    std::array<ComPtr<ID3D12Resource>, 3u> buffers;
    ComPtr<ID3D12Resource> readback;
    auto registry = ScarlettResourceAddressRegistry::Create();
    std::array<ScarlettResourceAddressRegistry::Registration, 3u> registrations;
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(native), allocator.Get(), false, nullptr),
        &ScarlettCommandList::Release);
    const auto* const vtable = GetScarlettCommandListVTable(false, true, false);
    if (!list->stream.Initialize(vtable, 64u) ||
        FAILED(createBuffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_FLAG_NONE, readback))) {
        std::puts("UAV-01 BLOCKED: stream or readback setup failed");
        return 2;
    }

    auto plan = std::make_shared<translated_shader_cache::TranslatedComputePlan>();
    plan->cs.userDataDwords = 1u;
    plan->cs.userData.push_back({0u, 0u, translated_shader_cache::kRootKindConstants, 0u, 0u});
    plan->cs.psv0.parsed = true;
    plan->cs.psv0.dxilOpsParsed = true;
    plan->cs.psv0.uavCount = static_cast<UINT>(buffers.size());
    plan->cs.psv0.hasBufferUavWriteOp = true;
    root->params.resize(params.size());
    root->params[0].type = params[0].ParameterType;
    root->params[0].num32BitValues = 1u;
    pso->root = root->root;
    pso->translatedRoot = root->root;
    pso->translatedPlan = plan;
    list->resourceRegistry = registry;
    list->activeDesktopDescriptorHeaps[0] = viewHeap.Get();
    list->activeDesktopDescriptorHeapCount = 1u;
    list->computeRecording.BindComputeRootSignature(root->root.Get(), root);
    list->computeRecording.BindComputePipeline(pso, pso->pipeline.Get());
    struct UavBufferCleanupGuard {
        std::array<ComPtr<ID3D12Resource>, 3u>* bufs = nullptr;
        ~UavBufferCleanupGuard() {
            if (!bufs) return;
            auto& trk = pc_compat::GpuWrittenResourceTracker::Instance();
            for (const auto& b : *bufs) {
                if (b) {
                    ForgetUmaRefreshedBuffer(b.Get());
                    trk.ForgetResource(b.Get());
                }
            }
        }
    } uavBufCleanup{&buffers};
    for (UINT i = 0u; i < buffers.size(); ++i) {
        if (FAILED(createBuffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, buffers[i]))) {
            std::puts("UAV-01 BLOCKED: UAV buffer creation failed");
            return 2;
        }
        ForgetUmaRefreshedBuffer(buffers[i].Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(buffers[i].Get());
        const UINT64 va = buffers[i]->GetGPUVirtualAddress();
        registrations[i] = registry->Register(va, buffers[i]->GetDesc().Width, buffers[i].Get());
        if (!registrations[i].Valid()) {
            std::puts("UAV-01 BLOCKED: UAV registration failed");
            return 2;
        }
        const UINT slot = i + 1u;
        root->params[slot].type = params[slot].ParameterType;
        plan->rootDescriptors.push_back({slot, static_cast<uint8_t>(slot), params[slot].ParameterType});
        list->computeRecording.StageRootUav(slot, va);
    }

    using DispatchFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, UINT, UINT, UINT);
    const auto dispatch = std::bit_cast<DispatchFn>(vtable[0x70u / sizeof(FARPROC)]);
    const auto hasTargetedBarriers = [&] {
        const auto* side = FindSideState(list.get());
        if (!side || side->pendingBarrierCount != buffers.size()) return false;
        for (size_t i = 0u; i < buffers.size(); ++i) {
            const auto& barrier = side->pendingBarriers[i];
            if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_UAV ||
                barrier.UAV.pResource != buffers[i].Get()) return false;
        }
        return true;
    };
    list->computeRecording.StageRoot32BitConstant(0u, 0u, 0u);
    dispatch(list.get(), 1u, 1u, 1u);
    if (!hasTargetedBarriers()) {
        std::puts("FAIL: UAV-01 translated dispatch did not queue all three targeted barriers");
        return 1;
    }
    D3D12_RESOURCE_BARRIER global{};
    global.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ScarlettCommandList::ResourceBarrierX(list.get(), 1u, &global);
    const auto* const side = FindSideState(list.get());
    if (side->pendingBarrierCount != 1u || side->pendingBarriers[0].Type != D3D12_RESOURCE_BARRIER_TYPE_UAV ||
        side->pendingBarriers[0].UAV.pResource != nullptr) {
        std::puts("FAIL: UAV-01 title global barrier did not replace all targeted barriers");
        return 1;
    }

    // Both consumers read the previous dispatch's UAV writes. The second
    // consumer has no title barrier before it, and its barriers reach Close.
    list->computeRecording.StageRoot32BitConstant(0u, 1u, 0u);
    for (UINT i = 0u; i < 2u; ++i) {
        dispatch(list.get(), 1u, 1u, 1u);
        if (!hasTargetedBarriers()) {
            std::puts("FAIL: UAV-01 dependent dispatch did not queue its targeted barriers");
            return 1;
        }
    }
    if (FAILED(ScarlettCommandList::Close(list.get())) ||
        side->pendingBarrierCount != 0u || side->pendingRegistered) {
        std::puts("FAIL: UAV-01 Close did not flush the final targeted barriers");
        return 1;
    }

    // Submit a separate readback list in the same batch to preserve explicit
    // UAV states across the native command-list boundary.
    if (FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                         nullptr, IID_PPV_ARGS(&copy)))) {
        std::puts("UAV-01 BLOCKED: readback command list creation failed");
        return 2;
    }
    for (size_t i = 0u; i < buffers.size(); ++i) {
        D3D12_RESOURCE_BARRIER transition{};
        transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        transition.Transition = {buffers[i].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        copy->ResourceBarrier(1u, &transition);
        copy->CopyBufferRegion(readback.Get(), i * sizeof(uint32_t), buffers[i].Get(), 0u, sizeof(uint32_t));
    }
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event || FAILED(copy->Close())) {
        if (event) CloseHandle(event);
        std::puts("UAV-01 BLOCKED: readback submission setup failed");
        return 2;
    }
    ID3D12CommandList* const lists[] = {list->desktop.Get(), copy.Get()};
    queue->ExecuteCommandLists(static_cast<UINT>(std::size(lists)), lists);
    const bool complete = SUCCEEDED(queue->Signal(fence.Get(), 1u)) &&
        SUCCEEDED(fence->SetEventOnCompletion(1u, event)) && WaitForSingleObject(event, 10000u) == WAIT_OBJECT_0;
    CloseHandle(event);
    std::array<uint32_t, 3u> actual{};
    const D3D12_RANGE readRange{0u, actual.size() * sizeof(actual[0])};
    void* mapped = nullptr;
    if (!complete || FAILED(device->GetDeviceRemovedReason()) ||
        FAILED(readback->Map(0u, &readRange, &mapped))) {
        std::puts("UAV-01 BLOCKED: GPU readback failed");
        return 2;
    }
    std::memcpy(actual.data(), mapped, readRange.End);
    const D3D12_RANGE noWrite{};
    readback->Unmap(0u, &noWrite);
    std::printf("UAV-01: targeted=3 titleGlobal=1 closePending=0 GPU readback=(%u %u %u)\n",
                actual[0], actual[1], actual[2]);
    if (actual != std::array<uint32_t, 3u>{55u, 25u, 39u}) {
        std::puts("FAIL: UAV-01 dependent dispatch readback mismatch");
        return 1;
    }
    std::puts("PASS: UAV-01 title barrier coalescing, work/Close flush, and dependent GPU UAV writes");
    return 0;
}

// Regression for DEMO-UMA-01 / Publish lazy token signature bug:
// After lastSyncedTokenSigPtr_ is initialized on a mirrored shader-visible heap,
// writing or copying lazy SRV/UAV views into direct-visible slots must leave their
// synced signature cleared so ResolveGpuTableForTranslated materializes the lazy
// ScarlettResource and binds the real UAV/SRV instead of lazyTagBuf / null SRV.
static int TestLazyDirectVisibleMaterialization()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat;
    using namespace d3d12_internal::cmdlist_binding_detail;
    using Bridge = ScarlettDescriptorBridge;

    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    const auto serializeRoot = d3d12Dll ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(d3d12Dll, "D3D12SerializeRootSignature")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || !serializeRoot ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) || !device) {
        std::puts("DEMO-UMA-01 BLOCKED: D3D12CreateDevice failed");
        return 2;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmdList))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        std::puts("DEMO-UMA-01 BLOCKED: D3D12 queue/list creation failed");
        return 2;
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) {
        return 2;
    }
    struct EvtGuard { HANDLE h = nullptr; ~EvtGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};

    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (inc != sizeof(Bridge::CpuMirrorToken)) {
        std::puts("DEMO-UMA-01 BLOCKED: incompatible descriptor stride");
        return 2;
    }
    constexpr UINT kLogicalSlots = 128u;
    constexpr UINT kViewHeapLimit = 63u;
    std::vector<Bridge::CpuMirrorToken> visTokens(kLogicalSlots);
    std::vector<Bridge::CpuMirrorToken> cpuTokens(8u);
    const UINT64 visBase = reinterpret_cast<UINT64>(visTokens.data());
    const UINT64 cpuBase = reinterpret_cast<UINT64>(cpuTokens.data());

    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(kViewHeapLimit, 0u);
    Bridge::HeapOptions visOpts{};
    visOpts.xboxCpu = {visBase, inc};
    visOpts.xboxGpu = {visBase, inc};
    visOpts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC visHd{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kLogicalSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> visHeap;
    if (FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap || !visHeap->NativeVisibleHeap()) {
        std::puts("DEMO-UMA-01 BLOCKED: visible heap creation failed");
        return 2;
    }
    Bridge::HeapOptions cpuOpts{};
    cpuOpts.xboxCpu = {cpuBase, inc};
    cpuOpts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC cpuHd{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    std::unique_ptr<Bridge::Heap> cpuHeap;
    if (FAILED(bridge.CreateHeap(cpuHd, cpuOpts, cpuHeap)) || !cpuHeap) {
        std::puts("DEMO-UMA-01 BLOCKED: cpu staging heap creation failed");
        return 2;
    }

    // Trigger a prior direct-table resolve so visHeap->lastSyncedTokenSigPtr_ is already
    // allocated (matching post-frame-0 placed and standard shader-visible heaps).
    D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
    nullSrv.Format = DXGI_FORMAT_R32_UINT;
    nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nullSrv.Texture2D.MipLevels = 1u;
    if (FAILED(bridge.CreateShaderResourceView(nullptr, &nullSrv, {static_cast<SIZE_T>(visBase + 15u * inc)}))) {
        return 2;
    }
    {
        D3D12_GPU_DESCRIPTOR_HANDLE initGpu{};
        ComPtr<Bridge::DynamicTableLease> initLease;
        if (FAILED(bridge.ResolveGpuTableForTranslated(
                visBase + 15u * inc, 1u, initGpu, nullptr, nullptr, nullptr, &initLease))) {
            std::puts("FAIL: DEMO-UMA-01 initial table resolve failed");
            return 1;
        }
    }

    // Keep texture allocation deferred until the descriptor bridge resolves its views.
    auto makeLazyTex = [&](ComPtr<ID3D12Resource>& outRes, ScarlettResource*& outProxy,
                           D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) -> bool {
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = 64u;
        td.Height = 64u;
        td.DepthOrArraySize = 1u;
        td.MipLevels = 2u;
        td.Format = DXGI_FORMAT_R32_UINT;
        td.SampleDesc.Count = 1u;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        td.Flags = flags;
        ScarlettResourceLazySpec spec{};
        spec.ctx = device.Get();
        spec.fn = [](void* rawCtx, ScarlettResource& self, ScarlettResourceMaterialization& result) noexcept -> HRESULT {
            auto* dev = static_cast<ID3D12Device*>(rawCtx);
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            const D3D12_RESOURCE_DESC d = self.PlannedNativeDesc();
            const HRESULT hr = dev->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(result.native.GetAddressOf()));
            return hr;
        };
        spec.desktopDevice = device.Get();
        spec.nativeDesc = td;
        spec.plannedHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        spec.estBytes = 65536ull;
        spec.initialState = D3D12_RESOURCE_STATE_COMMON;
        const HRESULT hr = ScarlettResource::CreateLazy(
            spec, 0x20000000ull, 65536ull, true, &td, nullptr, outRes.GetAddressOf());
        if (FAILED(hr) || !outRes) {
            return false;
        }
        outProxy = ScarlettResource::TryFromResource(outRes.Get());
        return outProxy != nullptr && !outProxy->IsMaterialized();
    };

    ComPtr<ID3D12Resource> lazyTexA;
    ScarlettResource* proxyA = nullptr;
    ComPtr<ID3D12Resource> lazyTexB;
    ScarlettResource* proxyB = nullptr;
    ComPtr<ID3D12Resource> lazyShadowSource;
    ScarlettResource* shadowProxy = nullptr;
    if (!makeLazyTex(lazyTexA, proxyA) || !makeLazyTex(lazyTexB, proxyB) ||
        !makeLazyTex(lazyShadowSource, shadowProxy, D3D12_RESOURCE_FLAG_NONE)) {
        std::puts("FAIL: DEMO-UMA-01 lazy texture setup failed");
        return 1;
    }

    // Write lazy SRV (mip 1) at vis slot 0 and lazy UAV (mip 1) at vis slot 4.
    D3D12_SHADER_RESOURCE_VIEW_DESC patSrv{};
    patSrv.Format = DXGI_FORMAT_R32_UINT;
    patSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    patSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    patSrv.Texture2D.MostDetailedMip = 1u;
    patSrv.Texture2D.MipLevels = 1u;
    D3D12_UNORDERED_ACCESS_VIEW_DESC patUav{};
    patUav.Format = DXGI_FORMAT_R32_UINT;
    patUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    patUav.Texture2D.MipSlice = 1u;
    D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
    nullUav.Format = DXGI_FORMAT_R32_UINT;
    nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    if (FAILED(bridge.CreateShaderResourceView(lazyTexA.Get(), &patSrv, {static_cast<SIZE_T>(visBase + 0u * inc)})) ||
        FAILED(bridge.CreateUnorderedAccessView(lazyTexA.Get(), nullptr, &patUav, {static_cast<SIZE_T>(visBase + 4u * inc)}))) {
        std::puts("FAIL: DEMO-UMA-01 lazy SRV/UAV write failed");
        return 1;
    }
    const auto unresolvedTexture = ScanTableAliasAccess(&bridge, visBase + 4u * inc, 1u, nullptr, true, true);
    if (proxyA->IsMaterialized() || unresolvedTexture.complete) {
        std::puts("FAIL: DEMO-UMA-01 an unmaterialized texture UAV must remain unresolved");
        return 1;
    }

    // Also test CopyDescriptorsSimple of a lazy UAV from CPU staging heap into vis slot 6.
    if (FAILED(bridge.CreateUnorderedAccessView(lazyTexB.Get(), nullptr, &patUav, {static_cast<SIZE_T>(cpuBase)}))) {
        std::puts("FAIL: DEMO-UMA-01 staging lazy UAV write failed");
        return 1;
    }
    bridge.CopyDescriptorsSimple(
        1u, {static_cast<SIZE_T>(visBase + 6u * inc)}, {static_cast<SIZE_T>(cpuBase)},
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (proxyB->IsMaterialized()) {
        std::puts("FAIL: DEMO-UMA-01 lazyTexB materialized prematurely during CopyDescriptorsSimple");
        return 1;
    }

    // Background bindless scans must not eagerly materialize unreferenced lazy views.
    (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, 16u, true);
    if (proxyA->IsMaterialized() || proxyB->IsMaterialized()) {
        std::puts("FAIL: DEMO-UMA-01 SyncPlacedMirroredHeaps prematurely materialized lazy views");
        return 1;
    }

    // Resolve vis slot 4 (direct lazy UAV) and vis slot 6 (copied lazy UAV): both must materialize.
    D3D12_GPU_DESCRIPTOR_HANDLE uavGpuA{};
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpuA{};
    D3D12_GPU_DESCRIPTOR_HANDLE uavGpuB{};
    ComPtr<Bridge::DynamicTableLease> leaseA;
    ComPtr<Bridge::DynamicTableLease> leaseSrvA;
    ComPtr<Bridge::DynamicTableLease> leaseB;
    if (FAILED(bridge.ResolveGpuTableForTranslated(visBase + 4u * inc, 1u, uavGpuA, nullptr, nullptr, nullptr, &leaseA)) ||
        !proxyA->IsMaterialized()) {
        std::puts("FAIL: DEMO-UMA-01 direct lazy UAV failed to materialize on table resolve");
        return 1;
    }
    if (FAILED(bridge.ResolveGpuTableForTranslated(visBase + 6u * inc, 1u, uavGpuB, nullptr, nullptr, nullptr, &leaseB)) ||
        !proxyB->IsMaterialized()) {
        std::puts("FAIL: DEMO-UMA-01 copied lazy UAV failed to materialize on table resolve");
        return 1;
    }

    // Slot 1 of this overflow table must bind a shadow because the source has no UAV flag.
    constexpr UINT kShadowTableSlot = 84u;
    const UINT64 shadowTitle = visBase + UINT64{kShadowTableSlot} * inc;
    const D3D12_CPU_DESCRIPTOR_HANDLE shadowSlot{static_cast<SIZE_T>(shadowTitle + inc)};
    D3D12_GPU_DESCRIPTOR_HANDLE shadowGpu{};
    ComPtr<Bridge::DynamicTableLease> shadowLease;
    // An explicit null CBV copied through a registered CPU heap retains
    // no-writer provenance even though its mirrored bytes are all zero.
    const D3D12_CPU_DESCRIPTOR_HANDLE nullCbvSource{static_cast<SIZE_T>(cpuBase + inc)};
    if (FAILED(bridge.CreateConstantBufferView(nullptr, nullCbvSource))) {
        std::puts("FAIL: DEMO-UMA-01 explicit null CBV publication");
        return 1;
    }
    bridge.CopyDescriptorsSimple(1u, {static_cast<SIZE_T>(shadowTitle)}, nullCbvSource,
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (FAILED(bridge.CreateUnorderedAccessView(lazyShadowSource.Get(), nullptr, &patUav, shadowSlot)) ||
        shadowProxy->IsMaterialized() ||
        FAILED(bridge.ResolveGpuTableForTranslated(shadowTitle, 2u, shadowGpu, nullptr, nullptr, nullptr, &shadowLease, true)) ||
        !shadowLease || !shadowLease->HasPublishedUavBindings() || shadowLease->FirstUnresolvedUavSlot() != UINT_MAX ||
        shadowLease->PublishedUavBindings().size() != 1u || shadowLease->UavShadows().size() != 1u) {
        std::puts("FAIL: DEMO-UMA-01 lazy texture shadow publication");
        return 1;
    }
    const auto& shadowBinding = shadowLease->PublishedUavBindings().front();
    const auto& shadow = shadowLease->UavShadows().front();
    ID3D12Resource* const nativeShadowSource = shadowProxy->NativeResourceIfMaterialized();
    if (!nativeShadowSource || !shadowBinding.resource || shadowBinding.resource == nativeShadowSource ||
        shadowBinding.slot != 1u || shadowBinding.resource != shadow.shadowResource.Get() || shadowBinding.counter ||
        shadowBinding.desc.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D ||
        shadowBinding.desc.Format != DXGI_FORMAT_R32_UINT || shadowBinding.desc.Texture2D.MipSlice != 1u ||
        shadow.sourceNativeResource.Get() != nativeShadowSource || shadow.subresource != 1u || shadow.readOnly) {
        std::puts("FAIL: DEMO-UMA-01 shadow provenance did not match the published texture UAV");
        return 1;
    }

    // Resolve a replacement null table at the same title address while keeping the old lease alive.
    D3D12_GPU_DESCRIPTOR_HANDLE replacementGpu{};
    ComPtr<Bridge::DynamicTableLease> replacementLease;
    if (FAILED(bridge.CreateUnorderedAccessView(nullptr, nullptr, &nullUav, shadowSlot)) ||
        FAILED(bridge.ResolveGpuTableForTranslated(shadowTitle, 2u, replacementGpu, nullptr, nullptr, nullptr,
                                                  &replacementLease, true)) ||
        !replacementLease || replacementGpu.ptr == shadowGpu.ptr || !replacementLease->HasPublishedUavBindings() ||
        !replacementLease->PublishedUavBindings().empty() || replacementLease->FirstUnresolvedUavSlot() != UINT_MAX) {
        std::puts("FAIL: DEMO-UMA-01 replacing the title UAV must preserve its live shadow lease");
        return 1;
    }
    AliasTableAccess shadowAccess;
    ScanTableAliasAccessInto(&bridge, shadowTitle, 2u, nullptr, true, true, {}, shadowAccess,
                             nullptr, shadowLease.Get());
    if (!shadowAccess.complete || shadowAccess.writers.size() != 1u ||
        shadowAccess.writers.front() != shadowBinding.resource || !shadowAccess.writerBounds.empty() ||
        shadowAccess.textures.size() != 1u) {
        std::puts("FAIL: DEMO-UMA-01 alias scan lost writer coverage for the old UAV publication");
        return 1;
    }
    const auto& textureWrite = shadowAccess.textures.front();
    if (textureWrite.resource.Get() != shadowBinding.resource || !textureWrite.write ||
        textureWrite.firstMip != shadowBinding.desc.Texture2D.MipSlice || textureWrite.mipCount != 1u ||
        textureWrite.firstSlice != 0u || textureWrite.sliceCount != 1u ||
        textureWrite.plane != shadowBinding.desc.Texture2D.PlaneSlice) {
        std::puts("FAIL: DEMO-UMA-01 alias scan did not keep the published shadow subresource");
        return 1;
    }
    shadowGpu.ptr += UINT64{shadowBinding.slot} * inc;
    if (FAILED(bridge.CreateShaderResourceView(lazyShadowSource.Get(), &patSrv, {static_cast<SIZE_T>(visBase + inc)})) ||
        FAILED(bridge.ResolveGpuTableForTranslated(visBase, 2u, srvGpuA, nullptr, nullptr, nullptr, &leaseSrvA, true))) {
        std::puts("FAIL: DEMO-UMA-01 texture readback SRV table resolve");
        return 1;
    }

    // Write through both UAVs, then sample the original textures after the shadow copy-back.
    std::vector<uint8_t> writeCs;
    std::vector<uint8_t> readCs;
    static constexpr char kWriteHlsl[] =
        "RWTexture2D<uint> outTex : register(u0);\n"
        "[numthreads(1,1,1)] void main() { outTex[uint2(3, 5)] = 0xABCD1234u; }\n";
    static constexpr char kReadHlsl[] =
        "Texture2D<uint> inTex : register(t0);\n"
        "Texture2D<uint> inShadowSource : register(t1);\n"
        "RWByteAddressBuffer outBuf : register(u0);\n"
        "RWTexture2D<uint> nullTex : register(u1);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "    uint empty = nullTex[uint2(0, 0)];\n"
        "    nullTex[uint2(0, 0)] = 0xDEADBEEFu;\n"
        "    outBuf.Store2(0, uint2(inTex.Load(int3(3, 5, 0)) ^ empty, inShadowSource.Load(int3(3, 5, 0))));\n"
        "}\n";
    if (!CompileTestHlsl(kWriteHlsl, "lazy_write.hlsl", writeCs) ||
        !CompileTestHlsl(kReadHlsl, "lazy_read.hlsl", readCs)) {
        std::puts("DEMO-UMA-01 BLOCKED: shader compilation failed");
        return 2;
    }

    ComPtr<ID3D12Resource> outBuf;
    ComPtr<ID3D12Resource> rbBuf;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 256u;
        bd.Height = 1u;
        bd.DepthOrArraySize = 1u;
        bd.MipLevels = 1u;
        bd.SampleDesc.Count = 1u;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                   D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&outBuf)))) {
            return 2;
        }
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf)))) {
            return 2;
        }
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC outUav{};
    outUav.Format = DXGI_FORMAT_R32_TYPELESS;
    outUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    outUav.Buffer.NumElements = 64u;
    outUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    // Keep the real buffer and R32_UINT texture null view together in an
    // overflow table. The retained lease owns this exact native table at dispatch.
    constexpr UINT kOutputTableSlot = 80u;
    const UINT64 outputTitle = visBase + UINT64{kOutputTableSlot} * inc;
    D3D12_GPU_DESCRIPTOR_HANDLE outBufGpu{};
    ComPtr<Bridge::DynamicTableLease> leaseOut;
    if (FAILED(bridge.CreateUnorderedAccessView(outBuf.Get(), nullptr, &outUav, {static_cast<SIZE_T>(outputTitle)})) ||
        FAILED(bridge.CreateUnorderedAccessView(nullptr, nullptr, &nullUav, {static_cast<SIZE_T>(outputTitle + inc)})) ||
        FAILED(bridge.ResolveGpuTableForTranslated(outputTitle, 2u, outBufGpu, nullptr, nullptr, nullptr, &leaseOut, true)) ||
        !leaseOut) {
        std::puts("FAIL: DEMO-UMA-01 mixed buffer and typed-null UAV lease creation");
        return 1;
    }
    const auto outputBindings = leaseOut->PublishedUavBindings();
    if (!leaseOut->HasPublishedUavBindings() || leaseOut->FirstUnresolvedUavSlot() != UINT_MAX ||
        outputBindings.size() != 1u || outputBindings.front().slot != 0u ||
        outputBindings.front().resource != outBuf.Get() || outputBindings.front().counter ||
        outputBindings.front().desc.ViewDimension != D3D12_UAV_DIMENSION_BUFFER ||
        outputBindings.front().desc.Buffer.Flags != D3D12_BUFFER_UAV_FLAG_RAW ||
        outputBindings.front().desc.Buffer.NumElements != outUav.Buffer.NumElements) {
        std::puts("FAIL: DEMO-UMA-01 mixed lease must publish only its valid raw buffer UAV");
        return 1;
    }
    std::array<Bridge::CpuMirrorToken, 2u> outputPrefix{};
    const auto outputScan = ScanDescriptorTableTokens(outputTitle, 2u, true, outputPrefix);
    const auto outputAccess = ScanTableAliasAccess(&bridge, outputTitle, 2u, &outputScan, true, true, outputPrefix);
    if (outputScan.uavTokens.size() != 2u || !outputAccess.complete || outputAccess.writers.size() != 1u ||
        outputAccess.writers.front() != outBuf.Get() || !outputAccess.textures.empty()) {
        std::puts("FAIL: DEMO-UMA-01 typed-null UAV must add no writer or texture transition");
        return 1;
    }
    auto staleNull = outputPrefix[1u];
    staleNull.kindAndGen ^= 1u << 4u;
    if (ScanTableAliasAccess(&bridge, reinterpret_cast<UINT64>(&staleNull), 1u).complete) {
        std::puts("FAIL: DEMO-UMA-01 stale UAV token accepted as an explicit null view");
        return 1;
    }

    auto makePso = [&](bool hasSrv, const std::vector<uint8_t>& cs,
                       ComPtr<ID3D12RootSignature>& outRs, ComPtr<ID3D12PipelineState>& outPso) -> bool {
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        D3D12_ROOT_PARAMETER params[2]{};
        UINT nParams = 0u;
        if (hasSrv) {
            ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2u, 0u, 0u, 0u};
            params[nParams].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[nParams].DescriptorTable = {1u, &ranges[0]};
            params[nParams].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            ++nParams;
        }
        ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, hasSrv ? 2u : 1u, 0u, 0u, 0u};
        params[nParams].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[nParams].DescriptorTable = {1u, &ranges[1]};
        params[nParams].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        ++nParams;
        D3D12_ROOT_SIGNATURE_DESC rsd{nParams, params, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob;
        if (FAILED(serializeRoot(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) ||
            FAILED(device->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&outRs)))) {
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = outRs.Get();
        pd.CS = {cs.data(), cs.size()};
        return SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&outPso)));
    };
    ComPtr<ID3D12RootSignature> rsWrite, rsRead;
    ComPtr<ID3D12PipelineState> psoWrite, psoRead;
    if (!makePso(false, writeCs, rsWrite, psoWrite) || !makePso(true, readCs, rsRead, psoRead)) {
        return 2;
    }

    ID3D12Resource* const natTexA = proxyA->NativeResourceIfMaterialized();
    const auto textureAccess = ScanTableAliasAccess(&bridge, visBase + 4u * inc, 1u, nullptr, true, true);
    if (!natTexA || !textureAccess.complete || textureAccess.textures.size() != 1u ||
        textureAccess.textures.front().resource.Get() != natTexA || textureAccess.textures.front().firstMip != 1u ||
        !textureAccess.textures.front().write) {
        std::puts("FAIL: DEMO-UMA-01 materialized texture UAV lost its backing or subresource");
        return 1;
    }
    ID3D12DescriptorHeap* heaps[] = {visHeap->NativeVisibleHeap()};
    cmdList->SetDescriptorHeaps(1u, heaps);
    D3D12_RESOURCE_BARRIER bToUav{};
    bToUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bToUav.Transition = {natTexA, 1u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    cmdList->ResourceBarrier(1u, &bToUav);
    cmdList->SetComputeRootSignature(rsWrite.Get());
    cmdList->SetPipelineState(psoWrite.Get());
    cmdList->SetComputeRootDescriptorTable(0u, uavGpuA);
    cmdList->Dispatch(1u, 1u, 1u);
    if (!bridge.RecordUavShadowPreSync(cmdList.Get(), shadow, D3D12_RESOURCE_STATE_COMMON,
                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) {
        std::puts("FAIL: DEMO-UMA-01 texture shadow pre-sync");
        return 1;
    }
    cmdList->SetComputeRootDescriptorTable(0u, shadowGpu);
    cmdList->Dispatch(1u, 1u, 1u);
    if (!bridge.RecordUavShadowPostSync(cmdList.Get(), shadow, D3D12_RESOURCE_STATE_COMMON,
                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) {
        std::puts("FAIL: DEMO-UMA-01 texture shadow copy-back");
        return 1;
    }

    D3D12_RESOURCE_BARRIER bToSrv[2]{};
    bToSrv[0].Type = bToSrv[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bToSrv[0].Transition = {natTexA, 1u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    bToSrv[1].Transition = {nativeShadowSource, 1u, D3D12_RESOURCE_STATE_COMMON,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    cmdList->ResourceBarrier(2u, bToSrv);
    cmdList->SetComputeRootSignature(rsRead.Get());
    cmdList->SetPipelineState(psoRead.Get());
    cmdList->SetComputeRootDescriptorTable(0u, srvGpuA);
    cmdList->SetComputeRootDescriptorTable(1u, outBufGpu);
    cmdList->Dispatch(1u, 1u, 1u);
    D3D12_RESOURCE_BARRIER bOutCopy{};
    bOutCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bOutCopy.Transition = {outBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    cmdList->ResourceBarrier(1u, &bOutCopy);
    std::array<uint32_t, 2u> readValues{};
    cmdList->CopyBufferRegion(rbBuf.Get(), 0ull, outBuf.Get(), 0ull, sizeof(readValues));
    if (FAILED(cmdList->Close())) {
        std::puts("FAIL: DEMO-UMA-01 command list close failed");
        return 1;
    }
    ID3D12CommandList* lists[] = {cmdList.Get()};
    queue->ExecuteCommandLists(1u, lists);
    if (FAILED(queue->Signal(fence.Get(), 1ull)) ||
        FAILED(fence->SetEventOnCompletion(1ull, fenceEvt)) ||
        WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
        std::puts("FAIL: DEMO-UMA-01 GPU wait failed");
        return 1;
    }
    void* mapped = nullptr;
    D3D12_RANGE rr{0u, sizeof(readValues)};
    if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) {
        return 1;
    }
    std::memcpy(readValues.data(), mapped, sizeof(readValues));
    D3D12_RANGE wr{0u, 0u};
    rbBuf->Unmap(0u, &wr);
    if (readValues != std::array<uint32_t, 2u>{0xABCD1234u, 0xABCD1234u}) {
        std::printf("FAIL: DEMO-UMA-01 direct mip1=0x%08X shadow source mip1=0x%08X expected both 0xABCD1234\n",
                    readValues[0], readValues[1]);
        return 1;
    }
    std::puts("PASS: DEMO-UMA-01 lazy SRV/UAV materialization and leased shadow mip1 copy-back GPU readback");
    return 0;
}

// Verifies deferred submit-time UMA buffer prologue uploads across out-of-order
// command lists and cross-queue (COMPUTE upload -> DIRECT consumer) synchronization.
static int TestDeferredUmaPrologueCrossListAndQueue()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    struct UmaForgetGuard {
        ID3D12Resource* res = nullptr;
        ~UmaForgetGuard() { if (res) ForgetUmaRefreshedBuffer(res); }
    };
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        std::puts("SKIP: UMA-PROLOGUE-01 D3D12CreateDevice unavailable");
        return 0;
    }
    D3D12_COMMAND_QUEUE_DESC directDesc{};
    directDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> directQueue;
    if (FAILED(device->CreateCommandQueue(&directDesc, IID_PPV_ARGS(directQueue.GetAddressOf())))) {
        return 1;
    }
    D3D12_COMMAND_QUEUE_DESC computeDesc{};
    computeDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> computeQueue;
    if (FAILED(device->CreateCommandQueue(&computeDesc, IID_PPV_ARGS(computeQueue.GetAddressOf())))) {
        return 1;
    }
    ComPtr<ID3D12Fence> directFence;
    ComPtr<ID3D12Fence> computeFence;
    if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(directFence.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(computeFence.GetAddressOf())))) {
        return 1;
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) {
        return 1;
    }
    struct EventGuard { HANDLE h; ~EventGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};
    struct DevicePrologueGuard {
        ID3D12Device* dev;
        ID3D12CommandQueue* q1;
        ID3D12CommandQueue* q2;
        ~DevicePrologueGuard() {
            ForgetUmaBufferPrologueQueue(q1);
            ForgetUmaBufferPrologueQueue(q2);
            ForgetUmaBufferPrologueDevice(dev);
        }
    } devGuard{device.Get(), directQueue.Get(), computeQueue.Get()};

    constexpr UINT64 kBufBytes = 65536ull;
    void* cpuMem = VirtualAlloc(nullptr, kBufBytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (!cpuMem) {
        return 1;
    }
    struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{cpuMem};
    auto* words = static_cast<uint32_t*>(cpuMem);
    words[0] = 0x11223344u;
    words[1] = 0x55667788u;

    D3D12_HEAP_PROPERTIES defHeap{};
    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_PROPERTIES rbHeap{};
    rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = kBufBytes;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.SampleDesc = {1u, 0u};
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> defBuf;
    ComPtr<ID3D12Resource> rbBuf;
    if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
        return 1;
    }
    pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());
    UmaForgetGuard forgetGuard{defBuf.Get()};

    ComPtr<ID3D12CommandAllocator> allocA, allocB;
    ComPtr<ID3D12GraphicsCommandList> listA, listB;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocA.GetAddressOf()))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocB.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocA.Get(), nullptr, IID_PPV_ARGS(listA.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocB.Get(), nullptr, IID_PPV_ARGS(listB.GetAddressOf())))) {
        return 1;
    }

    // Case 1: listB refreshes first (staging into prologue), listA refreshes second (sees clean)
    // and executes BEFORE listB. Prologue ensures listA sees 0x11223344/0x55667788.
    UmaBufferRefreshContext ctxB{};
    ctxB.device = device.Get();
    ctxB.cmdList = listB.Get();
    ctxB.listKey = listB.Get();
    ctxB.listGeneration = 1ull;
    ctxB.deferGpuCopyToPrologue = true;
    const auto rB = RefreshUmaBufferRange(
        ctxB, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, kBufBytes);
    if (rB.status != UmaBufferRefreshStatus::SyncedDefaultHeap || !HasPendingUmaBufferPrologueUploads()) {
        std::printf("FAIL: UMA-PROLOGUE-01 listB expected SyncedDefaultHeap+pending, got status=%u pending=%d\n",
            static_cast<unsigned>(rB.status), HasPendingUmaBufferPrologueUploads() ? 1 : 0);
        return 1;
    }

    UmaBufferRefreshContext ctxA{};
    ctxA.device = device.Get();
    ctxA.cmdList = listA.Get();
    ctxA.listKey = listA.Get();
    ctxA.listGeneration = 1ull;
    ctxA.deferGpuCopyToPrologue = true;
    const auto rA = RefreshUmaBufferRange(
        ctxA, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, kBufBytes);
    if (rA.status != UmaBufferRefreshStatus::UpToDate) {
        std::printf("FAIL: UMA-PROLOGUE-01 listA expected UpToDate, got status=%u\n",
            static_cast<unsigned>(rA.status));
        return 1;
    }
    listA->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 8ull);
    if (FAILED(listA->Close()) || FAILED(listB->Close())) {
        return 1;
    }

    UmaBufferPrologueUpload prologue1;
    if (PrepareUmaBufferPrologueUpload(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, prologue1) != S_OK ||
        !prologue1.list) {
        FinishUmaBufferPrologueUpload(prologue1, /*nativeExecuted=*/false);
        std::puts("FAIL: UMA-PROLOGUE-01 PrepareUmaBufferPrologueUpload(DIRECT) failed");
        return 1;
    }
    ID3D12CommandList* batch1[] = {prologue1.list.Get(), listA.Get(), listB.Get()};
    directQueue->ExecuteCommandLists(3u, batch1);
    FinishUmaBufferPrologueUpload(prologue1, /*nativeExecuted=*/true);
    if (FAILED(directQueue->Signal(directFence.Get(), 1ull)) ||
        FAILED(directFence->SetEventOnCompletion(1ull, fenceEvt)) ||
        WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
        return 1;
    }
    prologue1 = {};
    void* mapped = nullptr;
    uint32_t outWords[2] = {};
    D3D12_RANGE rr{0u, 8u};
    if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return 1;
    std::memcpy(outWords, mapped, sizeof(outWords));
    D3D12_RANGE wr{0u, 0u};
    rbBuf->Unmap(0u, &wr);
    if (outWords[0] != 0x11223344u || outWords[1] != 0x55667788u) {
        std::printf("FAIL: UMA-PROLOGUE-01 out-of-order listA read (0x%08X 0x%08X) expected (0x11223344 0x55667788)\n",
            outWords[0], outWords[1]);
        return 1;
    }

    // Case 2: CPU mutates buffer; COMPUTE queue drains the prologue upload, DIRECT queue
    // waits via WaitForCrossQueueUmaBufferUploads and reads the updated bytes.
    words[0] = 0xCAFEBABEu;
    words[1] = 0xDEADBEEFu;
    if (FAILED(allocA->Reset()) || FAILED(listA->Reset(allocA.Get(), nullptr))) return 1;
    ctxA.listGeneration = 2ull;
    const auto rA2 = RefreshUmaBufferRange(
        ctxA, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, kBufBytes);
    if (rA2.status != UmaBufferRefreshStatus::SyncedDefaultHeap || !HasPendingUmaBufferPrologueUploads()) {
        std::puts("FAIL: UMA-PROLOGUE-01 second mutation did not stage prologue copy");
        return 1;
    }
    listA->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 8ull);
    if (FAILED(listA->Close())) return 1;

    UmaBufferPrologueUpload prologue2;
    if (PrepareUmaBufferPrologueUpload(device.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE, prologue2) != S_OK ||
        !prologue2.list) {
        FinishUmaBufferPrologueUpload(prologue2, /*nativeExecuted=*/false);
        std::puts("FAIL: UMA-PROLOGUE-01 PrepareUmaBufferPrologueUpload(COMPUTE) failed");
        return 1;
    }
    ID3D12CommandList* compBatch[] = {prologue2.list.Get()};
    computeQueue->ExecuteCommandLists(1u, compBatch);
    FinishUmaBufferPrologueUpload(prologue2, /*nativeExecuted=*/true);
    if (FAILED(computeQueue->Signal(computeFence.Get(), 1ull))) return 1;
    NoteUmaBufferPrologueSubmitted(device.Get(), computeQueue.Get(), computeFence.Get(), 1ull);

    if (FAILED(WaitForCrossQueueUmaBufferUploads(device.Get(), directQueue.Get()))) {
        std::puts("FAIL: UMA-PROLOGUE-01 WaitForCrossQueueUmaBufferUploads failed");
        return 1;
    }
    ID3D12CommandList* dirBatch[] = {listA.Get()};
    directQueue->ExecuteCommandLists(1u, dirBatch);
    if (FAILED(directQueue->Signal(directFence.Get(), 2ull)) ||
        FAILED(directFence->SetEventOnCompletion(2ull, fenceEvt)) ||
        WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
        return 1;
    }
    prologue2 = {};
    if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return 1;
    std::memcpy(outWords, mapped, sizeof(outWords));
    rbBuf->Unmap(0u, &wr);
    if (outWords[0] != 0xCAFEBABEu || outWords[1] != 0xDEADBEEFu) {
        std::printf("FAIL: UMA-PROLOGUE-01 cross-queue DIRECT read (0x%08X 0x%08X) expected (0xCAFEBABE 0xDEADBEEF)\n",
            outWords[0], outWords[1]);
        return 1;
    }

    // Case 3: A buffer forgotten + released while a prologue copy is pending must be
    // pruned cleanly so PrepareUmaBufferPrologueUpload never records CopyBufferRegion
    // against a destroyed placed/committed buffer.
    {
        ComPtr<ID3D12Resource> ephemeralBuf;
        if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(ephemeralBuf.GetAddressOf())))) {
            return 1;
        }
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(ephemeralBuf.Get());
        if (FAILED(allocA->Reset()) || FAILED(listA->Reset(allocA.Get(), nullptr))) {
            return 1;
        }
        ctxA.listGeneration = 3ull;
        const auto rEph = RefreshUmaBufferRange(
            ctxA, ephemeralBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, kBufBytes);
        if (rEph.status != UmaBufferRefreshStatus::SyncedDefaultHeap || !HasPendingUmaBufferPrologueUploads()) {
            std::puts("FAIL: UMA-PROLOGUE-01 ephemeral buffer did not stage prologue copy");
            return 1;
        }
        ForgetUmaRefreshedBuffer(ephemeralBuf.Get());
        ephemeralBuf.Reset();
        if (FAILED(listA->Close())) {
            return 1;
        }
        UmaBufferPrologueUpload prologue3;
        const HRESULT hr3 = PrepareUmaBufferPrologueUpload(
            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, prologue3);
        FinishUmaBufferPrologueUpload(prologue3, /*nativeExecuted=*/false);
        if (hr3 != S_FALSE || prologue3.list != nullptr) {
            std::printf("FAIL: UMA-PROLOGUE-01 forgotten buffer still produced prologue (hr=0x%08lX)\n",
                static_cast<unsigned long>(hr3));
            return 1;
        }
    }

    // A rejected native submit must preserve an already-prepared upload. The
    // next upload changes only its second page and must win on that overlap.
    {
        auto submitLock = LockUmaBufferPrologueSubmission();
        constexpr UINT64 secondPage = 4096ull;
        constexpr uint32_t preserved = 0xA170A170u;
        constexpr uint32_t newest = 0xB290B290u;
        words[0] = preserved;
        words[secondPage / sizeof(uint32_t)] = 0xAA55AA55u;
        if (FAILED(allocA->Reset()) || FAILED(listA->Reset(allocA.Get(), nullptr))) return 1;
        ++ctxA.listGeneration;
        const auto stage = [&] {
            return RefreshUmaBufferRange(ctxA, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem),
                kBufBytes, 0ull, kBufBytes).status == UmaBufferRefreshStatus::SyncedDefaultHeap;
        };
        UmaBufferPrologueUpload rejected;
        if (!stage() || PrepareUmaBufferPrologueUpload(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                rejected) != S_OK || !rejected.list) {
            FinishUmaBufferPrologueUpload(rejected, /*nativeExecuted=*/false);
            return 1;
        }

        words[secondPage / sizeof(uint32_t)] = newest;
        ++ctxA.listGeneration;
        const bool stagedNewerSnapshot = stage();
        FinishUmaBufferPrologueUpload(rejected, /*nativeExecuted=*/false);
        if (!stagedNewerSnapshot) return 1;
        rejected = {};
        UmaBufferPrologueUpload retry;
        if (PrepareUmaBufferPrologueUpload(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                retry) != S_OK || !retry.list) {
            FinishUmaBufferPrologueUpload(retry, /*nativeExecuted=*/false);
            return 1;
        }

        listA->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, sizeof(uint32_t));
        listA->CopyBufferRegion(rbBuf.Get(), sizeof(uint32_t), defBuf.Get(), secondPage, sizeof(uint32_t));
        if (FAILED(listA->Close())) {
            FinishUmaBufferPrologueUpload(retry, /*nativeExecuted=*/false);
            return 1;
        }
        ID3D12CommandList* retryBatch[]{retry.list.Get(), listA.Get()};
        directQueue->ExecuteCommandLists(static_cast<UINT>(std::size(retryBatch)), retryBatch);
        FinishUmaBufferPrologueUpload(retry, /*nativeExecuted=*/true);
        submitLock.unlock();
        if (FAILED(directQueue->Signal(directFence.Get(), 3ull)) ||
            FAILED(directFence->SetEventOnCompletion(3ull, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) return 1;
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return 1;
        std::memcpy(outWords, mapped, sizeof(outWords));
        rbBuf->Unmap(0u, &wr);
        UmaBufferPrologueUpload afterSubmit;
        const HRESULT afterSubmitHr = PrepareUmaBufferPrologueUpload(
            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, afterSubmit);
        FinishUmaBufferPrologueUpload(afterSubmit, /*nativeExecuted=*/false);
        if (outWords[0] != preserved || outWords[1] != newest || afterSubmitHr != S_FALSE) {
            std::printf("FAIL: UMA-PROLOGUE-01 unsubmitted retry got %08X %08X\n", outWords[0], outWords[1]);
            return 1;
        }
    }

    // Case 4 (RND-28): Placed buffer whose parent ID3D12Heap is retained via
    // SetPrivateDataInterface survives external heap release and executes CopyBufferRegion cleanly.
    {
        D3D12_HEAP_DESC heapDesc{};
        heapDesc.SizeInBytes = kBufBytes;
        heapDesc.Properties = defHeap;
        heapDesc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
        ComPtr<ID3D12Heap> placedHeap;
        ComPtr<ID3D12Resource> placedBuf;
        if (SUCCEEDED(device->CreateHeap(&heapDesc, IID_PPV_ARGS(placedHeap.GetAddressOf()))) &&
            SUCCEEDED(device->CreatePlacedResource(placedHeap.Get(), 0ull, &bufDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(placedBuf.GetAddressOf())))) {
            static constexpr GUID kPlacedParentHeapGuid{
                0x4ae1ef3au, 0x5e49u, 0x4e52u, {0x9du, 0x97u, 0x19u, 0x17u, 0x6du, 0xb3u, 0x08u, 0xe7u}};
            if (FAILED(placedBuf->SetPrivateDataInterface(kPlacedParentHeapGuid, placedHeap.Get()))) {
                std::puts("FAIL: UMA-PROLOGUE-01 RND-28 failed SetPrivateDataInterface");
                return 1;
            }
            placedHeap.Reset();
            UmaForgetGuard placedForget{placedBuf.Get()};
            pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(placedBuf.Get());
            words[0] = 0x51A7ED01u;
            words[1] = 0x51A7ED02u;
            if (FAILED(allocA->Reset()) || FAILED(listA->Reset(allocA.Get(), nullptr))) return 1;
            ++ctxA.listGeneration;
            const auto rPlaced = RefreshUmaBufferRange(
                ctxA, placedBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, kBufBytes);
            if (rPlaced.status != UmaBufferRefreshStatus::SyncedDefaultHeap || !HasPendingUmaBufferPrologueUploads()) {
                std::puts("FAIL: UMA-PROLOGUE-01 RND-28 placed buffer did not stage prologue copy");
                return 1;
            }
            listA->CopyBufferRegion(rbBuf.Get(), 0ull, placedBuf.Get(), 0ull, 8ull);
            if (FAILED(listA->Close())) return 1;
            UmaBufferPrologueUpload placedPrologue;
            if (PrepareUmaBufferPrologueUpload(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, placedPrologue) != S_OK ||
                !placedPrologue.list) {
                FinishUmaBufferPrologueUpload(placedPrologue, /*nativeExecuted=*/false);
                std::puts("FAIL: UMA-PROLOGUE-01 RND-28 PrepareUmaBufferPrologueUpload(placed) failed");
                return 1;
            }
            ID3D12CommandList* placedBatch[]{placedPrologue.list.Get(), listA.Get()};
            directQueue->ExecuteCommandLists(static_cast<UINT>(std::size(placedBatch)), placedBatch);
            FinishUmaBufferPrologueUpload(placedPrologue, /*nativeExecuted=*/true);
            if (FAILED(directQueue->Signal(directFence.Get(), 4ull)) ||
                FAILED(directFence->SetEventOnCompletion(4ull, fenceEvt)) ||
                WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) return 1;
            if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return 1;
            std::memcpy(outWords, mapped, sizeof(outWords));
            rbBuf->Unmap(0u, &wr);
            if (outWords[0] != 0x51A7ED01u || outWords[1] != 0x51A7ED02u) {
                std::printf("FAIL: UMA-PROLOGUE-01 RND-28 placed copy mismatch (%08X %08X)\n",
                    outWords[0], outWords[1]);
                return 1;
            }
        }
    }

    // Case 5 (RND-28): Buffers that transition to InPlace after prologue enqueue, or unmapped
    // reserved buffers, must never record unsafe CopyBufferRegion calls in PrepareUpload.
    {
        ComPtr<ID3D12Resource> lateInPlaceBuf;
        if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(lateInPlaceBuf.GetAddressOf())))) {
            return 1;
        }
        UmaForgetGuard lateForget{lateInPlaceBuf.Get()};
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(lateInPlaceBuf.Get());
        if (FAILED(allocA->Reset()) || FAILED(listA->Reset(allocA.Get(), nullptr))) return 1;
        ++ctxA.listGeneration;
        words[0] = 0xDEAD0001u;
        const auto rLate = RefreshUmaBufferRange(
            ctxA, lateInPlaceBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, kBufBytes);
        if (rLate.status != UmaBufferRefreshStatus::SyncedDefaultHeap || !HasPendingUmaBufferPrologueUploads()) {
            std::puts("FAIL: UMA-PROLOGUE-01 RND-28 lateInPlace buffer did not stage prologue copy");
            return 1;
        }
        const UINT32 inPlaceTag = pc_compat::d3d12_internal::kScarlettInPlaceBufferTag;
        if (FAILED(lateInPlaceBuf->SetPrivateData(
                pc_compat::d3d12_internal::kScarlettInPlaceBufferGuid, sizeof(inPlaceTag), &inPlaceTag))) {
            return 1;
        }
        if (FAILED(listA->Close())) return 1;
        UmaBufferPrologueUpload latePrologue;
        const HRESULT lateHr = PrepareUmaBufferPrologueUpload(
            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, latePrologue);
        FinishUmaBufferPrologueUpload(latePrologue, /*nativeExecuted=*/false);
        if (lateHr != S_FALSE || latePrologue.list != nullptr) {
            std::printf("FAIL: UMA-PROLOGUE-01 RND-28 late InPlace buffer still recorded prologue (hr=0x%08lX)\n",
                static_cast<unsigned long>(lateHr));
            return 1;
        }

        ComPtr<ID3D12Resource> reservedBuf;
        if (SUCCEEDED(device->CreateReservedResource(&bufDesc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(reservedBuf.GetAddressOf())))) {
            UmaForgetGuard reservedForget{reservedBuf.Get()};
            const auto rReserved = RefreshUmaBufferRange(
                ctxA, reservedBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, kBufBytes);
            if (rReserved.status == UmaBufferRefreshStatus::SyncedDefaultHeap ||
                rReserved.recordedGpuCopy) {
                std::puts("FAIL: UMA-PROLOGUE-01 RND-28 unmapped reserved buffer queued unsafe prologue copy");
                return 1;
            }
        }
    }

    std::puts("PASS: UMA-PROLOGUE-01 deferred prologue, COMPUTE->DIRECT handoff, ForgetBuffer pruning, and ordered retry");
    return 0;
}

static int TestHotSubPagePartialSliceRoReArm()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        std::puts("SKIP: UMA-HOTSUB-RO-01 no D3D12 device");
        return 0;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 1;
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) {
        return 1;
    }
    struct EventGuard { HANDLE h; ~EventGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};

    // > 2 MiB buffer (kSmallPageBufferCapBytes) forces 64 KiB pageShift (kLargePageShift) and RO-Guard eligibility.
    constexpr UINT64 kBufBytes = 4ull * 1024ull * 1024ull;
    void* cpuMem = VirtualAlloc(nullptr, kBufBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!cpuMem) {
        return 1;
    }
    struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{cpuMem};
    auto* words = static_cast<uint32_t*>(cpuMem);
    constexpr size_t kSub0Word = 0u;
    constexpr size_t kSub1Word = 4096u / sizeof(uint32_t);
    constexpr size_t kSub8Word = 32768u / sizeof(uint32_t);
    words[kSub0Word] = 0x10101010u;
    words[kSub1Word] = 0x20202020u;
    words[kSub8Word] = 0x80808080u;

    D3D12_HEAP_PROPERTIES defHeap{};
    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_PROPERTIES rbHeap{};
    rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = kBufBytes;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.SampleDesc = {1u, 0u};
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> defBuf;
    ComPtr<ID3D12Resource> rbBuf;
    if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
        return 1;
    }
    pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());
    struct LocalUmaForgetGuard {
        ID3D12Resource* res;
        ~LocalUmaForgetGuard() { if (res) ForgetUmaRefreshedBuffer(res); }
    } forgetGuard{defBuf.Get()};

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
        return 1;
    }
    std::vector<ComPtr<ID3D12Resource>> transfers;
    UINT64 fenceVal = 0ull;
    auto execAndReadWord = [&](UINT64 byteOff, uint32_t& outWord) -> bool {
        D3D12_RESOURCE_BARRIER toCopySrc{};
        toCopySrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopySrc.Transition = {defBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1u, &toCopySrc);
        list->CopyBufferRegion(rbBuf.Get(), byteOff, defBuf.Get(), byteOff, sizeof(uint32_t));
        if (FAILED(list->Close())) {
            return false;
        }
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1u, lists);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        transfers.clear();
        void* mapped = nullptr;
        D3D12_RANGE rr{static_cast<SIZE_T>(byteOff), static_cast<SIZE_T>(byteOff + sizeof(uint32_t))};
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(&outWord, static_cast<const uint8_t*>(mapped) + byteOff, sizeof(uint32_t));
        D3D12_RANGE wr{0u, 0u};
        rbBuf->Unmap(0u, &wr);
        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
    };

    UmaBufferRefreshContext ctx{};
    ctx.device = device.Get();
    ctx.cmdList = list.Get();
    ctx.transferResources = &transfers;
    ctx.listKey = list.Get();
    ctx.listGeneration = 1ull;

    // Step 1: initial full-page landing of page 0.
    auto r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, 65536ull);
    if (r.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 initial landing did not sync");
        return 1;
    }
    uint32_t v = 0u;
    if (!execAndReadWord(0ull, v) || v != 0x10101010u) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 initial readback mismatch");
        return 1;
    }

    // Step 2: first CPU mutation on page 0 promotes page 0 to hotSubPageHashes.
    words[kSub0Word] = 0x11111111u;
    ctx.listGeneration = 2ull;
    r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, 65536ull);
    if (r.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 promotion mutation did not sync");
        return 1;
    }
    if (!execAndReadWord(0ull, v) || v != 0x11111111u) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 promotion readback mismatch");
        return 1;
    }

    // Step 3: mutate both sub-page 1 (4096) and sub-page 8 (32768), then refresh ONLY
    // the partial sub-64 KiB slice [4096, 8192) immediately during the 100 ms fault cooldown
    // (must sync sub-page 1 without poisoning roArmFailCount), then after cooldown elapses
    // refresh the same partial slice again: RO-Guard re-arm must expand once to sync all
    // 16 sub-pages so sibling sub-page 8 is never left stale under an armed 64 KiB guard.
    words[kSub1Word] = 0x22222222u;
    words[kSub8Word] = 0x88888888u;
    ctx.listGeneration = 3ull;
    r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 4096ull, 4096ull);
    if (r.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 partial-slice mutation did not sync");
        return 1;
    }
    if (!execAndReadWord(4096ull, v) || v != 0x22222222u) {
        std::printf("FAIL: UMA-HOTSUB-RO-01 immediate partial-slice readback mismatch (got 0x%08X)\n", v);
        return 1;
    }
    Sleep(160u);
    ctx.listGeneration = 4ull;
    r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 4096ull, 4096ull);
    if (r.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 post-cooldown partial-slice RO re-arm did not sync sibling sub-page 8");
        return 1;
    }
    if (!execAndReadWord(32768ull, v) || v != 0x88888888u) {
        std::printf("FAIL: UMA-HOTSUB-RO-01 sibling sub-page 8 stale after partial-slice RO re-arm (got 0x%08X)\n", v);
        return 1;
    }

    // Step 4: 20 repeated partial-slice refreshes across fresh list generations must NOT
    // re-hash hotSubPageHashes; RO-Guard / CleanSpanEntry must keep them O(1) hash-free.
    const UmaBufferRefreshStats before = SnapshotUmaBufferRefreshStats();
    for (UINT64 gen = 5ull; gen < 25ull; ++gen) {
        ctx.listGeneration = gen;
        r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 4096ull, 4096ull);
        if (r.status != UmaBufferRefreshStatus::UpToDate) {
            std::printf("FAIL: UMA-HOTSUB-RO-01 expected UpToDate on clean partial refresh gen=%llu\n",
                static_cast<unsigned long long>(gen));
            return 1;
        }
    }
    const UmaBufferRefreshStats after = SnapshotUmaBufferRefreshStats();
    const UINT64 deltaHotSub = after.hashHotSubPages - before.hashHotSubPages;
    if (deltaHotSub != 0ull) {
        std::printf("FAIL: UMA-HOTSUB-RO-01 clean partial-slice loop hashed hotSub %llu times (expected 0)\n",
            static_cast<unsigned long long>(deltaHotSub));
        return 1;
    }

    // Step 5: subsequent CPU mutation to sub-page 1 must still fault RO-Guard and sync.
    words[kSub1Word] = 0x33333333u;
    ctx.listGeneration = 25ull;
    r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 4096ull, 4096ull);
    if (r.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 post-rearm mutation did not sync");
        return 1;
    }
    if (!execAndReadWord(4096ull, v) || v != 0x33333333u) {
        std::printf("FAIL: UMA-HOTSUB-RO-01 post-rearm readback mismatch (got 0x%08X)\n", v);
        return 1;
    }
    std::puts("PASS: UMA-HOTSUB-RO-01 partial-slice hotSubPageHashes re-arms RO-Guard without stale sibling sub-pages or repeated hashing");
    return 0;
}

static int TestXMemUmaMemo()
{
    // XMem is a separately built module, as in the page-directory integration tests.
    const HMODULE xmem = LoadLibraryW(L"..\\..\\xmem\\build\\xmem.dll");
    if (!xmem) {
        if (GetLastError() == ERROR_MOD_NOT_FOUND &&
            GetFileAttributesW(L"..\\..\\xmem\\build\\xmem.dll") == INVALID_FILE_ATTRIBUTES) {
            std::puts("SKIP: DEMO-PERF-01 XMem build unavailable");
            return 0;
        }
        std::puts("FAIL: DEMO-PERF-01 could not load XMem build");
        return 2;
    }
    const auto allocate = std::bit_cast<XMemVirtualAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    if (!allocate) {
        std::puts("FAIL: DEMO-PERF-01 XMemVirtualAlloc export missing");
        return 2;
    }
    // Keep the DLL loaded since the UMA code caches mapping export addresses.
    return TestUmaMemo(allocate);
}

static UINT64 ReferenceScalarHashAndProbePage(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept
{
    UINT64 h0 = 0xCBF29CE484222325ull ^ static_cast<UINT64>(bytes);
    UINT64 h1 = 0x9E3779B97F4A7C15ull ^ static_cast<UINT64>(bytes);
    UINT64 h2 = 0x517CC1B727220A95ull ^ static_cast<UINT64>(bytes);
    UINT64 h3 = 0x94D049BB133111EBull ^ static_cast<UINT64>(bytes);
    UINT64 orAccum = 0ull;
    size_t offset = 0u;
    for (; bytes - offset >= 32u; offset += 32u) {
        UINT64 w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
        std::memcpy(&w0, data + offset, sizeof(w0));
        std::memcpy(&w1, data + offset + 8u, sizeof(w1));
        std::memcpy(&w2, data + offset + 16u, sizeof(w2));
        std::memcpy(&w3, data + offset + 24u, sizeof(w3));
        orAccum |= (w0 | w1 | w2 | w3);
#if defined(_M_X64) || defined(__x86_64__)
        h0 = _mm_crc32_u64(h0, w0);
        h1 = _mm_crc32_u64(h1, w1);
        h2 = _mm_crc32_u64(h2, w2);
        h3 = _mm_crc32_u64(h3, w3);
#else
        h0 = (h0 ^ w0) * 0x100000001B3ull;
        h1 = (h1 ^ w1) * 0x100000001B3ull;
        h2 = (h2 ^ w2) * 0x100000001B3ull;
        h3 = (h3 ^ w3) * 0x100000001B3ull;
#endif
    }
    UINT64 h = h0 ^
               ((h1 << 13u) | (h1 >> 51u)) ^
               ((h2 << 29u) | (h2 >> 35u)) ^
               ((h3 << 47u) | (h3 >> 17u));
    for (; bytes - offset >= sizeof(UINT64); offset += sizeof(UINT64)) {
        UINT64 word = 0ull;
        std::memcpy(&word, data + offset, sizeof(word));
        orAccum |= word;
        h ^= word;
        h *= 0x100000001B3ull;
        h ^= (h >> 32u);
    }
    for (; offset < bytes; ++offset) {
        const UINT64 b = static_cast<UINT64>(std::to_integer<uint8_t>(data[offset]));
        orAccum |= b;
        h ^= b;
        h *= 0x100000001B3ull;
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    outHasNonZero = (orAccum != 0ull);
    return h;
}

static int TestWcStreamingReadAndHash()
{
    constexpr size_t kAllocBytes = 128u * 1024u;
    auto* wcBuf = static_cast<std::byte*>(::VirtualAlloc(
        nullptr, kAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE | PAGE_WRITECOMBINE));
    auto* wbBuf = static_cast<std::byte*>(::VirtualAlloc(
        nullptr, kAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* dstBuf = static_cast<std::byte*>(::VirtualAlloc(
        nullptr, kAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!wcBuf || !wbBuf || !dstBuf) {
        if (wcBuf) ::VirtualFree(wcBuf, 0u, MEM_RELEASE);
        if (wbBuf) ::VirtualFree(wbBuf, 0u, MEM_RELEASE);
        if (dstBuf) ::VirtualFree(dstBuf, 0u, MEM_RELEASE);
        std::puts("FAIL: UMA-WC-STREAM-01 VirtualAlloc failed");
        return 1;
    }
    struct FreeGuard {
        void* a; void* b; void* c;
        ~FreeGuard() noexcept {
            ::VirtualFree(a, 0u, MEM_RELEASE);
            ::VirtualFree(b, 0u, MEM_RELEASE);
            ::VirtualFree(c, 0u, MEM_RELEASE);
        }
    } guard{wcBuf, wbBuf, dstBuf};

    for (size_t i = 0u; i < kAllocBytes; ++i) {
        const auto b = static_cast<std::byte>((i * 131u + 17u) & 0xFFu);
        wcBuf[i] = b;
        wbBuf[i] = b;
    }
    ::MemoryBarrier();

    // 1. Bit-exactness across alignments and sizes for HashAndProbePage, StreamCopy, CBV hash/copy.
    constexpr size_t kAligns[] = {0u, 1u, 3u, 7u, 8u, 15u, 16u, 24u, 31u, 32u, 48u, 63u, 64u};
    constexpr size_t kSizes[] = {0u, 1u, 7u, 8u, 15u, 16u, 31u, 32u, 48u, 63u, 64u, 65u, 96u, 127u, 128u, 255u, 256u, 512u, 4096u, 65536u};
    for (size_t align : kAligns) {
        for (size_t len : kSizes) {
            bool refNz = false;
            bool gotNz = false;
            const UINT64 refH = ReferenceScalarHashAndProbePage(wbBuf + align, len, refNz);
            const UINT64 gotH = pc_compat::d3d12_internal::uma_refresh_detail::HashAndProbePage(wcBuf + align, len, gotNz);
            if (refH != gotH || refNz != gotNz) {
                std::printf("FAIL: UMA-WC-STREAM-01 HashAndProbePage mismatch align=%zu len=%zu\n", align, len);
                return 1;
            }
            std::memset(dstBuf, 0xA5, len + 16u);
            pc_compat::uma_upload_detail::StreamCopyUmaUnchecked(dstBuf, wcBuf + align, len);
            if (len > 0u && std::memcmp(dstBuf, wbBuf + align, len) != 0) {
                std::printf("FAIL: UMA-WC-STREAM-01 StreamCopyUmaUnchecked mismatch align=%zu len=%zu\n", align, len);
                return 1;
            }
            if (len > 0u && len <= 4096u) {
                const UINT alignedLen = static_cast<UINT>((len + 255u) & ~size_t{255u});
                uint64_t cLo = 0ull, cHi = 0ull, cHead = 0ull;
                uint32_t cTail = 0u;
                const UINT64 wcAddr = static_cast<UINT64>(reinterpret_cast<uintptr_t>(wcBuf + align));
                if (!pc_compat::srv_backing::SafeCopyAndHashCbv128(
                        wcAddr, dstBuf, static_cast<UINT>(len), alignedLen, cLo, cHi, cHead, cTail)) {
                    std::printf("FAIL: UMA-WC-STREAM-01 SafeCopyAndHashCbv128 failed align=%zu len=%zu\n", align, len);
                    return 1;
                }
                if (std::memcmp(dstBuf, wbBuf + align, len) != 0) {
                    std::printf("FAIL: UMA-WC-STREAM-01 CBV copy mismatch align=%zu len=%zu\n", align, len);
                    return 1;
                }
                uint64_t hLo = 0ull, hHi = 0ull;
                const int hr = pc_compat::srv_backing::SafeHashCbv128(
                    wcAddr, static_cast<UINT>(len), (len >= 8u), cHead, cTail, hLo, hHi);
                if (hr != 1 || hLo != cLo || hHi != cHi) {
                    std::printf("FAIL: UMA-WC-STREAM-01 SafeHashCbv128 mismatch align=%zu len=%zu\n", align, len);
                    return 1;
                }
                const pc_compat::srv_backing::CbvVerifyExpect expect{
                    cLo, cHi, cHead, cTail, static_cast<UINT>(len), alignedLen};
                pc_compat::srv_backing::CbvHashResult verifyRes{};
                if (pc_compat::srv_backing::SafeTryVerifyOrCopyCbv128(wcAddr, dstBuf, expect, verifyRes) != 1) {
                    std::printf("FAIL: UMA-WC-STREAM-01 SafeTryVerifyOrCopyCbv128 hit failed align=%zu len=%zu\n", align, len);
                    return 1;
                }
            }
        }
    }

    // 2. Non-zero scanner edge cases on zeroed WC page (zero, head byte, middle byte, tail byte).
    std::memset(wcBuf, 0, 8192u);
    ::MemoryBarrier();
    for (size_t align : {size_t{0u}, size_t{3u}, size_t{16u}}) {
        bool nz = false;
        pc_compat::uma_upload_detail::StreamScanNonZeroUmaUnchecked(wcBuf + align, 4096u, nz);
        if (nz) {
            std::printf("FAIL: UMA-WC-STREAM-01 zero WC scan reported non-zero align=%zu\n", align);
            return 1;
        }
        for (size_t pos : {size_t{0u}, size_t{15u}, size_t{64u}, size_t{2048u}, size_t{4095u}}) {
            wcBuf[align + pos] = std::byte{0x42};
            ::MemoryBarrier();
            nz = false;
            pc_compat::uma_upload_detail::StreamScanNonZeroUmaUnchecked(wcBuf + align, 4096u, nz);
            wcBuf[align + pos] = std::byte{0};
            ::MemoryBarrier();
            if (!nz) {
                std::printf("FAIL: UMA-WC-STREAM-01 non-zero WC scan missed byte align=%zu pos=%zu\n", align, pos);
                return 1;
            }
        }
    }

    // 3. Measure actual WC vs WB throughput on this host CPU (64 KiB page).
    LARGE_INTEGER freq{}, t0{}, t1{};
    ::QueryPerformanceFrequency(&freq);
    constexpr int kIters = 128;
    constexpr size_t kPage = 65536u;
    UINT64 sink = 0ull;
    bool dummyNz = false;

    ::QueryPerformanceCounter(&t0);
    for (int i = 0; i < kIters; ++i) {
        sink ^= ReferenceScalarHashAndProbePage(wcBuf, kPage, dummyNz);
    }
    ::QueryPerformanceCounter(&t1);
    const double wcScalarUs = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1e6 / static_cast<double>(freq.QuadPart) / kIters;

    ::QueryPerformanceCounter(&t0);
    for (int i = 0; i < kIters; ++i) {
        sink ^= pc_compat::d3d12_internal::uma_refresh_detail::HashAndProbePage(wcBuf, kPage, dummyNz);
    }
    ::QueryPerformanceCounter(&t1);
    const double wcStreamUs = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1e6 / static_cast<double>(freq.QuadPart) / kIters;

    ::QueryPerformanceCounter(&t0);
    for (int i = 0; i < kIters; ++i) {
        std::memcpy(dstBuf, wcBuf, kPage);
    }
    ::QueryPerformanceCounter(&t1);
    const double wcMemcpyUs = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1e6 / static_cast<double>(freq.QuadPart) / kIters;

    ::QueryPerformanceCounter(&t0);
    for (int i = 0; i < kIters; ++i) {
        pc_compat::uma_upload_detail::StreamCopyUmaUnchecked(dstBuf, wcBuf, kPage);
    }
    ::QueryPerformanceCounter(&t1);
    const double wcCopyStreamUs = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1e6 / static_cast<double>(freq.QuadPart) / kIters;

    ::QueryPerformanceCounter(&t0);
    for (int i = 0; i < kIters; ++i) {
        sink ^= pc_compat::d3d12_internal::uma_refresh_detail::HashAndProbePage(wbBuf, kPage, dummyNz);
    }
    ::QueryPerformanceCounter(&t1);
    const double wbStreamUs = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1e6 / static_cast<double>(freq.QuadPart) / kIters;

    std::printf(
        "PASS: UMA-WC-STREAM-01 bit-exact WC MOVNTDQA (64KiB WC hash %.2fus->%.2fus [%.1fx], copy %.2fus->%.2fus [%.1fx], WB hash %.2fus, sink=0x%llx)\n",
        wcScalarUs, wcStreamUs, (wcStreamUs > 0.0) ? (wcScalarUs / wcStreamUs) : 0.0,
        wcMemcpyUs, wcCopyStreamUs, (wcCopyStreamUs > 0.0) ? (wcMemcpyUs / wcCopyStreamUs) : 0.0,
        wbStreamUs, static_cast<unsigned long long>(sink));
    return 0;
}

// Verify actual GPU reads, not just equality of staged virtual addresses.
// The opt-in wrap case intentionally retains the first recorded CBV across
// a full ring rotation, without submitting the command list.
static int TestConcurrentCbvGpuReadback(bool wrap, bool tables = false)
{
    using Microsoft::WRL::ComPtr;
    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    const auto serializeRoot = dll ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(dll, "D3D12SerializeRootSignature")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || !serializeRoot ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        std::puts("DESC-CBV-GPU BLOCKED: D3D12 device unavailable");
        return 2;
    }
    auto backing = pc_compat::ScarlettSrvBackingResolver::Create(device.Get(), nullptr);
    if (!backing) return 2;
    constexpr UINT kWorkers = 4u;
    constexpr std::array<UINT, 5> sizes{256u, 16128u, 16384u, 16640u, 65536u};
    constexpr UINT kSamples = kWorkers * static_cast<UINT>(sizes.size());
    std::array<std::vector<uint32_t>, sizes.size()> source;
    for (UINT i = 0; i < sizes.size(); ++i) {
        source[i].resize(sizes[i] / sizeof(uint32_t), 0x12340000u + i);
        source[i].back() = 0x98760000u + i;
    }
    std::array<D3D12_CONSTANT_BUFFER_VIEW_DESC, kSamples> staged{};
    std::array<pc_compat::ScarlettDescriptorBridge::CbvSnapshotPtr, kSamples> owners{};
    std::atomic<UINT> ready{0u};
    std::atomic<bool> go{false}, stageFailed{false};
    std::array<std::thread, kWorkers> workers;
    for (UINT t = 0; t < kWorkers; ++t) {
        workers[t] = std::thread([&, t] {
            ready.fetch_add(1u, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            for (UINT i = 0; i < sizes.size(); ++i) {
                auto& out = staged[t * sizes.size() + i];
                if (FAILED(backing->StageConstantBufferView(
                    reinterpret_cast<UINT64>(source[i].data()), sizes[i], out, owners[t * sizes.size() + i])) ||
                    !owners[t * sizes.size() + i] ||
                    out.SizeInBytes != sizes[i] || !out.BufferLocation ||
                    (out.BufferLocation & 255ull)) stageFailed.store(true);
            }
        });
    }
    while (ready.load(std::memory_order_acquire) != kWorkers) std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (auto& worker : workers) worker.join();
    if (stageFailed.load()) {
        std::puts("FAIL: DESC-CBV-GPU concurrent first-touch stage");
        return 1;
    }

    constexpr char shader[] =
        "cbuffer Input : register(b0) { uint4 data[4096]; };\n"
        "cbuffer Args : register(b1) { uint last; uint offset; };\n"
        "RWByteAddressBuffer result : register(u0);\n"
        "[numthreads(1,1,1)] void main() { result.Store2(offset, uint2(data[0].x, data[last].w)); }\n";
    std::vector<uint8_t> bytecode;
    std::array<D3D12_ROOT_PARAMETER, 3> params{};
    D3D12_DESCRIPTOR_RANGE cbvRange{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1u, 0u, 0u, 0u};
    params[0].ParameterType = tables ? D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE : D3D12_ROOT_PARAMETER_TYPE_CBV;
    if (tables) params[0].DescriptorTable = {1u, &cbvRange};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.ShaderRegister = 1u;
    params[1].Constants.Num32BitValues = 2u;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = static_cast<UINT>(params.size());
    rootDesc.pParameters = params.data();
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    if (!CompileTestHlsl(shader, "desc_cbv_gpu.hlsl", bytecode) ||
        FAILED(serializeRoot(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, nullptr)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                          IID_PPV_ARGS(&root)))) return 2;
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso)))) return 2;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(),
                                        IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return 2;
    constexpr UINT outputBytes = (kSamples + 1u) * 8u;
    const auto buffer = [&](D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state,
                            D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, outputBytes, 1, 1, 1,
                                DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
        return device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                               IID_PPV_ARGS(&out));
    };
    ComPtr<ID3D12Resource> result, readback;
    if (FAILED(buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, result)) ||
        FAILED(buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                      D3D12_RESOURCE_FLAG_NONE, readback))) return 2;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    Bridge bridge(device.Get());
    constexpr UINT kSlots = 128u;
    std::vector<Bridge::CpuMirrorToken> tokens(kSlots);
    std::unique_ptr<Bridge::Heap> heap;
    std::array<ComPtr<Bridge::DynamicTableLease>, kSamples + 1u> tableLeases;
    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, kSamples + 1u> tableGpu{};
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT64 titleBase = reinterpret_cast<UINT64>(tokens.data());
    const auto slotFor = [&](UINT sample) { return sample < 10u ? 4u + sample : 80u + sample - 10u; };
    const auto resolve = [&](UINT sample, UINT slot) {
        ID3D12DescriptorHeap* nativeHeap = nullptr;
        return SUCCEEDED(bridge.ResolveGpuTableForTranslated(titleBase + UINT64{slot} * inc, 1u,
            tableGpu[sample], &nativeHeap, nullptr, nullptr, &tableLeases[sample], true, true, {})) &&
            tableLeases[sample] && nativeHeap == heap->NativeVisibleHeap();
    };
    if (tables) {
        if (inc != sizeof(Bridge::CpuMirrorToken)) return 2;
        bridge.SetCpuCopyMirrorEnabled(true);
        bridge.SetTranslatedHeapLayout(63u, 0u);
        bridge.SetCbvRestageCallback([](void* ctx, UINT64 addr, UINT bytes,
            D3D12_CONSTANT_BUFFER_VIEW_DESC& desc, Bridge::CbvSnapshotPtr& owner) noexcept {
            return static_cast<pc_compat::ScarlettSrvBackingResolver*>(ctx)->StageConstantBufferView(addr, bytes, desc, owner);
        }, backing.get());
        Bridge::HeapOptions opts{};
        opts.xboxCpu = {titleBase, inc};
        opts.xboxGpu = {titleBase, inc};
        opts.mirrorXboxCpu = true;
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        if (FAILED(bridge.CreateHeap(hd, opts, heap)) || !heap) return 2;
        for (UINT i = 0; i < kSamples; ++i) {
            const UINT version = i % static_cast<UINT>(sizes.size());
            const UINT slot = slotFor(i);
            if (FAILED(bridge.CreateConstantBufferView(&staged[i], {static_cast<SIZE_T>(titleBase + UINT64{slot} * inc)},
                    reinterpret_cast<UINT64>(source[version].data()), sizes[version], owners[i])) ||
                !resolve(i, slot)) return 2;
            owners[i].reset();
            // Overflow tables are immutable copies. Destroy their source slot
            // to ensure only the recording lease owns the old backing.
            if (slot >= 80u) bridge.Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                static_cast<SIZE_T>(titleBase + UINT64{slot} * inc), 1u);
        }
        ID3D12DescriptorHeap* heaps[]{heap->NativeVisibleHeap()};
        list->SetDescriptorHeaps(1u, heaps);
    }
    list->SetComputeRootSignature(root.Get());
    list->SetComputeRootUnorderedAccessView(2, result->GetGPUVirtualAddress());
    const auto dispatch = [&](UINT sample, UINT size, D3D12_GPU_VIRTUAL_ADDRESS va) {
        const UINT args[]{size / 16u - 1u, sample * 8u};
        if (tables) list->SetComputeRootDescriptorTable(0, tableGpu[sample]);
        else list->SetComputeRootConstantBufferView(0, va);
        list->SetComputeRoot32BitConstants(1, 2, args, 0);
        list->Dispatch(1, 1, 1);
    };
    for (UINT i = 0; i < kSamples; ++i)
        dispatch(i, sizes[i % sizes.size()], staged[i].BufferLocation);
    // Mutate the same CPU address while the old snapshots are still recorded.
    std::vector<pc_compat::ScarlettDescriptorBridge::CbvSnapshotPtr> churnOwners;
    if (wrap) {
        std::vector<uint32_t> churn(65536u / sizeof(uint32_t));
        churnOwners.resize(544u);
        for (UINT i = 0; i < 544u; ++i) {
            churn.front() = i + 1u;
            churn.back() = ~i;
            D3D12_CONSTANT_BUFFER_VIEW_DESC ignored{};
            if (FAILED(backing->StageConstantBufferView(reinterpret_cast<UINT64>(churn.data()),
                                                        65536u, ignored, churnOwners[i]))) return 2;
        }
    }
    source[2].front() = 0xAABBCCDDu;
    source[2].back() = 0x11223344u;
    D3D12_CONSTANT_BUFFER_VIEW_DESC changed{};
    pc_compat::ScarlettDescriptorBridge::CbvSnapshotPtr changedOwner;
    if (FAILED(backing->StageConstantBufferView(reinterpret_cast<UINT64>(source[2].data()), sizes[2], changed, changedOwner)))
        return 2;
    if (tables) {
        if (!resolve(kSamples, slotFor(2u)) || tableGpu[kSamples].ptr == tableGpu[2u].ptr) return 2;
        changedOwner.reset();
    }
    dispatch(kSamples, sizes[2], changed.BufferLocation);
    if (wrap) {
        // Resolver Clear must not destroy resources still retained by a recording.
        backing->Clear();
        churnOwners.clear();
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {result.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(readback.Get(), 0, result.Get(), 0, outputBytes);
    if (FAILED(list->Close())) return 2;
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(queue->Signal(fence.Get(), 1))) return 2;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return 2;
    const HRESULT eventHr = fence->SetEventOnCompletion(1, event);
    const DWORD wait = SUCCEEDED(eventHr) ? WaitForSingleObject(event, 30000u) : WAIT_FAILED;
    CloseHandle(event);
    if (wait != WAIT_OBJECT_0 || FAILED(device->GetDeviceRemovedReason())) return 2;
    void* mapped = nullptr;
    const D3D12_RANGE readRange{0, outputBytes};
    if (FAILED(readback->Map(0, &readRange, &mapped)) || !mapped) return 2;
    const auto* words = static_cast<const uint32_t*>(mapped);
    bool match = true;
    for (UINT i = 0; i <= kSamples; ++i) {
        const UINT version = i % sizes.size();
        const uint32_t first = i == kSamples ? 0xAABBCCDDu : 0x12340000u + version;
        const uint32_t last = i == kSamples ? 0x11223344u : 0x98760000u + version;
        if (words[i * 2] != first || words[i * 2 + 1] != last) {
            std::printf("FAIL: DESC-CBV-GPU wrap=%u sample=%u first=%08x/%08x last=%08x/%08x\n",
                        wrap ? 1u : 0u, i, words[i * 2], first, words[i * 2 + 1], last);
            match = false;
        }
    }
    const D3D12_RANGE noWrite{0, 0};
    readback->Unmap(0, &noWrite);
    if (!match) return 1;
    std::printf("PASS: DESC-CBV-GPU concurrent first-touch, 16KiB boundary, mutation, wrap=%u tables=%u\n", wrap ? 1u : 0u, tables ? 1u : 0u);
    return 0;
}

static int TestHalfViewAndCrossThreadCbvActiveSharing()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) || !device) {
        std::puts("DESC-SHARE-01 SKIP: D3D12CreateDevice unavailable");
        return 0;
    }

    auto srvBackingPtr = pc_compat::ScarlettSrvBackingResolver::Create(device.Get(), nullptr);
    if (!srvBackingPtr) {
        std::puts("FAIL: DESC-SHARE-01 srvBacking creation failed");
        return 1;
    }
    auto& srvBacking = *srvBackingPtr;
    alignas(256) std::array<uint32_t, 64u> cbvData{};
    for (uint32_t i = 0u; i < cbvData.size(); ++i) cbvData[i] = 0x13579B00u + i;
    const UINT64 cbvAddr = reinterpret_cast<UINT64>(cbvData.data());
    const UINT cbvBytes = static_cast<UINT>(cbvData.size() * sizeof(uint32_t));

    // 1. Cross-thread CBV staging must publish immediately to L2 AND a persistent
    //    worker thread with a warm (now stale) L1 entry must converge on L2 after
    //    another thread mutates and publishes the CBV (including >16 KiB CBVs).
    D3D12_CONSTANT_BUFFER_VIEW_DESC descA1{};
    D3D12_CONSTANT_BUFFER_VIEW_DESC descB1{};
    D3D12_CONSTANT_BUFFER_VIEW_DESC descA2{};
    D3D12_CONSTANT_BUFFER_VIEW_DESC descB2{};
    Bridge::CbvSnapshotPtr ownerA1, ownerA2, ownerB1, ownerB2, largeOwnerA, largeOwnerB;
    if (FAILED(srvBacking.StageConstantBufferView(cbvAddr, cbvBytes, descA1, ownerA1))) {
        std::puts("FAIL: DESC-SHARE-01 initial CBV stage failed");
        return 1;
    }
    std::atomic<int> workerStep{0};
    std::atomic<int> workerDone{0};
    std::vector<uint32_t> largeCbvData(24576u / sizeof(uint32_t), 0x33445566u);
    const UINT64 largeCbvAddr = reinterpret_cast<UINT64>(largeCbvData.data());
    const UINT largeCbvBytes = static_cast<UINT>(largeCbvData.size() * sizeof(uint32_t));
    D3D12_CONSTANT_BUFFER_VIEW_DESC largeA{}, largeB{};
    std::thread warmWorker([&]() {
        (void)srvBacking.StageConstantBufferView(cbvAddr, cbvBytes, descB1, ownerB1);
        workerDone.store(1, std::memory_order_release);
        while (workerStep.load(std::memory_order_acquire) < 1) {
            std::this_thread::yield();
        }
        // Same persistent thread now has stale descB1 in its TLS L1; must hit L2 for descA2!
        (void)srvBacking.StageConstantBufferView(cbvAddr, cbvBytes, descB2, ownerB2);
        (void)srvBacking.StageConstantBufferView(largeCbvAddr, largeCbvBytes, largeB, largeOwnerB);
        workerDone.store(2, std::memory_order_release);
    });
    while (workerDone.load(std::memory_order_acquire) < 1) {
        std::this_thread::yield();
    }
    if (descB1.BufferLocation == 0ull || descB1.BufferLocation != descA1.BufferLocation) {
        workerStep.store(1, std::memory_order_release);
        warmWorker.join();
        std::printf("FAIL: DESC-SHARE-01 cross-thread CBV VA diverged on initial publish (A=0x%llx B=0x%llx)\n",
            static_cast<unsigned long long>(descA1.BufferLocation),
            static_cast<unsigned long long>(descB1.BufferLocation));
        return 1;
    }
    cbvData[0] ^= 0x55AA55AAu;
    if (FAILED(srvBacking.StageConstantBufferView(cbvAddr, cbvBytes, descA2, ownerA2)) ||
        descA2.BufferLocation == descA1.BufferLocation ||
        FAILED(srvBacking.StageConstantBufferView(largeCbvAddr, largeCbvBytes, largeA, largeOwnerA))) {
        workerStep.store(1, std::memory_order_release);
        warmWorker.join();
        std::puts("FAIL: DESC-SHARE-01 mutated/large CBV stage failed");
        return 1;
    }
    workerStep.store(1, std::memory_order_release);
    warmWorker.join();
    if (descB2.BufferLocation != descA2.BufferLocation) {
        std::printf("FAIL: DESC-SHARE-01 persistent-worker CBV VA diverged after mutation (A=0x%llx B=0x%llx)\n",
            static_cast<unsigned long long>(descA2.BufferLocation),
            static_cast<unsigned long long>(descB2.BufferLocation));
        return 1;
    }
    if (largeB.BufferLocation == 0ull || largeB.BufferLocation != largeA.BufferLocation) {
        std::printf("FAIL: DESC-SHARE-01 >16KiB CBV VA diverged across threads (A=0x%llx B=0x%llx)\n",
            static_cast<unsigned long long>(largeA.BufferLocation),
            static_cast<unsigned long long>(largeB.BufferLocation));
        return 1;
    }

    // 2. Active lease sharing must deduplicate half-view tables AND keep half-view
    //    vs normal-view leases at the same source index cleanly segregated.
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (inc != sizeof(Bridge::CpuMirrorToken)) {
        std::puts("DESC-SHARE-01 SKIP: incompatible descriptor increment");
        return 0;
    }
    constexpr UINT kLogicalSlots = 128u;
    constexpr UINT kViewLimit = 63u; // forces dynamicPool_ and overflows directLimit for idx >= 48
    std::vector<Bridge::CpuMirrorToken> visTokens(kLogicalSlots);
    const UINT64 visBase = reinterpret_cast<UINT64>(visTokens.data());

    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(kViewLimit, 0u);
    bridge.SetCbvRestageCallback(
        [](void* ctx, UINT64 addr, UINT bytes, D3D12_CONSTANT_BUFFER_VIEW_DESC& out, Bridge::CbvSnapshotPtr& owner) noexcept {
            return static_cast<pc_compat::ScarlettSrvBackingResolver*>(ctx)->StageConstantBufferView(addr, bytes, out, owner);
        },
        &srvBacking);
    Bridge::HeapOptions opts{};
    opts.xboxCpu = {visBase, inc};
    opts.xboxGpu = {visBase, inc};
    opts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC hd{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kLogicalSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> visHeap;
    if (FAILED(bridge.CreateHeap(hd, opts, visHeap)) || !visHeap) {
        std::puts("FAIL: DESC-SHARE-01 heap creation failed");
        return 1;
    }

    ComPtr<ID3D12Resource> structBuf;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 4096u;
        bd.Height = 1u;
        bd.DepthOrArraySize = 1u;
        bd.MipLevels = 1u;
        bd.SampleDesc.Count = 1u;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&structBuf)))) {
            std::puts("FAIL: DESC-SHARE-01 buffer creation failed");
            return 1;
        }
    }
    const UINT tblIdx = 80u; // > kViewLimit -> guaranteed dynamicPool_ path
    // Slot 0: typed R16G16B16A16_FLOAT buffer SRV (triggers half-view uint reinterpretation).
    D3D12_SHADER_RESOURCE_VIEW_DESC typedHalfSrv{};
    typedHalfSrv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    typedHalfSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    typedHalfSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    typedHalfSrv.Buffer.FirstElement = 0u;
    typedHalfSrv.Buffer.NumElements = 256u;
    typedHalfSrv.Buffer.StructureByteStride = 0u;
    // Slot 4: structured buffer SRV (positively verified as not needing half-view reinterpretation).
    D3D12_SHADER_RESOURCE_VIEW_DESC structSrv{};
    structSrv.Format = DXGI_FORMAT_UNKNOWN;
    structSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    structSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    structSrv.Buffer.FirstElement = 0u;
    structSrv.Buffer.NumElements = 256u;
    structSrv.Buffer.StructureByteStride = 16u;
    if (FAILED(bridge.CreateShaderResourceView(structBuf.Get(), &typedHalfSrv, {static_cast<SIZE_T>(visBase + (tblIdx + 0u) * inc)})) ||
        FAILED(bridge.CreateShaderResourceView(structBuf.Get(), &structSrv, {static_cast<SIZE_T>(visBase + (tblIdx + 4u) * inc)}))) {
        std::puts("FAIL: DESC-SHARE-01 SRV creation failed");
        return 1;
    }
    // A native D3D12 CBV needs the staged GPU VA, never the title CPU pointer.
    // Preserve the title address in the token so later resolves restage content.
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbvIn = descA2;
    if (FAILED(bridge.CreateConstantBufferView(&cbvIn, {static_cast<SIZE_T>(visBase + (tblIdx + 1u) * inc)}, cbvAddr, cbvBytes)) ||
        FAILED(bridge.CreateConstantBufferView(&cbvIn, {static_cast<SIZE_T>(visBase + (tblIdx + 5u) * inc)}, cbvAddr, cbvBytes))) {
        std::puts("FAIL: DESC-SHARE-01 CBV creation failed");
        return 1;
    }

    const std::array<uint32_t, 1u> halfSlots{0u};
    D3D12_GPU_DESCRIPTOR_HANDLE gpuN1{}, gpuN2{}, gpuH1{}, gpuH2{};
    ComPtr<Bridge::DynamicTableLease> leaseN1, leaseN2, leaseH1, leaseH2;
    const UINT64 tblHandle = visBase + UINT64{tblIdx} * inc;
    if (FAILED(bridge.ResolveGpuTableForTranslated(tblHandle, 2u, gpuN1, nullptr, nullptr, nullptr, &leaseN1, true, true, {})) ||
        FAILED(bridge.ResolveGpuTableForTranslated(tblHandle, 2u, gpuH1, nullptr, nullptr, nullptr, &leaseH1, true, true, halfSlots)) ||
        FAILED(bridge.ResolveGpuTableForTranslated(tblHandle, 2u, gpuN2, nullptr, nullptr, nullptr, &leaseN2, true, true, {})) ||
        FAILED(bridge.ResolveGpuTableForTranslated(tblHandle, 2u, gpuH2, nullptr, nullptr, nullptr, &leaseH2, true, true, halfSlots))) {
        std::puts("FAIL: DESC-SHARE-01 resolve failed");
        return 1;
    }
    if (!leaseN1 || !leaseH1 || leaseN1.Get() == leaseH1.Get()) {
        std::puts("FAIL: DESC-SHARE-01 half-view and normal-view falsely aliased");
        return 1;
    }
    if (leaseN2.Get() != leaseN1.Get() || leaseH2.Get() != leaseH1.Get()) {
        std::puts("FAIL: DESC-SHARE-01 active lease sharing failed for normal/half-view tables");
        return 1;
    }
    // Non-reinterpretable structured SRV table must positively verify no-twin and share
    // directly with normal resolves even when shader metadata lists slot 0 in halfSlots.
    D3D12_GPU_DESCRIPTOR_HANDLE gpuS1{}, gpuS2{};
    ComPtr<Bridge::DynamicTableLease> leaseS1, leaseS2;
    const UINT64 structTblHandle = visBase + UINT64{tblIdx + 4u} * inc;
    if (FAILED(bridge.ResolveGpuTableForTranslated(structTblHandle, 2u, gpuS1, nullptr, nullptr, nullptr, &leaseS1, true, true, {})) ||
        FAILED(bridge.ResolveGpuTableForTranslated(structTblHandle, 2u, gpuS2, nullptr, nullptr, nullptr, &leaseS2, true, true, halfSlots)) ||
        !leaseS1 || leaseS2.Get() != leaseS1.Get()) {
        std::puts("FAIL: DESC-SHARE-01 verified non-half table failed to share with normal lease");
        return 1;
    }
    // Keep all previous leases alive (not yet submitted). A changed CBV at
    // the same title address must not share the old table's active lease.
    cbvData[0] ^= 0xA5A5A5A5u;
    D3D12_GPU_DESCRIPTOR_HANDLE gpuChanged{};
    ComPtr<Bridge::DynamicTableLease> changedLease;
    if (FAILED(bridge.ResolveGpuTableForTranslated(tblHandle, 2u, gpuChanged, nullptr, nullptr, nullptr,
                                                    &changedLease, true, true, halfSlots)) ||
        !changedLease || changedLease.Get() == leaseH1.Get() || gpuChanged.ptr == gpuH1.ptr) {
        std::puts("FAIL: DESC-SHARE-01 changed CBV aliased an unsubmitted half-view lease");
        return 1;
    }
    std::puts("PASS: DESC-SHARE-01 cross-thread CBV L2 immediate publish and half-view active lease sharing");
    return 0;
}

static int TestNativeBackingRetirement()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        return 2;
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, 65536u, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> native;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&native)))) return 2;
    auto registry = ScarlettResourceAddressRegistry::Create();
    auto state = std::make_shared<ResourceLifecycleState>();
    auto budget = std::make_shared<ScarlettVramBudget>();
    state->vramBudget = budget;
    const auto retire = +[](void* ctx, ID3D12Resource* resource) noexcept {
        GpuWrittenResourceTracker::Instance().RetireNativeResource(resource);
        static_cast<ResourceLifecycleState*>(ctx)->nativeBufferGpuVas.Unregister(resource);
    };
    const auto check = [](bool good, const char* reason) {
        if (!good) std::printf("FAIL BACKING-RETIRE: %s\n", reason);
        return good;
    };
    auto* const identity = native.Get();
    const UINT64 gpuVa = native->GetGPUVirtualAddress();
    const UINT64 a = 0x1900000000ull, b = a + 65536;
    if (!registry || !check(ScarlettBackingBudgetTag::AttachResource(native.Get(), budget,
        desc.Width, true, state, retire) == S_OK, "attach native tag") ||
        !check(ScarlettBackingBudgetTag::AttachResource(native.Get(), budget,
        0, false, state, retire) == S_FALSE, "uncharged alias reuses tag"))
        return 1;
    state->nativeBufferGpuVas.Register(identity, gpuVa, desc.Width);
    auto wrap = [&](UINT64 base, ComPtr<ID3D12Resource>& out) {
        ScarlettResourceDestroyHook hook{&ScarlettDevice::OnScarlettResourceDestroyed,
            state, nullptr};
        return SUCCEEDED(ScarlettResource::Wrap(identity, base, desc.Width, true,
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(out.GetAddressOf()),
            registry, &desc, std::move(hook)));
    };
    // Test a deterministic overlap of real proxy destruction and registry
    // re-registration. The destroy callback pauses after the VA mutation,
    // so the test does not depend on thread scheduling luck.
    struct PausedCleanup {
        ResourceLifecycleState* state;
        HANDLE entered;
        HANDLE proceed;
        std::atomic<bool> finished{false};
    } paused{state.get(), CreateEventW(nullptr, TRUE, FALSE, nullptr),
             CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!paused.entered || !paused.proceed) {
        if (paused.entered) CloseHandle(paused.entered);
        if (paused.proceed) CloseHandle(paused.proceed);
        return 2;
    }
    // Exercise the real device cleanup against a populated page directory
    // as well as the registry. It must withdraw the removed VA only.
    auto directory = std::make_shared<ScarlettTranslatedPageDirectory>();
    ScarlettTranslatedPageDirectory::Config dirConfig{};
    dirConfig.maxCopies = 8;
    dirConfig.useSharedWriteWatchJournal = false;
    if (FAILED(directory->Initialize(device.Get(), registry, {}, nullptr, dirConfig))) {
        CloseHandle(paused.entered);
        CloseHandle(paused.proceed);
        return 2;
    }
    state->translatedPageDirectory = directory;
    ComPtr<ID3D12Resource> pending, survivor, unrelated;
    ScarlettResourceDestroyHook pausedHook{};
    pausedHook.ctx = &paused;
    pausedHook.owner = state;
    pausedHook.fn = +[](void* ctx, ID3D12Resource* resource,
                        const ScarlettResourceRetirement& retirement) noexcept {
        auto& pause = *static_cast<PausedCleanup*>(ctx);
        SetEvent(pause.entered);
        if (WaitForSingleObject(pause.proceed, 10000) == WAIT_OBJECT_0) {
            ScarlettDevice::OnScarlettResourceDestroyed(pause.state, resource, retirement);
            pause.finished.store(true, std::memory_order_release);
        }
    };
    if (FAILED(ScarlettResource::Wrap(identity, a, desc.Width, true,
            IID_PPV_ARGS(&pending), registry, &desc, std::move(pausedHook))) ||
        !wrap(b, survivor) ||
        !directory->RegisterTitleBuffer(identity, a, desc.Width, true) ||
        !directory->RegisterTitleBuffer(identity, b, desc.Width, true) ||
        FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&unrelated)))) {
        SetEvent(paused.proceed);
        pending.Reset();
        CloseHandle(paused.entered);
        CloseHandle(paused.proceed);
        return 2;
    }
    std::thread retireThread([&] { pending.Reset(); });
    const bool entered = WaitForSingleObject(paused.entered, 10000) == WAIT_OBJECT_0;
    bool gateCorrect = false;
    if (entered) {
        ScarlettResourceAddressRegistry::ResolvedEntry live{};
        const bool survivorVisible = registry->ResolveAny(b, live) && live.native.Get() == identity;
        const bool removedInvisible = !registry->ResolveAny(a, live);
        auto rejected = registry->Register(a, desc.Width, identity, &desc);
        auto unrelatedBinding = registry->Register(a, desc.Width, unrelated.Get(), &desc);
        auto deferred = registry->RegisterLazy(a + 2 * desc.Width, desc.Width, unrelated.Get(), desc);
        const bool lazyBlocked = deferred.Valid() && !deferred.AttachNative(identity, &desc);
        ComPtr<ID3D12Resource> retry;
        const bool proxyBlocked = !wrap(a, retry) && !retry;
        gateCorrect = survivorVisible && removedInvisible && !rejected.Valid() &&
            unrelatedBinding.Valid() && lazyBlocked && proxyBlocked;
    }
    SetEvent(paused.proceed);
    retireThread.join();
    CloseHandle(paused.entered);
    CloseHandle(paused.proceed);
    if (!check(entered && gateCorrect && paused.finished.load(std::memory_order_acquire),
        "concurrent cleanup excludes only the retiring native registration")) return 1;
    translated_shader_cache::PageDirectoryEntry oldEntry{}, survivorEntry{};
    const UINT64 pageBytes = ScarlettTranslatedPageDirectory::kPageBytes;
    if (!check(!directory->LookupPageEntry(a / pageBytes, oldEntry) &&
               directory->LookupPageEntry(b / pageBytes, survivorEntry) &&
               directory->IsWritableTitleBufferRange(b, desc.Width, identity, 0),
        "retiring alias removed from page directory, surviving alias remains writable")) return 1;
    ComPtr<ID3D12Resource> rebound;
    if (!check(wrap(a, rebound) && directory->RegisterTitleBuffer(identity, a, desc.Width, true),
        "re-registration after cleanup")) return 1;
    if (!check(directory->LookupPageEntry(a / pageBytes, oldEntry) &&
               oldEntry.copyIndexAndFlags == survivorEntry.copyIndexAndFlags &&
               oldEntry.byteOffsetInCopy == survivorEntry.byteOffsetInCopy,
        "rebound VA shares surviving raw UAV slot")) return 1;
    rebound.Reset();
    if (!check(!directory->LookupPageEntry(a / pageBytes, oldEntry) &&
               directory->LookupPageEntry(b / pageBytes, survivorEntry),
        "rebound unlink leaves surviving raw UAV")) return 1;
    survivor.Reset();
    if (!check(directory->SnapshotStats().titleBufferCopyCount == 0,
        "last alias retires page-directory backing")) return 1;
    state->translatedPageDirectory.reset();
    directory->Shutdown();

    // Multiple removal tokens protect the same backing independently. A
    // registry clear must not discard a still-live cleanup exclusion.
    auto ra = registry->Register(a, desc.Width, identity, &desc);
    auto rb = registry->Register(b, desc.Width, identity, &desc);
    auto removalA = ra.Reset();
    auto removalB = rb.Reset();
    if (!check(removalA.native == identity && removalB.native == identity &&
        removalA.remainingNativeBindings == 1 && removalB.remainingNativeBindings == 0,
        "overlapping retirement transactions")) return 1;
    removalA.retirement.reset();
    registry->Clear();
    if (!check(!registry->Register(a, desc.Width, identity, &desc).Valid(),
        "remaining retirement survives clear")) return 1;
    removalB.retirement.reset();
    auto deferred = registry->RegisterLazy(a, desc.Width, unrelated.Get(), desc);
    if (!check(deferred.Valid() && deferred.AttachNative(identity, &desc),
        "lazy attach succeeds after retirement completion")) return 1;
    deferred.Reset();
    std::puts("PASS: concurrent registered alias retirement excludes rebind and lazy attach; surviving raw UAV and unrelated registrations remain valid");

    // A stale secondary token must not publish the primary alone.
    auto stale = registry->RegisterLazy(a, desc.Width, unrelated.Get(), desc);
    registry->Clear();
    auto fresh = registry->RegisterLazy(b, desc.Width, unrelated.Get(), desc);
    ScarlettResourceAddressRegistry::SpanMetadata meta{};
    if (!check(fresh.Valid() && !registry->AttachNativeBindings(fresh, &stale, identity, &desc) &&
        registry->TryPeekAnyMetadata(b, meta) && !meta.hasNative,
        "stale secondary token leaves primary deferred")) return 1;
    fresh.Reset();
    stale.Reset();

    // A real lazy proxy has both an explicit title VA and a separately
    // reserved CPU shadow when that VA is not writable on the host.
    auto gate = registry->Register(a + 4 * desc.Width, desc.Width, identity, &desc);
    auto retiring = gate.Reset();
    ScarlettResourceLazySpec spec{};
    spec.ctx = identity;
    spec.desktopDevice = device.Get();
    spec.nativeDesc = desc;
    spec.estBytes = desc.Width;
    spec.fn = +[](void* ctx, ScarlettResource&, ScarlettResourceMaterialization& result) noexcept -> HRESULT {
        result.native = static_cast<ID3D12Resource*>(ctx);
        return S_OK;
    };
    ScarlettResourceDestroyHook lazyHook{};
    lazyHook.owner = state;
    lazyHook.fn = &ScarlettDevice::OnScarlettResourceDestroyed;
    lazyHook.lazyDestroyFn = &ScarlettDevice::OnScarlettLazyResourceDestroyed;
    lazyHook.lazyDeferredBytes = desc.Width;
    budget->RecordLazyUmaAlloc(desc.Width);
    ComPtr<ID3D12Resource> lazy;
    if (FAILED(ScarlettResource::CreateLazy(spec, a, desc.Width, true, IID_PPV_ARGS(&lazy),
        registry, &desc, std::move(lazyHook)))) return 2;
    auto* proxy = ScarlettResource::TryFromResource(lazy.Get());
    void* shadow = nullptr;
    if (!check(proxy && SUCCEEDED(lazy->Map(0, nullptr, &shadow)) && shadow,
        "lazy proxy reserves second VA")) return 1;
    const auto shadowVa = reinterpret_cast<UINT64>(shadow);
    if (!check(shadowVa != a, "separate owned backing")) return 1;
    if (!check(!proxy->EnsureNative() && !proxy->IsMaterialized() &&
        registry->TryPeekAnyMetadata(a, meta) && !meta.hasNative &&
        registry->TryPeekAnyMetadata(shadowVa, meta) && !meta.hasNative &&
        budget->SnapshotStats().liveLazyDeferredUmaBytes == desc.Width &&
        budget->SnapshotStats().liveUmaL1Bytes == desc.Width,
        "failed materialization preserves both deferred bindings and estimate")) return 1;
    retiring.retirement.reset();
    if (!check(proxy->EnsureNative() == identity && proxy->IsMaterialized() &&
        registry->TryPeekAnyMetadata(a, meta) && meta.nativeIdentity == reinterpret_cast<UINT64>(identity) &&
        registry->TryPeekAnyMetadata(shadowVa, meta) && meta.nativeIdentity == reinterpret_cast<UINT64>(identity) &&
        budget->SnapshotStats().liveLazyDeferredUmaBytes == 0,
        "retry atomically publishes both bindings and releases deferred charge")) return 1;
    lazy->Unmap(0, nullptr);
    lazy.Reset();
    if (!check(budget->SnapshotStats().liveLazyDeferredUmaBytes == 0 &&
        budget->SnapshotStats().liveUmaL1Bytes == desc.Width,
        "destruction does not subtract deferred or native charge twice")) return 1;
    std::puts("PASS: lazy two-VA attachment is transactional; failed publication preserves deferred charge, retry releases it once");

    // Real texture proxies with no title VA used to purge native
    // coherency metadata on every release. Check the notification and
    // gate with a mix of VA, unbound and materialized lazy owners.
    D3D12_RESOURCE_DESC textureDesc = desc;
    textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    textureDesc.Width = 64;
    textureDesc.Height = 64;
    textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    textureDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ComPtr<ID3D12Resource> texture, unbound, bound, lazyUnbound;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &textureDesc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture)))) return 2;
    static unsigned textureNotifications = 0;
    static ID3D12Resource* observedTexture = nullptr;
    textureNotifications = 0;
    observedTexture = texture.Get();
    struct RestoreHook {
        ScarlettResourceAddressRegistry::NativeUnregisterHookFn old;
        ~RestoreHook() { ScarlettResourceAddressRegistry::SetNativeUnregisterHook(old); }
    } restore{ScarlettResourceAddressRegistry::GetNativeUnregisterHook()};
    ScarlettResourceAddressRegistry::SetNativeUnregisterHook(+[](ID3D12Resource* n) noexcept {
        if (n == observedTexture) ++textureNotifications;
    });
    if (FAILED(ScarlettResource::Wrap(texture.Get(), 0, desc.Width, true,
        IID_PPV_ARGS(&unbound), registry, &textureDesc)) ||
        FAILED(ScarlettResource::Wrap(texture.Get(), a, desc.Width, true,
        IID_PPV_ARGS(&bound), registry, &textureDesc))) return 2;
    auto texSpec = spec;
    texSpec.ctx = texture.Get();
    texSpec.nativeDesc = textureDesc;
    if (FAILED(ScarlettResource::CreateLazy(texSpec, 0, desc.Width, true,
        IID_PPV_ARGS(&lazyUnbound), registry, &textureDesc))) return 2;
    auto* lazyTex = ScarlettResource::TryFromResource(lazyUnbound.Get());
    if (!check(lazyTex && lazyTex->EnsureNative() == texture.Get(), "zero-VA lazy owner published")) return 1;
    bound.Reset();
    if (!check(textureNotifications == 0, "last VA release preserves unbound texture owners")) return 1;
    unbound.Reset();
    if (!check(textureNotifications == 0, "unbound eager owner release preserves lazy owner")) return 1;
    lazyUnbound.Reset();
    if (!check(textureNotifications == 1, "last zero-VA owner triggers exactly one native texture notification")) return 1;

    // A zero-VA-only retirement must exclude even a new zero-VA wrap.
    if (!check(registry->AcquireNativeOwner(texture.Get()), "acquire owner without VA")) return 1;
    auto zeroRemoval = registry->ReleaseNativeOwner(texture.Get(), true);
    if (!check(zeroRemoval.retirement && !registry->AcquireNativeOwner(texture.Get()) &&
        FAILED(ScarlettResource::Wrap(texture.Get(), 0, desc.Width, true,
            IID_PPV_ARGS(&unbound), registry, &textureDesc)) && !unbound,
        "zero-VA retirement closes owner registration gate")) return 1;
    registry->Clear();
    if (!check(!registry->AcquireNativeOwner(texture.Get()), "clear preserves zero-VA retirement")) return 1;
    zeroRemoval.retirement.reset();
    if (!check(SUCCEEDED(ScarlettResource::Wrap(texture.Get(), 0, desc.Width, true,
        IID_PPV_ARGS(&unbound), registry, &textureDesc)), "zero-VA rebind after cleanup")) return 1;
    unbound.Reset();
    std::puts("PASS: zero-VA eager and lazy owners preserve texture identity until final owner; retirement gate covers addressless rebind");

    ComPtr<ID3D12Resource> first, sameBase, second;
    if (!wrap(a, first) || !wrap(a, sameBase) || !wrap(b, second)) return 2;
    auto& tracker = GpuWrittenResourceTracker::Instance();
    tracker.MarkWritten(identity, 16, 32);
    const auto epoch = tracker.QueryWriteEpoch(identity);
    if (!check(epoch != 0, "initial ownership epoch")) return 1;
    first.Reset();
    if (!check(tracker.QueryWriteEpoch(identity) == epoch, "same-base release preserves GPU ownership")) return 1;
    ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    if (!check(registry->ResolveAny(a, resolved) && resolved.native.Get() == identity,
        "same-base binding survives")) return 1;
    resolved = {};
    sameBase.Reset();
    if (!check(!registry->ResolveAny(a, resolved), "last same-base binding removed") ||
        !check(registry->ResolveAny(b, resolved), "other VA survives") ||
        !check(tracker.QueryOwnership(identity, 16, 16).rangeWritten, "alias retains written range")) return 1;
    resolved = {};
    second.Reset();
    UINT64 remaining = 0;
    if (!check(!registry->ResolveAny(b, resolved), "final VA removed") ||
        !check(tracker.QueryWriteEpoch(identity) == epoch, "native reference retains ownership after all proxies") ||
        !check(state->nativeBufferGpuVas.TryResolve(gpuVa, remaining) && remaining == desc.Width,
               "native VA index remains until backing retirement") ||
        !check(budget->SnapshotStats().liveUmaL1Bytes == desc.Width, "budget retained")) return 1;
    native.Reset();
    if (!check(tracker.QueryWriteEpoch(identity) == 0, "final native release retires tracker identity") ||
        !check(!state->nativeBufferGpuVas.TryResolve(gpuVa, remaining), "final native release retires native VA") ||
        !check(budget->SnapshotStats().liveUmaL1Bytes == 0, "final native release frees budget")) return 1;
    std::puts("PASS: same-base and distinct VA proxy retirement preserves native GPU ownership, VA and budget until COM release");

    auto& aliases = memory::ResourceAliasManager::Instance();
    auto shadowTwin = aliases.GetOrCreateShadowUavTwin(device.Get(), state, budget, unrelated.Get(), desc);
    if (!check(shadowTwin && shadowTwin.Get() != unrelated.Get(), "create an internal UAV shadow")) return 1;
    ID3D12Resource* const shadowIdentity = shadowTwin.Get();
    tracker.MarkWritten(shadowIdentity, 16u, 32u);
    const auto shadowEpoch = tracker.QueryWriteEpoch(shadowIdentity);
    // An outstanding native reference represents the one retained by a
    // recorded command list after the last title reference to the source goes away.
    aliases.EraseShadowTwinsForSource(unrelated.Get());
    if (!check(shadowEpoch != 0 && tracker.QueryWriteEpoch(shadowIdentity) == shadowEpoch,
        "evicting the UAV shadow preserves a retained native writer")) return 1;
    shadowTwin.Reset();
    if (!check(tracker.QueryWriteEpoch(shadowIdentity) == 0,
        "final UAV shadow release retires its writer identity")) return 1;

    memory::UnalignedRawShadowCache rawShadows;
    Microsoft::WRL::ComPtr<ID3D12Resource> rawShadow;
    if (!check(rawShadows.GetOrCreate(device.Get(), unrelated.Get(), 4u, 64u, true, rawShadow, false),
        "create an internal unaligned UAV shadow")) return 1;
    ID3D12Resource* const rawIdentity = rawShadow.Get();
    tracker.MarkWritten(rawIdentity, 0u, 64u);
    if (!check(tracker.QueryOwnership(rawIdentity, 0u, 64u).rangeWritten,
        "track writes to the unaligned UAV shadow")) return 1;
    rawShadow.Reset();
    if (!check(rawShadows.ForgetResource(unrelated.Get()), "recycle an unused UAV shadow") ||
        !check(rawShadows.GetOrCreate(device.Get(), unrelated.Get(), 8u, 64u, true, rawShadow, false),
            "reuse the allocation for a different source range") ||
        !check(rawShadow.Get() == rawIdentity && tracker.QueryWriteEpoch(rawIdentity) == 0,
            "recycled native allocation starts with fresh writer identity")) return 1;
    tracker.MarkWritten(rawIdentity, 0u, 64u);
    rawShadow.Reset();
    rawShadows.TrimTo(0ull);
    if (!check(tracker.QueryWriteEpoch(rawIdentity) == 0,
        "trimming the last native unaligned UAV reference retires its writer identity")) return 1;
    std::puts("PASS: internal UAV shadows retire GPU ownership at final native release");
    return 0;
}

// Submit a real raw-UAV consumer behind an unsignaled GPU queue fence.
// Unregister two native backings while that consumer is pending, then verify
// both descriptor slots and allocation lifetimes survive until completion.
static int TestNativeSlotSubmissionRetirement(bool useArena = false)
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;
    using Directory = ScarlettTranslatedPageDirectory;
    const auto check = [](bool ok, const char* where) {
        if (!ok) std::printf("FAIL NATIVE-SLOT-RETIRE: %s\n", where);
        return ok;
    };
    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto create = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    const auto serialize = dll ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(dll, "D3D12SerializeRootSignature")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!create || !serialize || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return 2;
    constexpr UINT64 bytes = Directory::kPageBytes;
    const UINT64 arenaBytes = useArena ? 16ull * 1024ull * 1024ull : bytes;
    const UINT64 va[2]{0x1900000000ull, 0x1900000000ull + arenaBytes};
    constexpr UINT values[2]{0x1234abcdu, 0x9876fedcu};
    struct TitleAllocation {
        void* ptr = nullptr;
        ~TitleAllocation() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
    } title;
    if (useArena) {
        title.ptr = VirtualAlloc(reinterpret_cast<void*>(va[0]), 2 * arenaBytes,
            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!title.ptr) return 2;
        auto* words = static_cast<UINT*>(title.ptr);
        for (UINT64 i = 0; i < 2 * arenaBytes / sizeof(UINT); ++i)
            words[i] = 0x654321abu ^ static_cast<UINT>(i * 0x9e3779b9u);
        for (UINT i = 0; i < 2; ++i)
            std::memcpy(reinterpret_cast<void*>(va[i]), &values[i], sizeof(UINT));
    }
    const auto makeBuffer = [&](D3D12_HEAP_TYPE heapType, UINT64 size, D3D12_RESOURCE_FLAGS flags,
                                D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& buffer) {
        const D3D12_HEAP_PROPERTIES hp{heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        const D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size,
            1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            state, nullptr, IID_PPV_ARGS(&buffer)));
    };
    ComPtr<ID3D12Resource> buffers[2], upload, output, readback;
    auto budget = std::make_shared<ScarlettVramBudget>();
    struct PrimaryBudgetScope {
        std::shared_ptr<ScarlettVramBudget> old = ScarlettVramBudget::GetPrimaryInstance();
        ~PrimaryBudgetScope() { ScarlettVramBudget::SetPrimaryInstance(old); }
    } primary;
    if (useArena) ScarlettVramBudget::SetPrimaryInstance(budget);
    Directory directory;
    Directory::Config config{};
    config.maxCopies = useArena ? 2u : 8u;
    config.arenaBytes = arenaBytes;
    config.maxArenaPages = static_cast<UINT>(2 * arenaBytes / bytes);
    config.useSharedWriteWatchJournal = false;
    if (FAILED(directory.Initialize(device.Get(), {}, {}, nullptr, config))) return 2;
    const UINT64 initialInternalBytes = budget->SnapshotStats().liveInternalL1Bytes;
    if (useArena) {
        for (UINT64 addr = va[0]; addr < va[0] + 2 * arenaBytes; addr += bytes)
            if (!directory.MapPage(addr / bytes)) return 2;
        if (!check(directory.SnapshotStats().arenaGpuBytes == 2 * arenaBytes,
                   "two real 16 MiB arena allocations")) return 1;
    }
    for (UINT i = 0; i < 2 && !useArena; ++i) {
        if (!makeBuffer(D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COMMON, buffers[i]) ||
            FAILED(ScarlettBackingBudgetTag::Attach(buffers[i].Get(), budget, bytes, true)) ||
            !directory.RegisterTitleBuffer(buffers[i].Get(), va[i], bytes, true)) return 2;
    }
    if (!makeBuffer(D3D12_HEAP_TYPE_UPLOAD, sizeof(values), D3D12_RESOURCE_FLAG_NONE,
                    D3D12_RESOURCE_STATE_GENERIC_READ, upload) ||
        !makeBuffer(D3D12_HEAP_TYPE_DEFAULT, sizeof(values), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COMMON, output) ||
        !makeBuffer(D3D12_HEAP_TYPE_READBACK, sizeof(values), D3D12_RESOURCE_FLAG_NONE,
                    D3D12_RESOURCE_STATE_COPY_DEST, readback)) return 2;
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0,0};
    if (FAILED(upload->Map(0, &noRead, &mapped))) return 2;
    std::memcpy(mapped, values, sizeof(values));
    upload->Unmap(0, nullptr);
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 9,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ComPtr<ID3D12DescriptorHeap> heap;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return 2;
    Directory::HeapRunAllocation run{};
    run.visibleHeap = heap.Get();
    run.cpuStart = heap->GetCPUDescriptorHandleForHeapStart();
    run.descriptorIncrement = device->GetDescriptorHandleIncrementSize(hd.Type);
    run.slotCount = hd.NumDescriptors;
    if (FAILED(directory.RegisterHeapRun(run)) || !directory.BuildBindingForHeap(heap.Get()).ready) return 2;
    UINT indices[2]{};
    for (UINT i = 0; i < 2; ++i) {
        translated_shader_cache::PageDirectoryEntry entry{};
        if (!directory.LookupPageEntry(va[i] / bytes, entry)) return 1;
        indices[i] = translated_shader_cache::DecodePageDirectoryCopyIndex(entry.copyIndexAndFlags);
        if (!indices[i]) return 1;
    }
    static constexpr char shader[] =
        "RWByteAddressBuffer a : register(u0); RWByteAddressBuffer b : register(u1);"
        "RWByteAddressBuffer dst : register(u2);"
        "[numthreads(1,1,1)] void main(){dst.Store2(0,uint2(a.Load(0),b.Load(0)));}";
    std::vector<uint8_t> code;
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    D3D12_ROOT_PARAMETER params[3]{};
    for (UINT i = 0; i < 2; ++i) {
        ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[i].NumDescriptors = 1;
        ranges[i].BaseShaderRegister = i;
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i].DescriptorTable = {1, &ranges[i]};
    }
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].Descriptor.ShaderRegister = 2;
    const D3D12_ROOT_SIGNATURE_DESC rsDesc{3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    if (!CompileTestHlsl(shader, "native_slot_retire.hlsl", code) ||
        FAILED(serialize(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, nullptr)) ||
        FAILED(device->CreateRootSignature(0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
                                           IID_PPV_ARGS(&root)))) return 2;
    D3D12_COMPUTE_PIPELINE_STATE_DESC psDesc{};
    psDesc.pRootSignature = root.Get();
    psDesc.CS = {code.data(), code.size()};
    if (FAILED(device->CreateComputePipelineState(&psDesc, IID_PPV_ARGS(&pso)))) return 2;
    D3D12_COMMAND_QUEUE_DESC qd{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence, gate;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)))) return 2;
    const auto wait = [&](UINT64 value) {
        const ULONGLONG start = GetTickCount64();
        while (fence->GetCompletedValue() < value && GetTickCount64() - start < 10000) Sleep(1);
        return fence->GetCompletedValue() == value && SUCCEEDED(device->GetDeviceRemovedReason());
    };
    if (!useArena)
        for (UINT i = 0; i < 2; ++i) list->CopyBufferRegion(buffers[i].Get(), 0, upload.Get(), i * 4, 4);
    // Compare every byte of the large, multi-chunk upload (not only offset
    // zero of each slab used by the descriptor-retirement shader).
    ComPtr<ID3D12Resource> fullReadback, arenaSources[2];
    if (useArena) {
        if (!makeBuffer(D3D12_HEAP_TYPE_READBACK, 2 * arenaBytes, D3D12_RESOURCE_FLAG_NONE,
                        D3D12_RESOURCE_STATE_COPY_DEST, fullReadback)) return 2;
        for (UINT i = 0; i < 2; ++i) {
            arenaSources[i] = directory.ArenaResourceForTesting(va[i] / bytes);
            if (!arenaSources[i]) return 2;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {arenaSources[i].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
            list->ResourceBarrier(1, &b);
            list->CopyBufferRegion(fullReadback.Get(), i * arenaBytes, arenaSources[i].Get(), 0, arenaBytes);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list->ResourceBarrier(1, &b);
        }
    }
    Directory::SubmissionUpload initial;
    if (directory.PrepareSubmissionUpload(qd.Type, initial) != S_OK ||
        !initial.list || FAILED(list->Close())) return 2;
    ID3D12CommandList* setup[]{initial.list.Get(), list.Get()};
    queue->ExecuteCommandLists(2, setup);
    if (FAILED(queue->Signal(fence.Get(), 1)) || !wait(1)) return 1;
    initial = {};
    if (useArena) {
        const D3D12_RANGE allBytes{0, static_cast<SIZE_T>(2 * arenaBytes)};
        if (FAILED(fullReadback->Map(0, &allBytes, &mapped)) || !mapped) return 2;
        const bool exactFull = std::memcmp(mapped, title.ptr, static_cast<size_t>(2 * arenaBytes)) == 0;
        fullReadback->Unmap(0, &noRead);
        fullReadback.Reset();
        for (auto& source : arenaSources) source.Reset();
        if (!check(exactFull && directory.SnapshotStats().uploadSnapshotDecommittedBytes >= 2 * arenaBytes,
                "32 MiB initial snapshot decommitted in chunks; full GPU readback exact")) return 1;
        std::puts("PASS: 32 MiB upload snapshot decommitted in staging-sized chunks; all GPU bytes exact");
    }
    const auto recordConsumer = [&]() {
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), pso.Get()))) return false;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        list->ResourceBarrier(1, &barrier);
        ID3D12DescriptorHeap* heaps[]{heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root.Get());
        for (UINT i = 0; i < 2; ++i) {
            auto h = heap->GetGPUDescriptorHandleForHeapStart();
            h.ptr += UINT64{indices[i]} * run.descriptorIncrement;
            list->SetComputeRootDescriptorTable(i, h);
        }
        list->SetComputeRootUnorderedAccessView(2, output->GetGPUVirtualAddress());
        list->Dispatch(1, 1, 1);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &barrier);
        list->CopyBufferRegion(readback.Get(), 0, output.Get(), 0, sizeof(values));
        return SUCCEEDED(list->Close());
    };
    Directory::SubmissionUpload consumer;
    if (!check(directory.PrepareSubmissionUpload(qd.Type, consumer, nullptr, {}, true) == S_FALSE &&
               !consumer.list && consumer.nativeLifetime, "clean submission retains a native epoch") ||
        !recordConsumer()) return 1;
    if (FAILED(queue->Wait(gate.Get(), 1))) return 2;
    ID3D12CommandList* work[]{list.Get()};
    queue->ExecuteCommandLists(1, work);
    const HRESULT signaled = queue->Signal(fence.Get(), 2);
    if (useArena) {
        // All recorded pages have no explicit leases in this synthetic raw
        // descriptor consumer. The submission epoch alone must protect the
        // retired arena, just as for late shader-directory lookups.
        bool unmapped = true;
        for (UINT64 end = va[0] + 2 * arenaBytes; end > va[0]; end -= bytes)
            unmapped &= directory.UnmapArenaPage((end - bytes) / bytes);
        directory.TrimEmptyArenas(1);
        directory.TrimEmptyArenas(61);
        const auto pending = directory.SnapshotStats();
        const bool retained = pending.arenaGpuBytes == arenaBytes &&
            pending.arenaRetiredGpuBytes == arenaBytes &&
            budget->SnapshotStats().liveInternalL1Bytes == initialInternalBytes + 2 * arenaBytes;
        // Refill the warm slab. The retired copy index must not be reused
        // while the old raw UAV consumer remains blocked.
        bool mappedWarm = true;
        for (UINT64 addr = va[0]; addr < va[0] + arenaBytes; addr += bytes)
            mappedWarm &= directory.MapPage(addr / bytes);
        const bool blocked = !directory.MapPage(va[1] / bytes);
        if (FAILED(gate->Signal(1)) || FAILED(signaled) || !wait(2)) return 1;
        if (!check(unmapped && retained && mappedWarm && blocked,
                   "retired arena stays charged and its descriptor is not reused before fence")) return 1;
        if (FAILED(readback->Map(0, nullptr, &mapped))) return 2;
        const bool oldExact = std::memcmp(mapped, values, sizeof(values)) == 0;
        readback->Unmap(0, &noRead);
        if (!check(oldExact, "in-flight arena raw UAV reads remain exact")) return 1;
        consumer.nativeLifetime.Reset();
        if (!check(budget->SnapshotStats().liveInternalL1Bytes == initialInternalBytes + arenaBytes &&
                   directory.SnapshotStats().arenaRetiredGpuBytes == 0,
                   "actual native allocation charge falls by 16 MiB after fence")) return 1;
        // Allocate in the same two-copy budget. The dormant descriptor must
        // be republished to the new native resource rather than consuming a
        // third index or leaving a stale/null raw UAV.
        constexpr UINT replacement = 0xaabbccddu;
        std::memcpy(reinterpret_cast<void*>(va[1]), &replacement, sizeof(replacement));
        if (!directory.MapPage(va[1] / bytes)) return 1;
        translated_shader_cache::PageDirectoryEntry newEntry{};
        if (!check(directory.LookupPageEntry(va[1] / bytes, newEntry) &&
                   translated_shader_cache::DecodePageDirectoryCopyIndex(newEntry.copyIndexAndFlags) == indices[1] &&
                   directory.SnapshotStats().copyCount == 2 &&
                   directory.SnapshotStats().arenaGpuBytes == 2 * arenaBytes,
                   "retired copy index reused under fixed descriptor budget")) return 1;
        Directory::SubmissionUpload replacementUpload;
        if (directory.PrepareSubmissionUpload(qd.Type, replacementUpload, nullptr, {}, true) != S_OK ||
            !recordConsumer()) return 1;
        ID3D12CommandList* replaceWork[]{replacementUpload.list.Get(), list.Get()};
        queue->ExecuteCommandLists(2, replaceWork);
        if (FAILED(queue->Signal(fence.Get(), 3)) || !wait(3)) return 1;
        if (FAILED(readback->Map(0, nullptr, &mapped))) return 2;
        const UINT expected[]{values[0], replacement};
        const bool newExact = std::memcmp(mapped, expected, sizeof(expected)) == 0;
        readback->Unmap(0, &noRead);
        if (!check(newExact, "reactivated arena raw UAV reads replacement data")) return 1;
        std::puts("PASS: idle arena GPU backing 32 MiB -> 16 MiB after fence, descriptor reuse and exact GPU data");
        return 0;
    }
    const bool removedA = directory.UnregisterTitleBuffer(buffers[0].Get());
    const bool removedB = directory.UnregisterTitleBuffer(buffers[1].Get());
    for (auto& buffer : buffers) buffer.Reset();
    const bool alive = budget->SnapshotStats().liveUmaL1Bytes == 2 * bytes;
    // Always unblock the GPU before reporting an assertion failure.
    if (FAILED(gate->Signal(1)) || FAILED(signaled) || !wait(2)) return 1;
    if (!check(removedA && removedB && alive, "both retired backings stay charged behind queue fence")) return 1;
    if (FAILED(readback->Map(0, nullptr, &mapped))) return 2;
    const bool exact = std::memcmp(mapped, values, sizeof(values)) == 0;
    readback->Unmap(0, &noRead);
    if (!check(exact, "in-flight raw UAV reads remain exact after VA removal")) return 1;
    consumer.nativeLifetime.Reset();
    if (!check(budget->SnapshotStats().liveUmaL1Bytes == 0, "old epoch chain releases both resources")) return 1;
    Directory::SubmissionUpload tombstones;
    if (!check(directory.PrepareSubmissionUpload(qd.Type, tombstones, nullptr, {}, true) == S_OK &&
               tombstones.list && tombstones.nativeLifetime, "publish removed VA mappings") ||
        !recordConsumer()) return 1;
    ID3D12CommandList* finalWork[]{tombstones.list.Get(), list.Get()};
    queue->ExecuteCommandLists(2, finalWork);
    if (FAILED(queue->Signal(fence.Get(), 3)) || !wait(3)) return 1;
    if (FAILED(readback->Map(0, nullptr, &mapped))) return 2;
    const UINT zero[2]{};
    const bool cleared = std::memcmp(mapped, zero, sizeof(zero)) == 0;
    readback->Unmap(0, &noRead);
    if (!check(cleared, "retired descriptor slots are null after old consumers complete")) return 1;
    std::puts("PASS: clean native slot submission retains two retired raw UAVs through a blocked GPU fence; exact readback and null retirement");
    return 0;
}

static int TestWindowedSrvBacking()
{
    using Microsoft::WRL::ComPtr;
    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return 2;
    auto backing = pc_compat::ScarlettSrvBackingResolver::Create(device.Get(), nullptr);
    if (!backing) return 2;
    constexpr UINT64 poolBytes = 16ull * 1024 * 1024;
    constexpr UINT64 viewOffset = 8ull * 1024 * 1024;
    constexpr UINT viewBytes = 64u * 1024u;
    std::vector<uint32_t> source(poolBytes / sizeof(uint32_t), 0x12345678u);
    source[viewOffset / 4] = 0xabcdef01u;
    source[(viewOffset + viewBytes) / 4 - 1] = 0x56781234u;
    std::array<uint8_t, 64> resource{}, view{};
    const auto put = [](auto& bytes, size_t offset, auto value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    };
    put(resource, 0x00, UINT{D3D12_RESOURCE_DIMENSION_BUFFER});
    put(resource, 0x10, poolBytes);
    put(view, 0x00, UINT{DXGI_FORMAT_UNKNOWN});
    put(view, 0x04, UINT{D3D12_SRV_DIMENSION_BUFFER});
    put(view, 0x08, UINT{D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING});
    put(view, 0x10, viewOffset / 4);
    put(view, 0x18, UINT{viewBytes / 4});
    put(view, 0x1c, UINT{4});
    put(view, 0x28, reinterpret_cast<UINT64>(source.data()));
    using Srv = pc_compat::ScarlettDescriptorBridge::NativeSrv;
    std::array<Srv, 4> result{};
    std::array<std::thread, 4> threads;
    std::atomic<unsigned> ready{0};
    std::atomic<bool> go{false}, ok{true};
    for (unsigned i = 0; i < threads.size(); ++i) {
        threads[i] = std::thread([&, i] {
            ready.fetch_add(1);
            while (!go.load()) std::this_thread::yield();
            if (FAILED(backing->Decode(resource.data(), view.data(), result[i]))) ok.store(false);
        });
    }
    while (ready.load() != threads.size()) std::this_thread::yield();
    go.store(true);
    for (auto& thread : threads) thread.join();
    if (!ok.load() || !result[0].resource) return 1;
    for (auto& srv : result) {
        if (srv.resource.Get() != result[0].resource.Get() ||
            srv.desc.Buffer.FirstElement != 0 || srv.desc.Buffer.NumElements != viewBytes / 4) return 1;
    }
    if (result[0].resource->GetDesc().Width != viewBytes || backing->LiveUmaBufferBytes() != viewBytes) return 1;
    // The old snapshot must survive a changed CPU source and a fresh decode.
    source[viewOffset / 4] = 0x11223344u;
    Srv changed{};
    if (FAILED(backing->Decode(resource.data(), view.data(), changed)) || !changed.resource ||
        changed.resource.Get() == result[0].resource.Get()) return 1;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    auto desc = result[0].resource->GetDesc();
    desc.Width = 2ull * viewBytes;
    ComPtr<ID3D12Resource> readback;
    D3D12_COMMAND_QUEUE_DESC qd{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) ||
        FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return 2;
    list->CopyBufferRegion(readback.Get(), 0, result[0].resource.Get(), 0, viewBytes);
    list->CopyBufferRegion(readback.Get(), viewBytes, changed.resource.Get(), 0, viewBytes);
    if (FAILED(list->Close())) return 2;
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(queue->Signal(fence.Get(), 1)) ||
        FAILED(fence->SetEventOnCompletion(1, nullptr))) return 2;
    void* mapped = nullptr;
    const D3D12_RANGE range{0, 2u * viewBytes};
    if (FAILED(readback->Map(0, &range, &mapped)) || !mapped) return 2;
    const auto* data = static_cast<const uint32_t*>(mapped);
    const bool valid = data[0] == 0xabcdef01u && data[viewBytes / 4] == 0x11223344u &&
        std::memcmp(data + 1, source.data() + viewOffset / 4 + 1, viewBytes - 4) == 0 &&
        std::memcmp(data + viewBytes / 4, source.data() + viewOffset / 4, viewBytes) == 0;
    const D3D12_RANGE noWrite{0, 0};
    readback->Unmap(0, &noWrite);
    if (!valid) return 1;
    std::puts("PASS: four SRVs share one 64 KiB backing for a 16 MiB pool; old/new GPU readback exact");
    return 0;
}

// Real XMem physical alias oracle: two 4 MiB VAs share an immutable GPU
// snapshot, diverge on remap, and reconverge without overwriting in-flight bytes.
static int TestPhysicalSrvBacking()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::page_mapping;
    const HMODULE xmem = LoadLibraryW(L"..\\..\\xmem\\build\\xmem.dll");
    if (!xmem) {
        std::puts("SKIP: physical SRV backing (xmem unavailable)");
        return 0;
    }
    using AllocFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    using FreeFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    const auto reserve = std::bit_cast<XMemVirtualAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    const auto alloc = std::bit_cast<AllocFn>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"));
    const auto map = std::bit_cast<MapFn>(GetProcAddress(xmem, "XMemMapPhysicalPages"));
    const auto freePages = std::bit_cast<FreeFn>(GetProcAddress(xmem, "XMemFreePhysicalPages"));
    const auto update = std::bit_cast<UpdateGpuPageMappingsFn>(
        GetProcAddress(xmem, "XMemCompatUpdateGpuPageMappingsV2"));
    if (!reserve || !alloc || !map || !freePages || !update) return 2;
    constexpr ULONG_PTR pages = 64;
    constexpr UINT64 bytes = pages * 65536ull;
    constexpr size_t words = bytes / sizeof(uint32_t);
    constexpr size_t changedWord = 262147;
    ULONG_PTR pfns[2 * pages]{}, count = 2 * pages;
    if (!alloc(0x280ull, &count, pfns) || count != 2 * pages) return 2;
    auto* a = static_cast<uint32_t*>(reserve(nullptr, bytes, MEM_RESERVE | 0x20400000u, 0x21ull, PAGE_READWRITE));
    auto* b = static_cast<uint32_t*>(reserve(nullptr, bytes, MEM_RESERVE | 0x20400000u, 0x21ull, PAGE_READWRITE));
    if (!a || !b || map(a, pages, pfns) != a || map(b, pages, pfns) != b) return 2;
    std::fill_n(a, words, 0x12345678u);
    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return 2;
    auto backing = pc_compat::ScarlettSrvBackingResolver::Create(device.Get(), nullptr);
    if (!backing) return 2;
    using Srv = pc_compat::ScarlettDescriptorBridge::NativeSrv;
    const auto decode = [&](uint32_t* va, Srv& srv) {
        std::array<uint8_t, 64> resource{}, view{};
        const auto put = [](auto& data, size_t offset, auto value) {
            std::memcpy(data.data() + offset, &value, sizeof(value));
        };
        put(resource, 0x00, UINT{D3D12_RESOURCE_DIMENSION_BUFFER});
        put(resource, 0x10, bytes);
        put(view, 0x00, UINT{DXGI_FORMAT_UNKNOWN});
        put(view, 0x04, UINT{D3D12_SRV_DIMENSION_BUFFER});
        put(view, 0x08, UINT{D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING});
        put(view, 0x18, static_cast<UINT>(words));
        put(view, 0x1c, UINT{4});
        put(view, 0x28, reinterpret_cast<UINT64>(va));
        return SUCCEEDED(backing->Decode(resource.data(), view.data(), srv)) &&
            srv.resource && srv.resource->GetDesc().Width == bytes &&
            srv.desc.Buffer.FirstElement == 0 && srv.desc.Buffer.NumElements == words;
    };
    Srv oldA{}, oldB{}, newA{}, newB{}, other{}, again{};
    if (!decode(a, oldA) || !decode(b, oldB) ||
        oldA.resource.Get() != oldB.resource.Get() || backing->LiveUmaBufferBytes() != bytes) {
        std::puts("FAIL: physical SRV aliases must share one 4 MiB resource");
        return 1;
    }
    b[changedWord] = 0xabcdef01u;
    if (!decode(b, newB) || !decode(a, newA) || newB.resource.Get() == oldA.resource.Get() ||
        newA.resource.Get() != newB.resource.Get() || backing->LiveUmaBufferBytes() != bytes) return 1;
    if (map(b, pages, pfns + pages) != b) return 2;
    std::fill_n(b, words, 0xfedcba98u);
    if (!decode(b, other) || other.resource.Get() == newA.resource.Get() ||
        backing->LiveUmaBufferBytes() != 2 * bytes) return 1;

    // Warm the cache for the second PFN run. During restoration to the first
    // run, the callback executes after the VA changes and before the public
    // generation advances. A stale lookup used to return that second run.
    const UINT64 vaB = reinterpret_cast<UINT64>(b);
    const auto warm = pc_compat::srv_backing::QueryDirectPhysicalSpanCached(vaB, bytes);
    if (!warm.Valid() || warm.firstPfn != pfns[pages]) return 1;
    struct SrvRemapObservation {
        UINT64 va;
        SIZE_T bytes;
        bool callbackRan = false;
        bool acceptedPhysicalSpan = false;
    } observed{vaB, bytes};
    const auto observe = [](void* context, uint64_t, uint64_t, bool isMap) noexcept {
        auto& result = *static_cast<SrvRemapObservation*>(context);
        if (!isMap) return;
        result.callbackRan = true;
        result.acceptedPhysicalSpan |=
            pc_compat::srv_backing::QueryDirectPhysicalSpanCached(result.va, result.bytes).Valid();
    };
    const ScarlettVmMappingOp restoreOp{kIncrementing, 0u, static_cast<UINT32>(pages)};
    const ScarlettVmRange restoreRange{vaB, 1u, 0u, &restoreOp};
    UINT64 restoredPages = 0ull;
    if (!update(1u, &restoreRange, reinterpret_cast<UINT64>(a), static_cast<UINT32>(pages),
                0u, &restoredPages, nullptr, observe, &observed) || restoredPages != pages) return 2;
    if (!observed.callbackRan || observed.acceptedPhysicalSpan) {
        std::puts("FAIL: SRV PFN cache accepted an observation during a mapping batch");
        return 1;
    }
    if (!decode(b, again) || again.resource.Get() != newA.resource.Get()) return 1;

    // Keep each historical resource alive through an actual GPU copy.
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    auto desc = oldA.resource->GetDesc();
    desc.Width = 3 * bytes;
    ComPtr<ID3D12Resource> readback;
    D3D12_COMMAND_QUEUE_DESC qd{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) ||
        FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return 2;
    list->CopyBufferRegion(readback.Get(), 0, oldA.resource.Get(), 0, bytes);
    list->CopyBufferRegion(readback.Get(), bytes, newB.resource.Get(), 0, bytes);
    list->CopyBufferRegion(readback.Get(), 2 * bytes, other.resource.Get(), 0, bytes);
    if (FAILED(list->Close())) return 2;
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(queue->Signal(fence.Get(), 1)) ||
        FAILED(fence->SetEventOnCompletion(1, nullptr))) return 2;
    void* mapped = nullptr;
    const D3D12_RANGE range{0, 3 * bytes};
    if (FAILED(readback->Map(0, &range, &mapped)) || !mapped) return 2;
    const auto* data = static_cast<const uint32_t*>(mapped);
    bool exact = true;
    for (size_t i = 0; i < words; ++i) {
        if (data[i] != 0x12345678u ||
            data[words + i] != (i == changedWord ? 0xabcdef01u : 0x12345678u) ||
            data[2 * words + i] != 0xfedcba98u) {
            exact = false;
            break;
        }
    }
    const D3D12_RANGE noWrite{0, 0};
    readback->Unmap(0, &noWrite);
    if (map(a, pages, nullptr) != a || map(b, pages, nullptr) != b) return 2;

    // Warm the no-alias cache, then make the same PFN appear at two offsets
    // while a real GPU page-mapping batch still exposes its old public generation.
    constexpr UINT64 pageBytes = 65536ull;
    constexpr UINT64 nativeOffset = 3ull * pageBytes;
    auto* const secondPage = a + pageBytes / sizeof(*a);
    if (map(a, 1u, pfns) != a || map(secondPage, 1u, pfns + 1u) != secondPage ||
        FAILED(list->Reset(allocator.Get(), nullptr))) return 2;
    {
        using namespace pc_compat::d3d12_internal;
        struct RemapTestSync {
            HANDLE warmed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            HANDLE remapped = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            HANDLE planned = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            bool callbackRan = false;

            ~RemapTestSync() {
                if (warmed) CloseHandle(warmed);
                if (remapped) CloseHandle(remapped);
                if (planned) CloseHandle(planned);
            }
            static void Report(void* raw, uint64_t, uint64_t, bool isMap) noexcept {
                auto& state = *static_cast<RemapTestSync*>(raw);
                if (!isMap) return;
                state.callbackRan = true;
                SetEvent(state.remapped);
                // Give the cached path a chance to complete during the batch.
                // The coherent planner resumes after this callback drops the mapping lock.
                WaitForSingleObject(state.planned, 500u);
            }
        } sync;
        if (!sync.warmed || !sync.remapped || !sync.planned) return 2;
        auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
        auto projection = registry->RegisterProjectedBuffer(
            reinterpret_cast<UINT64>(a), 2ull * pageBytes, oldA.resource.Get(), nativeOffset);
        auto nativeList = list;
        std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> recorder(
            new ScarlettCommandList(std::move(nativeList), allocator.Get(), false, nullptr),
            &ScarlettCommandList::Release);
        recorder->resourceRegistry = registry;
        bool conflict = false;
        std::jthread planner([&] {
            const ComputeBufferAliasWriter whole{oldA.resource.Get(), nativeOffset, nativeOffset + 2ull * pageBytes};
            std::vector<ComputeBufferAliasCopy> copies;
            const bool warmed = projection.Valid() &&
                PrepareComputeUavCrossAliasCopies(recorder.get(), std::span(&whole, 1u), copies) == S_OK && copies.empty();
            SetEvent(sync.warmed);
            if (!warmed || WaitForSingleObject(sync.remapped, 5000u) != WAIT_OBJECT_0) return;

            const ComputeBufferAliasWriter writer{
                oldA.resource.Get(), nativeOffset + sizeof(UINT32), nativeOffset + 2u * sizeof(UINT32)};
            ComputeBufferAliasFailure failure{};
            conflict = PrepareComputeUavCrossAliasCopies(recorder.get(), std::span(&writer, 1u), copies, &failure) ==
                    DXGI_ERROR_UNSUPPORTED && copies.empty() && failure.reason &&
                std::strcmp(failure.reason, "same-native-offset-conflict") == 0 &&
                failure.peer.resource == oldA.resource.Get() &&
                failure.peer.begin == writer.begin + pageBytes && failure.peer.end == writer.end + pageBytes;
            SetEvent(sync.planned);
        });
        const ScarlettVmMappingOp op{kIncrementing, 0u, 1u};
        const ScarlettVmRange remapRange{reinterpret_cast<UINT64>(secondPage), 1u, 0u, &op};
        UINT64 mappedPages = 0ull;
        const bool remapped = WaitForSingleObject(sync.warmed, 5000u) == WAIT_OBJECT_0 &&
            update(1u, &remapRange, reinterpret_cast<UINT64>(a), 1u, 0u,
                &mappedPages, nullptr, &RemapTestSync::Report, &sync);
        SetEvent(sync.remapped);
        planner.join();
        exact = exact && remapped && mappedPages == 1u && sync.callbackRan && conflict;
    }
    if (map(a, pages, nullptr) != a ||
        !VirtualFree(a, 0, MEM_RELEASE) || !VirtualFree(b, 0, MEM_RELEASE) ||
        !freePages(2 * pages, pfns)) return 2;
    if (!exact) {
        std::puts("FAIL: physical SRV readback or same-resource PFN overlap");
        return 1;
    }
    std::puts("PASS: 2 x 4 MiB physical SRVs share 4 MiB GPU backing; mutation and A-B-A remap, 12 MiB exact GPU readback");
    std::puts("PASS: SRV PFN cache rejects a live remap batch and reuses the correct backing after publication");
    std::puts("PASS: cached alias plan observes a repeated PFN during a GPU mapping batch and reports its native offsets");
    return 0;
}

static bool CreateOracleD3D12Device(Microsoft::WRL::ComPtr<ID3D12Device>& outDevice)
{
    using Microsoft::WRL::ComPtr;
    outDevice.Reset();
    const HMODULE d3dMod = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto createDevice = d3dMod ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3dMod, "D3D12CreateDevice")) : nullptr;
    if (!createDevice) {
        return false;
    }
    if (SUCCEEDED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&outDevice))) && outDevice) {
        return true;
    }
    const HMODULE dxgiMod = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
    const auto createFactory = dxgiMod ? reinterpret_cast<CreateFactoryFn>(
        GetProcAddress(dxgiMod, "CreateDXGIFactory1")) : nullptr;
    if (!createFactory) {
        return false;
    }
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> warp;
    if (FAILED(createFactory(IID_PPV_ARGS(&factory))) || !factory ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) || !warp) {
        return false;
    }
    return SUCCEEDED(createDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&outDevice))) &&
        outDevice != nullptr;
}

static bool SerializeOracleRootSignature(
    ID3D12Device* device,
    const D3D12_ROOT_SIGNATURE_DESC& desc,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRoot)
{
    using Microsoft::WRL::ComPtr;
    outRoot.Reset();
    const HMODULE d3dMod = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto serializeFn = d3dMod ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(d3dMod, "D3D12SerializeRootSignature")) : nullptr;
    if (!device || !serializeFn) {
        return false;
    }
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> err;
    if (FAILED(serializeFn(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) || !blob) {
        return false;
    }
    return SUCCEEDED(device->CreateRootSignature(
        0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&outRoot))) &&
        outRoot != nullptr;
}

static bool CompileOracleCs50(const char* src, std::vector<uint8_t>& outBytecode)
{
    using D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR,
        UINT, UINT, ID3DBlob**, ID3DBlob**);
    const HMODULE mod = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto fnCompile = mod ? reinterpret_cast<D3DCompileFn>(GetProcAddress(mod, "D3DCompile")) : nullptr;
    if (!fnCompile || !src) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3DBlob> code;
    Microsoft::WRL::ComPtr<ID3DBlob> err;
    const HRESULT hr = fnCompile(
        src, std::strlen(src), "oracle_cs.hlsl", nullptr, nullptr,
        "main", "cs_5_0", 0u, 0u, code.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !code || code->GetBufferSize() == 0u) {
        return false;
    }
    outBytecode.resize(code->GetBufferSize());
    std::memcpy(outBytecode.data(), code->GetBufferPointer(), code->GetBufferSize());
    return true;
}

static ULONG ProbeComRefCount(IUnknown* obj) noexcept
{
    if (!obj) {
        return 0u;
    }
    obj->AddRef();
    return obj->Release();
}

static int TestBugADeviceTeardownComCleanup()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) {
        std::puts("BUG-A BLOCKED: D3D12 device unavailable");
        return 2;
    }

    // 1. Translated indirect compute command signature cache must release all COM refs on device teardown.
    {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0u;
        param.Constants.RegisterSpace = 0u;
        param.Constants.Num32BitValues = 4u;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc{1u, &param, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3D12RootSignature> rootSig;
        if (!SerializeOracleRootSignature(device.Get(), rsDesc, rootSig)) {
            std::puts("BUG-A BLOCKED: root signature creation failed");
            return 2;
        }
        const ULONG baseRootRefs = ProbeComRefCount(rootSig.Get());
        if (baseRootRefs != 1u) {
            std::printf("FAIL: BUG-A unexpected baseline rootSig refs=%lu\n",
                static_cast<unsigned long>(baseRootRefs));
            return 1;
        }

        translated_shader_cache::TranslatedStagePlan csPlan{};
        csPlan.desktopUserDataParamIndex = 0u;
        csPlan.userDataDwords = 4u;
        csPlan.userData.push_back({0u, 0u, translated_shader_cache::kRootKindConstants, 0u, 0u});
        CommandSignatureMeta sigMeta{};
        sigMeta.byteStride = 16u;
        sigMeta.constantArgCount = 1u;
        sigMeta.constantArgs[0] = {0u, 0u, 0u, 1u};

        ComPtr<ID3D12CommandSignature> cmdSig;
        if (!translated_gfx_detail::ResolveTranslatedComputeIndirectCommandSignature(
                device.Get(), rootSig.Get(), csPlan, sigMeta, cmdSig) || !cmdSig) {
            std::puts("FAIL: BUG-A ResolveTranslatedComputeIndirectCommandSignature failed");
            return 1;
        }
        cmdSig.Reset();
        const ULONG cachedRootRefs = ProbeComRefCount(rootSig.Get());
        if (cachedRootRefs < 2u) {
            std::printf("FAIL: BUG-A indirect command signature cache did not retain entry (refs=%lu)\n",
                static_cast<unsigned long>(cachedRootRefs));
            return 1;
        }
        translated_gfx_detail::ReleaseTranslatedIndirectCachesForDevice(device.Get());
        const ULONG afterReleaseRefs = ProbeComRefCount(rootSig.Get());
        if (afterReleaseRefs != 1u) {
            std::printf("FAIL: BUG-A ReleaseTranslatedIndirectCachesForDevice leaked rootSig refs=%lu\n",
                static_cast<unsigned long>(afterReleaseRefs));
            return 1;
        }
    }

    // 2. Thread-local native root CBV UploadBlock must release immediately on invalidation
    //    and force cross-thread epoch refresh so stale device pointers never alias.
    {
        void* const cpuMem = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!cpuMem) {
            std::puts("BUG-A BLOCKED: VirtualAlloc failed");
            return 2;
        }
        struct CpuMemGuard {
            void* p = nullptr;
            ~CpuMemGuard() { if (p) VirtualFree(p, 0u, MEM_RELEASE); }
        } cpuGuard{cpuMem};
        std::memset(cpuMem, 0x5Au, 256u);

        D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC bufDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> nativeUpload;
        if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&nativeUpload))) || !nativeUpload) {
            std::puts("BUG-A BLOCKED: upload buffer creation failed");
            return 2;
        }

        auto makeBinding = [&]() {
            scarlett_compute::ResolvedRootGpuVa b{};
            b.resource = nativeUpload;
            b.gpuVirtualAddress = nativeUpload->GetGPUVirtualAddress();
            b.remainingBytes = 256ull;
            b.desc = bufDesc;
            return b;
        };

        auto binding = makeBinding();
        const UINT64 titleVa = reinterpret_cast<UINT64>(cpuMem);
        if (!TryStageNativeRootCbv(device.Get(), titleVa, D3D12_ROOT_PARAMETER_TYPE_CBV, binding) ||
            !binding.resource || binding.resource.Get() == nativeUpload.Get()) {
            std::puts("FAIL: BUG-A TryStageNativeRootCbv did not stage snapshot");
            return 1;
        }
        ComPtr<ID3D12Resource> tlsRes = binding.resource;
        binding.resource.Reset();
        if (ProbeComRefCount(tlsRes.Get()) != 2u) {
            std::printf("FAIL: BUG-A unexpected TLS CBV block refcount=%lu\n",
                static_cast<unsigned long>(ProbeComRefCount(tlsRes.Get())));
            return 1;
        }
        InvalidateNativeRootCbvBlocksForDevice(device.Get());
        if (native_root_cbv_detail::ThreadLocalNativeRootCbvBlock().resource != nullptr ||
            native_root_cbv_detail::ThreadLocalNativeRootCbvBlock().device != nullptr ||
            ProbeComRefCount(tlsRes.Get()) != 1u) {
            std::printf("FAIL: BUG-A InvalidateNativeRootCbvBlocksForDevice leaked TLS block (refs=%lu)\n",
                static_cast<unsigned long>(ProbeComRefCount(tlsRes.Get())));
            return 1;
        }
        tlsRes.Reset();

        // Cross-thread epoch invalidation check.
        bool workerOk = false;
        std::thread worker([&] {
            auto b1 = makeBinding();
            if (!TryStageNativeRootCbv(device.Get(), titleVa, D3D12_ROOT_PARAMETER_TYPE_CBV, b1) || !b1.resource) {
                return;
            }
            const UINT64 epoch1 = native_root_cbv_detail::ThreadLocalNativeRootCbvBlock().epoch;
            ComPtr<ID3D12Resource> hold1 = b1.resource;
            b1.resource.Reset();
            native_root_cbv_detail::NativeRootCbvInvalidationEpoch().fetch_add(1ull, std::memory_order_acq_rel);
            auto b2 = makeBinding();
            if (!TryStageNativeRootCbv(device.Get(), titleVa, D3D12_ROOT_PARAMETER_TYPE_CBV, b2) || !b2.resource) {
                InvalidateNativeRootCbvBlocksForDevice(device.Get());
                return;
            }
            const UINT64 epoch2 = native_root_cbv_detail::ThreadLocalNativeRootCbvBlock().epoch;
            const bool replaced = (b2.resource.Get() != hold1.Get()) && (epoch2 != epoch1);
            b2.resource.Reset();
            InvalidateNativeRootCbvBlocksForDevice(device.Get());
            workerOk = replaced && (ProbeComRefCount(hold1.Get()) == 1u) &&
                (native_root_cbv_detail::ThreadLocalNativeRootCbvBlock().resource == nullptr);
        });
        worker.join();
        if (!workerOk) {
            std::puts("FAIL: BUG-A cross-thread native root CBV epoch invalidation failed");
            return 1;
        }
    }

    // 3. PlacedUmaTextureHeapPool and cmdlist staging pools release cleanly for device.
    {
        auto& placedPool = srv_backing::PlacedUmaTextureHeapPool::Instance();
        placedPool.MarkDeviceRemoved(device.Get());
        placedPool.ReleaseForDevice(device.Get());
        cmdlist3d::uma_internal::ReleaseCmdListStagingPoolsForDevice(device.Get());
        if (cmdlist3d::uma_internal::TrimIdleCmdListStagingPools(0ull, 0ull) != 0ull) {
            std::puts("FAIL: BUG-A cmdlist staging pools retained slabs after ReleaseCmdListStagingPoolsForDevice");
            return 1;
        }
    }

    std::puts("PASS: BUG-A teardown COM caches (indirect cmdSig, TLS root CBV, placed pool, staging pools) release zero leaked refs");
    return 0;
}

static int TestBugBComputePsoFailClosedAndIndirectGpuOracle()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) {
        std::puts("BUG-B BLOCKED: D3D12 device unavailable");
        return 2;
    }

    // 1. Direct DispatchX and indirect ExecuteIndirectX MUST fail closed (poison list)
    //    when a bound compute PSO is pending/unavailable instead of silently dropping work.
    {
        ComPtr<ID3D12CommandAllocator> allocDirect;
        ComPtr<ID3D12CommandAllocator> allocIndirect;
        ComPtr<ID3D12GraphicsCommandList> nativeDirect;
        ComPtr<ID3D12GraphicsCommandList> nativeIndirect;
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocDirect))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocIndirect))) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocDirect.Get(),
                nullptr, IID_PPV_ARGS(&nativeDirect))) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocIndirect.Get(),
                nullptr, IID_PPV_ARGS(&nativeIndirect)))) {
            std::puts("BUG-B BLOCKED: command list creation failed");
            return 2;
        }
        const auto* const vtable = GetScarlettCommandListVTable(false, true, false);
        auto computeReg = std::make_shared<scarlett_compute::ComputePipelineRegistry>();
        auto pendingEntry = std::make_shared<scarlett_compute::ComputePipelineRegistry::Entry>();
        pendingEntry->pendingTranslation = true;
        int dummyTitlePso = 0;
        (void)computeReg->Register(&dummyTitlePso, pendingEntry);

        // 1a. Direct DispatchX fail-closed
        {
            std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
                new ScarlettCommandList(std::move(nativeDirect), allocDirect.Get(), false, nullptr),
                &ScarlettCommandList::Release);
            if (!list->stream.Initialize(vtable, 64u)) {
                std::puts("BUG-B BLOCKED: direct list stream init failed");
                return 2;
            }
            list->computeRegistry = computeReg;
            list->computeRecording.BindComputePipeline(pendingEntry, &dummyTitlePso);
            using DispatchFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, UINT, UINT, UINT);
            const auto dispatch = std::bit_cast<DispatchFn>(vtable[0x70u / sizeof(FARPROC)]);
            dispatch(list.get(), 1u, 1u, 1u);
            const HRESULT closeHr = ScarlettCommandList::Close(list.get());
            if (SUCCEEDED(list->recordingStatus) || SUCCEEDED(closeHr)) {
                std::printf("FAIL: BUG-B direct DispatchX with pending compute PSO did not fail closed (status=0x%08lX close=0x%08lX)\n",
                    static_cast<unsigned long>(list->recordingStatus), static_cast<unsigned long>(closeHr));
                return 1;
            }
        }

        // 1b. Indirect ExecuteIndirectX fail-closed
        {
            D3D12_INDIRECT_ARGUMENT_DESC argDesc{};
            argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
            D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
            sigDesc.ByteStride = static_cast<UINT>(sizeof(D3D12_DISPATCH_ARGUMENTS));
            sigDesc.NumArgumentDescs = 1u;
            sigDesc.pArgumentDescs = &argDesc;
            ComPtr<ID3D12CommandSignature> cmdSig;
            if (FAILED(device->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(&cmdSig))) || !cmdSig) {
                std::puts("BUG-B BLOCKED: dispatch command signature creation failed");
                return 2;
            }
            RegisterCommandSignatureMeta(cmdSig.Get(), sigDesc);

            D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT,
                D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC argBufDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 256ull, 1u, 1u, 1u,
                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            ComPtr<ID3D12Resource> argBuf;
            if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &argBufDesc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&argBuf))) || !argBuf) {
                std::puts("BUG-B BLOCKED: indirect arg buffer creation failed");
                return 2;
            }

            std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
                new ScarlettCommandList(std::move(nativeIndirect), allocIndirect.Get(), false, nullptr),
                &ScarlettCommandList::Release);
            if (!list->stream.Initialize(vtable, 64u)) {
                std::puts("BUG-B BLOCKED: indirect list stream init failed");
                return 2;
            }
            list->computeRegistry = computeReg;
            list->computeRecording.BindComputePipeline(pendingEntry, &dummyTitlePso);
            const bool recorded = list->TryRecordTranslatedExecuteIndirect(
                cmdSig.Get(), 1u, argBuf.Get(), 0ull, nullptr, 0ull);
            const HRESULT closeHr = ScarlettCommandList::Close(list.get());
            if (recorded || SUCCEEDED(list->recordingStatus) || SUCCEEDED(closeHr)) {
                std::printf("FAIL: BUG-B indirect ExecuteIndirectX with pending compute PSO did not fail closed (rec=%u status=0x%08lX close=0x%08lX)\n",
                    recorded ? 1u : 0u, static_cast<unsigned long>(list->recordingStatus),
                    static_cast<unsigned long>(closeHr));
                return 1;
            }
        }
    }

    // 2. Real GPU Compute Producer -> ExecuteIndirect Consumer -> Readback Oracle
    {
        static constexpr char kProducerHlsl[] =
            "RWByteAddressBuffer g_args : register(u0);\n"
            "[numthreads(1,1,1)] void main() {\n"
            "  g_args.Store3(0, uint3(4u, 1u, 1u));\n"
            "}\n";
        static constexpr char kConsumerHlsl[] =
            "RWByteAddressBuffer g_out : register(u0);\n"
            "[numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) {\n"
            "  g_out.Store(id.x * 4u, 0xC0DE0000u + id.x * 0x1111u);\n"
            "}\n";
        std::vector<uint8_t> prodBc;
        std::vector<uint8_t> consBc;
        if (!CompileOracleCs50(kProducerHlsl, prodBc) || !CompileOracleCs50(kConsumerHlsl, consBc)) {
            std::puts("BUG-B BLOCKED: HLSL compile failed");
            return 2;
        }
        D3D12_ROOT_PARAMETER uavParam{};
        uavParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        uavParam.Descriptor = {0u, 0u};
        uavParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc{1u, &uavParam, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3D12RootSignature> rootSig;
        if (!SerializeOracleRootSignature(device.Get(), rsDesc, rootSig)) {
            std::puts("BUG-B BLOCKED: GPU root sig creation failed");
            return 2;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC prodDesc{};
        prodDesc.pRootSignature = rootSig.Get();
        prodDesc.CS = {prodBc.data(), prodBc.size()};
        D3D12_COMPUTE_PIPELINE_STATE_DESC consDesc{};
        consDesc.pRootSignature = rootSig.Get();
        consDesc.CS = {consBc.data(), consBc.size()};
        ComPtr<ID3D12PipelineState> prodPso;
        ComPtr<ID3D12PipelineState> consPso;
        D3D12_INDIRECT_ARGUMENT_DESC dispArg{};
        dispArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sigDesc{
            static_cast<UINT>(sizeof(D3D12_DISPATCH_ARGUMENTS)), 1u, &dispArg, 0u};
        ComPtr<ID3D12CommandSignature> dispSig;
        if (FAILED(device->CreateComputePipelineState(&prodDesc, IID_PPV_ARGS(&prodPso))) ||
            FAILED(device->CreateComputePipelineState(&consDesc, IID_PPV_ARGS(&consPso))) ||
            FAILED(device->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(&dispSig)))) {
            std::puts("BUG-B BLOCKED: GPU PSO or command signature creation failed");
            return 2;
        }

        const D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_HEAP_PROPERTIES rbHeap{D3D12_HEAP_TYPE_READBACK,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC uavBufDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 256ull, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        const D3D12_RESOURCE_DESC rbBufDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 256ull, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> argBuf;
        ComPtr<ID3D12Resource> outBuf;
        ComPtr<ID3D12Resource> rbBuf;
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Fence> fence;
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&argBuf))) ||
            FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&outBuf))) ||
            FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbBufDesc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf))) ||
            FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&alloc))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            std::puts("BUG-B BLOCKED: GPU queue/buffer setup failed");
            return 2;
        }

        list->SetComputeRootSignature(rootSig.Get());
        list->SetPipelineState(prodPso.Get());
        list->SetComputeRootUnorderedAccessView(0u, argBuf->GetGPUVirtualAddress());
        list->Dispatch(1u, 1u, 1u);

        D3D12_RESOURCE_BARRIER toIndirect{};
        toIndirect.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toIndirect.Transition = {argBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
        list->ResourceBarrier(1u, &toIndirect);

        list->SetPipelineState(consPso.Get());
        list->SetComputeRootUnorderedAccessView(0u, outBuf->GetGPUVirtualAddress());
        list->ExecuteIndirect(dispSig.Get(), 1u, argBuf.Get(), 0ull, nullptr, 0ull);

        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition = {outBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1u, &toCopy);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, outBuf.Get(), 0ull, 16ull);
        if (FAILED(list->Close())) {
            std::puts("BUG-B BLOCKED: GPU command list Close failed");
            return 2;
        }
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1u, lists);
        if (FAILED(queue->Signal(fence.Get(), 1ull)) ||
            FAILED(fence->SetEventOnCompletion(1ull, nullptr))) {
            std::puts("BUG-B BLOCKED: GPU fence wait failed");
            return 2;
        }
        void* mapped = nullptr;
        const D3D12_RANGE rdRange{0u, 16u};
        if (FAILED(rbBuf->Map(0u, &rdRange, &mapped)) || !mapped) {
            std::puts("BUG-B BLOCKED: GPU readback Map failed");
            return 2;
        }
        const auto* words = static_cast<const uint32_t*>(mapped);
        const bool ok = (words[0] == 0xC0DE0000u && words[1] == 0xC0DE1111u &&
                         words[2] == 0xC0DE2222u && words[3] == 0xC0DE3333u);
        const D3D12_RANGE noWrite{0u, 0u};
        rbBuf->Unmap(0u, &noWrite);
        if (!ok) {
            std::puts("FAIL: BUG-B producer->ExecuteIndirect->consumer GPU readback mismatch");
            return 1;
        }

        // Place the second CPU-authored record on a different UMA page in a
        // large UAV-capable backing. A refresh limited to the first record
        // cannot make the second dispatch's seventh thread visible.
        constexpr UINT64 argBytes = 8ull * 1024ull * 1024ull;
        constexpr UINT64 argOffset = 65536ull - sizeof(D3D12_DISPATCH_ARGUMENTS);
        constexpr D3D12_DISPATCH_ARGUMENTS cpuRecords[]{{2u, 1u, 1u}, {7u, 1u, 1u}};
        alignas(16) std::array<uint8_t, 256u> outputBacking{};
        struct CpuBacking {
            void* address = VirtualAlloc(nullptr, argBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            ~CpuBacking() { if (address) VirtualFree(address, 0u, MEM_RELEASE); }
        } cpuBacking;
        if (!cpuBacking.address) return 2;
        std::memcpy(static_cast<uint8_t*>(cpuBacking.address) + argOffset, cpuRecords, sizeof(cpuRecords));

        auto cpuArgDesc = uavBufDesc;
        cpuArgDesc.Width = argBytes;
        ComPtr<ID3D12Resource> cpuArgs;
        ComPtr<ID3D12Resource> translatedOut;
        D3D12_DESCRIPTOR_HEAP_DESC viewHeapDesc{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        ComPtr<ID3D12DescriptorHeap> viewHeap;
        ComPtr<ID3D12CommandAllocator> translatedAlloc;
        ComPtr<ID3D12GraphicsCommandList> nativeTranslated;
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &cpuArgDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&cpuArgs))) ||
            FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&translatedOut))) ||
            FAILED(device->CreateDescriptorHeap(&viewHeapDesc, IID_PPV_ARGS(&viewHeap))) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&translatedAlloc))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, translatedAlloc.Get(), nullptr,
                IID_PPV_ARGS(&nativeTranslated)))) {
            std::puts("BUG-B BLOCKED: translated indirect UMA setup failed");
            return 2;
        }
        // These native fixtures bypass the proxy's retirement hooks.
        struct UmaFixtureCleanup {
            std::array<ID3D12Resource*, 2u> resources;
            ~UmaFixtureCleanup()
            {
                for (auto* resource : resources) {
                    ForgetUmaRefreshedBuffer(resource);
                    GpuWrittenResourceTracker::Instance().ForgetResource(resource);
                }
            }
        } cleanup{{cpuArgs.Get(), translatedOut.Get()}};
        std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> translated(
            new ScarlettCommandList(std::move(nativeTranslated), translatedAlloc.Get(), false, nullptr),
            &ScarlettCommandList::Release);
        if (!translated->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return 2;
        translated->activeDesktopDescriptorHeaps[0] = viewHeap.Get();
        translated->activeDesktopDescriptorHeapCount = 1u;
        translated->resourceRegistry = ScarlettResourceAddressRegistry::Create();
        const auto outputVa = reinterpret_cast<UINT64>(outputBacking.data());
        auto cpuArgsReg = translated->resourceRegistry->Register(
            reinterpret_cast<UINT64>(cpuBacking.address), argBytes, cpuArgs.Get());
        auto outputReg = translated->resourceRegistry->Register(outputVa, outputBacking.size(), translatedOut.Get());
        if (!cpuArgsReg.Valid() || !outputReg.Valid()) return 2;

        auto rootEntry = std::make_shared<scarlett_compute::RootSignatureCatalog::Entry>();
        rootEntry->root = rootSig;
        rootEntry->params.resize(1u);
        rootEntry->params[0].type = D3D12_ROOT_PARAMETER_TYPE_UAV;
        auto plan = std::make_shared<translated_shader_cache::TranslatedComputePlan>();
        plan->rootDescriptors.push_back({0u, 0u, D3D12_ROOT_PARAMETER_TYPE_UAV, false});
        auto psoEntry = std::make_shared<scarlett_compute::ComputePipelineRegistry::Entry>();
        psoEntry->pipeline = consPso;
        psoEntry->root = rootSig;
        psoEntry->translatedRoot = rootSig;
        psoEntry->translatedPlan = std::move(plan);
        translated->computeRecording.BindComputeRootSignature(rootSig.Get(), rootEntry);
        translated->computeRecording.BindComputePipeline(psoEntry, consPso.Get());
        translated->computeRecording.StageRootUav(0u, outputVa);
        RegisterCommandSignatureMeta(dispSig.Get(), sigDesc);
        if (!translated->TryRecordTranslatedExecuteIndirect(dispSig.Get(), 2u, cpuArgs.Get(), argOffset, nullptr, 0ull) ||
            !translated->indirectClampScratch || FAILED(translated->recordingStatus)) {
            std::puts("FAIL: BUG-B translated indirect UMA recording failed");
            return 1;
        }

        ID3D12GraphicsCommandList* const native = translated->desktop.Get();
        toCopy.Transition.pResource = translatedOut.Get();
        native->ResourceBarrier(1u, &toCopy);
        constexpr UINT64 outputBytes = 7u * sizeof(uint32_t);
        native->CopyBufferRegion(rbBuf.Get(), 0ull, translatedOut.Get(), 0ull, outputBytes);
        constexpr UINT64 inputReadbackOffset = 64u;
        native->CopyBufferRegion(rbBuf.Get(), inputReadbackOffset, cpuArgs.Get(), argOffset, sizeof(cpuRecords));
        if (FAILED(ScarlettCommandList::Close(translated.get()))) return 2;
        UmaBufferPrologueUpload prologue{};
        const UmaSubmittedListKey key{translated.get(), translated->bindingIdentity};
        if (PrepareTestUmaPrologueForLists(device.Get(), qd.Type, std::span(&key, 1u), prologue) != S_OK ||
            !prologue.list) {
            FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/false);
            return 2;
        }
        ID3D12CommandList* const translatedBatch[]{prologue.list.Get(), native};
        queue->ExecuteCommandLists(static_cast<UINT>(std::size(translatedBatch)), translatedBatch);
        FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
        if (FAILED(queue->Signal(fence.Get(), 2ull)) || FAILED(fence->SetEventOnCompletion(2ull, nullptr))) return 2;
        const D3D12_RANGE translatedReadRange{0u, inputReadbackOffset + sizeof(cpuRecords)};
        if (FAILED(rbBuf->Map(0u, &translatedReadRange, &mapped)) || !mapped) return 2;
        const auto* translatedWords = static_cast<const uint32_t*>(mapped);
        const uint32_t firstRecordOutput = translatedWords[1];
        const uint32_t secondRecordOutput = translatedWords[6];
        std::array<D3D12_DISPATCH_ARGUMENTS, 2u> gpuRecords{};
        std::memcpy(gpuRecords.data(), static_cast<const uint8_t*>(mapped) + inputReadbackOffset, sizeof(cpuRecords));
        rbBuf->Unmap(0u, &noWrite);
        if (std::memcmp(gpuRecords.data(), cpuRecords, sizeof(cpuRecords)) != 0 ||
            firstRecordOutput != 0xC0DE1111u || secondRecordOutput != 0xC0DE6666u) {
            std::printf("FAIL: BUG-B CPU indirect UMA records readback first=%08x second=%08x groups=%u,%u\n",
                        firstRecordOutput, secondRecordOutput, gpuRecords[0].ThreadGroupCountX, gpuRecords[1].ThreadGroupCountX);
            return 1;
        }
        std::puts("PASS: CPU-authored indirect dispatch records spanning adjacent UMA pages");

        // One native argument/count arena contains a CPU-authored GPU-RO page and
        // a UAV page with an untracked write. Exercise both roles in each page.
        HMODULE xmem = LoadLibraryW(L"xmem.dll");
        if (!xmem) xmem = LoadLibraryW(L"..\\..\\xmem\\build\\xmem.dll");
        if (!xmem) {
            std::puts("SKIP: mixed indirect CPU/GPU ownership (xmem.dll unavailable)");
        } else {
            struct MixedXMem {
                HMODULE module = nullptr;
                uint8_t* base = nullptr;
                bool split = false;
                ~MixedXMem()
                {
                    if (split) {
                        VirtualFree(base, 65536u, MEM_RELEASE | 2u);
                        VirtualFree(base + 65536u, 65536u, MEM_RELEASE | 2u);
                        VirtualFree(base, 131072u, MEM_RELEASE | 1u);
                    }
                    if (base) VirtualFree(base, 0u, MEM_RELEASE);
                    FreeLibrary(module);
                }
            } memory{xmem};
            using XMemVirtualAllocFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
            const auto xmemAlloc = reinterpret_cast<XMemVirtualAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
            constexpr UINT64 page = 65536u;
            constexpr UINT64 cpuArgOffset = page - sizeof(cpuRecords);
            constexpr UINT64 cpuCountOffset = 128u;
            constexpr UINT64 gpuArgOffset = page + 64u;
            constexpr UINT64 gpuCountOffset = page + 128u;
            if (!xmemAlloc) return 2;
            memory.base = static_cast<uint8_t*>(xmemAlloc(nullptr, 2u * page, MEM_RESERVE | 0x40000u, 3ull, PAGE_NOACCESS));
            if (!memory.base || !VirtualFree(memory.base, page, MEM_RELEASE | 2u)) return 2;
            memory.split = true;
            constexpr DWORD replace = MEM_RESERVE | MEM_COMMIT | 0x4000u;
            if (xmemAlloc(memory.base, page, replace, 3ull, PAGE_READWRITE | 0x1000u) != memory.base ||
                xmemAlloc(memory.base + page, page, replace, 3ull, PAGE_READWRITE | 0x2000u) != memory.base + page) {
                std::puts("BUG-B BLOCKED: split XMem indirect backing unavailable");
                return 2;
            }
            constexpr uint32_t cpuCount = 1u;
            constexpr D3D12_DISPATCH_ARGUMENTS staleGpuArgs{32u, 1u, 1u};
            std::memcpy(memory.base + cpuArgOffset, cpuRecords, sizeof(cpuRecords));
            std::memcpy(memory.base + cpuCountOffset, &cpuCount, sizeof(cpuCount));
            std::memcpy(memory.base + gpuArgOffset, &staleGpuArgs, sizeof(staleGpuArgs));

            auto mixedDesc = uavBufDesc;
            mixedDesc.Width = 2u * page;
            ComPtr<ID3D12Resource> mixed;
            ComPtr<ID3D12Resource> mixedOut;
            if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &mixedDesc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&mixed))) ||
                FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&mixedOut))) ||
                FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), prodPso.Get()))) return 2;
            UmaFixtureCleanup mixedCleanup{{mixed.Get(), mixedOut.Get()}};

            // The producer commits the RW records before the translated list is submitted.
            // The tracker knows the first GPU record but only sees an epoch for the count.
            auto mixedBarrier = toIndirect;
            mixedBarrier.Transition = {mixed.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            list->ResourceBarrier(1u, &mixedBarrier);
            list->SetComputeRootSignature(rootSig.Get());
            list->SetComputeRootUnorderedAccessView(0u, mixed->GetGPUVirtualAddress() + gpuArgOffset);
            list->Dispatch(1u, 1u, 1u);
            list->SetComputeRootUnorderedAccessView(0u, mixed->GetGPUVirtualAddress() + gpuCountOffset);
            list->Dispatch(1u, 1u, 1u);
            std::swap(mixedBarrier.Transition.StateBefore, mixedBarrier.Transition.StateAfter);
            list->ResourceBarrier(1u, &mixedBarrier);
            if (FAILED(list->Close())) return 2;
            queue->ExecuteCommandLists(1u, lists);
            if (FAILED(queue->Signal(fence.Get(), 3ull)) || FAILED(fence->SetEventOnCompletion(3ull, nullptr))) return 2;

            const auto mixedVa = reinterpret_cast<UINT64>(memory.base);
            auto& tracker = GpuWrittenResourceTracker::Instance();
            tracker.RegisterNativeTitleSpan(mixed.Get(), mixedVa, mixedDesc.Width);
            tracker.MarkWritten(mixed.Get(), gpuArgOffset, gpuArgOffset + sizeof(D3D12_DISPATCH_ARGUMENTS));
            tracker.AdvanceWriteEpoch(mixed.Get());
            ComPtr<ID3D12GraphicsCommandList> nativeMixed;
            if (FAILED(translatedAlloc->Reset()) || FAILED(device->CreateCommandList(0u, qd.Type, translatedAlloc.Get(),
                    nullptr, IID_PPV_ARGS(&nativeMixed)))) return 2;
            auto mixedList = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>(
                new ScarlettCommandList(std::move(nativeMixed), translatedAlloc.Get(), false, nullptr), &ScarlettCommandList::Release);
            if (!mixedList->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return 2;
            mixedList->activeDesktopDescriptorHeaps[0] = viewHeap.Get();
            mixedList->activeDesktopDescriptorHeapCount = 1u;
            mixedList->resourceRegistry = ScarlettResourceAddressRegistry::Create();
            auto mixedReg = mixedList->resourceRegistry->Register(mixedVa, mixedDesc.Width, mixed.Get());
            auto mixedOutReg = mixedList->resourceRegistry->Register(outputVa, outputBacking.size(), mixedOut.Get());
            if (!mixedReg.Valid() || !mixedOutReg.Valid()) return 2;
            mixedList->computeRecording.BindComputeRootSignature(rootSig.Get(), rootEntry);
            mixedList->computeRecording.BindComputePipeline(psoEntry, consPso.Get());
            mixedList->computeRecording.StageRootUav(0u, outputVa);
            if (!mixedList->TryRecordTranslatedExecuteIndirect(dispSig.Get(), 2u, mixed.Get(), cpuArgOffset, mixed.Get(), gpuCountOffset) ||
                !mixedList->TryRecordTranslatedExecuteIndirect(dispSig.Get(), 1u, mixed.Get(), gpuArgOffset, mixed.Get(), cpuCountOffset)) {
                std::puts("FAIL: mixed indirect argument/count recording failed");
                return 1;
            }

            auto* const desktopMixed = mixedList->desktop.Get();
            toCopy.Transition.pResource = mixedOut.Get();
            desktopMixed->ResourceBarrier(1u, &toCopy);
            desktopMixed->CopyBufferRegion(rbBuf.Get(), 0ull, mixedOut.Get(), 0ull, outputBytes);
            desktopMixed->CopyBufferRegion(rbBuf.Get(), 64u, mixed.Get(), cpuArgOffset, sizeof(cpuRecords));
            desktopMixed->CopyBufferRegion(rbBuf.Get(), 88u, mixed.Get(), cpuCountOffset, sizeof(cpuCount));
            desktopMixed->CopyBufferRegion(rbBuf.Get(), 92u, mixed.Get(), gpuArgOffset, sizeof(D3D12_DISPATCH_ARGUMENTS));
            desktopMixed->CopyBufferRegion(rbBuf.Get(), 104u, mixed.Get(), gpuCountOffset, sizeof(cpuCount));
            if (FAILED(ScarlettCommandList::Close(mixedList.get()))) return 2;
            UmaBufferPrologueUpload mixedPrologue{};
            const UmaSubmittedListKey mixedKey{mixedList.get(), mixedList->bindingIdentity};
            const HRESULT submitHr = PrepareTestUmaPrologueForLists(device.Get(), qd.Type,
                std::span(&mixedKey, 1u), mixedPrologue);
            if (FAILED(submitHr)) return 2;
            ID3D12CommandList* const mixedBatch[]{mixedPrologue.list.Get(), desktopMixed};
            const bool hasPrologue = mixedPrologue.list != nullptr;
            queue->ExecuteCommandLists(hasPrologue ? 2u : 1u, mixedBatch + (hasPrologue ? 0u : 1u));
            FinishUmaBufferPrologueUpload(mixedPrologue, /*nativeExecuted=*/true);
            if (FAILED(queue->Signal(fence.Get(), 4ull)) || FAILED(fence->SetEventOnCompletion(4ull, nullptr))) return 2;
            const D3D12_RANGE mixedReadRange{0u, 108u};
            if (FAILED(rbBuf->Map(0u, &mixedReadRange, &mapped)) || !mapped) return 2;
            const auto* mixedWords = static_cast<const uint32_t*>(mapped);
            const bool cpuLanded = std::memcmp(mixedWords + 16u, cpuRecords, sizeof(cpuRecords)) == 0 && mixedWords[22] == cpuCount;
            const bool gpuPreserved = mixedWords[23] == 4u && mixedWords[24] == 1u && mixedWords[25] == 1u && mixedWords[26] == 4u;
            const bool dispatched = mixedWords[6] == 0xC0DE6666u;
            rbBuf->Unmap(0u, &noWrite);
            if (!cpuLanded || !gpuPreserved || !dispatched) {
                std::printf("FAIL: mixed indirect ownership (cpu=%u gpu=%u dispatch=%u prologue=%u)\n",
                    cpuLanded ? 1u : 0u, gpuPreserved ? 1u : 0u, dispatched ? 1u : 0u, hasPrologue ? 1u : 0u);
                return 1;
            }
            std::puts("PASS: mixed CPU/GPU indirect argument and count ownership");
        }

        // Two title windows of one native buffer each realize their projection
        // on first use. The count suppresses the second, larger dispatch.
        constexpr UINT64 argOrigin = 64ull;
        constexpr UINT64 countOrigin = 160ull;
        constexpr UINT64 argGuestOffset = 4ull;
        constexpr UINT64 countGuestOffset = 12ull;
        constexpr D3D12_DISPATCH_ARGUMENTS projectedRecords[]{{3u, 1u, 1u}, {7u, 1u, 1u}};
        constexpr UINT32 projectedCount = 1u;
        constexpr UINT64 argWindowBytes = argGuestOffset + sizeof(projectedRecords);
        constexpr UINT64 countWindowBytes = countGuestOffset + sizeof(projectedCount);

        ComPtr<ID3D12Resource> sharedArgs, initialData;
        const D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        std::array<ComPtr<ID3D12Resource>, 2u> projectedOut;
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&sharedArgs))) ||
            FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &rbBufDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&initialData)))) return 2;
        for (auto& output : projectedOut) {
            if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&output)))) return 2;
        }
        UmaFixtureCleanup projectedCleanup{{projectedOut[0].Get(), projectedOut[1].Get()}};
        struct SharedArgsCleanup {
            ID3D12Resource* resource;
            ~SharedArgsCleanup() { GpuWrittenResourceTracker::Instance().ForgetResource(resource); }
        } sharedCleanup{sharedArgs.Get()};

        constexpr D3D12_DISPATCH_ARGUMENTS unprojectedRecord{1u, 1u, 2u};
        std::array<std::byte, 256u> initialBytes{};
        std::memcpy(initialBytes.data() + argGuestOffset, &unprojectedRecord, sizeof(unprojectedRecord));
        std::memcpy(initialBytes.data() + argOrigin + argGuestOffset, projectedRecords, sizeof(projectedRecords));
        std::memcpy(initialBytes.data() + countOrigin + countGuestOffset, &projectedCount, sizeof(projectedCount));
        if (FAILED(initialData->Map(0u, &noWrite, &mapped)) || !mapped) return 2;
        std::memcpy(mapped, initialBytes.data(), initialBytes.size());
        initialData->Unmap(0u, nullptr);
        if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) return 2;
        list->CopyBufferRegion(sharedArgs.Get(), 0ull, initialData.Get(), 0ull, initialBytes.size());
        for (const auto& output : projectedOut) {
            list->CopyBufferRegion(output.Get(), 0ull, initialData.Get(), 192ull, outputBytes);
        }
        if (FAILED(list->Close())) return 2;
        queue->ExecuteCommandLists(1u, lists);
        if (FAILED(queue->Signal(fence.Get(), 5ull)) || FAILED(fence->SetEventOnCompletion(5ull, nullptr))) return 2;
        auto& tracker = GpuWrittenResourceTracker::Instance();
        tracker.ForgetResource(sharedArgs.Get());
        tracker.MarkWritten(sharedArgs.Get(), 0ull, initialBytes.size());
        tracker.AdvanceWriteEpoch(sharedArgs.Get());

        const auto releaseTitle = [](void* address) { if (address) VirtualFree(address, 0u, MEM_RELEASE); };
        std::unique_ptr<void, decltype(releaseTitle)> titlePages(
            VirtualAlloc(nullptr, 65536u, MEM_RESERVE, PAGE_NOACCESS), releaseTitle);
        if (!titlePages) return 2;
        const auto titleBase = reinterpret_cast<UINT64>(titlePages.get());
        auto registry = ScarlettResourceAddressRegistry::Create();
        struct LazyWindow { ID3D12Resource* native; UINT64 origin; };
        LazyWindow lazyArgs{sharedArgs.Get(), argOrigin};
        LazyWindow lazyCount{sharedArgs.Get(), countOrigin};
        const auto createLazyWindow = [&](UINT64 title, UINT64 bytes, LazyWindow& window,
                                           ComPtr<ID3D12Resource>& out) {
            ScarlettResourceLazySpec spec{};
            spec.desktopDevice = device.Get();
            spec.nativeDesc = uavBufDesc;
            spec.nativeDesc.Width = bytes;
            spec.plannedHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
            spec.mayMaterializeProjectedBuffer = true;
            spec.ctx = &window;
            spec.fn = [](void* ctx, ScarlettResource&, ScarlettResourceMaterialization& result) noexcept {
                const auto& projection = *static_cast<const LazyWindow*>(ctx);
                result.native = projection.native;
                result.nativeBufferOrigin = projection.origin;
                return S_OK;
            };
            // Register the allocation-sized window so the first touch also tests
            // replacing stale padding with the published logical interval.
            return SUCCEEDED(ScarlettResource::CreateLazy(spec, title, 64ull, true,
                IID_PPV_ARGS(&out), registry, &spec.nativeDesc));
        };
        using CompatList = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>;
        const auto makeProjectedList = [&](UINT64 outTitle) -> CompatList {
            CompatList compat(nullptr, &ScarlettCommandList::Release);
            ComPtr<ID3D12CommandAllocator> allocator;
            ComPtr<ID3D12GraphicsCommandList> desktop;
            if (FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))) ||
                FAILED(device->CreateCommandList(0u, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&desktop)))) return compat;
            compat.reset(new ScarlettCommandList(std::move(desktop), allocator.Get(), false, nullptr));
            if (!compat->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) {
                compat.reset();
                return compat;
            }
            compat->activeDesktopDescriptorHeaps[0] = viewHeap.Get();
            compat->activeDesktopDescriptorHeapCount = 1u;
            compat->resourceRegistry = registry;
            compat->computeRecording.BindComputeRootSignature(rootSig.Get(), rootEntry);
            compat->computeRecording.BindComputePipeline(psoEntry, consPso.Get());
            compat->computeRecording.StageRootUav(0u, outTitle);
            return compat;
        };

        for (UINT i = 0u; i < projectedOut.size(); ++i) {
            const UINT64 argsTitle = titleBase + 256ull * i;
            const UINT64 countTitle = argsTitle + 128ull;
            const UINT64 outTitle = titleBase + 1024ull + 256ull * i;
            ComPtr<ID3D12Resource> argsProxy, countProxy;
            if (!createLazyWindow(argsTitle, argWindowBytes, lazyArgs, argsProxy) ||
                !createLazyWindow(countTitle, countWindowBytes, lazyCount, countProxy)) return 2;
            // The newer view at the same VA cannot cover the raw-VA request.
            // The older lazy view must supply the full argument or count range.
            auto shortBinding = i == 0u
                ? registry->RegisterProjectedBuffer(countTitle, countGuestOffset, sharedArgs.Get(), 0ull)
                : registry->RegisterProjectedBuffer(argsTitle, argGuestOffset + sizeof(D3D12_DISPATCH_ARGUMENTS),
                    sharedArgs.Get(), 0ull);
            auto outBinding = registry->Register(outTitle, uavBufDesc.Width, projectedOut[i].Get());
            auto projected = makeProjectedList(outTitle);
            if (!shortBinding.Valid() || !outBinding.Valid() || !projected) return 2;

            // Exercise both forms in both roles, with a fresh lazy member each time.
            void* const argsInput = i == 0u ? argsProxy.Get() : reinterpret_cast<void*>(argsTitle);
            void* const countInput = i == 0u ? reinterpret_cast<void*>(countTitle) : countProxy.Get();
            if (!projected->TryRecordTranslatedExecuteIndirect(
                    dispSig.Get(), 2u, argsInput, argGuestOffset, countInput, countGuestOffset) ||
                !projected->indirectClampScratch || FAILED(projected->recordingStatus) ||
                !ScarlettResource::TryFromResource(argsProxy.Get())->HasBufferProjection() ||
                !ScarlettResource::TryFromResource(countProxy.Get())->HasBufferProjection()) {
                std::printf("FAIL: projected indirect first use (case %u)\n", i);
                return 1;
            }
            toCopy.Transition.pResource = projectedOut[i].Get();
            auto* const desktop = projected->desktop.Get();
            desktop->ResourceBarrier(1u, &toCopy);
            desktop->CopyBufferRegion(rbBuf.Get(), 0ull, projectedOut[i].Get(), 0ull, outputBytes);
            if (FAILED(ScarlettCommandList::Close(projected.get()))) return 2;
            ID3D12CommandList* const batch[]{desktop};
            queue->ExecuteCommandLists(1u, batch);
            const UINT64 completion = 6ull + i;
            if (FAILED(queue->Signal(fence.Get(), completion)) ||
                FAILED(fence->SetEventOnCompletion(completion, nullptr))) return 2;

            const D3D12_RANGE outputRange{0u, outputBytes};
            if (FAILED(rbBuf->Map(0u, &outputRange, &mapped)) || !mapped) return 2;
            constexpr UINT32 expected[]{0xC0DE0000u, 0xC0DE1111u, 0xC0DE2222u, 0u, 0u, 0u, 0u};
            const bool dispatchMatches = std::memcmp(mapped, expected, sizeof(expected)) == 0;
            rbBuf->Unmap(0u, &noWrite);
            if (!dispatchMatches) {
                std::printf("FAIL: projected indirect GPU argument/count readback (case %u)\n", i);
                return 1;
            }

            auto rejected = makeProjectedList(outTitle);
            auto adjacent = registry->RegisterProjectedBuffer(countTitle + countWindowBytes,
                sizeof(projectedCount), sharedArgs.Get(), countOrigin + countGuestOffset);
            if (!rejected || !adjacent.Valid()) return 2;
            // The offset reaches a valid neighboring registration, outside this count projection.
            if (!rejected->TryRecordTranslatedExecuteIndirect(
                    dispSig.Get(), 2u, argsInput, argGuestOffset, countInput, countWindowBytes) ||
                rejected->indirectClampScratch) return 1;
            // Three records fit natively, but only two fit inside the title projection.
            if (rejected->TryRecordTranslatedExecuteIndirect(dispSig.Get(), 3u, argsInput, argGuestOffset, nullptr, 0ull) ||
                rejected->recordingStatus != E_INVALIDARG || rejected->indirectClampScratch) return 1;
        }
        std::puts("PASS: projected indirect argument/count first touch, GPU dispatch, and logical bounds");
    }

    std::puts("PASS: BUG-B compute pending fail-closed (direct+indirect) and GPU producer->ExecuteIndirect->consumer readback");
    return 0;
}

static int TestBugDDepthTwinsAndCrossQueueGpuOracles()
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) {
        std::puts("BUG-D BLOCKED: D3D12 device unavailable");
        return 2;
    }
    struct BlitPassCleanup {
        ID3D12Device* dev = nullptr;
        ~BlitPassCleanup()
        {
            if (dev) {
                ScarlettDepthPlaneBlitPass::ReleaseForDevice(dev);
            }
        }
    } blitCleanup{device.Get()};

    const D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};

    D3D12_COMMAND_QUEUE_DESC directQd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    D3D12_COMMAND_QUEUE_DESC computeQd{D3D12_COMMAND_LIST_TYPE_COMPUTE, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    ComPtr<ID3D12CommandQueue> directQueue;
    ComPtr<ID3D12CommandQueue> computeQueue;
    ComPtr<ID3D12CommandAllocator> directAlloc;
    ComPtr<ID3D12CommandAllocator> computeAlloc;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&directQd, IID_PPV_ARGS(&directQueue))) ||
        FAILED(device->CreateCommandQueue(&computeQd, IID_PPV_ARGS(&computeQueue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&directAlloc))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&computeAlloc))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        std::puts("BUG-D BLOCKED: queue/allocator/fence creation failed");
        return 2;
    }
    UINT64 fenceVal = 0ull;
    auto runDirectList = [&](ID3D12GraphicsCommandList* cmd) -> bool {
        if (FAILED(cmd->Close())) {
            return false;
        }
        ID3D12CommandList* lists[]{cmd};
        directQueue->ExecuteCommandLists(1u, lists);
        ++fenceVal;
        return SUCCEEDED(directQueue->Signal(fence.Get(), fenceVal)) &&
            SUCCEEDED(fence->SetEventOnCompletion(fenceVal, nullptr));
    };
    auto createBuf = [&](D3D12_HEAP_TYPE heap, UINT64 bytes, D3D12_RESOURCE_STATES state,
                         D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& out) -> bool {
        const D3D12_HEAP_PROPERTIES hp{heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
        return SUCCEEDED(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, IID_PPV_ARGS(&out))) && out != nullptr;
    };
    auto emitBarrier = [](ID3D12GraphicsCommandList* cmd, ID3D12Resource* res, UINT sub,
                          D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        if (before == after) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {res, sub, before, after};
        cmd->ResourceBarrier(1u, &b);
    };
    auto makeSubresLoc = [](ID3D12Resource* res, UINT sub) noexcept {
        D3D12_TEXTURE_COPY_LOCATION loc{};
        loc.pResource = res;
        loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        loc.SubresourceIndex = sub;
        return loc;
    };
    auto makeFootprintLoc = [](ID3D12Resource* res, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) noexcept {
        D3D12_TEXTURE_COPY_LOCATION loc{};
        loc.pResource = res;
        loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        loc.PlacedFootprint = fp;
        return loc;
    };

    ScarlettDescriptorBridge bridge(device.Get());
    constexpr UINT kW = 16u;
    constexpr UINT kH = 16u;

    // Oracle D1: 6-slice D16_UNORM (R16_TYPELESS) multi-slice depth twin GPU readback + OOB plane guard.
    {
        constexpr UINT kSlices = 6u;
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = kW;
        depthDesc.Height = kH;
        depthDesc.DepthOrArraySize = static_cast<UINT16>(kSlices);
        depthDesc.MipLevels = 1u;
        depthDesc.Format = DXGI_FORMAT_R16_TYPELESS;
        depthDesc.SampleDesc = {1u, 0u};
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_RESOURCE_DESC twinDesc = depthDesc;
        twinDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> depthArr;
        ComPtr<ID3D12Resource> twinArr;
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&depthArr))) ||
            FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&twinArr)))) {
            std::puts("BUG-D BLOCKED: D16 array resource creation failed");
            return 2;
        }
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kSlices> twinFps{};
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kSlices> depthFps{};
        UINT64 twinBytes = 0ull;
        UINT64 depthBytes = 0ull;
        device->GetCopyableFootprints(&twinDesc, 0u, kSlices, 0ull, twinFps.data(), nullptr, nullptr, &twinBytes);
        device->GetCopyableFootprints(&depthDesc, 0u, kSlices, 0ull, depthFps.data(), nullptr, nullptr, &depthBytes);
        ComPtr<ID3D12Resource> uploadBuf;
        ComPtr<ID3D12Resource> rbBuf;
        if (!createBuf(D3D12_HEAP_TYPE_UPLOAD, twinBytes, D3D12_RESOURCE_STATE_GENERIC_READ,
                D3D12_RESOURCE_FLAG_NONE, uploadBuf) ||
            !createBuf(D3D12_HEAP_TYPE_READBACK, depthBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, rbBuf)) {
            std::puts("BUG-D BLOCKED: D16 staging buffer creation failed");
            return 2;
        }
        void* upMapped = nullptr;
        const D3D12_RANGE noRead{0u, 0u};
        if (FAILED(uploadBuf->Map(0u, &noRead, &upMapped)) || !upMapped) {
            std::puts("BUG-D BLOCKED: D16 upload map failed");
            return 2;
        }
        auto* upBytes = static_cast<uint8_t*>(upMapped);
        for (UINT s = 0u; s < kSlices; ++s) {
            const uint16_t val = static_cast<uint16_t>(0x1001u * (s + 1u));
            for (UINT y = 0u; y < kH; ++y) {
                auto* row = reinterpret_cast<uint16_t*>(
                    upBytes + twinFps[s].Offset + UINT64{y} * twinFps[s].Footprint.RowPitch);
                for (UINT x = 0u; x < kW; ++x) {
                    row[x] = val;
                }
            }
        }
        uploadBuf->Unmap(0u, nullptr);

        ComPtr<ID3D12GraphicsCommandList> cmd;
        if (FAILED(directAlloc->Reset()) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, directAlloc.Get(),
                nullptr, IID_PPV_ARGS(&cmd)))) {
            std::puts("BUG-D BLOCKED: D16 command list creation failed");
            return 2;
        }
        emitBarrier(cmd.Get(), twinArr.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        for (UINT s = 0u; s < kSlices; ++s) {
            const auto dst = makeSubresLoc(twinArr.Get(), s);
            const auto src = makeFootprintLoc(uploadBuf.Get(), twinFps[s]);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        emitBarrier(cmd.Get(), twinArr.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        ScarlettDescriptorBridge::UavShadowEntry entry{};
        entry.shadowResource = twinArr;
        entry.sourceNativeResource = depthArr;
        entry.sourceFormat = DXGI_FORMAT_R16_TYPELESS;
        entry.shadowFormat = DXGI_FORMAT_R16_TYPELESS;
        entry.shadowViewFormat = DXGI_FORMAT_R16_UINT;
        entry.subresource = 0u;
        entry.shadowSubresource = 0u;
        entry.arraySliceCount = kSlices;
        entry.plane = 0u;
        entry.isDepthStencil = true;
        std::vector<ComPtr<ID3D12Resource>> keepAlive;
        bool clobbered = false;
        if (!bridge.RecordUavShadowPostSync(cmd.Get(), entry, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered)) {
            std::puts("FAIL: BUG-D D16 6-slice RecordUavShadowPostSync returned false");
            return 1;
        }
        // Out-of-bounds slice span must fail cleanly without partial copies and increment blitFailures.
        ScarlettDescriptorBridge::UavShadowEntry oobEntry = entry;
        oobEntry.subresource = 4u;
        oobEntry.arraySliceCount = 4u;
        const uint64_t failsBefore = ScarlettDepthPlaneBlitPass::SnapshotGlobalTelemetry().blitFailures;
        if (bridge.RecordUavShadowPostSync(cmd.Get(), oobEntry, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered) ||
            ScarlettDepthPlaneBlitPass::SnapshotGlobalTelemetry().blitFailures <= failsBefore) {
            std::puts("FAIL: BUG-D out-of-bounds multi-slice depth shadow did not fail with telemetry");
            return 1;
        }

        emitBarrier(cmd.Get(), depthArr.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (UINT s = 0u; s < kSlices; ++s) {
            const auto src = makeSubresLoc(depthArr.Get(), s);
            const auto dst = makeFootprintLoc(rbBuf.Get(), depthFps[s]);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        if (!runDirectList(cmd.Get())) {
            std::puts("BUG-D BLOCKED: D16 GPU execution failed");
            return 2;
        }
        void* rbMapped = nullptr;
        const D3D12_RANGE rbRange{0u, static_cast<SIZE_T>(depthBytes)};
        if (FAILED(rbBuf->Map(0u, &rbRange, &rbMapped)) || !rbMapped) {
            std::puts("BUG-D BLOCKED: D16 readback map failed");
            return 2;
        }
        const auto* rbBytes = static_cast<const uint8_t*>(rbMapped);
        bool d16Ok = true;
        for (UINT s = 0u; s < kSlices && d16Ok; ++s) {
            const uint16_t expected = static_cast<uint16_t>(0x1001u * (s + 1u));
            for (UINT y = 0u; y < kH && d16Ok; ++y) {
                const auto* row = reinterpret_cast<const uint16_t*>(
                    rbBytes + depthFps[s].Offset + UINT64{y} * depthFps[s].Footprint.RowPitch);
                for (UINT x = 0u; x < kW; ++x) {
                    if (row[x] != expected) {
                        d16Ok = false;
                        break;
                    }
                }
            }
        }
        rbBuf->Unmap(0u, &noRead);
        if (!d16Ok) {
            std::puts("FAIL: BUG-D 6-slice D16_UNORM depth twin GPU readback mismatch");
            return 1;
        }
    }

    // Oracle D2: D32_FLOAT_S8X24_UINT (R32G8X24_TYPELESS) depth pre/post sync + stencil preservation.
    {
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = kW;
        depthDesc.Height = kH;
        depthDesc.DepthOrArraySize = 1u;
        depthDesc.MipLevels = 1u;
        depthDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
        depthDesc.SampleDesc = {1u, 0u};
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE clearVal{};
        clearVal.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        clearVal.DepthStencil = {0.25f, 0x5Au};

        D3D12_RESOURCE_DESC twinDesc = depthDesc;
        twinDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        twinDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> depthTex;
        ComPtr<ID3D12Resource> twinTex;
        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u,
            D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        ComPtr<ID3D12DescriptorHeap> dsvHeap;
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearVal, IID_PPV_ARGS(&depthTex))) ||
            FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&twinTex))) ||
            FAILED(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)))) {
            std::puts("BUG-D BLOCKED: D32S8 resource/DSV creation failed");
            return 2;
        }
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(depthTex.Get(), &dsvDesc, dsvHeap->GetCPUDescriptorHandleForHeapStart());

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT twinFp{}, depthFp{}, stencilFp{};
        UINT64 twinBytes = 0ull, depthBytes = 0ull, stencilBytes = 0ull;
        device->GetCopyableFootprints(&twinDesc, 0u, 1u, 0ull, &twinFp, nullptr, nullptr, &twinBytes);
        device->GetCopyableFootprints(&depthDesc, 0u, 1u, 0ull, &depthFp, nullptr, nullptr, &depthBytes);
        device->GetCopyableFootprints(&depthDesc, 1u, 1u, 0ull, &stencilFp, nullptr, nullptr, &stencilBytes);

        ComPtr<ID3D12Resource> upload075, preRb, depthRb, stencilRb;
        if (!createBuf(D3D12_HEAP_TYPE_UPLOAD, twinBytes, D3D12_RESOURCE_STATE_GENERIC_READ,
                D3D12_RESOURCE_FLAG_NONE, upload075) ||
            !createBuf(D3D12_HEAP_TYPE_READBACK, twinBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, preRb) ||
            !createBuf(D3D12_HEAP_TYPE_READBACK, depthBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, depthRb) ||
            !createBuf(D3D12_HEAP_TYPE_READBACK, stencilBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, stencilRb)) {
            std::puts("BUG-D BLOCKED: D32S8 staging buffer creation failed");
            return 2;
        }
        const D3D12_RANGE noRead{0u, 0u};
        void* upPtr = nullptr;
        if (FAILED(upload075->Map(0u, &noRead, &upPtr)) || !upPtr) {
            std::puts("BUG-D BLOCKED: D32S8 upload map failed");
            return 2;
        }
        for (UINT y = 0u; y < kH; ++y) {
            auto* row = reinterpret_cast<float*>(
                static_cast<uint8_t*>(upPtr) + UINT64{y} * twinFp.Footprint.RowPitch);
            for (UINT x = 0u; x < kW; ++x) row[x] = 0.75f;
        }
        upload075->Unmap(0u, nullptr);

        ComPtr<ID3D12GraphicsCommandList> cmd;
        if (FAILED(directAlloc->Reset()) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, directAlloc.Get(),
                nullptr, IID_PPV_ARGS(&cmd)))) {
            std::puts("BUG-D BLOCKED: D32S8 command list creation failed");
            return 2;
        }
        cmd->ClearDepthStencilView(dsvHeap->GetCPUDescriptorHandleForHeapStart(),
            D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.25f, 0x5Au, 0u, nullptr);
        emitBarrier(cmd.Get(), depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);

        ScarlettDescriptorBridge::UavShadowEntry entry{};
        entry.shadowResource = twinTex;
        entry.sourceNativeResource = depthTex;
        entry.sourceFormat = DXGI_FORMAT_R32G8X24_TYPELESS;
        entry.shadowFormat = DXGI_FORMAT_R32_TYPELESS;
        entry.shadowViewFormat = DXGI_FORMAT_R32_FLOAT;
        entry.subresource = 0u;
        entry.shadowSubresource = 0u;
        entry.arraySliceCount = 1u;
        entry.plane = 0u;
        entry.isDepthStencil = true;
        std::vector<ComPtr<ID3D12Resource>> keepAlive;
        bool clobbered = false;
        if (!bridge.RecordUavShadowPreSync(cmd.Get(), entry, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered)) {
            std::puts("FAIL: BUG-D D32S8 RecordUavShadowPreSync returned false");
            return 1;
        }
        emitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        {
            const auto src = makeSubresLoc(twinTex.Get(), 0u);
            const auto dst = makeFootprintLoc(preRb.Get(), twinFp);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        emitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        {
            const auto dst = makeSubresLoc(twinTex.Get(), 0u);
            const auto src = makeFootprintLoc(upload075.Get(), twinFp);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        emitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (!bridge.RecordUavShadowPostSync(cmd.Get(), entry, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered)) {
            std::puts("FAIL: BUG-D D32S8 RecordUavShadowPostSync returned false");
            return 1;
        }
        emitBarrier(cmd.Get(), depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        {
            const auto src0 = makeSubresLoc(depthTex.Get(), 0u);
            const auto dst0 = makeFootprintLoc(depthRb.Get(), depthFp);
            cmd->CopyTextureRegion(&dst0, 0u, 0u, 0u, &src0, nullptr);
            const auto src1 = makeSubresLoc(depthTex.Get(), 1u);
            const auto dst1 = makeFootprintLoc(stencilRb.Get(), stencilFp);
            cmd->CopyTextureRegion(&dst1, 0u, 0u, 0u, &src1, nullptr);
        }
        if (!runDirectList(cmd.Get())) {
            std::puts("BUG-D BLOCKED: D32S8 GPU execution failed");
            return 2;
        }
        void *prePtr = nullptr, *dPtr = nullptr, *sPtr = nullptr;
        const D3D12_RANGE preR{0u, static_cast<SIZE_T>(twinBytes)};
        const D3D12_RANGE dR{0u, static_cast<SIZE_T>(depthBytes)};
        const D3D12_RANGE sR{0u, static_cast<SIZE_T>(stencilBytes)};
        if (FAILED(preRb->Map(0u, &preR, &prePtr)) || !prePtr ||
            FAILED(depthRb->Map(0u, &dR, &dPtr)) || !dPtr ||
            FAILED(stencilRb->Map(0u, &sR, &sPtr)) || !sPtr) {
            std::puts("BUG-D BLOCKED: D32S8 readback map failed");
            return 2;
        }
        bool d32Ok = true;
        for (UINT y = 0u; y < kH && d32Ok; ++y) {
            const auto* preRow = reinterpret_cast<const float*>(
                static_cast<const uint8_t*>(prePtr) + UINT64{y} * twinFp.Footprint.RowPitch);
            const auto* dRow = reinterpret_cast<const float*>(
                static_cast<const uint8_t*>(dPtr) + UINT64{y} * depthFp.Footprint.RowPitch);
            const auto* sRow = static_cast<const uint8_t*>(sPtr) + UINT64{y} * stencilFp.Footprint.RowPitch;
            for (UINT x = 0u; x < kW; ++x) {
                if (preRow[x] != 0.25f || dRow[x] != 0.75f || sRow[x] != 0x5Au) {
                    d32Ok = false;
                    break;
                }
            }
        }
        preRb->Unmap(0u, &noRead);
        depthRb->Unmap(0u, &noRead);
        stencilRb->Unmap(0u, &noRead);
        if (!d32Ok) {
            std::puts("FAIL: BUG-D D32_FLOAT_S8X24_UINT depth+stencil preservation GPU readback mismatch");
            return 1;
        }
    }

    // Oracle D3: D24_UNORM_S8_UINT (R24G8_TYPELESS) compute-queue rejection + telemetry,
    //            AND direct-queue RecordD24Seed + RecordBlit with INDEPENDENT plane-0/plane-1 states
    //            verifying both written depth and preserved stencil on GPU readback.
    {
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = kW;
        depthDesc.Height = kH;
        depthDesc.DepthOrArraySize = 1u;
        depthDesc.MipLevels = 1u;
        depthDesc.Format = DXGI_FORMAT_R24G8_TYPELESS;
        depthDesc.SampleDesc = {1u, 0u};
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE clearVal{};
        clearVal.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        clearVal.DepthStencil = {0.25f, 0xA5u};

        D3D12_RESOURCE_DESC twinDesc = depthDesc;
        twinDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        twinDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> depthTex;
        ComPtr<ID3D12Resource> twinTex;
        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u,
            D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        ComPtr<ID3D12DescriptorHeap> dsvHeap;
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearVal, IID_PPV_ARGS(&depthTex))) ||
            FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&twinTex))) ||
            FAILED(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)))) {
            std::puts("BUG-D BLOCKED: D24S8 resource/DSV creation failed");
            return 2;
        }
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(depthTex.Get(), &dsvDesc, dsvHeap->GetCPUDescriptorHandleForHeapStart());

        auto blitPass = ScarlettDepthPlaneBlitPass::AcquireForDevice(device.Get());
        if (!blitPass) {
            std::puts("BUG-D BLOCKED: ScarlettDepthPlaneBlitPass acquire failed");
            return 2;
        }

        // D3a: Compute-queue D24S8 must fail cleanly and record blitFailures telemetry.
        {
            ComPtr<ID3D12GraphicsCommandList> compCmd;
            if (FAILED(computeAlloc->Reset()) ||
                FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_COMPUTE, computeAlloc.Get(),
                    nullptr, IID_PPV_ARGS(&compCmd)))) {
                std::puts("BUG-D BLOCKED: D24S8 compute list creation failed");
                return 2;
            }
            ScarlettDescriptorBridge::UavShadowEntry d24Entry{};
            d24Entry.shadowResource = twinTex;
            d24Entry.sourceNativeResource = depthTex;
            d24Entry.sourceFormat = DXGI_FORMAT_R24G8_TYPELESS;
            d24Entry.shadowFormat = DXGI_FORMAT_R32_TYPELESS;
            d24Entry.shadowViewFormat = DXGI_FORMAT_R32_FLOAT;
            d24Entry.subresource = 0u;
            d24Entry.shadowSubresource = 0u;
            d24Entry.arraySliceCount = 1u;
            d24Entry.plane = 0u;
            d24Entry.isDepthStencil = true;
            std::vector<ComPtr<ID3D12Resource>> keepAlive;
            bool clobbered = false;
            const uint64_t failsBefore = ScarlettDepthPlaneBlitPass::SnapshotGlobalTelemetry().blitFailures;
            const bool preOk = bridge.RecordUavShadowPreSync(compCmd.Get(), d24Entry,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered);
            const bool postOk = bridge.RecordUavShadowPostSync(compCmd.Get(), d24Entry,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered);
            const bool directBlitOk = blitPass->RecordBlit(compCmd.Get(), depthTex.Get(), twinTex.Get(),
                0u, 0u, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, D3D12_RESOURCE_STATE_COMMON);
            const uint64_t failsAfter = ScarlettDepthPlaneBlitPass::SnapshotGlobalTelemetry().blitFailures;
            (void)compCmd->Close();
            if (preOk || postOk || directBlitOk || failsAfter < failsBefore + 3ull) {
                std::printf("FAIL: BUG-D compute-queue D24S8 did not fail with telemetry (pre=%u post=%u blit=%u fails=%llu->%llu)\n",
                    preOk ? 1u : 0u, postOk ? 1u : 0u, directBlitOk ? 1u : 0u,
                    static_cast<unsigned long long>(failsBefore), static_cast<unsigned long long>(failsAfter));
                return 1;
            }
        }

        // D3b: Direct-queue D24S8 seed + RecordBlit with DIVERGENT plane states:
        //      plane 0 = DEPTH_WRITE, plane 1 (stencil) = COMMON -> verifies depth updated & stencil 0xA5 preserved!
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT twinFp{}, depthFp{}, stencilFp{};
        UINT64 twinBytes = 0ull, depthBytes = 0ull, stencilBytes = 0ull;
        device->GetCopyableFootprints(&twinDesc, 0u, 1u, 0ull, &twinFp, nullptr, nullptr, &twinBytes);
        device->GetCopyableFootprints(&depthDesc, 0u, 1u, 0ull, &depthFp, nullptr, nullptr, &depthBytes);
        device->GetCopyableFootprints(&depthDesc, 1u, 1u, 0ull, &stencilFp, nullptr, nullptr, &stencilBytes);

        ComPtr<ID3D12Resource> upload075, seedRb, depthRb, stencilRb;
        if (!createBuf(D3D12_HEAP_TYPE_UPLOAD, twinBytes, D3D12_RESOURCE_STATE_GENERIC_READ,
                D3D12_RESOURCE_FLAG_NONE, upload075) ||
            !createBuf(D3D12_HEAP_TYPE_READBACK, twinBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, seedRb) ||
            !createBuf(D3D12_HEAP_TYPE_READBACK, depthBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, depthRb) ||
            !createBuf(D3D12_HEAP_TYPE_READBACK, stencilBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, stencilRb)) {
            std::puts("BUG-D BLOCKED: D24S8 staging buffer creation failed");
            return 2;
        }
        const D3D12_RANGE noRead{0u, 0u};
        void* upPtr = nullptr;
        if (FAILED(upload075->Map(0u, &noRead, &upPtr)) || !upPtr) {
            std::puts("BUG-D BLOCKED: D24S8 upload map failed");
            return 2;
        }
        for (UINT y = 0u; y < kH; ++y) {
            auto* row = reinterpret_cast<float*>(
                static_cast<uint8_t*>(upPtr) + UINT64{y} * twinFp.Footprint.RowPitch);
            for (UINT x = 0u; x < kW; ++x) row[x] = 0.75f;
        }
        upload075->Unmap(0u, nullptr);

        ComPtr<ID3D12GraphicsCommandList> cmd;
        if (FAILED(directAlloc->Reset()) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, directAlloc.Get(),
                nullptr, IID_PPV_ARGS(&cmd)))) {
            std::puts("BUG-D BLOCKED: D24S8 direct list creation failed");
            return 2;
        }
        cmd->ClearDepthStencilView(dsvHeap->GetCPUDescriptorHandleForHeapStart(),
            D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.25f, 0xA5u, 0u, nullptr);
        // Move both planes to COMMON so RecordD24Seed reads plane 0 while plane 1 rests in COMMON.
        emitBarrier(cmd.Get(), depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);

        std::vector<ComPtr<ID3D12Resource>> keepAlive;
        bool seedClobbered = false;
        if (!blitPass->RecordD24Seed(cmd.Get(), depthTex.Get(), twinTex.Get(), 0u, 0u,
                DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &seedClobbered) || !seedClobbered) {
            std::puts("FAIL: BUG-D D24S8 RecordD24Seed failed");
            return 1;
        }
        emitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        {
            const auto src = makeSubresLoc(twinTex.Get(), 0u);
            const auto dst = makeFootprintLoc(seedRb.Get(), twinFp);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        emitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        {
            const auto dst = makeSubresLoc(twinTex.Get(), 0u);
            const auto src = makeFootprintLoc(upload075.Get(), twinFp);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        emitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        // Divergent plane states: plane 0 in DEPTH_WRITE, plane 1 in COMMON.
        emitBarrier(cmd.Get(), depthTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (!blitPass->RecordBlit(cmd.Get(), depthTex.Get(), twinTex.Get(), 0u, 0u,
                DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, D3D12_RESOURCE_STATE_COMMON)) {
            std::puts("FAIL: BUG-D D24S8 RecordBlit with independent plane-0/plane-1 states failed");
            return 1;
        }
        // Plane 0 must be back in DEPTH_WRITE and plane 1 back in COMMON.
        emitBarrier(cmd.Get(), depthTex.Get(), 0u,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        emitBarrier(cmd.Get(), depthTex.Get(), 1u,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        {
            const auto src0 = makeSubresLoc(depthTex.Get(), 0u);
            const auto dst0 = makeFootprintLoc(depthRb.Get(), depthFp);
            cmd->CopyTextureRegion(&dst0, 0u, 0u, 0u, &src0, nullptr);
            const auto src1 = makeSubresLoc(depthTex.Get(), 1u);
            const auto dst1 = makeFootprintLoc(stencilRb.Get(), stencilFp);
            cmd->CopyTextureRegion(&dst1, 0u, 0u, 0u, &src1, nullptr);
        }
        if (!runDirectList(cmd.Get())) {
            std::puts("BUG-D BLOCKED: D24S8 GPU execution failed");
            return 2;
        }
        void *seedPtr = nullptr, *dPtr = nullptr, *sPtr = nullptr;
        const D3D12_RANGE seedR{0u, static_cast<SIZE_T>(twinBytes)};
        const D3D12_RANGE dR{0u, static_cast<SIZE_T>(depthBytes)};
        const D3D12_RANGE sR{0u, static_cast<SIZE_T>(stencilBytes)};
        if (FAILED(seedRb->Map(0u, &seedR, &seedPtr)) || !seedPtr ||
            FAILED(depthRb->Map(0u, &dR, &dPtr)) || !dPtr ||
            FAILED(stencilRb->Map(0u, &sR, &sPtr)) || !sPtr) {
            std::puts("BUG-D BLOCKED: D24S8 readback map failed");
            return 2;
        }
        bool d24Ok = true;
        for (UINT y = 0u; y < kH && d24Ok; ++y) {
            const auto* seedRow = reinterpret_cast<const float*>(
                static_cast<const uint8_t*>(seedPtr) + UINT64{y} * twinFp.Footprint.RowPitch);
            const auto* dRow = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(dPtr) + UINT64{y} * depthFp.Footprint.RowPitch);
            const auto* sRow = static_cast<const uint8_t*>(sPtr) + UINT64{y} * stencilFp.Footprint.RowPitch;
            for (UINT x = 0u; x < kW; ++x) {
                const float decodedD24 = static_cast<float>(dRow[x] & 0x00FFFFFFu) / 16777215.0f;
                if (std::fabs(seedRow[x] - 0.25f) > 1e-4f ||
                    std::fabs(decodedD24 - 0.75f) > 1e-4f ||
                    sRow[x] != 0xA5u) {
                    d24Ok = false;
                    break;
                }
            }
        }
        seedRb->Unmap(0u, &noRead);
        depthRb->Unmap(0u, &noRead);
        stencilRb->Unmap(0u, &noRead);
        if (!d24Ok) {
            std::puts("FAIL: BUG-D D24_UNORM_S8_UINT independent-plane depth+stencil GPU readback mismatch");
            return 1;
        }
    }

    // Oracle D4: Two same-size distinct DSVs never conflate + Cross-Queue Compute->Direct coherency readback.
    {
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = kW;
        depthDesc.Height = kH;
        depthDesc.DepthOrArraySize = 1u;
        depthDesc.MipLevels = 1u;
        depthDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        depthDesc.SampleDesc = {1u, 0u};
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE clearA{};
        clearA.Format = DXGI_FORMAT_D32_FLOAT;
        clearA.DepthStencil = {0.25f, 0u};
        D3D12_CLEAR_VALUE clearB{};
        clearB.Format = DXGI_FORMAT_D32_FLOAT;
        clearB.DepthStencil = {0.875f, 0u};
        D3D12_RESOURCE_DESC twinDesc = depthDesc;
        twinDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> depthA, depthB, twinA, twinB;
        D3D12_DESCRIPTOR_HEAP_DESC dsvHd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        ComPtr<ID3D12DescriptorHeap> dsvHeap;
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearA, IID_PPV_ARGS(&depthA))) ||
            FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearB, IID_PPV_ARGS(&depthB))) ||
            FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&twinA))) ||
            FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&twinB))) ||
            FAILED(device->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap)))) {
            std::puts("BUG-D BLOCKED: dual DSV resource creation failed");
            return 2;
        }
        const UINT dsvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        const D3D12_CPU_DESCRIPTOR_HANDLE hA = dsvHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_CPU_DESCRIPTOR_HANDLE hB{hA.ptr + dsvStep};
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(depthA.Get(), &dsvDesc, hA);
        device->CreateDepthStencilView(depthB.Get(), &dsvDesc, hB);

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 fpBytes = 0ull;
        device->GetCopyableFootprints(&twinDesc, 0u, 1u, 0ull, &fp, nullptr, nullptr, &fpBytes);
        ComPtr<ID3D12Resource> rbA, rbB;
        if (!createBuf(D3D12_HEAP_TYPE_READBACK, fpBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, rbA) ||
            !createBuf(D3D12_HEAP_TYPE_READBACK, fpBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, rbB)) {
            std::puts("BUG-D BLOCKED: dual DSV readback buffer creation failed");
            return 2;
        }
        ComPtr<ID3D12GraphicsCommandList> cmd;
        if (FAILED(directAlloc->Reset()) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, directAlloc.Get(),
                nullptr, IID_PPV_ARGS(&cmd)))) {
            std::puts("BUG-D BLOCKED: dual DSV command list creation failed");
            return 2;
        }
        cmd->ClearDepthStencilView(hA, D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0u, 0u, nullptr);
        cmd->ClearDepthStencilView(hB, D3D12_CLEAR_FLAG_DEPTH, 0.875f, 0u, 0u, nullptr);
        emitBarrier(cmd.Get(), depthA.Get(), 0u, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
        emitBarrier(cmd.Get(), depthB.Get(), 0u, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);

        ScarlettDescriptorBridge::UavShadowEntry entA{};
        entA.shadowResource = twinA;
        entA.sourceNativeResource = depthA;
        entA.sourceFormat = DXGI_FORMAT_R32_TYPELESS;
        entA.shadowFormat = DXGI_FORMAT_R32_TYPELESS;
        entA.shadowViewFormat = DXGI_FORMAT_R32_FLOAT;
        entA.isDepthStencil = true;
        ScarlettDescriptorBridge::UavShadowEntry entB = entA;
        entB.shadowResource = twinB;
        entB.sourceNativeResource = depthB;
        std::vector<ComPtr<ID3D12Resource>> keepAlive;
        bool clobbered = false;
        if (!bridge.RecordUavShadowPreSync(cmd.Get(), entA, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered) ||
            !bridge.RecordUavShadowPreSync(cmd.Get(), entB, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered)) {
            std::puts("FAIL: BUG-D dual same-size DSV pre-sync failed");
            return 1;
        }
        emitBarrier(cmd.Get(), twinA.Get(), 0u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        emitBarrier(cmd.Get(), twinB.Get(), 0u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        {
            const auto srcA = makeSubresLoc(twinA.Get(), 0u);
            const auto dstA = makeFootprintLoc(rbA.Get(), fp);
            cmd->CopyTextureRegion(&dstA, 0u, 0u, 0u, &srcA, nullptr);
            const auto srcB = makeSubresLoc(twinB.Get(), 0u);
            const auto dstB = makeFootprintLoc(rbB.Get(), fp);
            cmd->CopyTextureRegion(&dstB, 0u, 0u, 0u, &srcB, nullptr);
        }
        if (!runDirectList(cmd.Get())) {
            std::puts("BUG-D BLOCKED: dual DSV GPU execution failed");
            return 2;
        }
        const D3D12_RANGE noRead{0u, 0u};
        const D3D12_RANGE fpRange{0u, static_cast<SIZE_T>(fpBytes)};
        void *pA = nullptr, *pB = nullptr;
        if (FAILED(rbA->Map(0u, &fpRange, &pA)) || !pA ||
            FAILED(rbB->Map(0u, &fpRange, &pB)) || !pB) {
            std::puts("BUG-D BLOCKED: dual DSV readback map failed");
            return 2;
        }
        bool dualOk = true;
        for (UINT y = 0u; y < kH && dualOk; ++y) {
            const auto* rowA = reinterpret_cast<const float*>(
                static_cast<const uint8_t*>(pA) + UINT64{y} * fp.Footprint.RowPitch);
            const auto* rowB = reinterpret_cast<const float*>(
                static_cast<const uint8_t*>(pB) + UINT64{y} * fp.Footprint.RowPitch);
            for (UINT x = 0u; x < kW; ++x) {
                if (rowA[x] != 0.25f || rowB[x] != 0.875f) {
                    dualOk = false;
                    break;
                }
            }
        }
        rbA->Unmap(0u, &noRead);
        rbB->Unmap(0u, &noRead);
        if (!dualOk) {
            std::puts("FAIL: BUG-D two same-size distinct DSVs readback mismatch");
            return 1;
        }

        // Cross-queue Compute producer -> Fence Wait -> Direct consumer readback (64 dwords)
        static constexpr char kCrossQueueHlsl[] =
            "RWByteAddressBuffer g_bvh : register(u0);\n"
            "[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID) {\n"
            "  g_bvh.Store(id.x * 4u, 0xB0700000u | id.x);\n"
            "}\n";
        std::vector<uint8_t> csBc;
        if (!CompileOracleCs50(kCrossQueueHlsl, csBc)) {
            std::puts("BUG-D BLOCKED: cross-queue CS compile failed");
            return 2;
        }
        D3D12_ROOT_PARAMETER uavParam{};
        uavParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        uavParam.Descriptor = {0u, 0u};
        uavParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc{1u, &uavParam, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3D12RootSignature> csRoot;
        if (!SerializeOracleRootSignature(device.Get(), rsDesc, csRoot)) {
            std::puts("BUG-D BLOCKED: cross-queue root sig failed");
            return 2;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc{};
        csDesc.pRootSignature = csRoot.Get();
        csDesc.CS = {csBc.data(), csBc.size()};
        ComPtr<ID3D12PipelineState> csPso;
        ComPtr<ID3D12Resource> bvhBuf, bvhRb;
        ComPtr<ID3D12GraphicsCommandList> compCmd, dirCmd;
        if (FAILED(device->CreateComputePipelineState(&csDesc, IID_PPV_ARGS(&csPso))) ||
            !createBuf(D3D12_HEAP_TYPE_DEFAULT, 256ull, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, bvhBuf) ||
            !createBuf(D3D12_HEAP_TYPE_READBACK, 256ull, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, bvhRb) ||
            FAILED(computeAlloc->Reset()) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_COMPUTE, computeAlloc.Get(),
                nullptr, IID_PPV_ARGS(&compCmd))) ||
            FAILED(directAlloc->Reset()) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, directAlloc.Get(),
                nullptr, IID_PPV_ARGS(&dirCmd)))) {
            std::puts("BUG-D BLOCKED: cross-queue resource/list setup failed");
            return 2;
        }
        emitBarrier(compCmd.Get(), bvhBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        compCmd->SetComputeRootSignature(csRoot.Get());
        compCmd->SetPipelineState(csPso.Get());
        compCmd->SetComputeRootUnorderedAccessView(0u, bvhBuf->GetGPUVirtualAddress());
        compCmd->Dispatch(1u, 1u, 1u);
        emitBarrier(compCmd.Get(), bvhBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        if (FAILED(compCmd->Close())) {
            std::puts("BUG-D BLOCKED: cross-queue compute Close failed");
            return 2;
        }
        ID3D12CommandList* compLists[]{compCmd.Get()};
        computeQueue->ExecuteCommandLists(1u, compLists);
        const UINT64 prodVal = ++fenceVal;
        if (FAILED(computeQueue->Signal(fence.Get(), prodVal)) ||
            FAILED(directQueue->Wait(fence.Get(), prodVal))) {
            std::puts("BUG-D BLOCKED: cross-queue fence sync failed");
            return 2;
        }
        emitBarrier(dirCmd.Get(), bvhBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        dirCmd->CopyBufferRegion(bvhRb.Get(), 0ull, bvhBuf.Get(), 0ull, 256ull);
        if (!runDirectList(dirCmd.Get())) {
            std::puts("BUG-D BLOCKED: cross-queue direct execution failed");
            return 2;
        }
        void* bvhPtr = nullptr;
        const D3D12_RANGE bvhRange{0u, 256u};
        if (FAILED(bvhRb->Map(0u, &bvhRange, &bvhPtr)) || !bvhPtr) {
            std::puts("BUG-D BLOCKED: cross-queue readback map failed");
            return 2;
        }
        const auto* bvhWords = static_cast<const uint32_t*>(bvhPtr);
        bool xqOk = true;
        for (UINT i = 0u; i < 64u; ++i) {
            if (bvhWords[i] != (0xB0700000u | i)) {
                xqOk = false;
                break;
            }
        }
        bvhRb->Unmap(0u, &noRead);
        if (!xqOk) {
            std::puts("FAIL: BUG-D cross-queue compute->direct GPU readback mismatch");
            return 1;
        }
    }

    std::puts("PASS: BUG-D depth twins (6-slice D16, D32S8, D24S8 divergent planes + compute rejection, dual DSV, cross-queue)");
    return 0;
}

static int TestPhase6bGpuRoClipAndSelectiveUavReadback()
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;

    const HMODULE d3dDll = LoadLibraryW(L"d3d12.dll");
    const auto createDeviceFn = d3dDll
        ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3dDll, "D3D12CreateDevice"))
        : nullptr;
    ComPtr<ID3D12Device> dev;
    if (!createDeviceFn || FAILED(createDeviceFn(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(dev.GetAddressOf())))) {
        std::puts("SKIP: Phase 6B GPU-RO/UAV readback test (no D3D12 device)");
        return 0;
    }

    // 1. Verify GpuWrittenResourceTracker::MarkWritten clips PAGE_GRAPHICS_EXECUTE_READ
    //    sub-ranges inside a mixed-protection split placeholder buffer while keeping
    //    the PAGE_GRAPHICS_READWRITE suffix marked GPU-written.
    HMODULE xmemMod = GetModuleHandleW(L"xmem.dll");
    bool loadedXmemHere = false;
    if (!xmemMod) {
        const wchar_t* const xmemPaths[] = {
            L"xmem.dll",
            L"..\\..\\xmem\\build\\xmem.dll",
            L"..\\xmem\\build\\xmem.dll",
        };
        for (const wchar_t* p : xmemPaths) {
            xmemMod = LoadLibraryW(p);
            if (xmemMod) {
                loadedXmemHere = true;
                break;
            }
        }
    }
    if (xmemMod) {
        using PfnXMemVirtualAlloc = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
        const auto xmemVirtAlloc = reinterpret_cast<PfnXMemVirtualAlloc>(
            GetProcAddress(xmemMod, "XMemVirtualAlloc"));
        if (xmemVirtAlloc) {
            constexpr SIZE_T kSegBytes = 64u * 1024u;
            constexpr SIZE_T kTotalBytes = 2u * kSegBytes;
            constexpr DWORD kReservePlaceholder = 0x40000u;
            constexpr DWORD kReplacePlaceholder = 0x4000u;
            constexpr DWORD kPreservePlaceholder = 2u;
            constexpr DWORD kGpuExecRead = 0x00008000u;
            constexpr DWORD kGpuReadWrite = 0x00002000u;

            auto* const phBase = static_cast<uint8_t*>(xmemVirtAlloc(
                nullptr, kTotalBytes, MEM_RESERVE | kReservePlaceholder, 3ull, PAGE_NOACCESS));
            if (phBase && VirtualFree(phBase, kSegBytes, MEM_RELEASE | kPreservePlaceholder)) {
                void* const segRo = xmemVirtAlloc(
                    phBase, kSegBytes, MEM_RESERVE | kReplacePlaceholder | MEM_COMMIT,
                    3ull, PAGE_READWRITE | kGpuExecRead);
                void* const segRw = xmemVirtAlloc(
                    phBase + kSegBytes, kSegBytes, MEM_RESERVE | kReplacePlaceholder | MEM_COMMIT,
                    3ull, PAGE_READWRITE | kGpuReadWrite);
                if (segRo == phBase && segRw == phBase + kSegBytes) {
                    D3D12_HEAP_PROPERTIES defHp{};
                    defHp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    defHp.CreationNodeMask = 1u;
                    defHp.VisibleNodeMask = 1u;
                    D3D12_RESOURCE_DESC mixedDesc{};
                    mixedDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    mixedDesc.Width = kTotalBytes;
                    mixedDesc.Height = 1u;
                    mixedDesc.DepthOrArraySize = 1u;
                    mixedDesc.MipLevels = 1u;
                    mixedDesc.SampleDesc.Count = 1u;
                    mixedDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    mixedDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    ComPtr<ID3D12Resource> mixedRes;
                    if (SUCCEEDED(dev->CreateCommittedResource(
                            &defHp, D3D12_HEAP_FLAG_NONE, &mixedDesc,
                            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(mixedRes.GetAddressOf())))) {
                        auto& tracker = GpuWrittenResourceTracker::Instance();
                        tracker.ForgetResource(mixedRes.Get());
                        tracker.RegisterNativeTitleSpan(
                            mixedRes.Get(), reinterpret_cast<UINT64>(phBase), kTotalBytes);
                        tracker.MarkWritten(mixedRes.Get(), 0ull, UINT64_MAX);
                        const bool roPrefixClean = !tracker.IsRangeWritten(mixedRes.Get(), 0ull, kSegBytes);
                        const bool rwSuffixWritten = tracker.IsRangeWritten(mixedRes.Get(), kSegBytes, kSegBytes);
                        std::vector<GpuWrittenResourceTracker::ByteRange> writable;
                        const bool clippedOk =
                            tracker.QueryClippedGpuWritableSubranges(mixedRes.Get(), 0ull, kTotalBytes, writable) &&
                            writable.size() == 1u &&
                            writable[0].begin == kSegBytes &&
                            writable[0].end == kTotalBytes;
                        tracker.ForgetResource(mixedRes.Get());
                        if (!roPrefixClean || !rwSuffixWritten || !clippedOk) {
                            std::printf(
                                "FAIL: Phase 6B GPU-RO clipping failed (roClean=%u rwWritten=%u clippedOk=%u)\n",
                                roPrefixClean ? 1u : 0u, rwSuffixWritten ? 1u : 0u, clippedOk ? 1u : 0u);
                            VirtualFree(phBase, kSegBytes, MEM_RELEASE | kPreservePlaceholder);
                            VirtualFree(phBase + kSegBytes, kSegBytes, MEM_RELEASE | kPreservePlaceholder);
                            VirtualFree(phBase, 0u, MEM_RELEASE);
                            if (loadedXmemHere) FreeLibrary(xmemMod);
                            return 1;
                        }
                    }
                }
                VirtualFree(phBase, kSegBytes, MEM_RELEASE | kPreservePlaceholder);
                VirtualFree(phBase + kSegBytes, kSegBytes, MEM_RELEASE | kPreservePlaceholder);
                VirtualFree(phBase, 0u, MEM_RELEASE);
            }
        }
        if (loadedXmemHere) {
            FreeLibrary(xmemMod);
        }
    }

    // 2. GPU oracle for differential 3-way selective readback:
    //    GPU mutates only dword 1 while CPU concurrently mutates dword 0;
    //    PlacedBufferReadback::Publish must land GPU dword 1 without clobbering CPU dword 0.
    constexpr UINT64 kBufBytes = 4096ull;
    auto* const titleCpu = static_cast<uint32_t*>(
        VirtualAlloc(nullptr, static_cast<SIZE_T>(kBufBytes), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!titleCpu) {
        return 1;
    }
    for (size_t i = 0u; i < kBufBytes / sizeof(uint32_t); ++i) {
        titleCpu[i] = 0x10000000u + static_cast<uint32_t>(i);
    }
    D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES upHp{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES rbHp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC bufDesc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0u, kBufBytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC upDesc = bufDesc;
    upDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_RESOURCE_DESC rbDesc = upDesc;
    rbDesc.Width = 2ull * kBufBytes;

    ComPtr<ID3D12Resource> gpuBuf, upInit, upPatch, rbStage, proxyWrap;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12Fence> fence;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool setupOk =
        ev != nullptr &&
        SUCCEEDED(dev->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(gpuBuf.GetAddressOf()))) &&
        SUCCEEDED(dev->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &upDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upInit.GetAddressOf()))) &&
        SUCCEEDED(dev->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &upDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upPatch.GetAddressOf()))) &&
        SUCCEEDED(dev->CreateCommittedResource(&rbHp, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbStage.GetAddressOf()))) &&
        SUCCEEDED(ScarlettResource::Wrap(gpuBuf.Get(), reinterpret_cast<UINT64>(titleCpu), kBufBytes, true,
            IID_PPV_ARGS(proxyWrap.GetAddressOf()), nullptr, &bufDesc)) &&
        SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) &&
        SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) &&
        SUCCEEDED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(cmd.GetAddressOf()))) &&
        SUCCEEDED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())));
    if (!setupOk) {
        if (ev) CloseHandle(ev);
        VirtualFree(titleCpu, 0u, MEM_RELEASE);
        return 1;
    }

    void* mapInit = nullptr;
    void* mapPatch = nullptr;
    const D3D12_RANGE noRead{0u, 0u};
    if (FAILED(upInit->Map(0u, &noRead, &mapInit)) || FAILED(upPatch->Map(0u, &noRead, &mapPatch))) {
        CloseHandle(ev);
        VirtualFree(titleCpu, 0u, MEM_RELEASE);
        return 1;
    }
    std::memcpy(mapInit, titleCpu, static_cast<size_t>(kBufBytes));
    const uint32_t gpuMutatedWord = 0xDEADBEEFu;
    std::memcpy(mapPatch, &gpuMutatedWord, sizeof(gpuMutatedWord));
    upInit->Unmap(0u, nullptr);
    upPatch->Unmap(0u, nullptr);

    PlacedBufferReadback rb{};
    rb.source = gpuBuf;
    rb.destination = gpuBuf;
    rb.titleBuffer = proxyWrap;
    rb.titleBacking = titleCpu;
    rb.destinationOffset = 0ull;
    rb.readback = rbStage;
    rb.rowBytes = rb.titlePitch = static_cast<UINT>(kBufBytes);
    rb.hostFootprint = {kBufBytes, {DXGI_FORMAT_UNKNOWN, static_cast<UINT>(kBufBytes), 1u, 1u, static_cast<UINT>(kBufBytes)}};
    rb.compareBeforeOffset = 0ull;
    rb.deferAfterCopyToSubmit = true;
    rb.urgentSyncPublish = true;
    rb.notifyUmaDirtyOnPublish = true;
    if (!rb.CaptureMappingGeneration()) {
        CloseHandle(ev);
        VirtualFree(titleCpu, 0u, MEM_RELEASE);
        return 1;
    }

    // Upload baseline, capture "before" snapshot, simulate GPU mutation of dword 1, capture "after".
    auto barrier = [&](D3D12_RESOURCE_STATES beforeSt, D3D12_RESOURCE_STATES afterSt) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = gpuBuf.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = beforeSt;
        b.Transition.StateAfter = afterSt;
        cmd->ResourceBarrier(1u, &b);
    };
    barrier(D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->CopyBufferRegion(gpuBuf.Get(), 0ull, upInit.Get(), 0ull, kBufBytes);
    barrier(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmd->CopyBufferRegion(rbStage.Get(), 0ull, gpuBuf.Get(), 0ull, kBufBytes);
    barrier(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->CopyBufferRegion(gpuBuf.Get(), 4ull, upPatch.Get(), 0ull, 4ull);
    barrier(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmd->CopyBufferRegion(rbStage.Get(), kBufBytes, gpuBuf.Get(), 0ull, kBufBytes);
    barrier(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (FAILED(cmd->Close())) {
        CloseHandle(ev);
        VirtualFree(titleCpu, 0u, MEM_RELEASE);
        return 1;
    }
    ID3D12CommandList* execList = cmd.Get();
    queue->ExecuteCommandLists(1u, &execList);
    queue->Signal(fence.Get(), 1ull);
    fence->SetEventOnCompletion(1ull, ev);
    WaitForSingleObject(ev, 5000u);
    CloseHandle(ev);

    // Concurrent CPU write to dword 0 must survive differential GPU->CPU publish.
    titleCpu[0] = 0xCAFEBABEu;
    const HRESULT pubHr = rb.Publish();
    const bool oracleOk =
        pubHr == S_OK &&
        titleCpu[0] == 0xCAFEBABEu &&
        titleCpu[1] == 0xDEADBEEFu &&
        titleCpu[2] == 0x10000002u;
    VirtualFree(titleCpu, 0u, MEM_RELEASE);
    if (!oracleOk) {
        std::printf("FAIL: Phase 6B differential selective readback mismatch (hr=0x%08lX)\n",
            static_cast<unsigned long>(pubHr));
        return 1;
    }
    std::puts("PASS: Phase 6B GPU-RO MarkWritten clipping and differential selective compute-UAV readback");
    return 0;
}

static int TestPhase7aPartialRangeLargeRingAndReplay()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        std::puts("SKIP: PHASE7A-RING-01 no D3D12 device");
        return 0;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 1;
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) return 1;
    struct EvtGuard { HANDLE h; ~EvtGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};

    // > 4 MiB ring buffer forces per-64KiB-block partial-range epoch tracking!
    constexpr UINT64 kRingBytes = 12ull * 1024ull * 1024ull;
    constexpr UINT64 kSliceBOff = 8ull * 1024ull * 1024ull;
    void* cpuMem = nullptr;
    HMODULE xmem = GetModuleHandleW(L"xmem.dll");
    if (!xmem) {
        xmem = LoadLibraryW(L"..\\..\\xmem\\build\\xmem.dll");
    }
    if (xmem) {
        const auto xmemVirtAlloc = std::bit_cast<XMemVirtualAllocFn>(
            GetProcAddress(xmem, "XMemVirtualAlloc"));
        if (xmemVirtAlloc) {
            constexpr DWORD kXbox64kPages = 0x20000000u;
            constexpr ULONGLONG kXboxGraphics40Bit = 0x3ull;
            cpuMem = xmemVirtAlloc(nullptr, kRingBytes, MEM_RESERVE | MEM_COMMIT | kXbox64kPages,
                                   kXboxGraphics40Bit, PAGE_READWRITE);
        }
    }
    if (!cpuMem) {
        cpuMem = VirtualAlloc(nullptr, kRingBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    if (!cpuMem) return 1;
    struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{cpuMem};
    const UINT64 titleBase = reinterpret_cast<UINT64>(cpuMem);
    auto* words = static_cast<uint32_t*>(cpuMem);

    D3D12_HEAP_PROPERTIES defHeap{};
    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_PROPERTIES rbHeap{};
    rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = kRingBytes;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.SampleDesc = {1u, 0u};
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> defBuf;
    ComPtr<ID3D12Resource> rbBuf;
    if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
        return 1;
    }
    pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());
    struct CleanupGuard {
        ID3D12Resource* res;
        const void* listA;
        const void* listB;
        ~CleanupGuard()
        {
            if (listA) ForgetUmaListRefs(listA);
            if (listB) ForgetUmaListRefs(listB);
            if (res) ForgetUmaRefreshedBuffer(res);
        }
    } cleanup{defBuf.Get(), nullptr, nullptr};

    ComPtr<ID3D12CommandAllocator> allocA, allocB;
    ComPtr<ID3D12GraphicsCommandList> listA, listB;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocA.GetAddressOf()))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocB.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocA.Get(), nullptr, IID_PPV_ARGS(listA.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocB.Get(), nullptr, IID_PPV_ARGS(listB.GetAddressOf())))) {
        return 1;
    }
    cleanup.listA = listA.Get();
    cleanup.listB = listB.Get();
    UINT64 fenceVal = 0ull;

    auto execListAndRead = [&](ID3D12GraphicsCommandList* cl, UINT64 listId, UINT64 byteOff,
                               bool expectPrologue, uint32_t& outWord) -> bool {
        UmaBufferPrologueUpload prologue{};
        const UmaSubmittedListKey key{cl, listId};
        const HRESULT phr = PrepareTestUmaPrologueForLists(
            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&key, 1u), prologue);
        if (FAILED(phr)) return false;
        if (expectPrologue && (phr != S_OK || !prologue.list)) {
            FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/false);
            return false;
        }
        ID3D12CommandList* batch[2]{};
        UINT n = 0u;
        if (prologue.list) batch[n++] = prologue.list.Get();
        batch[n++] = cl;
        queue->ExecuteCommandLists(n, batch);
        FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        prologue = {};
        void* mapped = nullptr;
        D3D12_RANGE rr{static_cast<SIZE_T>(byteOff), static_cast<SIZE_T>(byteOff + sizeof(uint32_t))};
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return false;
        std::memcpy(&outWord, static_cast<const uint8_t*>(mapped) + byteOff, sizeof(uint32_t));
        D3D12_RANGE wr{0u, 0u};
        rbBuf->Unmap(0u, &wr);
        return true;
    };

    // CPU writes BOTH [0] and [8 MiB] BEFORE Batch A runs.
    words[0] = 0xAAAAAAAAu;
    words[kSliceBOff / sizeof(uint32_t)] = 0xBBBBBBBBu;

    // Batch A references ONLY [0..4096) in deferred submit-grouped mode.
    UmaBufferRefreshContext ctxA{};
    ctxA.device = device.Get();
    ctxA.cmdList = listA.Get();
    ctxA.listKey = listA.Get();
    ctxA.listIdentity = 7001ull;
    ctxA.listGeneration = 1ull;
    ctxA.deferGpuCopyToPrologue = true;
    ctxA.deferSyncToSubmit = true;
    (void)RefreshUmaBufferRange(ctxA, defBuf.Get(), titleBase, kRingBytes, 0ull, 4096ull);
    listA->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
    if (FAILED(listA->Close())) return 1;

    uint32_t got = 0u;
    if (!execListAndRead(listA.Get(), 7001ull, 0ull, /*expectPrologue=*/true, got) || got != 0xAAAAAAAAu) {
        std::printf("FAIL: PHASE7A-RING-01 Batch A expected 0xAAAAAAAA got 0x%08X\n", got);
        return 1;
    }

    // Batch B references [8 MiB..8 MiB + 4096) with NO new CPU writes: must STILL upload 0xBBBBBBBB!
    UmaBufferRefreshContext ctxB{};
    ctxB.device = device.Get();
    ctxB.cmdList = listB.Get();
    ctxB.listKey = listB.Get();
    ctxB.listIdentity = 7002ull;
    ctxB.listGeneration = 1ull;
    ctxB.deferGpuCopyToPrologue = true;
    ctxB.deferSyncToSubmit = true;
    (void)RefreshUmaBufferRange(ctxB, defBuf.Get(), titleBase, kRingBytes, kSliceBOff, 4096ull);
    listB->CopyBufferRegion(rbBuf.Get(), kSliceBOff, defBuf.Get(), kSliceBOff, 4ull);
    if (FAILED(listB->Close())) return 1;

    if (!execListAndRead(listB.Get(), 7002ull, kSliceBOff, /*expectPrologue=*/true, got) || got != 0xBBBBBBBBu) {
        std::printf("FAIL: PHASE7A-RING-01 Batch B (8 MiB) expected 0xBBBBBBBB got 0x%08X\n", got);
        return 1;
    }

    // Mutate BOTH [0] and [8 MiB]; replay listA (syncs [0] ONLY), then REPLAY closed listB
    // WITHOUT calling RefreshUmaBufferRange again: listB MUST still see 0xDDDDDDDD!
    words[0] = 0xCCCCCCCCu;
    words[kSliceBOff / sizeof(uint32_t)] = 0xDDDDDDDDu;
    if (!execListAndRead(listA.Get(), 7001ull, 0ull, /*expectPrologue=*/true, got) || got != 0xCCCCCCCCu) {
        std::printf("FAIL: PHASE7A-RING-01 Replay listA expected 0xCCCCCCCC got 0x%08X\n", got);
        return 1;
    }
    if (!execListAndRead(listB.Get(), 7002ull, kSliceBOff, /*expectPrologue=*/true, got) || got != 0xDDDDDDDDu) {
        std::printf("FAIL: PHASE7A-RING-01 Replay listB (8 MiB) expected 0xDDDDDDDD got 0x%08X\n", got);
        return 1;
    }

    std::puts("PASS: PHASE7A-RING-01 >4 MiB partial-range block epochs and closed command-list replay verified on GPU");
    return 0;
}

static int TestPhase7aDirectStorageWakeupAndGpuWrittenReclaim()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        std::puts("SKIP: PHASE7A-DS-01 no D3D12 device");
        return 0;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 1;
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) return 1;
    struct EvtGuard { HANDLE h; ~EvtGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};

    constexpr UINT64 kBufBytes = 65536ull;
    void* cpuMem = VirtualAlloc(nullptr, kBufBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!cpuMem) return 1;
    struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{cpuMem};
    const UINT64 titleBase = reinterpret_cast<UINT64>(cpuMem);
    pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(titleBase, kBufBytes);
    auto* words = static_cast<uint32_t*>(cpuMem);
    words[0] = 0x11112222u;

    D3D12_HEAP_PROPERTIES defHeap{};
    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_PROPERTIES rbHeap{};
    rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = kBufBytes;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.SampleDesc = {1u, 0u};
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> defBuf;
    ComPtr<ID3D12Resource> rbBuf;
    if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
        return 1;
    }
    auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
    ForgetUmaRefreshedBuffer(defBuf.Get());
    gpuTracker.ForgetResource(defBuf.Get());
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
        return 1;
    }
    ForgetUmaListRefs(list.Get());
    struct CleanupGuard {
        ID3D12Resource* res;
        const void* lst;
        ~CleanupGuard()
        {
            if (lst) ForgetUmaListRefs(lst);
            if (res) {
                ForgetUmaRefreshedBuffer(res);
                pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(res);
            }
        }
    } cleanup{defBuf.Get(), list.Get()};

    // Part A: CPU-initialized RW UAV pattern (deferred Refresh BEFORE MarkWritten).
    UmaBufferRefreshContext ctx{};
    ctx.device = device.Get();
    ctx.cmdList = list.Get();
    ctx.listKey = list.Get();
    ctx.listIdentity = 7003ull;
    ctx.listGeneration = 1ull;
    ctx.deferGpuCopyToPrologue = true;
    ctx.deferSyncToSubmit = true;
    (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBufBytes, 0ull, kBufBytes);
    gpuTracker.MarkWritten(defBuf.Get(), 0ull, kBufBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
    if (FAILED(list->Close())) return 1;

    UINT64 fenceVal = 0ull;
    auto runAndRead = [&](HRESULT& outPrologueHr, uint32_t& outWord) -> bool {
        UmaBufferPrologueUpload prologue{};
        const UmaSubmittedListKey key{list.Get(), 7003ull};
        outPrologueHr = PrepareTestUmaPrologueForLists(
            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&key, 1u), prologue);
        if (FAILED(outPrologueHr)) return false;
        ID3D12CommandList* batch[2]{};
        UINT n = 0u;
        if (prologue.list) batch[n++] = prologue.list.Get();
        batch[n++] = list.Get();
        queue->ExecuteCommandLists(n, batch);
        FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        prologue = {};
        void* mapped = nullptr;
        D3D12_RANGE rr{0u, 4u};
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return false;
        std::memcpy(&outWord, mapped, sizeof(uint32_t));
        D3D12_RANGE wr{0u, 0u};
        rbBuf->Unmap(0u, &wr);
        return true;
    };

    HRESULT phr = E_FAIL;
    uint32_t got = 0u;
    if (!runAndRead(phr, got) || phr != S_OK || got != 0x11112222u) {
        std::printf("FAIL: PHASE7A-DS-01 Part A RW UAV initial data lost (hr=0x%08lX got=0x%08X)\n",
            static_cast<unsigned long>(phr), got);
        return 1;
    }

    // Part B: Clean replay with no CPU write produces S_FALSE (0 uploads) and keeps GPU-written active.
    if (!runAndRead(phr, got) || phr != S_FALSE || got != 0x11112222u ||
        !gpuTracker.IsRangeWritten(defBuf.Get(), 0ull, 4096ull)) {
        std::printf("FAIL: PHASE7A-DS-01 Part B clean replay uploaded unexpectedly (hr=0x%08lX)\n",
            static_cast<unsigned long>(phr));
        return 1;
    }

    // Part C: MarkDirectStorageDirtyRange wakes up sync on page 0, uploads 0x99887766, and
    // reclaims page 0 via ClearWrittenRange while preserving GPU-written ownership on page 1.
    MarkDirectStorageDirtyRange(titleBase, 4096ull);
    words[0] = 0x99887766u;
    MarkDirectStorageDirtyRange(titleBase, 4096ull);
    if (!runAndRead(phr, got) || phr != S_OK || got != 0x99887766u) {
        const auto& radix = pc_compat::UmaPageEpochRadix::SharedInstance();
        const auto roSt = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().QueryPageState(titleBase);
        const bool hasWw = pc_compat::ScarlettWriteWatchJournal::SharedInstance().HasXmemWriteWatch(
            cpuMem, static_cast<size_t>(kBufBytes));
        std::printf(
            "FAIL: PHASE7A-DS-01 Part C DirectStorage wakeup failed "
            "(hr=0x%08lX got=0x%08X word0=0x%08X radixCur=%llu radixP0=%llu roArmed=%u roEp=%llu hasWw=%u wr0=%u wr1=%u)\n",
            static_cast<unsigned long>(phr), got, words[0],
            static_cast<unsigned long long>(radix.CurrentEpoch()),
            static_cast<unsigned long long>(radix.RangeMaxEpoch(titleBase, 4096ull)),
            roSt.armed ? 1u : 0u, static_cast<unsigned long long>(roSt.epoch),
            hasWw ? 1u : 0u,
            gpuTracker.IsRangeWritten(defBuf.Get(), 0ull, 4096ull) ? 1u : 0u,
            gpuTracker.IsRangeWritten(defBuf.Get(), 4096ull, 4096ull) ? 1u : 0u);
        return 1;
    }
    if (gpuTracker.IsRangeWritten(defBuf.Get(), 0ull, 4096ull) ||
        !gpuTracker.IsRangeWritten(defBuf.Get(), 4096ull, 4096ull)) {
        std::puts("FAIL: PHASE7A-DS-01 Part C ClearWrittenRange did not surgically reclaim page 0");
        return 1;
    }
    std::puts("PASS: PHASE7A-DS-01 RW UAV initial landing, clean GPU preservation, DirectStorage wakeup, and surgical ClearWrittenRange verified");
    return 0;
}

// Phase 9A: Verify >4 MiB landed buffers NEVER overwrite later GPU-written unlanded blocks
// with stale CPU bytes, NoteGpuReadbackLandedIntoTitleRange never triggers self-reupload,
// and CPU zero-writes on a GPU-written virgin page still upload and surgically reclaim.
static int TestPhase9aGpuWrittenPreservationAndReadbackSelfEpoch()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        std::puts("SKIP: PHASE9A-GPU-01 no D3D12 device");
        return 0;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 1;
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) return 1;
    struct EvtGuard { HANDLE h; ~EvtGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};

    // 6 MiB (> kWholeBufferSyncCapBytes = 4 MiB) uses per-64KiB-block partial-range tracking.
    constexpr UINT64 kBigBufBytes = 6ull * 1024ull * 1024ull;
    constexpr UINT64 kGpuBlockOff = 2ull * 1024ull * 1024ull; // block 32
    constexpr UINT64 kBlockBytes = 65536ull;
    void* cpuMem = VirtualAlloc(nullptr, kBigBufBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!cpuMem) return 1;
    struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{cpuMem};
    auto* words = static_cast<uint32_t*>(cpuMem);
    words[0] = 0xAAAAAAAAu;
    words[kGpuBlockOff / 4u] = 0x11111111u; // stale CPU bytes at block 32

    D3D12_HEAP_PROPERTIES defHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES upHeap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES rbHeap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC bigDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kBigBufBytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC smallDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> defBuf, gpuSrcBuf, rbBuf;
    if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bigDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &smallDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(gpuSrcBuf.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &smallDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
        return 1;
    }
    {
        void* upPtr = nullptr;
        D3D12_RANGE noRead{0u, 0u};
        if (FAILED(gpuSrcBuf->Map(0u, &noRead, &upPtr)) || !upPtr) return 1;
        const uint32_t gpuVal = 0xBEEFCAFEu;
        std::memcpy(upPtr, &gpuVal, sizeof(gpuVal));
        gpuSrcBuf->Unmap(0u, nullptr);
    }

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
        return 1;
    }

    const UINT64 titleBase = reinterpret_cast<UINT64>(cpuMem);
    auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
    struct Cleanup {
        ID3D12Resource* res;
        ID3D12GraphicsCommandList* key;
        ~Cleanup() {
            if (key) ForgetUmaListRefs(key);
            if (res) {
                ForgetUmaRefreshedBuffer(res);
                pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(res);
            }
        }
    } cleanup{defBuf.Get(), list.Get()};

    UINT64 fenceVal = 0ull;
    auto submitAndReadWord = [&](UINT64 readOff, UINT64 listId, HRESULT& outPrologueHr, uint32_t& outWord) -> bool {
        UmaBufferPrologueUpload prologue{};
        const UmaSubmittedListKey key{list.Get(), listId};
        outPrologueHr = PrepareTestUmaPrologueForLists(
            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&key, 1u), prologue);
        if (FAILED(outPrologueHr)) return false;
        ID3D12CommandList* batch[2]{};
        UINT n = 0u;
        if (prologue.list) batch[n++] = prologue.list.Get();
        batch[n++] = list.Get();
        queue->ExecuteCommandLists(n, batch);
        FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        prologue = {};
        void* mapped = nullptr;
        D3D12_RANGE rr{0u, 4u};
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return false;
        std::memcpy(&outWord, mapped, sizeof(uint32_t));
        D3D12_RANGE wr{0u, 0u};
        rbBuf->Unmap(0u, &wr);
        static_cast<void>(readOff);
        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
    };

    UmaBufferRefreshContext ctx{};
    ctx.device = device.Get();
    ctx.cmdList = list.Get();
    ctx.listKey = list.Get();
    ctx.deferGpuCopyToPrologue = true;
    ctx.deferSyncToSubmit = true;

    // Step 1: Land ONLY block 0 (initialWasGpuWritten == false).
    ctx.listIdentity = 9001ull;
    ctx.listGeneration = 1ull;
    (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBufBytes, 0ull, kBlockBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
    if (FAILED(list->Close())) return 1;
    HRESULT phr = E_FAIL;
    uint32_t got = 0u;
    if (!submitAndReadWord(0ull, 9001ull, phr, got) || phr != S_OK || got != 0xAAAAAAAAu) {
        std::printf("FAIL: PHASE9A-GPU-01 Step 1 block 0 landing failed (hr=0x%08lX got=0x%08X)\n",
            static_cast<unsigned long>(phr), got);
        return 1;
    }

    // Step 2: GPU writes 0xBEEFCAFE into unlanded block 32 and marks [2 MiB, 2 MiB + 64K) GPU-written.
    list->CopyBufferRegion(defBuf.Get(), kGpuBlockOff, gpuSrcBuf.Get(), 0ull, 4ull);
    D3D12_RESOURCE_BARRIER bCopy{};
    bCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bCopy.Transition.pResource = defBuf.Get();
    bCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    bCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1u, &bCopy);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), kGpuBlockOff, 4ull);
    if (FAILED(list->Close())) return 1;
    gpuTracker.MarkWritten(defBuf.Get(), kGpuBlockOff, kGpuBlockOff + kBlockBytes);
    if (!submitAndReadWord(kGpuBlockOff, 9002ull, phr, got) || got != 0xBEEFCAFEu) {
        std::printf("FAIL: PHASE9A-GPU-01 Step 2 GPU write setup failed (got=0x%08X)\n", got);
        return 1;
    }

    // Step 3: Graphics/compute reads block 32 on Submit 3 -> MUST NOT clobber GPU's 0xBEEFCAFE
    // with stale CPU 0x11111111 even though rec->initialWasGpuWritten was false at Step 1!
    ctx.listIdentity = 9003ull;
    ctx.listGeneration = 3ull;
    (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBufBytes, kGpuBlockOff, kBlockBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), kGpuBlockOff, 4ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadWord(kGpuBlockOff, 9003ull, phr, got) || phr != S_FALSE || got != 0xBEEFCAFEu) {
        std::printf("FAIL: PHASE9A-GPU-01 Step 3 GPU-written unlanded block clobbered! (hr=0x%08lX got=0x%08X)\n",
            static_cast<unsigned long>(phr), got);
        return 1;
    }

    // Step 4: NoteGpuReadbackLandedIntoTitleRange on defBuf itself must NOT trigger self-reupload
    // or clear defBuf's GPU-written ownership.
    NoteGpuReadbackLandedIntoTitleRange(defBuf.Get(), titleBase + kGpuBlockOff, 4096ull);
    ctx.listIdentity = 9004ull;
    ctx.listGeneration = 4ull;
    (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBufBytes, kGpuBlockOff, kBlockBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), kGpuBlockOff, 4ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadWord(kGpuBlockOff, 9004ull, phr, got) || phr != S_FALSE || got != 0xBEEFCAFEu ||
        !gpuTracker.IsRangeWritten(defBuf.Get(), kGpuBlockOff, 4096ull)) {
        std::printf("FAIL: PHASE9A-GPU-01 Step 4 NoteGpuReadbackLandedIntoTitleRange clobbered self (hr=0x%08lX got=0x%08X)\n",
            static_cast<unsigned long>(phr), got);
        return 1;
    }

    // Step 5: DirectStorage wakeup + CPU zero-write (0x00000000) to GPU-written virgin page 0 of
    // block 32 MUST upload 0x00000000 (not zeroPageSkip!) and surgically reclaim only [0..4K).
    // Match PHASE7A-DS-01 DirectStorage contract: disarm RO-guard via MarkDirectStorageDirtyRange
    // before writing so CPU write does not trigger a coarse 64 KiB VEH stamp across sibling pages.
    MarkDirectStorageDirtyRange(titleBase + kGpuBlockOff, 4096ull);
    words[kGpuBlockOff / 4u] = 0u;
    MarkDirectStorageDirtyRange(titleBase + kGpuBlockOff, 4096ull);
    ctx.listIdentity = 9005ull;
    ctx.listGeneration = 5ull;
    (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBufBytes, kGpuBlockOff, kBlockBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), kGpuBlockOff, 4ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadWord(kGpuBlockOff, 9005ull, phr, got) || phr != S_OK || got != 0u ||
        gpuTracker.IsRangeWritten(defBuf.Get(), kGpuBlockOff, 4096ull) ||
        !gpuTracker.IsRangeWritten(defBuf.Get(), kGpuBlockOff + 4096ull, 4096ull)) {
        std::printf("FAIL: PHASE9A-GPU-01 Step 5 CPU zero-write reclaim failed (hr=0x%08lX got=0x%08X)\n",
            static_cast<unsigned long>(phr), got);
        return 1;
    }

    std::puts("PASS: PHASE9A-GPU-01 >4MiB GPU-written block preservation, readback self-epoch isolation, and zero-write reclaim verified");
    return 0;
}

// Phase 10A Regression:
// 1) Transient ReadTitleUmaRange failure (#281 #3) must NEVER advance blockSyncedEpoch or
//    arm RO-guard on the failed block so pages retry cleanly once readable again.
// 2) Adaptive RO-guard fault backoff suppresses VirtualProtect re-arm thrashing on hot
//    large (> 256 KiB) dynamic buffers and re-arms cleanly once cold.
static int TestPhase10aReadFailureRetryAndAdaptiveRoBackoff()
{
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
        std::puts("SKIP: PHASE10A-RO-01 (no D3D12 device)");
        return 0;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 1;
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) return 1;
    struct EvtGuard { HANDLE h; ~EvtGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
        return 1;
    }

    D3D12_HEAP_PROPERTIES defHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES rbHeap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC rbDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> rbBuf;
    if (FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
        return 1;
    }

    UINT64 fenceVal = 0ull;
    auto submitAndReadWord = [&](UINT64 listId, HRESULT& outPrologueHr, uint32_t& outWord) -> bool {
        UmaBufferPrologueUpload prologue{};
        const UmaSubmittedListKey key{list.Get(), listId};
        outPrologueHr = PrepareTestUmaPrologueForLists(
            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&key, 1u), prologue);
        if (FAILED(outPrologueHr)) return false;
        ID3D12CommandList* batch[2]{};
        UINT n = 0u;
        if (prologue.list) batch[n++] = prologue.list.Get();
        batch[n++] = list.Get();
        queue->ExecuteCommandLists(n, batch);
        FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        prologue = {};
        void* mapped = nullptr;
        D3D12_RANGE rr{0u, 4u};
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return false;
        std::memcpy(&outWord, mapped, sizeof(uint32_t));
        D3D12_RANGE wr{0u, 0u};
        rbBuf->Unmap(0u, &wr);
        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
    };

    // Part 1: Transient ReadTitleUmaRange failure (#281 #3).
    {
        constexpr UINT64 kBufBytes = 128ull * 1024ull;
        constexpr UINT64 kBlk1Off = 65536ull;
        void* cpuMem = VirtualAlloc(nullptr, kBufBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!cpuMem) return 1;
        struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{cpuMem};
        auto* words = static_cast<uint32_t*>(cpuMem);
        words[0] = 0x13572468u;
        words[kBlk1Off / 4u] = 0x2468ACE0u;

        D3D12_RESOURCE_DESC bufDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kBufBytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> defBuf;
        if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf())))) {
            return 1;
        }
        struct Cleanup {
            ID3D12Resource* res;
            ID3D12GraphicsCommandList* key;
            ~Cleanup() {
                if (key) ForgetUmaListRefs(key);
                if (res) ForgetUmaRefreshedBuffer(res);
            }
        } cleanup{defBuf.Get(), list.Get()};

        const UINT64 titleBase = reinterpret_cast<UINT64>(cpuMem);
        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.cmdList = list.Get();
        ctx.listKey = list.Get();
        ctx.deferGpuCopyToPrologue = true;
        ctx.deferSyncToSubmit = true;

        // Make block 1 transiently unreadable during Submit 1.
        DWORD oldProt = 0u;
        if (!VirtualProtect(static_cast<std::byte*>(cpuMem) + kBlk1Off, kBlk1Off, PAGE_NOACCESS, &oldProt)) {
            return 1;
        }
        ctx.listIdentity = 10001ull;
        ctx.listGeneration = 1ull;
        (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBufBytes, 0ull, kBufBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
        if (FAILED(list->Close())) return 1;
        HRESULT phr = E_FAIL;
        uint32_t got = 0u;
        if (!submitAndReadWord(10001ull, phr, got) || phr != S_OK || got != 0x13572468u) {
            DWORD restoreDummy = 0u;
            (void)VirtualProtect(static_cast<std::byte*>(cpuMem) + kBlk1Off, kBlk1Off, oldProt, &restoreDummy);
            std::printf("FAIL: PHASE10A Part 1 Submit 1 block 0 failed (hr=0x%08lX got=0x%08X)\n",
                static_cast<unsigned long>(phr), got);
            return 1;
        }

        // Restore block 1 readability WITHOUT writing new CPU bytes or marking DirectStorage.
        DWORD restoreDummy = 0u;
        if (!VirtualProtect(static_cast<std::byte*>(cpuMem) + kBlk1Off, kBlk1Off, oldProt, &restoreDummy)) {
            return 1;
        }

        // Submit 2 MUST retry block 1 and upload 0x2468ACE0 (not permanently skipped!).
        ctx.listIdentity = 10002ull;
        ctx.listGeneration = 2ull;
        (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBufBytes, 0ull, kBufBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), kBlk1Off, 4ull);
        if (FAILED(list->Close())) return 1;
        if (!submitAndReadWord(10002ull, phr, got) || phr != S_OK || got != 0x2468ACE0u) {
            std::printf("FAIL: PHASE10A Part 1 Submit 2 block 1 permanently skipped! (hr=0x%08lX got=0x%08X)\n",
                static_cast<unsigned long>(phr), got);
            return 1;
        }

        // Submit 3 with no changes MUST be clean UpToDate (S_FALSE).
        ctx.listIdentity = 10003ull;
        ctx.listGeneration = 3ull;
        (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBufBytes, 0ull, kBufBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), kBlk1Off, 4ull);
        if (FAILED(list->Close())) return 1;
        if (!submitAndReadWord(10003ull, phr, got) || phr != S_FALSE || got != 0x2468ACE0u) {
            std::printf("FAIL: PHASE10A Part 1 Submit 3 expected clean S_FALSE (hr=0x%08lX got=0x%08X)\n",
                static_cast<unsigned long>(phr), got);
            return 1;
        }
    }

    // Part 2: Adaptive RO-guard fault backoff on hot large (> 256 KiB) buffer.
    {
        constexpr UINT64 kBigBytes = 512ull * 1024ull; // 8 x 64 KiB blocks (> 4-block threshold)
        void* cpuMem = VirtualAlloc(nullptr, kBigBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!cpuMem) return 1;
        struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{cpuMem};
        auto* words = static_cast<uint32_t*>(cpuMem);
        for (size_t b = 0u; b < 8u; ++b) {
            words[(b * 65536u) / 4u] = static_cast<uint32_t>(0x3000u + b);
        }

        D3D12_RESOURCE_DESC bufDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kBigBytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> defBuf;
        if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf())))) {
            return 1;
        }
        struct Cleanup {
            ID3D12Resource* res;
            ID3D12GraphicsCommandList* key;
            UINT64 va;
            UINT64 bytes;
            ~Cleanup() {
                pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(va, bytes);
                if (key) ForgetUmaListRefs(key);
                if (res) ForgetUmaRefreshedBuffer(res);
            }
        } cleanup{defBuf.Get(), list.Get(), reinterpret_cast<UINT64>(cpuMem), kBigBytes};

        const UINT64 titleBase = reinterpret_cast<UINT64>(cpuMem);
        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.cmdList = list.Get();
        ctx.listKey = list.Get();
        ctx.deferGpuCopyToPrologue = true;
        ctx.deferSyncToSubmit = true;

        // Initial submit arms all 8 blocks in a single batched VirtualProtect.
        ctx.listIdentity = 10101ull;
        ctx.listGeneration = 1ull;
        (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBytes, 0ull, kBigBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
        if (FAILED(list->Close())) return 1;
        HRESULT phr = E_FAIL;
        uint32_t got = 0u;
        if (!submitAndReadWord(10101ull, phr, got) || phr != S_OK || got != 0x3000u) {
            std::printf("FAIL: PHASE10A Part 2 initial landing failed (hr=0x%08lX got=0x%08X)\n",
                static_cast<unsigned long>(phr), got);
            return 1;
        }

        // Write to block 0 -> triggers 1 VEH RO fault; then keep writing every submit after
        // waiting past kReArmCooldownMs so cooldown alone wouldn't block re-arm.
        words[0] = 0x4001u;
        ctx.listIdentity = 10102ull;
        ctx.listGeneration = 2ull;
        (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBytes, 0ull, kBigBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
        if (FAILED(list->Close())) return 1;
        if (!submitAndReadWord(10102ull, phr, got) || phr != S_OK || got != 0x4001u) {
            return 1;
        }
        Sleep(160);
        const UINT64 faultsAfterFirst = SnapshotUmaBufferRefreshStats().roGuardFaults;
        for (uint32_t iter = 0u; iter < 3u; ++iter) {
            words[0] = 0x4002u + iter;
            ctx.listIdentity = 10103ull + iter;
            ctx.listGeneration = 3ull + iter;
            (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBytes, 0ull, kBigBytes);
            list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
            if (FAILED(list->Close())) return 1;
            if (!submitAndReadWord(10103ull + iter, phr, got) || phr != S_OK || got != (0x4002u + iter)) {
                return 1;
            }
        }
        // Adaptive faultBackoff must prevent ANY extra RO re-arm / VEH fault while block 0 is hot!
        if (SnapshotUmaBufferRefreshStats().roGuardFaults != faultsAfterFirst) {
            std::printf("FAIL: PHASE10A Part 2 hot block re-armed and VEH-faulted!\n");
            return 1;
        }

        // Stop writing: after 2 clean passes (faultBackoff == 1 -> streak >= 2), block 0
        // cleanly re-arms RO-guard on the 3rd quiet submit and subsequent submits hit roClean!
        for (uint32_t q = 0u; q < 3u; ++q) {
            ctx.listIdentity = 10200ull + q;
            ctx.listGeneration = 10ull + q;
            (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBytes, 0ull, kBigBytes);
            list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
            if (FAILED(list->Close())) return 1;
            if (!submitAndReadWord(10200ull + q, phr, got) || phr != S_FALSE || got != 0x4004u) {
                return 1;
            }
        }
        const auto pgAfterCold = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().QueryPageState(titleBase);
        if (!pgAfterCold.armed) {
            std::printf("FAIL: PHASE10A Part 2 cooled block did not re-arm RO-guard after clean passes\n");
            return 1;
        }
    }

    std::puts("PASS: PHASE10A-RO-01 transient ReadTitleUmaRange retry and adaptive hot-block RO backoff verified");
    return 0;
}

static int TestPhase11aRootBufferScatterViewsAndRefresh()
{
    using namespace pc_compat::scarlett_compute;
    using Microsoft::WRL::ComPtr;

    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll
        ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3d12Dll, "D3D12CreateDevice"))
        : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) ||
        !device) {
        std::puts("PHASE11A-ROOT-SRV SKIPPED: native D3D12 device unavailable");
        return 0;
    }

    // Resolve VirtualAlloc2 + MapViewOfFile3 from kernelbase.dll to construct real
    // contiguous 64 KiB scatter-mapped views (each with its own distinct AllocationBase!).
    using VirtualAlloc2Fn = PVOID(WINAPI*)(
        HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    using MapViewOfFile3Fn = PVOID(WINAPI*)(
        HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    const HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    const auto fnVirtualAlloc2 = kb
        ? reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kb, "VirtualAlloc2"))
        : nullptr;
    const auto fnMapViewOfFile3 = kb
        ? reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kb, "MapViewOfFile3"))
        : nullptr;
    if (!fnVirtualAlloc2 || !fnMapViewOfFile3) {
        std::puts("PHASE11A-ROOT-SRV SKIPPED: VirtualAlloc2/MapViewOfFile3 unavailable");
        return 0;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    struct EventGuard {
        HANDLE h = nullptr;
        ~EventGuard() { if (h) CloseHandle(h); }
    } eventGuard{fenceEvent};
    if (!fenceEvent ||
        FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, qd.Type, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))) ||
        FAILED(list->Close()) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 1;
    }

    D3D12_HEAP_PROPERTIES rbHeap{
        D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC rbDesc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 64ull, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> rbBuf;
    if (FAILED(device->CreateCommittedResource(
            &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
        return 1;
    }

    UINT64 fenceVal = 0ull;
    const auto readGpuWordAtOffset = [&](ID3D12Resource* srcRes, UINT64 srcOffset, uint32_t& outWord) -> bool {
        outWord = 0u;
        if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) {
            return false;
        }
        list->CopyBufferRegion(rbBuf.Get(), 0ull, srcRes, srcOffset, sizeof(uint32_t));
        if (FAILED(list->Close())) {
            return false;
        }
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1u, lists);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvent)) ||
            WaitForSingleObject(fenceEvent, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        void* mapped = nullptr;
        const D3D12_RANGE rr{0u, sizeof(uint32_t)};
        const D3D12_RANGE nw{0u, 0u};
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(&outWord, mapped, sizeof(uint32_t));
        rbBuf->Unmap(0u, &nw);
        return true;
    };

    // Part 1: 100 contiguous 64 KiB scatter-mapped views (6.25 MiB > 4 MiB tile boundary),
    // each with its own AllocationBase, plus a PAGE_READONLY protection split on view 1.
    constexpr SIZE_T kViewBytes = 65536u;
    constexpr SIZE_T kViewCount = 100u; // 6.25 MiB
    constexpr SIZE_T kTotalBytes = kViewCount * kViewBytes;
    HANDLE section = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        static_cast<DWORD>(kTotalBytes >> 32u), static_cast<DWORD>(kTotalBytes), nullptr);
    if (!section) {
        return 1;
    }
    struct SectionGuard {
        HANDLE h = nullptr;
        ~SectionGuard() { if (h) CloseHandle(h); }
    } sectionGuard{section};

    // Reserve a 4 MiB-aligned placeholder so view 64 lands cleanly on a 4 MiB boundary.
    MEM_ADDRESS_REQUIREMENTS addrReq{};
    addrReq.Alignment = 4ull * 1024ull * 1024ull;
    MEM_EXTENDED_PARAMETER extParam{};
    extParam.Type = MemExtendedParameterAddressRequirements;
    extParam.Pointer = &addrReq;
    auto* const basePtr = static_cast<uint8_t*>(fnVirtualAlloc2(
        GetCurrentProcess(), nullptr, kTotalBytes,
        MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, &extParam, 1u));
    if (!basePtr) {
        return 1;
    }
    struct ScatterGuard {
        uint8_t* base = nullptr;
        SIZE_T mappedViews = 0u;
        SIZE_T totalViews = 0u;
        ~ScatterGuard() {
            if (!base) return;
            for (SIZE_T i = 0u; i < mappedViews; ++i) {
                UnmapViewOfFile(base + i * kViewBytes);
            }
            for (SIZE_T i = mappedViews; i < totalViews; ++i) {
                VirtualFree(base + i * kViewBytes, 0u, MEM_RELEASE);
            }
        }
    } scatterGuard{basePtr, 0u, kViewCount};

    for (SIZE_T i = 0u; i + 1u < kViewCount; ++i) {
        if (!VirtualFree(basePtr + i * kViewBytes, kViewBytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            return 1;
        }
    }
    for (SIZE_T i = 0u; i < kViewCount; ++i) {
        void* view = fnMapViewOfFile3(
            section, GetCurrentProcess(), basePtr + i * kViewBytes,
            static_cast<ULONG64>(i * kViewBytes), kViewBytes,
            MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0u);
        if (view != basePtr + i * kViewBytes) {
            return 1;
        }
        scatterGuard.mappedViews = i + 1u;
    }

    // Confirm view 0 and view 1 genuinely have distinct AllocationBases!
    MEMORY_BASIC_INFORMATION mbi0{}, mbi1{};
    if (VirtualQuery(basePtr, &mbi0, sizeof(mbi0)) != sizeof(mbi0) ||
        VirtualQuery(basePtr + kViewBytes, &mbi1, sizeof(mbi1)) != sizeof(mbi1) ||
        mbi0.AllocationBase == mbi1.AllocationBase) {
        std::puts("FAIL: PHASE11A-ROOT-SRV scatter views did not produce distinct AllocationBases");
        return 1;
    }

    auto writeWord = [&](SIZE_T off, uint32_t v) {
        std::memcpy(basePtr + off, &v, sizeof(v));
    };
    constexpr SIZE_T kOff0 = 0u;
    constexpr SIZE_T kOff64k = kViewBytes;
    constexpr SIZE_T kOff1_5M = 24u * kViewBytes;   // 1.5 MiB (> old 256 KiB refresh window)
    constexpr SIZE_T kOff2M = 32u * kViewBytes;     // 2.0 MiB
    constexpr SIZE_T kOff4M = 64u * kViewBytes;     // 4.0 MiB (crosses 4 MiB tile boundary!)
    constexpr SIZE_T kOff5M = 80u * kViewBytes;     // 5.0 MiB
    writeWord(kOff0, 0x11110001u);
    writeWord(kOff64k, 0x22220002u);
    writeWord(kOff1_5M, 0x33330003u);
    writeWord(kOff2M, 0x44440004u);
    writeWord(kOff4M, 0x55550005u);
    writeWord(kOff5M, 0x66660006u);

    // Flip view 1 (+64 KiB) to PAGE_READONLY to verify RO-guard protection splits never truncate SRVs.
    DWORD oldProt = 0u;
    if (!VirtualProtect(basePtr + kOff64k, kViewBytes, PAGE_READONLY, &oldProt)) {
        return 1;
    }

    UmaRootBufferPool pool(UmaRootBufferPool::kDefaultTileBytes, 64ull * 1024ull * 1024ull);
    const UINT64 baseVa = reinterpret_cast<UINT64>(basePtr);
    ResolvedRootGpuVa out{};
    bool createdNew = false;
    if (!pool.ResolveWithBounds(
            nullptr, 0ull, device.Get(), baseVa,
            D3D12_ROOT_PARAMETER_TYPE_SRV, 4ull, out, &createdNew) ||
        !createdNew || !out.resource || out.remainingBytes < 6ull * 1024ull * 1024ull) {
        std::printf("FAIL: PHASE11A-ROOT-SRV unsized root SRV truncated on scatter views (rem=%llu)\n",
            static_cast<unsigned long long>(out.remainingBytes));
        return 1;
    }
    const UINT64 entryOffset = out.gpuVirtualAddress - out.resource->GetGPUVirtualAddress();
    const struct { SIZE_T off; uint32_t expected; } kChecks[] = {
        {kOff0, 0x11110001u},
        {kOff64k, 0x22220002u},
        {kOff1_5M, 0x33330003u},
        {kOff2M, 0x44440004u},
        {kOff4M, 0x55550005u},
        {kOff5M, 0x66660006u},
    };
    for (const auto& c : kChecks) {
        uint32_t got = 0u;
        if (!readGpuWordAtOffset(out.resource.Get(), entryOffset + c.off, got) || got != c.expected) {
            std::printf("FAIL: PHASE11A-ROOT-SRV GPU data mismatch at +0x%zX (got=0x%08X want=0x%08X)\n",
                c.off, got, c.expected);
            return 1;
        }
    }

    // A shader using the same root address can index beyond the first 4 MiB.
    constexpr uint32_t kUpdated5mWord = 0xABCD5000u;
    writeWord(kOff5M, kUpdated5mWord);
    ResolvedRootGpuVa outRefresh{};
    if (!pool.ResolveWithBounds(
            nullptr, 0ull, device.Get(), baseVa,
            D3D12_ROOT_PARAMETER_TYPE_SRV, 4ull, outRefresh) ||
        outRefresh.resource.Get() != out.resource.Get()) {
        std::puts("FAIL: PHASE11A-ROOT-SRV refresh lookup failed");
        return 1;
    }
    uint32_t gotRefreshed = 0u;
    const UINT64 refOff = outRefresh.gpuVirtualAddress - outRefresh.resource->GetGPUVirtualAddress();
    if (!readGpuWordAtOffset(outRefresh.resource.Get(), refOff + kOff5M, gotRefreshed) ||
        gotRefreshed != kUpdated5mWord) {
        std::printf("FAIL: PHASE11A-ROOT-SRV +5 MiB CPU write stale after refresh (got=0x%08X)\n", gotRefreshed);
        return 1;
    }

    // Verify an unsized root SRV starting near the 4 MiB tile boundary (+3.5 MiB) reaches >= 2.5 MiB across it!
    constexpr SIZE_T kOff3_5M = 56u * kViewBytes;
    ResolvedRootGpuVa outCrossTile{};
    if (!pool.ResolveWithBounds(
            nullptr, 0ull, device.Get(), baseVa + kOff3_5M,
            D3D12_ROOT_PARAMETER_TYPE_SRV, 4ull, outCrossTile) ||
        !outCrossTile.resource || outCrossTile.remainingBytes < 2560ull * 1024ull) {
        std::printf("FAIL: PHASE11A-ROOT-SRV cross-4MiB lookup truncated (rem=%llu)\n",
            static_cast<unsigned long long>(outCrossTile.remainingBytes));
        return 1;
    }
    uint32_t got5m = 0u;
    const UINT64 crossOff = outCrossTile.gpuVirtualAddress - outCrossTile.resource->GetGPUVirtualAddress();
    if (!readGpuWordAtOffset(outCrossTile.resource.Get(), crossOff + (kOff5M - kOff3_5M), got5m) ||
        got5m != kUpdated5mWord) {
        std::printf("FAIL: PHASE11A-ROOT-SRV cross-4MiB GPU word mismatch (got=0x%08X)\n", got5m);
        return 1;
    }

    // Part 2: MEM_PRIVATE pool entry arms RO-guard after clean hits and still detects +1.5 MiB CPU write.
    constexpr SIZE_T kPrivBytes = 2u * 1024u * 1024u;
    auto* const privMem = static_cast<uint8_t*>(VirtualAlloc(
        nullptr, kPrivBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!privMem) {
        return 1;
    }
    struct PrivGuard {
        uint8_t* p = nullptr;
        ~PrivGuard() {
            if (p) {
                pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(
                    reinterpret_cast<UINT64>(p), kPrivBytes);
                VirtualFree(p, 0u, MEM_RELEASE);
            }
        }
    } privGuard{privMem};
    const uint32_t initPriv = 0x77770001u;
    std::memcpy(privMem + kOff1_5M, &initPriv, sizeof(initPriv));
    const UINT64 privVa = reinterpret_cast<UINT64>(privMem);
    ResolvedRootGpuVa privOut{};
    for (int iter = 0; iter < 4; ++iter) {
        if (!pool.ResolveWithBounds(
                nullptr, 0ull, device.Get(), privVa,
                D3D12_ROOT_PARAMETER_TYPE_SRV, 4ull, privOut) ||
            !privOut.resource) {
            return 1;
        }
    }
    const uint32_t updatedPriv = 0x77779999u;
    std::memcpy(privMem + kOff1_5M, &updatedPriv, sizeof(updatedPriv));
    if (!pool.ResolveWithBounds(
            nullptr, 0ull, device.Get(), privVa,
            D3D12_ROOT_PARAMETER_TYPE_SRV, 4ull, privOut) ||
        !privOut.resource) {
        return 1;
    }
    uint32_t gotPriv = 0u;
    const UINT64 privEntryOff = privOut.gpuVirtualAddress - privOut.resource->GetGPUVirtualAddress();
    if (!readGpuWordAtOffset(privOut.resource.Get(), privEntryOff + kOff1_5M, gotPriv) ||
        gotPriv != updatedPriv) {
        std::printf("FAIL: PHASE11A-ROOT-SRV MEM_PRIVATE RO-guarded +1.5 MiB update missed (got=0x%08X)\n", gotPriv);
        return 1;
    }

    // Part 3: Root SRV + Root UAV coexistence inside the same scatter-mapped pool must
    // split the pure-SRV entry cleanly so UAV receives a disjoint ID3D12Resource (zero
    // translated-root-view-alias) while preserving UAV->SRV GPU-to-GPU coherency.
    pool.Clear();
    constexpr SIZE_T kOffView4 = 4u * kViewBytes;
    constexpr SIZE_T kOffView8 = 8u * kViewBytes;
    writeWord(kOffView4, 0x44440004u);
    writeWord(kOffView8, 0x88880008u);
    ResolvedRootGpuVa srvBeforeSplit{};
    if (!pool.ResolveWithBounds(
            nullptr, 0ull, device.Get(), baseVa,
            D3D12_ROOT_PARAMETER_TYPE_SRV, 4ull, srvBeforeSplit) ||
        !srvBeforeSplit.resource || srvBeforeSplit.remainingBytes < kOffView8) {
        std::puts("FAIL: PHASE11A-ROOT-SRV Part 3 initial SRV resolve failed");
        return 1;
    }
    ResolvedRootGpuVa uavMid{};
    if (!pool.ResolveWithBounds(
            nullptr, 0ull, device.Get(), baseVa + kOffView4,
            D3D12_ROOT_PARAMETER_TYPE_UAV, 4ull, uavMid) ||
        !uavMid.resource ||
        uavMid.resource.Get() == srvBeforeSplit.resource.Get() ||
        uavMid.remainingBytes != kViewBytes) {
        std::printf("FAIL: PHASE11A-ROOT-SRV Part 3 UAV split failed (sameRes=%d rem=%llu)\n",
            uavMid.resource.Get() == srvBeforeSplit.resource.Get() ? 1 : 0,
            static_cast<unsigned long long>(uavMid.remainingBytes));
        return 1;
    }
    ResolvedRootGpuVa srvPrefixAfterSplit{};
    if (!pool.ResolveWithBounds(
            nullptr, 0ull, device.Get(), baseVa,
            D3D12_ROOT_PARAMETER_TYPE_SRV, 4ull, srvPrefixAfterSplit) ||
        !srvPrefixAfterSplit.resource ||
        srvPrefixAfterSplit.resource.Get() == uavMid.resource.Get() ||
        srvPrefixAfterSplit.remainingBytes != kOffView4) {
        std::printf("FAIL: PHASE11A-ROOT-SRV Part 3 prefix SRV aliased or expanded past UAV (sameRes=%d rem=%llu)\n",
            srvPrefixAfterSplit.resource.Get() == uavMid.resource.Get() ? 1 : 0,
            static_cast<unsigned long long>(srvPrefixAfterSplit.remainingBytes));
        return 1;
    }
    ResolvedRootGpuVa srvAtUav{};
    if (!pool.ResolveWithBounds(
            nullptr, 0ull, device.Get(), baseVa + kOffView4,
            D3D12_ROOT_PARAMETER_TYPE_SRV, 4ull, srvAtUav) ||
        srvAtUav.resource.Get() != uavMid.resource.Get()) {
        std::puts("FAIL: PHASE11A-ROOT-SRV Part 3 SRV at UAV address broke GPU-to-GPU coherency");
        return 1;
    }
    ResolvedRootGpuVa srvAfterUav{};
    if (!pool.ResolveWithBounds(
            nullptr, 0ull, device.Get(), baseVa + kOffView8,
            D3D12_ROOT_PARAMETER_TYPE_SRV, 4ull, srvAfterUav) ||
        !srvAfterUav.resource ||
        srvAfterUav.resource.Get() == uavMid.resource.Get()) {
        std::puts("FAIL: PHASE11A-ROOT-SRV Part 3 SRV after UAV aliased UAV resource");
        return 1;
    }

    // Part 4: Partially committed SEC_RESERVE mapped section clamps cleanly to committed prefix.
    constexpr SIZE_T kReserveSectionBytes = 512u * 1024u;
    constexpr SIZE_T kCommitPrefixBytes = 256u * 1024u;
    HANDLE resSec = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
        0u, static_cast<DWORD>(kReserveSectionBytes), nullptr);
    if (!resSec) {
        return 1;
    }
    struct ResSecGuard {
        HANDLE h = nullptr;
        void* view = nullptr;
        ~ResSecGuard() {
            if (view) UnmapViewOfFile(view);
            if (h) CloseHandle(h);
        }
    } resSecGuard{resSec, nullptr};
    resSecGuard.view = MapViewOfFile(resSec, FILE_MAP_ALL_ACCESS, 0u, 0u, kReserveSectionBytes);
    if (!resSecGuard.view ||
        !VirtualAlloc(resSecGuard.view, kCommitPrefixBytes, MEM_COMMIT, PAGE_READWRITE)) {
        return 1;
    }
    const uint32_t secWord = 0x5EC0CAFEu;
    std::memcpy(resSecGuard.view, &secWord, sizeof(secWord));
    ResolvedRootGpuVa secOut{};
    if (!pool.ResolveWithBounds(
            nullptr, 0ull, device.Get(), reinterpret_cast<UINT64>(resSecGuard.view),
            D3D12_ROOT_PARAMETER_TYPE_SRV, 4ull, secOut) ||
        !secOut.resource || secOut.remainingBytes != kCommitPrefixBytes) {
        std::printf("FAIL: PHASE11A-ROOT-SRV Part 4 SEC_RESERVE clamp failed (rem=%llu)\n",
            static_cast<unsigned long long>(secOut.remainingBytes));
        return 1;
    }
    uint32_t gotSec = 0u;
    const UINT64 secOff = secOut.gpuVirtualAddress - secOut.resource->GetGPUVirtualAddress();
    if (!readGpuWordAtOffset(secOut.resource.Get(), secOff, gotSec) || gotSec != secWord) {
        std::printf("FAIL: PHASE11A-ROOT-SRV Part 4 SEC_RESERVE GPU readback mismatch (got=0x%08X)\n", gotSec);
        return 1;
    }

    pool.Clear();
    std::puts("PASS: PHASE11A-ROOT-SRV scatter-mapped 64KiB views (>6 MiB), +5 MiB refresh, RO split, SRV/UAV split, and SEC_RESERVE clamp verified");
    return 0;
}

// Phase 12A Regression:
// 1) P0 Visual Clobber Fix: A GPU-written indirect-arg buffer sharing a 64 KiB RO-guarded
//    page with a sibling buffer must NEVER be overwritten with stale CPU template bytes
//    (e.g. (0,1,1)) by EITHER a sibling readback DisarmRange() OR a sibling CPU VEH write,
//    while a genuine CPU write to the buffer itself still uploads & reclaims cleanly.
// 2) >4 MiB XmemWriteWatch quiescent block epoch catch-up restores the O(1) shared-lock
//    fast path on the very next submit after a single block is dirtied.
static int TestPhase12aSiblingDisarmNoClobberAndLargeRingQuiescent()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    if (!pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
        std::puts("SKIP: PHASE12A-VISUAL-CLOBBER RO-guard disabled");
        return 0;
    }
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        std::puts("SKIP: PHASE12A-VISUAL-CLOBBER no D3D12 device");
        return 0;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 1;
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) return 1;
    struct EvtGuard { HANDLE h; ~EvtGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};

    // Part 1: Shared 64 KiB page with Sibling A (+0x0000) and 8 KiB Buffer B (+0x1000..+0x3000)
    // whose page 1 (+0x2000, offset 4096 in Buffer B) holds CPU indirect-arg template (0,1,1)
    // and is GPU-written to (128,1,1) BEFORE Buffer B's first UMA refresh.
    // Pick a fresh 64 KiB page with zero prior RO-guard history so OS VA reuse from earlier
    // subtests cannot trigger 2nd-disarm backoff on Trigger A (eliminates 1-in-8 flake).
    constexpr SIZE_T kSharedPageBytes = 65536u;
    constexpr SIZE_T kProbePoolPages = 16u;
    constexpr UINT64 kBufBOffInPage = 4096ull;
    constexpr UINT64 kBufBBytes = 8192ull;
    constexpr UINT64 kArgOffInBufB = 4096ull;
    void* probePoolMem = VirtualAlloc(
        nullptr, kProbePoolPages * kSharedPageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!probePoolMem) return 1;
    struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{probePoolMem};
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    void* sharedMem = probePoolMem;
    for (SIZE_T pg = 0u; pg < kProbePoolPages; ++pg) {
        auto* const cand = static_cast<uint8_t*>(probePoolMem) + pg * kSharedPageBytes;
        const auto st = roGuard.QueryPageState(reinterpret_cast<UINT64>(cand));
        if (st.faultCount == 0u && !st.armed && !st.backedOff && !st.faultCooldownActive) {
            sharedMem = cand;
            break;
        }
    }
    auto* sharedWords = static_cast<uint32_t*>(sharedMem);
    // Pre-populate CPU indirect-arg template (0, 1, 1) at Buffer B + 4096 (+0x2000 in shared page).
    sharedWords[((kBufBOffInPage + kArgOffInBufB) / 4u) + 0u] = 0u;
    sharedWords[((kBufBOffInPage + kArgOffInBufB) / 4u) + 1u] = 1u;
    sharedWords[((kBufBOffInPage + kArgOffInBufB) / 4u) + 2u] = 1u;

    D3D12_HEAP_PROPERTIES defHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES upHeap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES rbHeap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC bufDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kBufBBytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC smallDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> bufB, gpuSrcBuf, rbBuf;
    if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufB.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &smallDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(gpuSrcBuf.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &smallDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
        return 1;
    }
    {
        void* upPtr = nullptr;
        D3D12_RANGE noRead{0u, 0u};
        if (FAILED(gpuSrcBuf->Map(0u, &noRead, &upPtr)) || !upPtr) return 1;
        const uint32_t gpuArgs[3] = {128u, 1u, 1u};
        std::memcpy(upPtr, gpuArgs, sizeof(gpuArgs));
        gpuSrcBuf->Unmap(0u, nullptr);
    }

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
        return 1;
    }

    const UINT64 sharedPageVa = reinterpret_cast<UINT64>(sharedMem);
    const UINT64 bufBTitleVa = sharedPageVa + kBufBOffInPage;
    auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
    struct Cleanup {
        ID3D12Resource* res;
        ID3D12GraphicsCommandList* key;
        UINT64 pageVa;
        ~Cleanup() {
            pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(pageVa, 65536ull);
            if (key) ForgetUmaListRefs(key);
            if (res) {
                ForgetUmaRefreshedBuffer(res);
                pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(res);
            }
        }
    } cleanup{bufB.Get(), list.Get(), sharedPageVa};

    UINT64 fenceVal = 0ull;
    auto submitAndReadArg0 = [&](UINT64 listId, HRESULT& outPrologueHr, uint32_t& outArg0) -> bool {
        UmaBufferPrologueUpload prologue{};
        const UmaSubmittedListKey key{list.Get(), listId};
        outPrologueHr = PrepareTestUmaPrologueForLists(
            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&key, 1u), prologue);
        if (FAILED(outPrologueHr)) return false;
        ID3D12CommandList* batch[2]{};
        UINT n = 0u;
        if (prologue.list) batch[n++] = prologue.list.Get();
        batch[n++] = list.Get();
        queue->ExecuteCommandLists(n, batch);
        FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        prologue = {};
        void* mapped = nullptr;
        D3D12_RANGE rr{0u, 12u};
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return false;
        std::memcpy(&outArg0, mapped, sizeof(uint32_t));
        D3D12_RANGE wr{0u, 0u};
        rbBuf->Unmap(0u, &wr);
        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
    };

    // Step 0: GPU writes (128, 1, 1) into Buffer B page 1 (+4096) and marks [4096, 8192) GPU-written.
    list->CopyBufferRegion(bufB.Get(), kArgOffInBufB, gpuSrcBuf.Get(), 0ull, 12ull);
    D3D12_RESOURCE_BARRIER toSrc{};
    toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toSrc.Transition = {bufB.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1u, &toSrc);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    gpuTracker.MarkWritten(bufB.Get(), kArgOffInBufB, kBufBBytes);
    HRESULT phr = E_FAIL;
    uint32_t gotArg0 = 0u;
    if (!submitAndReadArg0(12000ull, phr, gotArg0) || gotArg0 != 128u) {
        std::printf("FAIL: PHASE12A Step 0 GPU write setup failed (got=%u)\n", gotArg0);
        return 1;
    }

    UmaBufferRefreshContext ctx{};
    ctx.device = device.Get();
    ctx.cmdList = list.Get();
    ctx.listKey = list.Get();
    ctx.deferGpuCopyToPrologue = true;
    ctx.deferSyncToSubmit = true;

    // Step 1: Land Buffer B and arm RO-guard on the shared 64 KiB page (seeding baseline hash
    // of CPU (0,1,1) on GPU-written page 1 WITHOUT uploading over GPU's (128,1,1)).
    for (uint32_t initPass = 0u; initPass < 3u && !roGuard.QueryPageState(sharedPageVa).armed; ++initPass) {
        ctx.listIdentity = 12001ull + initPass;
        ctx.listGeneration = 1ull + initPass;
        (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
        if (FAILED(list->Close())) return 1;
        if (!submitAndReadArg0(12001ull + initPass, phr, gotArg0) || phr != S_FALSE || gotArg0 != 128u) {
            std::printf("FAIL: PHASE12A Step 1 pass %u clobbered GPU indirect args (hr=0x%08lX got=%u)\n",
                initPass, static_cast<unsigned long>(phr), gotArg0);
            return 1;
        }
    }
    if (!roGuard.QueryPageState(sharedPageVa).armed) {
        std::puts("FAIL: PHASE12A Step 1 shared page did not arm RO-guard");
        return 1;
    }

    // Trigger A: Sibling Buffer A readback disarms the shared 64 KiB page and stamps ONLY [+0x0000..+0x1000).
    // Buffer B page 1 (+0x2000) MUST NOT treat DisarmRange as a CPU reclaim event or overwrite GPU's (128,1,1)!
    roGuard.DisarmRange(sharedPageVa, kSharedPageBytes, /*applyCooldown=*/true);
    MarkDirectStorageDirtyRange(sharedPageVa, 4096ull);
    ctx.listIdentity = 12005ull;
    ctx.listGeneration = 5ull;
    (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadArg0(12005ull, phr, gotArg0) || phr != S_FALSE || gotArg0 != 128u ||
        !gpuTracker.IsRangeWritten(bufB.Get(), kArgOffInBufB, 4096ull)) {
        std::printf("FAIL: PHASE12A Trigger A sibling DisarmRange clobbered GPU indirect args! (hr=0x%08lX got=%u)\n",
            static_cast<unsigned long>(phr), gotArg0);
        return 1;
    }

    // Re-arm Buffer B's shared page after cooldown + 2 clean passes (faultBackoff == 1).
    Sleep(static_cast<DWORD>(pc_compat::ScarlettReadOnlyPageGuard::kReArmCooldownMs + 60ull));
    for (uint32_t q = 0u; q < 4u && !roGuard.QueryPageState(sharedPageVa).armed; ++q) {
        ctx.listIdentity = 12010ull + q;
        ctx.listGeneration = 10ull + q;
        (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
        if (FAILED(list->Close())) return 1;
        if (!submitAndReadArg0(12010ull + q, phr, gotArg0) || phr != S_FALSE || gotArg0 != 128u) {
            return 1;
        }
    }
    if (!roGuard.QueryPageState(sharedPageVa).armed) {
        std::puts("FAIL: PHASE12A shared page did not re-arm before Trigger B");
        return 1;
    }

    // Trigger B: Real CPU VEH write to Sibling Buffer A at +0x0000 (Buffer B +0x2000 unchanged!).
    // Baseline hash seeded on arm prevents clobbering GPU's (128, 1, 1) with CPU's stale (0, 1, 1)!
    sharedWords[0] = 0x51B11A01u;
    ctx.listIdentity = 12020ull;
    ctx.listGeneration = 20ull;
    (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadArg0(12020ull, phr, gotArg0) || phr != S_FALSE || gotArg0 != 128u ||
        !gpuTracker.IsRangeWritten(bufB.Get(), kArgOffInBufB, 4096ull)) {
        std::printf("FAIL: PHASE12A Trigger B sibling VEH write clobbered GPU indirect args! (hr=0x%08lX got=%u)\n",
            static_cast<unsigned long>(phr), gotArg0);
        return 1;
    }

    // Trigger C: DirectStorage/CPU write to Buffer B page 1 (+0x2000) changing (0,1,1) -> (64,1,1)
    // MUST upload (64, 1, 1) and reclaim GPU-written ownership!
    sharedWords[((kBufBOffInPage + kArgOffInBufB) / 4u) + 0u] = 64u;
    MarkDirectStorageDirtyRange(bufBTitleVa + kArgOffInBufB, 4096ull);
    ctx.listIdentity = 12030ull;
    ctx.listGeneration = 30ull;
    (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadArg0(12030ull, phr, gotArg0) || phr != S_OK || gotArg0 != 64u ||
        gpuTracker.IsRangeWritten(bufB.Get(), kArgOffInBufB, 4096ull)) {
        std::printf("FAIL: PHASE12A Trigger C genuine CPU write to Buffer B did not reclaim! (hr=0x%08lX got=%u)\n",
            static_cast<unsigned long>(phr), gotArg0);
        return 1;
    }

    // Trigger D: While sharedPageVa remains DISARMED in RO-guard backoff (no VEH fault possible),
    // GPU re-writes (128, 1, 1) to Buffer B page 1:
    //   D1) Unchanged CPU RAM (64, 1, 1) MUST NOT clobber GPU's (128, 1, 1).
    //   D2) Subsequent genuine CPU write (64 -> 77) WITHOUT MarkDirectStorageDirtyRange or VEH
    //       MUST be detected via baseline-hash-diff, upload (77, 1, 1), and reclaim GPU ownership.
    D3D12_RESOURCE_BARRIER toDest{};
    toDest.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toDest.Transition = {bufB.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                         D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1u, &toDest);
    list->CopyBufferRegion(bufB.Get(), kArgOffInBufB, gpuSrcBuf.Get(), 0ull, 12ull);
    list->ResourceBarrier(1u, &toSrc);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    gpuTracker.MarkWritten(bufB.Get(), kArgOffInBufB, kBufBBytes);
    if (!submitAndReadArg0(12039ull, phr, gotArg0) || gotArg0 != 128u ||
        roGuard.QueryPageState(sharedPageVa).armed) {
        std::printf("FAIL: PHASE12A Trigger D setup failed (got=%u armed=%d)\n",
            gotArg0, roGuard.QueryPageState(sharedPageVa).armed ? 1 : 0);
        return 1;
    }
    ctx.listIdentity = 12040ull;
    ctx.listGeneration = 40ull;
    (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadArg0(12040ull, phr, gotArg0) || phr != S_FALSE || gotArg0 != 128u ||
        !gpuTracker.IsRangeWritten(bufB.Get(), kArgOffInBufB, 4096ull) ||
        roGuard.QueryPageState(sharedPageVa).armed) {
        std::printf("FAIL: PHASE12A Trigger D1 unchanged CPU while disarmed clobbered GPU! (hr=0x%08lX got=%u)\n",
            static_cast<unsigned long>(phr), gotArg0);
        return 1;
    }
    sharedWords[((kBufBOffInPage + kArgOffInBufB) / 4u) + 0u] = 77u;
    ctx.listIdentity = 12041ull;
    ctx.listGeneration = 41ull;
    (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadArg0(12041ull, phr, gotArg0) || phr != S_OK || gotArg0 != 77u ||
        gpuTracker.IsRangeWritten(bufB.Get(), kArgOffInBufB, 4096ull)) {
        std::printf("FAIL: PHASE12A Trigger D2 CPU write while RO-guard disarmed did not reclaim! (hr=0x%08lX got=%u)\n",
            static_cast<unsigned long>(phr), gotArg0);
        return 1;
    }

    // Part 2: >4 MiB XmemWriteWatch quiescent block epoch catch-up restores O(1) shared-lock fast path.
    HMODULE xmem = GetModuleHandleW(L"xmem.dll");
    bool loadedXmemHere = false;
    if (!xmem) {
        xmem = LoadLibraryW(L"xmem.dll");
        loadedXmemHere = (xmem != nullptr);
    }
    struct XMemLibGuard { HMODULE h; bool own; ~XMemLibGuard() { if (own && h) FreeLibrary(h); } } xmemGuard{xmem, loadedXmemHere};
    if (xmem) {
        using XMemVirtAllocFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
        if (const auto xmemVirtAlloc = std::bit_cast<XMemVirtAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"))) {
            constexpr SIZE_T kRingBytes = 6u * 1024u * 1024u;
            constexpr DWORD kXbox64kPages = 0x20000000u;
            constexpr ULONGLONG kXboxGraphics40Bit = 0x10000000000ull;
            void* ringMem = xmemVirtAlloc(
                nullptr, kRingBytes, MEM_RESERVE | MEM_COMMIT | kXbox64kPages,
                kXboxGraphics40Bit, PAGE_READWRITE);
            if (ringMem) {
                struct RingMemGuard { void* p; ~RingMemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } rmGuard{ringMem};
                D3D12_RESOURCE_DESC ringDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kRingBytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
                ComPtr<ID3D12Resource> ringBuf;
                if (SUCCEEDED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &ringDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(ringBuf.GetAddressOf())))) {
                    struct RingBufCleanup {
                        ID3D12Resource* r;
                        ~RingBufCleanup() { if (r) ForgetUmaRefreshedBuffer(r); }
                    } rbClean{ringBuf.Get()};
                    auto* ringWords = static_cast<uint32_t*>(ringMem);
                    const UINT64 ringTitleVa = reinterpret_cast<UINT64>(ringMem);
                    ringWords[0] = 0x1001u;
                    // Submit 1: land full 6 MiB span.
                    ctx.listIdentity = 12101ull;
                    ctx.listGeneration = 101ull;
                    (void)RefreshUmaBufferRange(ctx, ringBuf.Get(), ringTitleVa, kRingBytes, 0ull, kRingBytes);
                    list->CopyBufferRegion(rbBuf.Get(), 0ull, ringBuf.Get(), 0ull, 4ull);
                    if (FAILED(list->Close()) || !submitAndReadArg0(12101ull, phr, gotArg0) || gotArg0 != 0x1001u) return 1;
                    // Dirty ONLY block 50 (+3.125 MiB), leaving blocks 0..49 & 51..95 clean.
                    ringWords[(50u * 65536u) / 4u] = 0x5050u;
                    ctx.listIdentity = 12102ull;
                    ctx.listGeneration = 102ull;
                    (void)RefreshUmaBufferRange(ctx, ringBuf.Get(), ringTitleVa, kRingBytes, 0ull, kRingBytes);
                    list->CopyBufferRegion(rbBuf.Get(), 0ull, ringBuf.Get(), 50ull * 65536ull, 4ull);
                    if (FAILED(list->Close()) || !submitAndReadArg0(12102ull, phr, gotArg0) || gotArg0 != 0x5050u) return 1;
                    // Submit 3 (no CPU writes): clean siblings caught up to quiescentPreEp on Submit 2,
                    // so Submit 3 MUST hit the O(1) shared-lock fast path!
                    const UINT64 shBefore = SnapshotUmaBufferRefreshStats().sharedLockHits;
                    ctx.listIdentity = 12103ull;
                    ctx.listGeneration = 103ull;
                    (void)RefreshUmaBufferRange(ctx, ringBuf.Get(), ringTitleVa, kRingBytes, 0ull, kRingBytes);
                    list->CopyBufferRegion(rbBuf.Get(), 0ull, ringBuf.Get(), 50ull * 65536ull, 4ull);
                    if (FAILED(list->Close()) || !submitAndReadArg0(12103ull, phr, gotArg0) || phr != S_FALSE || gotArg0 != 0x5050u) return 1;
                    const UINT64 shAfter = SnapshotUmaBufferRefreshStats().sharedLockHits;
                    if (shAfter <= shBefore) {
                        std::printf("FAIL: PHASE12A >4MiB XmemWriteWatch did not restore O(1) shared-lock fast path (sh=%llu->%llu)\n",
                            static_cast<unsigned long long>(shBefore), static_cast<unsigned long long>(shAfter));
                        return 1;
                    }
                }
            }
        }
    }

    std::puts("PASS: PHASE12A sibling DisarmRange/VEH indirect-arg preservation and >4MiB XmemWriteWatch quiescent fast path verified");
    return 0;
}

static int TestPhase13aFastWbHashLargeWwRingAndTableCache()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;

    // Part 1: HashAndProbePageFastWb bit-exactness vs HashAndProbePage + HasNonZeroBytes edge cases.
    {
        std::vector<std::byte> pattern(4096u + 64u);
        for (size_t i = 0u; i < pattern.size(); ++i) {
            pattern[i] = static_cast<std::byte>((i * 131u + 17u) & 0xFFu);
        }
        constexpr size_t kAligns[] = {0u, 1u, 7u, 8u, 15u, 16u, 31u, 32u, 63u};
        constexpr size_t kLens[] = {0u, 1u, 7u, 8u, 15u, 16u, 31u, 32u, 63u, 64u, 95u, 96u, 127u, 128u, 4096u};
        for (size_t align : kAligns) {
            for (size_t len : kLens) {
                bool refNz = false;
                bool fastNz = false;
                const UINT64 refH = uma_refresh_detail::HashAndProbePage(pattern.data() + align, len, refNz);
                const UINT64 fastH = uma_refresh_detail::HashAndProbePageFastWb(pattern.data() + align, len, fastNz);
                if (refH != fastH || refNz != fastNz) {
                    std::printf("FAIL: PHASE13A HashAndProbePageFastWb mismatch align=%zu len=%zu\n", align, len);
                    return 1;
                }
            }
        }
        std::vector<std::byte> zeros(4096u, std::byte{0});
        if (uma_refresh_detail::HasNonZeroBytes(zeros.data(), zeros.size())) {
            std::puts("FAIL: PHASE13A HasNonZeroBytes returned true on all-zero buffer");
            return 1;
        }
        constexpr size_t kProbeOffsets[] = {0u, 15u, 63u, 64u, 2048u, 4095u};
        for (size_t off : kProbeOffsets) {
            zeros[off] = std::byte{0x42};
            if (!uma_refresh_detail::HasNonZeroBytes(zeros.data(), zeros.size())) {
                std::printf("FAIL: PHASE13A HasNonZeroBytes missed byte at offset %zu\n", off);
                return 1;
            }
            zeros[off] = std::byte{0};
        }
    }

    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        std::puts("SKIP: PHASE13A no D3D12 device");
        return 0;
    }

    // Part 2: SimpleTableCache hits across distinct titleHandle addresses with identical SRV tokens.
    {
        using Bridge = pc_compat::ScarlettDescriptorBridge;
        const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (inc == sizeof(Bridge::CpuMirrorToken)) {
            std::array<Bridge::CpuMirrorToken, 4u> cpuTokens{};
            std::array<Bridge::CpuMirrorToken, 16u> visTokens{};
            const UINT64 cpuBase = reinterpret_cast<UINT64>(cpuTokens.data());
            const UINT64 heapBase = reinterpret_cast<UINT64>(visTokens.data());
            Bridge bridge(device.Get());
            bridge.SetCpuCopyMirrorEnabled(true);
            Bridge::HeapOptions cpuOpts{};
            cpuOpts.xboxCpu = {cpuBase, inc};
            cpuOpts.mirrorXboxCpu = true;
            D3D12_DESCRIPTOR_HEAP_DESC cpuHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u,
                D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
            std::unique_ptr<Bridge::Heap> cpuHeap;
            Bridge::HeapOptions visOpts{};
            visOpts.xboxCpu = {heapBase, inc};
            visOpts.xboxGpu = {heapBase, inc};
            visOpts.mirrorXboxCpu = true;
            D3D12_DESCRIPTOR_HEAP_DESC visHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16u,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
            std::unique_ptr<Bridge::Heap> visHeap;
            if (FAILED(bridge.CreateHeap(cpuHd, cpuOpts, cpuHeap)) || !cpuHeap ||
                FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap) {
                return 1;
            }

            void* srvMem = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!srvMem) return 1;
            struct SrvMemGuard { void* p; ~SrvMemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } smGuard{srvMem};
            static_cast<uint32_t*>(srvMem)[0] = 0x13A013A0u;

            D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            ComPtr<ID3D12Resource> srvBuf;
            if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(srvBuf.GetAddressOf())))) {
                return 1;
            }
            struct SrvBufCleanup {
                ID3D12Resource* r;
                ~SrvBufCleanup() { if (r) ForgetUmaRefreshedBuffer(r); }
            } sbClean{srvBuf.Get()};

            auto reg = pc_compat::ScarlettResourceAddressRegistry::Create();
            if (!reg) return 1;
            ComPtr<ID3D12Resource> srvProxy;
            if (FAILED(pc_compat::ScarlettResource::Wrap(
                    srvBuf.Get(), reinterpret_cast<UINT64>(srvMem), 4096ull, true,
                    IID_PPV_ARGS(srvProxy.GetAddressOf()), reg))) {
                return 1;
            }

            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srvDesc.Buffer.NumElements = 1024u;
            srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            const UINT64 handleA = heapBase + 0u * static_cast<UINT64>(inc);
            const UINT64 handleB = heapBase + 4u * static_cast<UINT64>(inc);
            if (FAILED(bridge.CreateShaderResourceView(srvBuf.Get(), &srvDesc, {static_cast<SIZE_T>(cpuBase)}))) {
                return 1;
            }
            bridge.CopyDescriptorsSimple(
                1u, {static_cast<SIZE_T>(handleA)}, {static_cast<SIZE_T>(cpuBase)},
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            bridge.CopyDescriptorsSimple(
                1u, {static_cast<SIZE_T>(handleB)}, {static_cast<SIZE_T>(cpuBase)},
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

            ComPtr<ID3D12CommandAllocator> tblAlloc;
            ComPtr<ID3D12GraphicsCommandList> tblList;
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(tblAlloc.GetAddressOf()))) ||
                FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, tblAlloc.Get(), nullptr, IID_PPV_ARGS(tblList.GetAddressOf())))) {
                return 1;
            }
            struct TblListCleanup {
                ID3D12GraphicsCommandList* k;
                ~TblListCleanup() { if (k) ForgetUmaListRefs(k); }
            } tlClean{tblList.Get()};

            UmaBufferRefreshContext tCtx{};
            tCtx.device = device.Get();
            tCtx.cmdList = tblList.Get();
            tCtx.listKey = tblList.Get();
            tCtx.listIdentity = 13001ull;
            tCtx.listGeneration = 1ull;
            tCtx.resourceRegistry = reg.get();
            tCtx.deferGpuCopyToPrologue = true;
            tCtx.deferSyncToSubmit = true;

            (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, handleA, 4u);
            const UINT64 memoBefore = SnapshotUmaBufferRefreshStats().tableMemoHits;
            (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, handleB, 4u);
            const UINT64 memoAfter = SnapshotUmaBufferRefreshStats().tableMemoHits;
            if (memoAfter != memoBefore + 1ull) {
                std::printf("FAIL: PHASE13A SimpleTableCache missed identical SRV tokens across distinct titleHandle (%llu -> %llu)\n",
                    static_cast<unsigned long long>(memoBefore), static_cast<unsigned long long>(memoAfter));
                return 1;
            }
        }
    }

    // Part 3: >4 MiB XmemWriteWatch O(dirty) ForEachDirtyPageSince + landedBlocksFloorEpoch
    //         + multi-block MEM_RESERVE hole fast-skip.
    HMODULE xmem = GetModuleHandleW(L"xmem.dll");
    bool loadedXmemHere = false;
    if (!xmem) {
        xmem = LoadLibraryW(L"xmem.dll");
        loadedXmemHere = (xmem != nullptr);
    }
    struct XMemLibGuard { HMODULE h; bool own; ~XMemLibGuard() { if (own && h) FreeLibrary(h); } } xmemGuard{xmem, loadedXmemHere};
    if (xmem) {
        using XMemVirtAllocFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
        if (const auto xmemVirtAlloc = std::bit_cast<XMemVirtAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"))) {
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            ComPtr<ID3D12CommandQueue> queue;
            ComPtr<ID3D12Fence> fence;
            ComPtr<ID3D12CommandAllocator> alloc;
            ComPtr<ID3D12GraphicsCommandList> list;
            HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!fenceEvt) return 1;
            struct EvtGuard { HANDLE h; ~EvtGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};
            if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
                FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) ||
                FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
                FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
                return 1;
            }

            constexpr SIZE_T kSparseBytes = 6u * 1024u * 1024u; // 96 blocks of 64 KiB
            constexpr SIZE_T kCommitTailOff = 5u * 1024u * 1024u; // Block 80..95 committed; blocks 16..79 MEM_RESERVE
            constexpr DWORD kXbox64kPages = 0x20000000u;
            constexpr ULONGLONG kXboxGraphics40Bit = 0x10000000000ull;
            void* sparseMem = xmemVirtAlloc(
                nullptr, kSparseBytes, MEM_RESERVE | kXbox64kPages,
                kXboxGraphics40Bit, PAGE_READWRITE);
            if (sparseMem) {
                struct SparseMemGuard { void* p; ~SparseMemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } spGuard{sparseMem};
                void* headCommit = xmemVirtAlloc(
                    sparseMem, 1024u * 1024u, MEM_COMMIT | kXbox64kPages,
                    kXboxGraphics40Bit, PAGE_READWRITE);
                void* tailCommit = xmemVirtAlloc(
                    static_cast<uint8_t*>(sparseMem) + kCommitTailOff, 1024u * 1024u,
                    MEM_COMMIT | kXbox64kPages, kXboxGraphics40Bit, PAGE_READWRITE);
                if (headCommit && tailCommit) {
                    D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                    D3D12_HEAP_PROPERTIES rbHp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                    D3D12_RESOURCE_DESC spDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kSparseBytes, 1u, 1u, 1u,
                        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
                    D3D12_RESOURCE_DESC rbDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
                        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
                    ComPtr<ID3D12Resource> sparseBuf, rbBuf;
                    if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &spDesc,
                            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(sparseBuf.GetAddressOf()))) ||
                        FAILED(device->CreateCommittedResource(&rbHp, D3D12_HEAP_FLAG_NONE, &rbDesc,
                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
                        return 1;
                    }
                    struct SparseCleanup {
                        ID3D12Resource* r;
                        ID3D12GraphicsCommandList* k;
                        ~SparseCleanup() {
                            if (k) ForgetUmaListRefs(k);
                            if (r) ForgetUmaRefreshedBuffer(r);
                        }
                    } sc{sparseBuf.Get(), list.Get()};

                    UINT64 fenceVal = 0ull;
                    auto submitReadTwo = [&](UINT64 listId, HRESULT& outHr, uint32_t& outHead, uint32_t& outTail) -> bool {
                        UmaBufferPrologueUpload prologue{};
                        const UmaSubmittedListKey key{list.Get(), listId};
                        outHr = PrepareTestUmaPrologueForLists(
                            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&key, 1u), prologue);
                        if (FAILED(outHr)) return false;
                        ID3D12CommandList* batch[2]{};
                        UINT n = 0u;
                        if (prologue.list) batch[n++] = prologue.list.Get();
                        batch[n++] = list.Get();
                        queue->ExecuteCommandLists(n, batch);
                        FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
                        ++fenceVal;
                        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
                            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
                            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
                            return false;
                        }
                        prologue = {};
                        void* mapped = nullptr;
                        D3D12_RANGE rr{0u, 8u};
                        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return false;
                        std::memcpy(&outHead, mapped, 4u);
                        std::memcpy(&outTail, static_cast<const uint8_t*>(mapped) + 4u, 4u);
                        D3D12_RANGE wr{0u, 0u};
                        rbBuf->Unmap(0u, &wr);
                        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
                    };

                    auto* spWords = static_cast<uint32_t*>(sparseMem);
                    const UINT64 spVa = reinterpret_cast<UINT64>(sparseMem);
                    spWords[0] = 0x13000001u;
                    spWords[kCommitTailOff / 4u] = 0x13000080u;

                    UmaBufferRefreshContext sCtx{};
                    sCtx.device = device.Get();
                    sCtx.cmdList = list.Get();
                    sCtx.listKey = list.Get();
                    sCtx.deferGpuCopyToPrologue = true;
                    sCtx.deferSyncToSubmit = true;

                    HRESULT phr = E_FAIL;
                    uint32_t gotHead = 0u, gotTail = 0u;
                    // Submit 1: initial landing across head + 4 MiB MEM_RESERVE hole + tail.
                    sCtx.listIdentity = 13101ull;
                    sCtx.listGeneration = 1ull;
                    (void)RefreshUmaBufferRange(sCtx, sparseBuf.Get(), spVa, kSparseBytes, 0ull, kSparseBytes);
                    list->CopyBufferRegion(rbBuf.Get(), 0ull, sparseBuf.Get(), 0ull, 4ull);
                    list->CopyBufferRegion(rbBuf.Get(), 4ull, sparseBuf.Get(), kCommitTailOff, 4ull);
                    if (FAILED(list->Close()) || !submitReadTwo(13101ull, phr, gotHead, gotTail) ||
                        gotHead != 0x13000001u || gotTail != 0x13000080u) {
                        std::printf("FAIL: PHASE13A sparse WW initial land mismatch (0x%08X, 0x%08X)\n", gotHead, gotTail);
                        return 1;
                    }

                    // Submit 2 (dirty 1 word in block 0 and 1 word in block 80): exercises
                    // O(dirty) ForEachDirtyPageSince + O(1) landedBlocksFloorEpoch.
                    spWords[0] = 0x13AA0001u;
                    spWords[kCommitTailOff / 4u] = 0x13AA0080u;
                    sCtx.listIdentity = 13102ull;
                    sCtx.listGeneration = 2ull;
                    (void)RefreshUmaBufferRange(sCtx, sparseBuf.Get(), spVa, kSparseBytes, 0ull, kSparseBytes);
                    list->CopyBufferRegion(rbBuf.Get(), 0ull, sparseBuf.Get(), 0ull, 4ull);
                    list->CopyBufferRegion(rbBuf.Get(), 4ull, sparseBuf.Get(), kCommitTailOff, 4ull);
                    if (FAILED(list->Close()) || !submitReadTwo(13102ull, phr, gotHead, gotTail) ||
                        phr != S_OK || gotHead != 0x13AA0001u || gotTail != 0x13AA0080u) {
                        std::printf("FAIL: PHASE13A O(dirty) WW upload mismatch (hr=0x%08lX 0x%08X, 0x%08X)\n",
                            static_cast<unsigned long>(phr), gotHead, gotTail);
                        return 1;
                    }

                    // Submit 3 (clean): MUST hit O(1) wholeMinBlockEpoch shared-lock fast path!
                    const UINT64 shBefore = SnapshotUmaBufferRefreshStats().sharedLockHits;
                    sCtx.listIdentity = 13103ull;
                    sCtx.listGeneration = 3ull;
                    (void)RefreshUmaBufferRange(sCtx, sparseBuf.Get(), spVa, kSparseBytes, 0ull, kSparseBytes);
                    list->CopyBufferRegion(rbBuf.Get(), 0ull, sparseBuf.Get(), 0ull, 4ull);
                    list->CopyBufferRegion(rbBuf.Get(), 4ull, sparseBuf.Get(), kCommitTailOff, 4ull);
                    if (FAILED(list->Close()) || !submitReadTwo(13103ull, phr, gotHead, gotTail) ||
                        phr != S_FALSE || gotHead != 0x13AA0001u || gotTail != 0x13AA0080u) {
                        std::puts("FAIL: PHASE13A clean submit after landedBlocksFloorEpoch did not skip cleanly");
                        return 1;
                    }
                    if (SnapshotUmaBufferRefreshStats().sharedLockHits <= shBefore) {
                        std::puts("FAIL: PHASE13A clean submit did not hit O(1) shared-lock fast path");
                        return 1;
                    }

                    // Submit 4 (partial sub-range dirty on tail 1 MiB): exercises pendingRangeAdvance + blockMinEpoch4m.
                    spWords[kCommitTailOff / 4u] = 0x13BB0080u;
                    sCtx.listIdentity = 13104ull;
                    sCtx.listGeneration = 4ull;
                    (void)RefreshUmaBufferRange(
                        sCtx, sparseBuf.Get(), spVa, kSparseBytes, kCommitTailOff, 1024ull * 1024ull);
                    list->CopyBufferRegion(rbBuf.Get(), 0ull, sparseBuf.Get(), 0ull, 4ull);
                    list->CopyBufferRegion(rbBuf.Get(), 4ull, sparseBuf.Get(), kCommitTailOff, 4ull);
                    if (FAILED(list->Close()) || !submitReadTwo(13104ull, phr, gotHead, gotTail) ||
                        phr != S_OK || gotHead != 0x13AA0001u || gotTail != 0x13BB0080u) {
                        std::puts("FAIL: PHASE13A sub-range dirty WW upload mismatch");
                        return 1;
                    }
                }
            }
        }
    }

    std::puts("PASS: PHASE13A fast WB hash, SimpleTableCache handle-agnostic memo, and >4MiB O(dirty) WW ring + MEM_RESERVE skip verified");
    return 0;
}

static int TestPhase14UmaTableCacheRoSubsetAndAvx2()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;

    // Part 1: Runtime AVX2 256-bit VMOVNTDQA HashAndProbePage bit-exactness across
    // 32B/16B/unaligned offsets and lengths against both FastWb and scalar reference.
    {
        constexpr size_t kBufBytes = 8192u;
        void* rawAligned = VirtualAlloc(nullptr, kBufBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!rawAligned) return 1;
        struct RawGuard { void* p; ~RawGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } rg{rawAligned};
        auto* bytes = static_cast<std::byte*>(rawAligned);
        for (size_t i = 0u; i < kBufBytes; ++i) {
            bytes[i] = static_cast<std::byte>((i * 173u + 29u) & 0xFFu);
        }
        constexpr size_t kAligns[] = {0u, 1u, 7u, 15u, 16u, 31u, 32u, 48u, 63u, 64u};
        constexpr size_t kLens[] = {0u, 1u, 7u, 8u, 15u, 16u, 31u, 32u, 33u, 63u, 64u, 65u, 95u, 96u, 127u, 128u, 255u, 256u, 4096u};
        for (size_t align : kAligns) {
            for (size_t len : kLens) {
                bool wcNz = false, wbNz = false, refNz = false;
                const UINT64 wcH = uma_refresh_detail::HashAndProbePage(bytes + align, len, wcNz);
                const UINT64 wbH = uma_refresh_detail::HashAndProbePageFastWb(bytes + align, len, wbNz);
                const UINT64 refH = ReferenceScalarHashAndProbePage(bytes + align, len, refNz);
                if (wcH != wbH || wcH != refH || wcNz != wbNz || wcNz != refNz) {
                    std::printf("FAIL: PHASE14 AVX2 HashAndProbePage mismatch align=%zu len=%zu\n", align, len);
                    return 1;
                }
            }
        }
        std::memset(bytes, 0, 4096u);
        bool zeroNz = true;
        const UINT64 zeroH = uma_refresh_detail::HashAndProbePage(bytes, 4096u, zeroNz);
        if (zeroNz) {
            std::puts("FAIL: PHASE14 AVX2 HashAndProbePage reported non-zero on all-zero 4 KiB page");
            return 1;
        }
        constexpr size_t kFlipOffs[] = {0u, 31u, 32u, 63u, 64u, 2048u, 4095u};
        for (size_t off : kFlipOffs) {
            bytes[off] = std::byte{0x5Au};
            bool flipNz = false;
            const UINT64 flipH = uma_refresh_detail::HashAndProbePage(bytes, 4096u, flipNz);
            if (!flipNz || flipH == zeroH) {
                std::printf("FAIL: PHASE14 AVX2 HashAndProbePage missed non-zero byte at offset %zu\n", off);
                return 1;
            }
            bytes[off] = std::byte{0};
        }
    }

    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        std::puts("SKIP: PHASE14 no D3D12 device");
        return 0;
    }

    // Part 2: SimpleTableCache same-list repeat skip, ForgetUmaListRefs invalidation,
    // and immunity to unrelated heap-epoch bumps.
    {
        using Bridge = pc_compat::ScarlettDescriptorBridge;
        const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (inc == sizeof(Bridge::CpuMirrorToken)) {
            std::array<Bridge::CpuMirrorToken, 4u> cpuTokens{};
            std::array<Bridge::CpuMirrorToken, 4u> extraCpuTokens{};
            std::array<Bridge::CpuMirrorToken, 8u> visTokens{};
            const UINT64 cpuBase = reinterpret_cast<UINT64>(cpuTokens.data());
            const UINT64 extraCpuBase = reinterpret_cast<UINT64>(extraCpuTokens.data());
            const UINT64 visBase = reinterpret_cast<UINT64>(visTokens.data());
            Bridge bridge(device.Get());
            bridge.SetCpuCopyMirrorEnabled(true);
            Bridge::HeapOptions cpuOpts{};
            cpuOpts.xboxCpu = {cpuBase, inc};
            cpuOpts.mirrorXboxCpu = true;
            D3D12_DESCRIPTOR_HEAP_DESC cpuHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u,
                D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
            std::unique_ptr<Bridge::Heap> cpuHeap;
            Bridge::HeapOptions visOpts{};
            visOpts.xboxCpu = {visBase, inc};
            visOpts.xboxGpu = {visBase, inc};
            visOpts.mirrorXboxCpu = true;
            D3D12_DESCRIPTOR_HEAP_DESC visHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8u,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
            std::unique_ptr<Bridge::Heap> visHeap;
            if (FAILED(bridge.CreateHeap(cpuHd, cpuOpts, cpuHeap)) || !cpuHeap ||
                FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap) {
                return 1;
            }

            void* srvMem = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!srvMem) return 1;
            struct SrvMemGuard { void* p; ~SrvMemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } smGuard{srvMem};
            static_cast<uint32_t*>(srvMem)[0] = 0x14011401u;

            D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            ComPtr<ID3D12Resource> srvBuf;
            if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(srvBuf.GetAddressOf())))) {
                return 1;
            }
            struct SrvBufCleanup {
                ID3D12Resource* r;
                ~SrvBufCleanup() { if (r) ForgetUmaRefreshedBuffer(r); }
            } sbClean{srvBuf.Get()};

            auto reg = pc_compat::ScarlettResourceAddressRegistry::Create();
            if (!reg) return 1;
            ComPtr<ID3D12Resource> srvProxy;
            if (FAILED(pc_compat::ScarlettResource::Wrap(
                    srvBuf.Get(), reinterpret_cast<UINT64>(srvMem), 4096ull, true,
                    IID_PPV_ARGS(srvProxy.GetAddressOf()), reg))) {
                return 1;
            }

            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srvDesc.Buffer.NumElements = 1024u;
            srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            if (FAILED(bridge.CreateShaderResourceView(srvBuf.Get(), &srvDesc, {static_cast<SIZE_T>(cpuBase)}))) {
                return 1;
            }
            bridge.CopyDescriptorsSimple(
                1u, {static_cast<SIZE_T>(visBase)}, {static_cast<SIZE_T>(cpuBase)},
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

            ComPtr<ID3D12CommandAllocator> tblAlloc;
            ComPtr<ID3D12GraphicsCommandList> tblList;
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(tblAlloc.GetAddressOf()))) ||
                FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, tblAlloc.Get(), nullptr, IID_PPV_ARGS(tblList.GetAddressOf())))) {
                return 1;
            }
            struct TblListCleanup {
                ID3D12GraphicsCommandList* k;
                ~TblListCleanup() { if (k) ForgetUmaListRefs(k); }
            } tlClean{tblList.Get()};

            UmaBufferRefreshContext tCtx{};
            tCtx.device = device.Get();
            tCtx.cmdList = tblList.Get();
            tCtx.listKey = tblList.Get();
            tCtx.listIdentity = 14001ull;
            tCtx.listGeneration = 1ull;
            tCtx.resourceRegistry = reg.get();
            tCtx.deferGpuCopyToPrologue = true;
            tCtx.deferSyncToSubmit = true;

            // Call 1 (miss): populates SimpleTableCache and records 1 deferred ref.
            const auto st0 = SnapshotUmaBufferRefreshStats();
            (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 4u);
            const auto st1 = SnapshotUmaBufferRefreshStats();
            if (st1.calls != st0.calls + 1ull) {
                std::puts("FAIL: PHASE14 Part 2 initial table scan did not record buffer ref");
                return 1;
            }

            // Call 2 (same list/gen): MUST hit same-list repeat skip (memo +1, calls +0).
            (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 4u);
            const auto st2 = SnapshotUmaBufferRefreshStats();
            if (st2.tableMemoHits != st1.tableMemoHits + 1ull || st2.calls != st1.calls) {
                std::printf("FAIL: PHASE14 Part 2 same-list skip failed (memo %llu->%llu calls %llu->%llu)\n",
                    static_cast<unsigned long long>(st1.tableMemoHits),
                    static_cast<unsigned long long>(st2.tableMemoHits),
                    static_cast<unsigned long long>(st1.calls),
                    static_cast<unsigned long long>(st2.calls));
                return 1;
            }

            // Unrelated CreateHeap bumps curMirrorVer.heaps: SimpleTableCache MUST stay hot!
            Bridge::HeapOptions extraOpts{};
            extraOpts.xboxCpu = {extraCpuBase, inc};
            extraOpts.mirrorXboxCpu = true;
            std::unique_ptr<Bridge::Heap> extraHeap;
            if (FAILED(bridge.CreateHeap(cpuHd, extraOpts, extraHeap)) || !extraHeap) {
                return 1;
            }
            (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 4u);
            const auto st3 = SnapshotUmaBufferRefreshStats();
            if (st3.tableMemoHits != st2.tableMemoHits + 1ull || st3.calls != st2.calls) {
                std::puts("FAIL: PHASE14 Part 2 unrelated CreateHeap evicted SimpleTableCache");
                return 1;
            }

            // ForgetUmaListRefs MUST invalidate same-list repeat skip so buffer is re-recorded!
            ForgetUmaListRefs(tCtx.listKey);
            (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 4u);
            const auto st4 = SnapshotUmaBufferRefreshStats();
            if (st4.tableMemoHits != st3.tableMemoHits + 1ull || st4.calls != st3.calls + 1ull) {
                std::printf("FAIL: PHASE14 Part 2 ForgetUmaListRefs did not re-record (memo %llu->%llu calls %llu->%llu)\n",
                    static_cast<unsigned long long>(st3.tableMemoHits),
                    static_cast<unsigned long long>(st4.tableMemoHits),
                    static_cast<unsigned long long>(st3.calls),
                    static_cast<unsigned long long>(st4.calls));
                return 1;
            }

            // New listGeneration MUST also re-record into the bucket while keeping table memo hit!
            tCtx.listGeneration = 2ull;
            (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 4u);
            const auto st5 = SnapshotUmaBufferRefreshStats();
            if (st5.tableMemoHits != st4.tableMemoHits + 1ull || st5.calls != st4.calls + 1ull) {
                std::puts("FAIL: PHASE14 Part 2 new listGeneration did not re-record");
                return 1;
            }
        }
    }

    // Part 3: SectionOrNoWw non-gap-merge on disjoint spans, RO-split VAD WB preservation,
    // and Mixed Hot/Cold O(1) armed-subset skip + cold shared_lock hit + VEH fault wakeup.
    {
        constexpr SIZE_T kBlocks = 16u;
        constexpr SIZE_T kBlockBytes = 65536u;
        constexpr SIZE_T kBufBytes = kBlocks * kBlockBytes; // 1 MiB (<= 4 MiB, > 64 KiB)
        constexpr SIZE_T kCandidateWindows = 4u;
        struct PrivMemGuard {
            void* reservation;
            UINT64 firstGuardedPage = 0ull;
            ~PrivMemGuard()
            {
                if (firstGuardedPage) {
                    pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(firstGuardedPage, kBufBytes);
                }
                if (reservation) VirtualFree(reservation, 0u, MEM_RELEASE);
            }
        } pmGuard{VirtualAlloc(nullptr, kCandidateWindows * kBufBytes, MEM_RESERVE, PAGE_READWRITE)};
        if (!pmGuard.reservation) return 1;
        auto& guardHistory = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        const auto reservedVa = reinterpret_cast<UINT64>(pmGuard.reservation);
        void* privMem = nullptr;
        // Windows can recycle VAs from earlier fault-injection fixtures. This
        // test requires all sixteen pages to start outside RO guard cooldown.
        for (SIZE_T i = 0u; i < kCandidateWindows; ++i) {
            const UINT64 candidate = reservedVa + i * kBufBytes;
            bool clean = true;
            for (SIZE_T b = 0u; b < kBlocks; ++b) {
                const auto state = guardHistory.QueryPageState(candidate + b * kBlockBytes);
                if (state.armed || state.faulted || state.backedOff || state.faultCooldownActive ||
                    state.faultCount || state.lastVehFaultEpoch) {
                    clean = false;
                    break;
                }
            }
            if (clean) {
                privMem = VirtualAlloc(reinterpret_cast<void*>(candidate), kBufBytes, MEM_COMMIT, PAGE_READWRITE);
                break;
            }
        }
        if (!privMem) {
            std::puts("FAIL: PHASE14 Part 3 could not allocate an isolated RO guard window");
            return 1;
        }
        const UINT64 privVa = reinterpret_cast<UINT64>(privMem);
        pmGuard.firstGuardedPage = privVa;

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12Fence> fence;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fenceEvt) return 1;
        struct EvtGuard { HANDLE h; ~EvtGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
            FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
            return 1;
        }

        D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_HEAP_PROPERTIES rbHp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kBufBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        D3D12_RESOURCE_DESC rbDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> bufA, bufSplitCheck, rbBuf;
        if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufA.GetAddressOf()))) ||
            FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufSplitCheck.GetAddressOf()))) ||
            FAILED(device->CreateCommittedResource(&rbHp, D3D12_HEAP_FLAG_NONE, &rbDesc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
            return 1;
        }
        struct BufCleanup {
            ID3D12Resource* a;
            ID3D12Resource* b;
            ID3D12GraphicsCommandList* k;
            ~BufCleanup()
            {
                if (k) ForgetUmaListRefs(k);
                if (a) ForgetUmaRefreshedBuffer(a);
                if (b) ForgetUmaRefreshedBuffer(b);
            }
        } bc{bufA.Get(), bufSplitCheck.Get(), list.Get()};

        UINT64 fenceVal = 0ull;
        auto submitReadFour = [&](UINT64 listId, HRESULT& outHr,
                                  uint32_t& outB0, uint32_t& outB7, uint32_t& outB10, uint32_t& outB15) -> bool {
            UmaBufferPrologueUpload prologue{};
            const UmaSubmittedListKey key{list.Get(), listId};
            outHr = PrepareTestUmaPrologueForLists(
                device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&key, 1u), prologue);
            if (FAILED(outHr)) return false;
            ID3D12CommandList* batch[2]{};
            UINT n = 0u;
            if (prologue.list) batch[n++] = prologue.list.Get();
            batch[n++] = list.Get();
            queue->ExecuteCommandLists(n, batch);
            FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
            ++fenceVal;
            if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
                FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
                WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
                return false;
            }
            prologue = {};
            void* mapped = nullptr;
            D3D12_RANGE rr{0u, 16u};
            if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return false;
            const auto* words = static_cast<const uint32_t*>(mapped);
            outB0 = words[0];
            outB7 = words[1];
            outB10 = words[2];
            outB15 = words[3];
            D3D12_RANGE wr{0u, 0u};
            rbBuf->Unmap(0u, &wr);
            return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
        };

        auto* words = static_cast<uint32_t*>(privMem);
        words[0u] = 0x14000001u;
        words[(7u * kBlockBytes) / 4u] = 0xDEAD0007u;
        words[(15u * kBlockBytes) / 4u] = 0x1400000Fu;

        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.cmdList = list.Get();
        ctx.listKey = list.Get();
        ctx.deferGpuCopyToPrologue = true;
        ctx.deferSyncToSubmit = true;

        auto recordCopies = [&]() {
            list->CopyBufferRegion(rbBuf.Get(), 0ull, bufA.Get(), 0ull, 4ull);
            list->CopyBufferRegion(rbBuf.Get(), 4ull, bufA.Get(), 7ull * kBlockBytes, 4ull);
            list->CopyBufferRegion(rbBuf.Get(), 8ull, bufA.Get(), 10ull * kBlockBytes, 4ull);
            list->CopyBufferRegion(rbBuf.Get(), 12ull, bufA.Get(), 15ull * kBlockBytes, 4ull);
        };

        // Submit 1: Two disjoint spans [0..4K) and [15*64K..15*64K+4K) on a 1 MiB SectionOrNoWw
        // buffer MUST NOT gap-merge block 7 (0xDEAD0007u remains unuploaded on GPU).
        HRESULT phr = E_FAIL;
        uint32_t b0 = 0u, b7 = 0u, b10 = 0u, b15 = 0u;
        ctx.listIdentity = 14101ull;
        ctx.listGeneration = 1ull;
        (void)RefreshUmaBufferRange(ctx, bufA.Get(), privVa, kBufBytes, 0ull, 4096ull);
        (void)RefreshUmaBufferRange(ctx, bufA.Get(), privVa, kBufBytes, 15ull * kBlockBytes, 4096ull);
        recordCopies();
        if (FAILED(list->Close()) || !submitReadFour(14101ull, phr, b0, b7, b10, b15) ||
            phr != S_OK || b0 != 0x14000001u || b7 != 0u || b15 != 0x1400000Fu) {
            std::printf("FAIL: PHASE14 Part 3A disjoint non-gap-merge mismatch (hr=0x%08lX b0=0x%08X b7=0x%08X b15=0x%08X)\n",
                static_cast<unsigned long>(phr), b0, b7, b15);
            return 1;
        }

        if (pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
            // Right now block 0 and block 15 are PAGE_READONLY while blocks 1..14 are PAGE_READWRITE
            // (a 3-segment RO-split VAD). Classifying bufSplitCheck over the exact same split VAD
            // MUST still detect normal Write-Back RAM (cpuPagesWriteCombined == false).
            ctx.listIdentity = 14102ull;
            ctx.listGeneration = 2ull;
            (void)RefreshUmaBufferRange(ctx, bufSplitCheck.Get(), privVa, kBufBytes, 0ull, 4096ull);
            UmaBufferPrologueUpload splitPrologue{};
            const UmaSubmittedListKey splitKey{list.Get(), 14102ull};
            const HRESULT splitHr = PrepareTestUmaPrologueForLists(
                device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&splitKey, 1u), splitPrologue);
            FinishUmaBufferPrologueUpload(splitPrologue, /*nativeExecuted=*/false);
            if (FAILED(splitHr)) {
                return 1;
            }
            splitPrologue = {};
            if (auto splitRec = uma_refresh_detail::FindBufferRecord(bufSplitCheck.Get())) {
                std::shared_lock<std::shared_mutex> sl(splitRec->syncMutex);
                if (splitRec->cpuPagesWriteCombined) {
                    std::puts("FAIL: PHASE14 Part 3B RO-split VAD falsely classified WB RAM as Write-Combined");
                    return 1;
                }
            } else {
                return 1;
            }
            // Discard the probe upload and keep the page guard on the CPU
            // span shared with bufA until the fixture ends.
            ForgetUmaBufferPrologueBuffer(bufSplitCheck.Get());

            // Submit 2: Sync whole 1 MiB on bufA -> arms all 16 blocks cleanly (roSummaryAllCleanArmed).
            ctx.listIdentity = 14103ull;
            ctx.listGeneration = 3ull;
            (void)RefreshUmaBufferRange(ctx, bufA.Get(), privVa, kBufBytes, 0ull, kBufBytes);
            recordCopies();
            if (FAILED(list->Close()) || !submitReadFour(14103ull, phr, b0, b7, b10, b15) ||
                b0 != 0x14000001u || b7 != 0xDEAD0007u || b15 != 0x1400000Fu) {
                std::puts("FAIL: PHASE14 Part 3B whole 1 MiB initial land mismatch");
                return 1;
            }

            // Fault ONLY block 0 (leaving blocks 1..15 RO-armed). Submit 3 builds roArmedSubsetValid
            // with roUnarmedBlocks == {0}.
            words[0u] = 0x14001111u;
            ctx.listIdentity = 14104ull;
            ctx.listGeneration = 4ull;
            (void)RefreshUmaBufferRange(ctx, bufA.Get(), privVa, kBufBytes, 0ull, kBufBytes);
            recordCopies();
            if (FAILED(list->Close()) || !submitReadFour(14104ull, phr, b0, b7, b10, b15) ||
                phr != S_OK || b0 != 0x14001111u) {
                std::puts("FAIL: PHASE14 Part 3B VEH fault on block 0 did not upload");
                return 1;
            }
            if (auto recA = uma_refresh_detail::FindBufferRecord(bufA.Get())) {
                std::shared_lock<std::shared_mutex> sl(recA->syncMutex);
                if (!recA->roArmedSubsetValid || recA->roUnarmedBlocks.size() != 1u ||
                    recA->roUnarmedBlocks[0] != 0u) {
                    std::printf("FAIL: PHASE14 Part 3B expected roArmedSubsetValid with hot={0} (valid=%u count=%zu)\n",
                        recA->roArmedSubsetValid ? 1u : 0u, recA->roUnarmedBlocks.size());
                    return 1;
                }
            }

            // Submit 4: Reference ONLY cold blocks [2..13] (zero hot blocks in range) ->
            // MUST hit O(1) shared_lock fast path via roArmedSubsetValid!
            const UINT64 shBefore = SnapshotUmaBufferRefreshStats().sharedLockHits;
            ctx.listIdentity = 14105ull;
            ctx.listGeneration = 5ull;
            (void)RefreshUmaBufferRange(ctx, bufA.Get(), privVa, kBufBytes, 2ull * kBlockBytes, 12ull * kBlockBytes);
            recordCopies();
            if (FAILED(list->Close()) || !submitReadFour(14105ull, phr, b0, b7, b10, b15) ||
                phr != S_FALSE || SnapshotUmaBufferRefreshStats().sharedLockHits <= shBefore) {
                std::puts("FAIL: PHASE14 Part 3B cold sub-range on mixed hot/cold buffer missed shared_lock fast path");
                return 1;
            }

            // Submit 5: Modify hot block 0 again (no new VEH fault) and sync whole 1 MiB ->
            // O(1) armed-subset jump skips all 15 cold blocks, uploads block 0, preserves subset!
            words[0u] = 0x14002222u;
            const UINT64 roSkipBefore = SnapshotUmaBufferRefreshStats().roGuardCleanSkips;
            ctx.listIdentity = 14106ull;
            ctx.listGeneration = 6ull;
            (void)RefreshUmaBufferRange(ctx, bufA.Get(), privVa, kBufBytes, 0ull, kBufBytes);
            recordCopies();
            if (FAILED(list->Close()) || !submitReadFour(14106ull, phr, b0, b7, b10, b15) ||
                phr != S_OK || b0 != 0x14002222u ||
                SnapshotUmaBufferRefreshStats().roGuardCleanSkips < roSkipBefore + 15ull) {
                std::puts("FAIL: PHASE14 Part 3B O(1) armed-subset skip did not skip cold blocks or upload hot block");
                return 1;
            }

            // Submit 6: Now fault cold armed block 10 -> MUST invalidate armed-subset skip and upload block 10!
            words[(10u * kBlockBytes) / 4u] = 0x14009999u;
            ctx.listIdentity = 14107ull;
            ctx.listGeneration = 7ull;
            (void)RefreshUmaBufferRange(ctx, bufA.Get(), privVa, kBufBytes, 0ull, kBufBytes);
            recordCopies();
            if (FAILED(list->Close()) || !submitReadFour(14107ull, phr, b0, b7, b10, b15) ||
                phr != S_OK || b0 != 0x14002222u || b10 != 0x14009999u || b15 != 0x1400000Fu) {
                std::printf("FAIL: PHASE14 Part 3B cold armed block 10 VEH fault missed (hr=0x%08lX b10=0x%08X)\n",
                    static_cast<unsigned long>(phr), b10);
                return 1;
            }
        }
    }

    std::puts("PASS: PHASE14 AVX2 WC hash, SimpleTableCache same-list skip, non-gap-merge, RO-split WB, and mixed hot/cold O(1) armed-subset skip verified");
    return 0;
}

static int TestPhase16MirrorCbvIndexAndRoGuard()
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;
    using Bridge = ScarlettDescriptorBridge;

    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto create = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        std::puts("PHASE16 SKIP: native D3D12 device unavailable");
        return 0;
    }
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (inc != sizeof(Bridge::CpuMirrorToken)) {
        std::puts("PHASE16 SKIP: incompatible descriptor increment");
        return 0;
    }

    // 8 x 64 KiB = 16,384 title slots -> DirectVisibleCount() == 8,192 (4 full 64 KiB RO blocks).
    constexpr size_t kMirrorPages = 8u;
    constexpr size_t kMirrorBytes = kMirrorPages * 65536u;
    constexpr UINT kVisSlots = static_cast<UINT>(kMirrorBytes / sizeof(Bridge::CpuMirrorToken)); // 16384
    auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    struct PrivMirrorAlloc {
        uint8_t* ptr = nullptr;
        ~PrivMirrorAlloc() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
    } visMem;
    for (uintptr_t va = 0x1e60000000ull; va < 0x1ef0000000ull && !visMem.ptr; va += 0x1000000ull) {
        bool virgin = true;
        for (size_t i = 0u; i < kMirrorPages; ++i) {
            const auto st = roGuard.QueryPageState(static_cast<uint64_t>(va) + i * 65536ull);
            if (st.armed || st.backedOff || st.faultCooldownActive || st.faultCount != 0u) {
                virgin = false;
                break;
            }
        }
        if (!virgin) continue;
        visMem.ptr = static_cast<uint8_t*>(VirtualAlloc(
            reinterpret_cast<void*>(va), kMirrorBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    if (!visMem.ptr) {
        visMem.ptr = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, kMirrorBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    if (!visMem.ptr) {
        std::puts("FAIL: PHASE16 VirtualAlloc failed");
        return 1;
    }
    const UINT64 visBase = reinterpret_cast<UINT64>(visMem.ptr);

    std::array<Bridge::CpuMirrorToken, 8u> cpuTokens{};
    const UINT64 cpuBase = reinterpret_cast<UINT64>(cpuTokens.data());

    auto srvBacking = ScarlettSrvBackingResolver::Create(device.Get(), nullptr);
    if (!srvBacking) {
        std::puts("FAIL: PHASE16 ScarlettSrvBackingResolver::Create failed");
        return 1;
    }
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetCbvRestageCallback(
        [](void* ctx, UINT64 addr, UINT bytes, D3D12_CONSTANT_BUFFER_VIEW_DESC& out, Bridge::CbvSnapshotPtr& owner) noexcept {
            return static_cast<ScarlettSrvBackingResolver*>(ctx)->StageConstantBufferView(addr, bytes, out, owner);
        },
        srvBacking.get());

    Bridge::HeapOptions visOpts{};
    visOpts.xboxCpu = {visBase, inc};
    visOpts.xboxGpu = {visBase, inc};
    visOpts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC visHd{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kVisSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> visHeap;
    if (FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap) {
        std::puts("FAIL: PHASE16 visible mirror heap creation failed");
        return 1;
    }
    Bridge::HeapOptions cpuOpts{};
    cpuOpts.xboxCpu = {cpuBase, inc};
    cpuOpts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC cpuHd{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, static_cast<UINT>(cpuTokens.size()),
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    std::unique_ptr<Bridge::Heap> cpuHeap;
    if (FAILED(bridge.CreateHeap(cpuHd, cpuOpts, cpuHeap)) || !cpuHeap) {
        std::puts("FAIL: PHASE16 cpu staging heap creation failed");
        return 1;
    }

    ComPtr<ID3D12Resource> dummyBuf;
    {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 4096u;
        bd.Height = 1u;
        bd.DepthOrArraySize = 1u;
        bd.MipLevels = 1u;
        bd.SampleDesc.Count = 1u;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&dummyBuf)))) {
            std::puts("FAIL: PHASE16 dummy buffer creation failed");
            return 1;
        }
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Buffer.FirstElement = 0u;
    srvDesc.Buffer.NumElements = 64u;
    srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

    // 1. Populate all 512 stripes with non-CBV SRVs plus 3 direct title CBVs
    //    (slots 0 & 512 in stripe 0, slot 1025 in stripe 1) + 1 SRV in block 2 (slot 4096).
    for (UINT i = 0u; i < 512u; ++i) {
        const UINT s = 10u + i;
        if (s == 512u) continue;
        if (FAILED(bridge.CreateShaderResourceView(
                dummyBuf.Get(), &srvDesc, {static_cast<SIZE_T>(visBase + UINT64{s} * inc)}))) {
            std::puts("FAIL: PHASE16 SRV population failed");
            return 1;
        }
    }
    if (FAILED(bridge.CreateShaderResourceView(
            dummyBuf.Get(), &srvDesc, {static_cast<SIZE_T>(visBase + UINT64{4096u} * inc)}))) {
        std::puts("FAIL: PHASE16 block-2 SRV creation failed");
        return 1;
    }

    alignas(256) std::array<uint32_t, 64u> cbvData[3]{};
    cbvData[0][0] = 0x16000001u;
    cbvData[1][0] = 0x16000002u;
    cbvData[2][0] = 0x16000003u;
    const UINT cbvSlots[3]{0u, 512u, 1025u};
    for (int i = 0; i < 3; ++i) {
        D3D12_CONSTANT_BUFFER_VIEW_DESC staged{};
        Bridge::CbvSnapshotPtr snap;
        const UINT64 titleAddr = reinterpret_cast<UINT64>(cbvData[i].data());
        if (FAILED(srvBacking->StageConstantBufferView(titleAddr, 256u, staged, snap)) || !snap ||
            FAILED(bridge.CreateConstantBufferView(
                &staged, {static_cast<SIZE_T>(visBase + UINT64{cbvSlots[i]} * inc)},
                titleAddr, 256u, snap))) {
            std::puts("FAIL: PHASE16 title CBV creation failed");
            return 1;
        }
    }
    if (visHeap->DirectTitleCbvCount() != 3u ||
        visHeap->StripeTitleCbvCount(0u) != 2u ||
        visHeap->StripeTitleCbvCount(1025u) != 1u) {
        std::printf("FAIL: PHASE16 titleCbvSlots count mismatch total=%u s0=%zu s1=%zu\n",
            visHeap->DirectTitleCbvCount(),
            visHeap->StripeTitleCbvCount(0u),
            visHeap->StripeTitleCbvCount(1025u));
        return 1;
    }

    // Initial clean sync establishes rolling hashes; then mutate cbvData[0] and cbvData[2].
    (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, true);
    if (bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, true) != 0u) {
        std::puts("FAIL: PHASE16 expected 0 synced on clean CBV submit");
        return 1;
    }
    cbvData[0][0] = 0x16000101u;
    cbvData[2][0] = 0x16000303u;
    const UINT refreshedTwo = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, true);
    if (refreshedTwo != 2u) {
        std::printf("FAIL: PHASE16 expected 2 refreshed title CBVs, got %u\n", refreshedTwo);
        return 1;
    }
    if (bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, true) != 0u) {
        std::puts("FAIL: PHASE16 expected 0 refreshed on unchanged CBVs");
        return 1;
    }

    // Replace slot 512 (stripe 0) with SRV, and erase slot 1025 (stripe 1) via NULL CBV.
    if (FAILED(bridge.CreateShaderResourceView(
            dummyBuf.Get(), &srvDesc, {static_cast<SIZE_T>(visBase + UINT64{512u} * inc)})) ||
        FAILED(bridge.CreateConstantBufferView(
            nullptr, {static_cast<SIZE_T>(visBase + UINT64{1025u} * inc)}))) {
        std::puts("FAIL: PHASE16 CBV replace/erase failed");
        return 1;
    }
    if (visHeap->DirectTitleCbvCount() != 1u ||
        visHeap->StripeTitleCbvCount(0u) != 1u ||
        visHeap->StripeFirstTitleCbvSlot(0u) != 0u ||
        visHeap->StripeTitleCbvCount(1025u) != 0u) {
        std::printf("FAIL: PHASE16 titleCbvSlots after replace/erase total=%u s0=%zu s1=%zu\n",
            visHeap->DirectTitleCbvCount(),
            visHeap->StripeTitleCbvCount(0u),
            visHeap->StripeTitleCbvCount(1025u));
        return 1;
    }
    // Sync the replace/erase descriptor changes first, then mutate all 3 CBV buffers:
    // ONLY surviving slot 0 must refresh!
    (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, true);
    cbvData[0][0] = 0x16000201u;
    cbvData[1][0] = 0x16000202u;
    cbvData[2][0] = 0x16000203u;
    const UINT refreshedOne = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, true);
    if (refreshedOne != 1u) {
        std::printf("FAIL: PHASE16 expected 1 refreshed surviving title CBV, got %u\n", refreshedOne);
        return 1;
    }

    // Replacing a token while the old buffer changes must refresh the replacement's
    // backing on later submits. The content refresh precedes the raw mirror scan.
    D3D12_CONSTANT_BUFFER_VIEW_DESC replacement{};
    Bridge::CbvSnapshotPtr replacementSnapshot;
    const UINT64 replacementAddr = reinterpret_cast<UINT64>(cbvData[1].data());
    if (FAILED(srvBacking->StageConstantBufferView(replacementAddr, 256u, replacement, replacementSnapshot)) ||
        !replacementSnapshot || FAILED(bridge.CreateConstantBufferView(
            &replacement, {static_cast<SIZE_T>(cpuBase)}, replacementAddr, 256u, replacementSnapshot))) {
        std::puts("FAIL: PHASE16 replacement CBV creation failed");
        return 1;
    }
    cbvData[0][0] = 0x16000301u;
    std::memcpy(visMem.ptr, &cpuTokens[0], sizeof(Bridge::CpuMirrorToken));
    (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, true);
    cbvData[1][0] = 0x16000302u;
    if (bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, true) != 1u) {
        std::puts("FAIL: PHASE16 CBV content refresh hid a raw token replacement");
        return 1;
    }

    // 2. End-to-end SyncPlacedMirroredHeaps hybrid RO-guard arm, raw memcpy VEH write,
    //    StoreLastSyncedTokenSig(slot, 0) cold invalidation, and Heap::~Heap() disarm.
    if (ScarlettReadOnlyPageGuard::IsEnabled() && visHeap->MirrorRangeValidated()) {
        for (int s = 0; s < 3; ++s) {
            (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, true);
        }
        // Block 0 was faulted during Part 1's CBV replace/erase (entering 300ms fault cooldown),
        // while cold direct-visible blocks 1..3 (slots 2048..8191) must all be armed PAGE_READONLY.
        if (visHeap->MirrorRoArmedCount() < 3u) {
            std::printf("FAIL: PHASE16 expected >= 3 armed mirror RO blocks (blocks 1..3), got %llu\n",
                static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()));
            return 1;
        }
        for (size_t i = 1u; i < 4u; ++i) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(visMem.ptr + i * 65536u, &mbi, sizeof(mbi)) == 0u ||
                (mbi.Protect & 0xFFu) != PAGE_READONLY) {
                std::printf("FAIL: PHASE16 mirror page %zu not PAGE_READONLY\n", i);
                return 1;
            }
        }
        // Raw memcpy of a CPU-staged SRV token into armed block 3 (slot 6144) triggers VEH cleanly.
        if (FAILED(bridge.CreateShaderResourceView(
                dummyBuf.Get(), &srvDesc, {static_cast<SIZE_T>(cpuBase)}))) {
            std::puts("FAIL: PHASE16 CPU staging SRV creation failed");
            return 1;
        }
        std::memcpy(visMem.ptr + SIZE_T{6144u} * sizeof(Bridge::CpuMirrorToken),
                    &cpuTokens[0], sizeof(Bridge::CpuMirrorToken));
        const UINT syncedRaw = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, true);
        if (syncedRaw < 1u) {
            std::printf("FAIL: PHASE16 raw memcpy into armed block 3 missed by SyncPlacedMirroredHeaps (%u)\n", syncedRaw);
            return 1;
        }
        // Force-dirty invalidation on cold armed block 2 (slot 4096) without VEH fault.
        visHeap->ClearLastSyncedTokenSig(4096u);
        const UINT syncedForceDirty = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, true);
        if (syncedForceDirty < 1u) {
            std::printf("FAIL: PHASE16 StoreLastSyncedTokenSig(4096,0) on armed block 2 missed (%u)\n", syncedForceDirty);
            return 1;
        }
        // Heap::~Heap() must disarm all 4 guarded pages back to PAGE_READWRITE before VirtualFree.
        visHeap.reset();
        for (size_t i = 0u; i < kMirrorPages; ++i) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(visMem.ptr + i * 65536u, &mbi, sizeof(mbi)) == 0u ||
                (mbi.Protect & 0xFFu) != PAGE_READWRITE ||
                roGuard.QueryPageState(visBase + i * 65536ull).armed) {
                std::printf("FAIL: PHASE16 Heap::~Heap() left mirror page %zu armed/RO\n", i);
                return 1;
            }
        }
    }

    std::puts("PASS: PHASE16 O(CBVs) RefreshDirectTitleCbvsLocked tracking and end-to-end SyncPlacedMirroredHeaps RO-guard verified");
    return 0;
}

static int TestMirroredHeapWriteWatchRecovery()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    struct WatchFixture {
        enum class Step { Normal, FailAfterReset, ProtectAfterReset, PauseAfterReset };
        std::atomic<Step> step{Step::Normal};
        std::atomic<bool> notifyHas{false};
        DWORD originalProtection = 0u;
        HANDLE resetDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE resume = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE secondEntered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE secondDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);

        static WatchFixture*& Active() { static WatchFixture* fixture = nullptr; return fixture; }
        ~WatchFixture() {
            Active() = nullptr;
            for (HANDLE event : {resetDone, resume, secondEntered, secondDone}) {
                if (event) CloseHandle(event);
            }
        }
        static BOOL WINAPI Has(LPCVOID base, SIZE_T size) {
            auto& f = *Active();
            if (f.notifyHas.exchange(false)) SetEvent(f.secondEntered);
            ULONG_PTR count = 1u;
            PVOID page = nullptr;
            DWORD granularity = 0u;
            return GetWriteWatch(0u, const_cast<PVOID>(base), (std::min)(size, SIZE_T{4096u}),
                                 &page, &count, &granularity) == 0u;
        }
        static BOOL WINAPI Query(PVOID base, SIZE_T bytes, PVOID* pages, ULONG_PTR* count,
                                 LPDWORD granularity, BOOL reset) {
            auto& f = *Active();
            if (GetWriteWatch(reset ? WRITE_WATCH_FLAG_RESET : 0u, base, bytes,
                              pages, count, granularity) != 0u) return FALSE;
            if (!reset || *count == 0u) return TRUE;
            switch (f.step.exchange(Step::Normal)) {
            case Step::FailAfterReset:
                return FALSE;
            case Step::ProtectAfterReset:
                return VirtualProtect(base, 4096u, PAGE_NOACCESS, &f.originalProtection);
            case Step::PauseAfterReset:
                SetEvent(f.resetDone);
                return WaitForSingleObject(f.resume, 5000u) == WAIT_OBJECT_0;
            case Step::Normal:
                return TRUE;
            }
            return FALSE;
        }
    };

    const HMODULE d3d = LoadLibraryW(L"d3d12.dll");
    const auto create = d3d ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        std::puts("SKIP: mirrored heap WriteWatch requires a D3D12 device");
        return 0;
    }
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                  D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 65536u, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(buffer.GetAddressOf())))) return 1;

    const auto run = [&](D3D12_DESCRIPTOR_HEAP_TYPE type) {
        const bool sampler = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        const auto fail = [&](const char* check) {
            std::printf("FAIL: WriteWatch %s heap %s\n", sampler ? "sampler" : "view", check);
            return false;
        };
        const UINT stride = device->GetDescriptorHandleIncrementSize(type);
        const size_t tokenBytes = sampler ? sizeof(Bridge::SamplerMirrorToken) : sizeof(Bridge::CpuMirrorToken);
        if (stride < tokenBytes || 4096u % stride != 0u || stride > 1024u) return fail("descriptor increment");
        auto freeMemory = [](void* p) noexcept { if (p) VirtualFree(p, 0u, MEM_RELEASE); };
        std::unique_ptr<void, decltype(freeMemory)> visibleMemory(
            VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE), freeMemory);
        if (!visibleMemory) return fail("watched allocation");
        auto* const visibleBytes = static_cast<uint8_t*>(visibleMemory.get());
        const auto visibleBase = reinterpret_cast<uintptr_t>(visibleBytes);
        alignas(64) std::array<uint8_t, 1024u> stagingToken{};
        const auto stagingBase = reinterpret_cast<uintptr_t>(stagingToken.data());
        Bridge bridge(device.Get());
        bridge.SetCpuCopyMirrorEnabled(true);
        Bridge::HeapOptions visibleOpts{}, stagingOpts{};
        visibleOpts.xboxCpu = visibleOpts.xboxGpu = {visibleBase, stride};
        stagingOpts.xboxCpu = {stagingBase, stride};
        visibleOpts.mirrorXboxCpu = stagingOpts.mirrorXboxCpu = true;
        const D3D12_DESCRIPTOR_HEAP_DESC visibleDesc{
            type, 4096u / stride, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        const D3D12_DESCRIPTOR_HEAP_DESC stagingDesc{type, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        std::unique_ptr<Bridge::Heap> visibleHeap, stagingHeap;
        if (FAILED(bridge.CreateHeap(visibleDesc, visibleOpts, visibleHeap)) ||
            FAILED(bridge.CreateHeap(stagingDesc, stagingOpts, stagingHeap))) return fail("creation");
        if (sampler) {
            D3D12_SAMPLER_DESC desc{};
            desc.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            desc.AddressU = desc.AddressV = desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            desc.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            desc.MaxLOD = D3D12_FLOAT32_MAX;
            if (FAILED(bridge.CreateSampler(&desc, {stagingBase}))) return fail("staging token");
        } else {
            D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
            desc.Format = DXGI_FORMAT_R32_TYPELESS;
            desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            desc.Buffer.NumElements = 16u;
            desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            if (FAILED(bridge.CreateShaderResourceView(buffer.Get(), &desc, {stagingBase}))) return fail("staging token");
        }
        WatchFixture f;
        if (!f.resetDone || !f.resume || !f.secondEntered || !f.secondDone) return fail("test events");
        WatchFixture::Active() = &f;
        const auto sync = [&] { return bridge.SyncPlacedMirroredHeaps(&WatchFixture::Query, &WatchFixture::Has); };
        const auto rawCopy = [&](UINT slot) {
            std::memcpy(visibleBytes + SIZE_T{slot} * stride, stagingToken.data(), tokenBytes);
        };
        const auto published = [&](UINT slot) {
            D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
            return SUCCEEDED(visibleHeap->ResolveGpu(visibleBase + SIZE_T{slot} * stride, 1u, gpu, true));
        };
        rawCopy(0u);
        f.step = WatchFixture::Step::FailAfterReset;
        if (sync() != 1u || f.step != WatchFixture::Step::Normal || !published(0u))
            return fail("did not publish in the same call after reset failure");

        // A real reset consumes the dirty bit, then the page becomes
        // temporarily unreadable. Restoring access does not write any bytes.
        rawCopy(1u);
        f.step = WatchFixture::Step::ProtectAfterReset;
        const UINT whileProtected = sync();
        DWORD ignored = 0u;
        if (f.originalProtection == 0u ||
            !VirtualProtect(visibleBytes, 4096u, f.originalProtection, &ignored) ||
            whileProtected != 0u || sync() != 1u || !published(1u))
            return fail("did not publish after restoring access without rewriting the token");
        if (sampler) return sync() == 0u || fail("clean recheck changed a slot");

        rawCopy(2u);
        f.step = WatchFixture::Step::PauseAfterReset;
        UINT firstSync = 0u;
        std::jthread first([&] { firstSync = sync(); });
        if (WaitForSingleObject(f.resetDone, 5000u) != WAIT_OBJECT_0) {
            SetEvent(f.resume);
            return fail("did not pause after the first reset");
        }
        f.notifyHas = true;
        std::jthread second([&] { (void)sync(); SetEvent(f.secondDone); });
        const DWORD entered = WaitForSingleObject(f.secondEntered, 5000u);
        const DWORD beforeRelease = WaitForSingleObject(f.secondDone, 200u);
        SetEvent(f.resume);
        first.join();
        second.join();
        if (entered != WAIT_OBJECT_0 || beforeRelease != WAIT_TIMEOUT ||
            firstSync != 1u || !published(2u) || sync() != 0u)
            return fail("did not serialize overlapping submissions");
        return true;
    };
    if (!run(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) ||
        !run(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
        std::puts("FAIL: mirrored heap WriteWatch recovery or reset/publication order");
        return 1;
    }
    std::puts("PASS: mirrored heap WriteWatch recovery and serialized dirty publication");
    return 0;
}

struct DeferredMirrorTestDecoder {
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    ID3D12Resource* buffer = nullptr;
    UINT deferredProbes = 0u;

    void Attach(Bridge& bridge) noexcept
    {
        bridge.SetPendingRawMaterializeCallback(
            [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
               Bridge::PendingRawMaterializeResult& out) noexcept {
                auto& decoder = *static_cast<DeferredMirrorTestDecoder*>(context);
                D3D12_RESOURCE_DESC resource{};
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                if (req.isUav || req.resLen != sizeof(resource) || req.viewLen < sizeof(srv)) return false;
                std::memcpy(&resource, req.resBytes, sizeof(resource));
                std::memcpy(&srv, req.viewBytes, sizeof(srv));
                if (srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER && decoder.buffer) {
                    out.resource = decoder.buffer;
                    out.resourceIsNativeUnwrapped = true;
                    out.srvDesc = srv;
                } else if (srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
                    out.isDeferredUmaTex = true;
                    auto& tex = out.deferredUmaTex;
                    tex.titleAddr = reinterpret_cast<UINT64>(context);
                    tex.backingBytes = 65536ull;
                    tex.scarlettDesc = resource;
                    tex.createFmt = tex.viewFmt = srv.Format;
                    tex.expectedDim = resource.Dimension;
                    tex.viewDim = srv.ViewDimension;
                    tex.width = static_cast<UINT>(resource.Width);
                    tex.height = resource.Height;
                } else {
                    return false;
                }
                out.ok = true;
                return true;
            }, this);
        bridge.SetDeferredUmaTexMaterializeCallback(
            [](void* context, const Bridge::DeferredUmaTexMirrorDesc&, bool,
               Microsoft::WRL::ComPtr<ID3D12Resource>&, D3D12_SHADER_RESOURCE_VIEW_DESC&) noexcept {
                ++static_cast<DeferredMirrorTestDecoder*>(context)->deferredProbes;
                return S_FALSE; // The texture remains unavailable until streaming completes.
            }, this);
    }

    static HRESULT StageTexture(Bridge& bridge, SIZE_T slot) noexcept
    {
        const D3D12_RESOURCE_DESC resource{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, 64u, 64u, 1u, 1u,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = resource.Format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1u;
        return bridge.StagePendingRawWrite(slot, false, &resource, static_cast<uint8_t>(sizeof(resource)),
            &srv, static_cast<uint8_t>(sizeof(srv)));
    }

    static BOOL WINAPI HasWatch(LPCVOID base, SIZE_T bytes) noexcept
    {
        ULONG_PTR count = 1u;
        PVOID page = nullptr;
        DWORD granularity = 0u;
        return GetWriteWatch(0u, const_cast<PVOID>(base), (std::min)(bytes, SIZE_T{4096u}),
                             &page, &count, &granularity) == 0u;
    }

    static BOOL WINAPI QueryWatch(PVOID base, SIZE_T bytes, PVOID* pages, ULONG_PTR* count,
                                  LPDWORD granularity, BOOL reset) noexcept
    {
        return GetWriteWatch(reset ? WRITE_WATCH_FLAG_RESET : 0u, base, bytes, pages, count, granularity) == 0u;
    }
};

// Dispatch against the actual visible descriptor handles while their owners are alive.
static bool ReadMirroredRawSrvWords(ID3D12Device* device, ID3D12DescriptorHeap* visible,
    std::span<const D3D12_GPU_DESCRIPTOR_HANDLE> handles, std::span<UINT32> values)
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::translated_detail::CreateDefaultBuffer;
    using pc_compat::translated_detail::MakeTransitionBarrier;

    if (handles.empty() || handles.size() != values.size()) return false;
    const UINT64 bufferBytes = handles.size() * D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
    const D3D12_HEAP_PROPERTIES props{
        D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, bufferBytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> output, readback;
    if (FAILED(CreateDefaultBuffer(device, bufferBytes, true, output)) ||
        FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)))) return false;

    static constexpr char shader[] =
        "ByteAddressBuffer source : register(t0); RWByteAddressBuffer output : register(u0);"
        "[numthreads(1,1,1)] void main() { output.Store(0, source.Load(0)); }";
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 0u, 0u};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1u, &range};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{2u, params, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    std::vector<uint8_t> bytecode;
    ComPtr<ID3D12RootSignature> root;
    if (!CompileOracleCs50(shader, bytecode) || !SerializeOracleRootSignature(device, rootDesc, root)) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))) ||
        FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(),
            IID_PPV_ARGS(&list))) || FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return false;
    auto barrier = MakeTransitionBarrier(output.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(1u, &barrier);
    ID3D12DescriptorHeap* const heaps[]{visible};
    list->SetDescriptorHeaps(1u, heaps);
    list->SetComputeRootSignature(root.Get());
    for (size_t i = 0u; i < handles.size(); ++i) {
        list->SetComputeRootDescriptorTable(0u, handles[i]);
        list->SetComputeRootUnorderedAccessView(1u,
            output->GetGPUVirtualAddress() + i * D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
        list->Dispatch(1u, 1u, 1u);
    }
    barrier = MakeTransitionBarrier(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1u, &barrier);
    list->CopyBufferRegion(readback.Get(), 0u, output.Get(), 0u, bufferBytes);
    if (FAILED(list->Close())) return false;
    HANDLE completed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!completed) return false;
    ID3D12CommandList* const lists[]{list.Get()};
    queue->ExecuteCommandLists(1u, lists);
    const bool done = SUCCEEDED(queue->Signal(fence.Get(), 1ull)) &&
        SUCCEEDED(fence->SetEventOnCompletion(1ull, completed)) && WaitForSingleObject(completed, 5000u) == WAIT_OBJECT_0;
    CloseHandle(completed);
    void* mapped = nullptr;
    const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(bufferBytes)}, noRead{};
    if (!done || FAILED(readback->Map(0u, &readRange, &mapped)) || !mapped) return false;
    for (size_t i = 0u; i < handles.size(); ++i) {
        std::memcpy(&values[i], static_cast<const std::byte*>(mapped) + i * D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT,
            sizeof(values[i]));
    }
    readback->Unmap(0u, &noRead);
    return true;
}

static constexpr UINT kMirrorRawSourceBytes = 32u;

static bool CreateMirrorRawSource(ID3D12Device* device, UINT32 pattern, Microsoft::WRL::ComPtr<ID3D12Resource>& source)
{
    const D3D12_HEAP_PROPERTIES props{
        D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, kMirrorRawSourceBytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&source)))) return false;
    void* mapped = nullptr;
    const D3D12_RANGE noRead{}, dataWritten{0u, sizeof(pattern)};
    if (FAILED(source->Map(0u, &noRead, &mapped)) || !mapped) return false;
    std::memcpy(mapped, &pattern, sizeof(pattern));
    source->Unmap(0u, &dataWritten);
    return true;
}

static int TestDeferredMirrorRawReplacement()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;

    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> source;
    constexpr UINT32 pattern = 0xA74CF2D5u;
    if (!CreateOracleD3D12Device(device) || !CreateMirrorRawSource(device.Get(), pattern, source)) return 2;

    auto freeMemory = [](void* p) noexcept { if (p) VirtualFree(p, 0u, MEM_RELEASE); };
    constexpr UINT mirrorBytes = 4096u;
    std::unique_ptr<void, decltype(freeMemory)> memory(
        VirtualAlloc(nullptr, mirrorBytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE), freeMemory);
    if (!memory) return 2;
    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (increment != sizeof(Bridge::CpuMirrorToken)) return 2;
    auto* const tokens = static_cast<Bridge::CpuMirrorToken*>(memory.get());
    const SIZE_T base = reinterpret_cast<SIZE_T>(tokens);
    DeferredMirrorTestDecoder decoder{source.Get()};
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    decoder.Attach(bridge);
    Bridge::HeapOptions opts{};
    opts.xboxCpu = opts.xboxGpu = {base, increment};
    opts.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, mirrorBytes / increment,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (FAILED(bridge.CreateHeap(heapDesc, opts, heap)) || !heap || heap->DirectVisibleCount() < 2u ||
        FAILED(decoder.StageTexture(bridge, base)) || FAILED(decoder.StageTexture(bridge, base + increment))) return 2;
    const auto sync = [&](bool watch) {
        return bridge.SyncPlacedMirroredHeaps(watch ? &DeferredMirrorTestDecoder::QueryWatch : nullptr,
            watch ? &DeferredMirrorTestDecoder::HasWatch : nullptr, heapDesc.NumDescriptors,
            /*allowDeferredUmaTex=*/false);
    };
    const Bridge::CpuMirrorToken repeatedTexture = tokens[0];
    (void)sync(true);
    const UINT initialProbes = decoder.deferredProbes;
    // Recopy the existing token through a real watched store before testing
    // replacement, so the same-token path cannot pass by seeing a clean page.
    std::memcpy(&tokens[0], &repeatedTexture, sizeof(repeatedTexture));
    PVOID dirtyPage = nullptr;
    ULONG_PTR dirtyCount = 1u;
    DWORD granularity = 0u;
    if (initialProbes == 0u || !bridge.HasAnyShaderVisibleDeferredTexPending() ||
        GetWriteWatch(0u, tokens, mirrorBytes, &dirtyPage, &dirtyCount, &granularity) != 0u ||
        dirtyCount != 1u || dirtyPage != tokens ||
        sync(true) != 0u || decoder.deferredProbes != initialProbes) {
        std::puts("FAIL: deferred mirror replacement fixture did not keep both placeholders queued");
        return 1;
    }

    const auto srcDesc = source->GetDesc();
    D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    raw.Buffer = {0u, kMirrorRawSourceBytes / sizeof(UINT32), 0u, D3D12_BUFFER_SRV_FLAG_RAW};
    Bridge::CpuMirrorToken replacement{};
    if (FAILED(bridge.StagePendingRawWrite(reinterpret_cast<SIZE_T>(&replacement), false, &srcDesc,
            static_cast<uint8_t>(sizeof(srcDesc)), &raw, static_cast<uint8_t>(sizeof(raw)))) ||
        !Bridge::IsPendingRawToken(replacement)) return 2;
    // The title writes descriptor bytes directly. The old deferred bit is still set on both destinations.
    std::memcpy(&tokens[0], &replacement, sizeof(replacement));
    if (sync(true) != 1u || bridge.GetCpuMirrorStats().writeWatchActive != 1u) {
        std::puts("FAIL: WriteWatch missed a raw token replacing a queued placeholder");
        return 1;
    }
    std::memcpy(&tokens[1], &replacement, sizeof(replacement));
    if (sync(false) != 1u || bridge.GetCpuMirrorStats().writeWatchActive != 0u ||
        sync(false) != 0u || bridge.HasAnyShaderVisibleDeferredTexPending()) {
        std::puts("FAIL: fallback scan missed or republished a raw token replacing a queued placeholder");
        return 1;
    }

    ID3D12DescriptorHeap* const visible = heap->NativeVisibleHeap();
    const auto start = visible->GetGPUDescriptorHandleForHeapStart();
    const std::array<D3D12_GPU_DESCRIPTOR_HANDLE, 2u> handles{start, D3D12_GPU_DESCRIPTOR_HANDLE{start.ptr + increment}};
    std::array<UINT32, handles.size()> values{};
    if (!ReadMirroredRawSrvWords(device.Get(), visible, handles, values)) return 2;
    if (values != std::array{pattern, pattern}) {
        std::puts("FAIL: raw copy replacement GPU readback differs between WriteWatch and fallback");
        return 1;
    }
    std::puts("PASS: queued deferred placeholder replacements publish the same GPU descriptor with or without WriteWatch");
    return 0;
}

static int TestPendingRawActiveLeaseEviction()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr UINT32 originalWord = 0x53A071C9u;
    constexpr UINT32 replacementWord = 0x964BE125u;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> original, replacement, unrelated;
    if (!CreateOracleD3D12Device(device) ||
        !CreateMirrorRawSource(device.Get(), originalWord, original) ||
        !CreateMirrorRawSource(device.Get(), replacementWord, replacement) ||
        !CreateMirrorRawSource(device.Get(), 0u, unrelated)) return 2;

    constexpr UINT logicalSlots = 128u, viewLimit = 63u, tableSlot = 80u;
    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (increment != sizeof(Bridge::CpuMirrorToken)) return 2;
    std::array<Bridge::CpuMirrorToken, logicalSlots> tokens{};
    const SIZE_T base = reinterpret_cast<SIZE_T>(tokens.data());
    const SIZE_T table = base + SIZE_T{tableSlot} * increment;
    DeferredMirrorTestDecoder decoder{original.Get()};
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(viewLimit, 0u);
    decoder.Attach(bridge);
    Bridge::HeapOptions opts{};
    opts.xboxCpu = opts.xboxGpu = {base, increment};
    opts.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, logicalSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (FAILED(bridge.CreateHeap(heapDesc, opts, heap)) || !heap || tableSlot < heap->DirectVisibleCount()) return 2;

    const auto resourceDesc = original->GetDesc();
    D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    raw.Buffer = {0u, kMirrorRawSourceBytes / sizeof(UINT32), 0u, D3D12_BUFFER_SRV_FLAG_RAW};
    // The staging callback consumes the desktop-shaped prefix. The production VA guard reads the title VA at 0x28.
    constexpr UINT64 titleVa = 0x65A4000000ull;
    constexpr size_t titleVaOffset = 0x28u;
    static_assert(sizeof(raw) <= titleVaOffset);
    std::array<uint8_t, titleVaOffset + sizeof(titleVa)> viewBytes{};
    std::memcpy(viewBytes.data(), &raw, sizeof(raw));
    std::memcpy(viewBytes.data() + titleVaOffset, &titleVa, sizeof(titleVa));
    if (FAILED(bridge.StagePendingRawWrite(table, false, &resourceDesc,
            static_cast<uint8_t>(sizeof(resourceDesc)), viewBytes.data(), static_cast<uint8_t>(viewBytes.size()))) ||
        !Bridge::IsPendingRawToken(tokens[tableSlot]) ||
        FAILED(bridge.CreateShaderResourceView(unrelated.Get(), &raw, {base}, true))) return 2;

    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, 4u> handles{};
    std::array<ComPtr<Bridge::DynamicTableLease>, handles.size()> leases{};
    const auto resolve = [&](size_t step) {
        return SUCCEEDED(bridge.ResolveGpuTableForTranslated(table, 1u, handles[step], nullptr, nullptr, nullptr,
                   &leases[step], true)) && leases[step] && handles[step].ptr != 0ull &&
            leases[step]->Count() == 1u && !leases[step]->HasUnresolvedSlot();
    };
    if (!resolve(0u)) {
        std::puts("FAIL: pending raw eviction fixture did not publish the initial lease");
        return 1;
    }
    const auto beforeForget = bridge.SnapshotMirrorEpochs();
    const auto beforeShare = bridge.GetCpuMirrorStats();
    bridge.ForgetMirroredResource(unrelated.Get());
    const auto afterForget = bridge.SnapshotMirrorEpochs();
    if (afterForget.recordEvict == beforeForget.recordEvict || afterForget.vaInvalidation != beforeForget.vaInvalidation) {
        std::puts("FAIL: unrelated eviction fixture did not isolate the record epoch change");
        return 1;
    }
    if (!resolve(1u) || leases[1].Get() != leases[0].Get() || handles[1].ptr != handles[0].ptr) {
        std::puts("FAIL: pending raw table lost its active lease after unrelated record eviction");
        return 1;
    }
    const auto afterShare = bridge.GetCpuMirrorStats();
    if (afterShare.pendingSrvTableCandidates != beforeShare.pendingSrvTableCandidates + 1ull ||
        afterShare.pendingSrvTableReuseHits != beforeShare.pendingSrvTableReuseHits + 1ull) {
        std::puts("FAIL: pending raw table reuse did not report exact publication validation");
        return 1;
    }

    // Keep all leases until readback so a stale lookup cannot pass by recycling a released GPU handle.
    decoder.buffer = replacement.Get();
    bridge.ForgetMirroredResource(original.Get());
    const auto afterSourceForget = bridge.SnapshotMirrorEpochs();
    if (afterSourceForget.recordEvict == afterForget.recordEvict ||
        afterSourceForget.vaInvalidation != afterForget.vaInvalidation || !resolve(2u) ||
        leases[2].Get() == leases[0].Get() || handles[2].ptr == handles[0].ptr ||
        bridge.GetCpuMirrorStats().pendingSrvTableReuseHits != afterShare.pendingSrvTableReuseHits) {
        std::puts("FAIL: pending raw table shared a lease after its own record was evicted");
        return 1;
    }
    decoder.buffer = original.Get();
    bridge.NotifyRegistryVaMutated(titleVa, kMirrorRawSourceBytes);
    if (bridge.SnapshotMirrorEpochs().vaInvalidation == afterSourceForget.vaInvalidation || !resolve(3u) ||
        leases[3].Get() == leases[0].Get() || leases[3].Get() == leases[2].Get() ||
        handles[3].ptr == handles[0].ptr || handles[3].ptr == handles[2].ptr ||
        bridge.GetCpuMirrorStats().pendingSrvTableReuseHits != afterShare.pendingSrvTableReuseHits) {
        std::puts("FAIL: pending raw table shared a lease after its tracked VA changed");
        return 1;
    }
    std::array<UINT32, handles.size()> values{};
    if (!ReadMirroredRawSrvWords(device.Get(), heap->NativeVisibleHeap(), handles, values)) return 2;
    if (values != std::array{originalWord, originalWord, replacementWord, originalWord}) {
        std::printf("FAIL: pending raw GPU words after unrelated/source/VA invalidation: %08X %08X %08X %08X\n",
            values[0], values[1], values[2], values[3]);
        return 1;
    }
    std::puts("PASS: pending raw active lease survives unrelated eviction and preserves each GPU publication across source changes");
    return 0;
}

static int TestConcurrentWideTablePublication()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr UINT32 originalWord = 0xFE664521u, replacementWord = 0x25CE817Bu;
    constexpr UINT logicalSlots = 1536u, rawBase = 1024u, tableSlot = 1100u, width = 164u;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> original, replacement;
    if (!CreateOracleD3D12Device(device) ||
        !CreateMirrorRawSource(device.Get(), originalWord, original) ||
        !CreateMirrorRawSource(device.Get(), replacementWord, replacement)) return 2;
    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (increment != sizeof(Bridge::CpuMirrorToken)) return 2;
    std::array<Bridge::CpuMirrorToken, logicalSlots> tokens{};
    const SIZE_T base = reinterpret_cast<SIZE_T>(tokens.data());
    const SIZE_T table = base + SIZE_T{tableSlot} * increment;
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(rawBase - 1u, rawBase);
    Bridge::HeapOptions opts{};
    opts.xboxCpu = opts.xboxGpu = {base, increment};
    opts.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, logicalSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (FAILED(bridge.CreateHeap(heapDesc, opts, heap)) || !heap || !heap->NativeVisibleHeap() ||
        tableSlot < heap->DirectVisibleCount() || heap->RawViewsBase() != rawBase) return 2;
    struct DecodeGate {
        ID3D12Resource* resource = nullptr;
        HANDLE entered = nullptr;
        HANDLE release = nullptr;
        ~DecodeGate() {
            if (entered) CloseHandle(entered);
            if (release) CloseHandle(release);
        }
    } gate{original.Get(), CreateEventW(nullptr, TRUE, FALSE, nullptr), CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!gate.entered || !gate.release) return 2;
    bridge.SetPendingRawMaterializeCallback(
        [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
           Bridge::PendingRawMaterializeResult& out) noexcept {
            const auto& block = *static_cast<DecodeGate*>(context);
            if (req.isUav || req.viewLen < sizeof(out.srvDesc) || !SetEvent(block.entered) ||
                WaitForSingleObject(block.release, 10000u) != WAIT_OBJECT_0) return false;
            std::memcpy(&out.srvDesc, req.viewBytes, sizeof(out.srvDesc));
            out.resource = block.resource;
            out.resourceIsNativeUnwrapped = true;
            out.ok = true;
            return true;
        }, &gate);
    const auto resourceDesc = original->GetDesc();
    D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    raw.Buffer = {0u, kMirrorRawSourceBytes / sizeof(UINT32), 0u, D3D12_BUFFER_SRV_FLAG_RAW};

    // Leave a pinned high-end slice below a 64-slot hole. Two redundant 164-slot slices
    // below it make the eventual 164-slot request fail even with 175 total slots free.
    constexpr SIZE_T holeSlot = 600u, blockerSlot = 720u;
    constexpr UINT holeCount = 64u, blockerCount = 8u;
    const SIZE_T holeTable = base + holeSlot * increment;
    const SIZE_T blockerTable = base + blockerSlot * increment;
    D3D12_GPU_DESCRIPTOR_HANDLE guardHandle{};
    ComPtr<Bridge::DynamicTableLease> hole, blocker;
    if (FAILED(bridge.CreateShaderResourceView(replacement.Get(), &raw, {blockerTable}, true)) ||
        FAILED(bridge.ResolveGpuTableForTranslated(holeTable, holeCount, guardHandle, nullptr, nullptr, nullptr,
            &hole, true)) || !hole ||
        FAILED(bridge.ResolveGpuTableForTranslated(blockerTable, blockerCount, guardHandle, nullptr, nullptr, nullptr,
            &blocker, true)) || !blocker || blocker->BaseIndex() + blockerCount != hole->BaseIndex()) return 2;
    hole.Reset();
    const auto before = bridge.SnapshotDescriptorPools();
    if (before.size() != 1u || before[0].pool.capacity != 511u || before[0].pool.usedSlots != blockerCount) return 2;

    constexpr UINT64 titleVa = 0x65A4000000ull;
    constexpr size_t titleVaOffset = 0x28u;
    static_assert(sizeof(raw) <= titleVaOffset);
    std::array<uint8_t, titleVaOffset + sizeof(titleVa)> viewBytes{};
    std::memcpy(viewBytes.data(), &raw, sizeof(raw));
    std::memcpy(viewBytes.data() + titleVaOffset, &titleVa, sizeof(titleVa));
    if (FAILED(bridge.StagePendingRawWrite(table, false, &resourceDesc,
            static_cast<uint8_t>(sizeof(resourceDesc)), viewBytes.data(), static_cast<uint8_t>(viewBytes.size()))) ||
        !Bridge::IsPendingRawToken(tokens[tableSlot])) return 2;

    std::array<ComPtr<Bridge::DynamicTableLease>, 3u> leases{};
    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, leases.size()> handles{};
    std::array<HRESULT, leases.size()> results{};
    const auto resolve = [&](size_t step) {
        results[step] = bridge.ResolveGpuTableForTranslated(table, width, handles[step], nullptr, nullptr, nullptr,
            &leases[step], true);
    };
    std::thread first(resolve, 0u);
    if (WaitForSingleObject(gate.entered, 5000u) != WAIT_OBJECT_0) {
        SetEvent(gate.release);
        first.join();
        return 2;
    }
    std::thread second(resolve, 1u);
    // Let both recorders reserve a private slice before either can publish a descriptor table.
    const ULONGLONG deadline = GetTickCount64() + 5000ull;
    bool bothAllocated = false;
    while (GetTickCount64() < deadline) {
        const auto pools = bridge.SnapshotDescriptorPools();
        if (pools[0].pool.usedSlots == blockerCount + 2u * width) {
            bothAllocated = true;
            break;
        }
        Sleep(1u);
    }
    SetEvent(gate.release);
    first.join();
    second.join();
    if (!bothAllocated || FAILED(results[0]) || FAILED(results[1]) || !leases[0] || !leases[1] ||
        leases[0]->HasUnresolvedSlot() || leases[1]->HasUnresolvedSlot()) return 2;
    const auto shared = bridge.SnapshotDescriptorPools();
    const bool onePublication = leases[0].Get() == leases[1].Get() && handles[0].ptr == handles[1].ptr &&
        leases[0]->Count() == width && shared[0].pool.usedSlots == blockerCount + width &&
        shared[0].pool.totalAllocCount == before[0].pool.totalAllocCount + 2ull &&
        shared[0].pool.totalReleaseCount == before[0].pool.totalReleaseCount + 1ull;
    // Keep both old handles alive while a different table needs the space the duplicate occupied.
    if (FAILED(bridge.CreateShaderResourceView(replacement.Get(), &raw, {table}, true))) return 2;
    resolve(2u);
    if (!onePublication) {
        std::printf("FAIL: concurrent exact wide publications retained two GPU slices, free=%u maxRun=%u next=0x%08lX\n",
            shared[0].pool.freeSlots, shared[0].pool.largestFreeRun, static_cast<unsigned long>(results[2]));
        return 1;
    }
    if (FAILED(results[2]) || !leases[2] || leases[2].Get() == leases[0].Get() ||
        handles[2].ptr == handles[0].ptr) {
        std::puts("FAIL: a changed descriptor incorrectly shared the old wide lease");
        return 1;
    }
    const UINT64 twinOffset = UINT64{rawBase} * increment;
    const std::array<D3D12_GPU_DESCRIPTOR_HANDLE, 5u> gpuHandles{
        handles[0], handles[1], {handles[0].ptr + twinOffset}, handles[2], {handles[2].ptr + twinOffset}
    };
    std::array<UINT32, gpuHandles.size()> values{};
    if (!ReadMirroredRawSrvWords(device.Get(), heap->NativeVisibleHeap(), gpuHandles, values)) return 2;
    if (values != std::array{originalWord, originalWord, originalWord, replacementWord, replacementWord}) {
        std::puts("FAIL: shared and replacement wide leases did not preserve primary and RAW twin GPU reads");
        return 1;
    }
    std::puts("PASS: two concurrent exact wide publications share one live slice and preserve distinct GPU descriptor contents");
    return 0;
}

static int TestPhase17DeferredPendingRoArmAndCbvHash()
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;
    using Bridge = ScarlettDescriptorBridge;

    // Part A: Zero-SEH SSE2 HashCbvTitleBytes correctness across scalar, SSE2,
    // multi-page boundaries, single-byte mutations, and unreadable addresses.
    {
        struct CbvBufAlloc {
            uint8_t* ptr = nullptr;
            ~CbvBufAlloc() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
        } cbvMem;
        cbvMem.ptr = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 16384u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!cbvMem.ptr) {
            std::puts("FAIL: PHASE17 CBV VirtualAlloc failed");
            return 1;
        }
        for (size_t i = 0u; i < 16384u; ++i) {
            cbvMem.ptr[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
        }
        const UINT64 baseVa = reinterpret_cast<UINT64>(cbvMem.ptr);
        const UINT sizes[]{16u, 48u, 64u, 256u, 4096u, 8208u};
        for (UINT sz : sizes) {
            bool usedAlias = true;
            const uint64_t h0 = Bridge::HashCbvTitleBytesForTesting(baseVa, sz, &usedAlias);
            const uint64_t hRepeat = Bridge::HashCbvTitleBytesForTesting(baseVa, sz, &usedAlias);
            if (h0 == 0ull || h0 != hRepeat) {
                std::printf("FAIL: PHASE17 HashCbvTitleBytes unstable for sz=%u\n", sz);
                return 1;
            }
            const UINT offsets[]{0u, sz / 2u, sz - 1u};
            for (UINT off : offsets) {
                cbvMem.ptr[off] ^= 0x5Au;
                const uint64_t hMut = Bridge::HashCbvTitleBytesForTesting(baseVa, sz);
                cbvMem.ptr[off] ^= 0x5Au;
                const uint64_t hRestored = Bridge::HashCbvTitleBytesForTesting(baseVa, sz);
                if (hMut == 0ull || hMut == h0 || hRestored != h0) {
                    std::printf("FAIL: PHASE17 HashCbvTitleBytes mutation check failed sz=%u off=%u\n", sz, off);
                    return 1;
                }
            }
        }
        if (Bridge::HashCbvTitleBytesForTesting(0ull, 256u) != 0ull ||
            Bridge::HashCbvTitleBytesForTesting(0x100ull, 256u) != 0ull ||
            Bridge::HashCbvTitleBytesForTesting(baseVa, 0u) != 0ull) {
            std::puts("FAIL: PHASE17 HashCbvTitleBytes did not reject invalid inputs");
            return 1;
        }
        DWORD oldProt = 0u;
        if (VirtualProtect(cbvMem.ptr, 4096u, PAGE_NOACCESS, &oldProt)) {
            const uint64_t noAccessHash = Bridge::HashCbvTitleBytesForTesting(baseVa, 256u);
            VirtualProtect(cbvMem.ptr, 4096u, oldProt, &oldProt);
            if (noAccessHash != 0ull) {
                std::puts("FAIL: PHASE17 HashCbvTitleBytes did not return 0 on PAGE_NOACCESS");
                return 1;
            }
        }
    }

    // Part B: A published placeholder stays quiet while queued for streaming,
    // so its mirror block can arm PAGE_READONLY and survive a quiet signature clear.
    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto create = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        std::puts("PHASE17 SKIP: native D3D12 device unavailable for Part B");
        return 0;
    }
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (inc != sizeof(Bridge::CpuMirrorToken)) {
        std::puts("PHASE17 SKIP: incompatible descriptor increment for Part B");
        return 0;
    }

    constexpr size_t kMirrorPages = 8u;
    constexpr size_t kMirrorBytes = kMirrorPages * 65536u;
    constexpr UINT kVisSlots = static_cast<UINT>(kMirrorBytes / sizeof(Bridge::CpuMirrorToken)); // 16384 -> 8192 direct (4 RO blocks)
    auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    struct PrivMirrorAlloc17 {
        uint8_t* ptr = nullptr;
        ~PrivMirrorAlloc17() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
    } visMem;
    for (uintptr_t va = 0x1f00000000ull; va < 0x1f80000000ull && !visMem.ptr; va += 0x1000000ull) {
        bool virgin = true;
        for (size_t i = 0u; i < kMirrorPages; ++i) {
            const auto st = roGuard.QueryPageState(static_cast<uint64_t>(va) + i * 65536ull);
            if (st.armed || st.backedOff || st.faultCooldownActive || st.faultCount != 0u) {
                virgin = false;
                break;
            }
        }
        if (!virgin) continue;
        visMem.ptr = static_cast<uint8_t*>(VirtualAlloc(
            reinterpret_cast<void*>(va), kMirrorBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    if (!visMem.ptr) {
        visMem.ptr = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, kMirrorBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    if (!visMem.ptr) {
        std::puts("FAIL: PHASE17 VirtualAlloc failed");
        return 1;
    }
    const UINT64 visBase = reinterpret_cast<UINT64>(visMem.ptr);

    DeferredMirrorTestDecoder decoder;
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    decoder.Attach(bridge);
    Bridge::HeapOptions visOpts{};
    visOpts.xboxCpu = {visBase, inc};
    visOpts.xboxGpu = {visBase, inc};
    visOpts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC visHd{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kVisSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> visHeap;
    if (FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap) {
        std::puts("FAIL: PHASE17 visible mirror heap creation failed");
        return 1;
    }

    if (FAILED(decoder.StageTexture(bridge, visBase + 4096u * inc)) ||
        bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, /*allowDeferredUmaTex=*/false) != 1u ||
        !bridge.HasAnyShaderVisibleDeferredTexPending()) {
        std::puts("FAIL: PHASE17 did not publish a real deferred placeholder");
        return 1;
    }
    const UINT initialProbes = decoder.deferredProbes;

    if (ScarlettReadOnlyPageGuard::IsEnabled() && visHeap->MirrorRangeValidated()) {
        for (int s = 0; s < 4; ++s) {
            const UINT synced = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, /*allowDeferredUmaTex=*/false);
            if (synced != 0u || decoder.deferredProbes != initialProbes) {
                std::printf("FAIL: PHASE17 deferred-pending slot unexpectedly synced=%u on pass %d\n", synced, s);
                return 1;
            }
        }
        MEMORY_BASIC_INFORMATION mbi2{};
        if (visHeap->MirrorRoArmedCount() < 4u ||
            VirtualQuery(visMem.ptr + 2u * 65536u, &mbi2, sizeof(mbi2)) == 0u ||
            (mbi2.Protect & 0xFFu) != PAGE_READONLY) {
            std::printf("FAIL: PHASE17 block 2 with deferred-pending slot failed to arm PAGE_READONLY (armed=%llu prot=0x%lX)\n",
                static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
                static_cast<unsigned long>(mbi2.Protect));
            return 1;
        }
        // Quiet ClearLastSyncedTokenSig(4096, false) must NOT trigger force-dirty rescan or disarm block 2.
        visHeap->ClearLastSyncedTokenSig(4096u, /*invalidateMirrorRo=*/false);
        const UINT syncedQuiet = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, /*allowDeferredUmaTex=*/false);
        MEMORY_BASIC_INFORMATION mbi2After{};
        if (syncedQuiet != 0u ||
            VirtualQuery(visMem.ptr + 2u * 65536u, &mbi2After, sizeof(mbi2After)) == 0u ||
            (mbi2After.Protect & 0xFFu) != PAGE_READONLY) {
            std::puts("FAIL: PHASE17 quiet ClearLastSyncedTokenSig disturbed armed block 2");
            return 1;
        }
        visHeap.reset();
        for (size_t i = 0u; i < 4u; ++i) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(visMem.ptr + i * 65536u, &mbi, sizeof(mbi)) == 0u ||
                (mbi.Protect & 0xFFu) != PAGE_READWRITE ||
                roGuard.QueryPageState(visBase + i * 65536ull).armed) {
                std::printf("FAIL: PHASE17 Heap::~Heap() left block %zu armed\n", i);
                return 1;
            }
        }
    }

    std::puts("PASS: PHASE17 zero-SEH SSE2 HashCbvTitleBytes and deferred-pending RO-guard arming verified");
    return 0;
}

static int TestPhase18DirectCbvRoGuardColdSkipAndMutation()
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;
    using Bridge = ScarlettDescriptorBridge;

    if (!ScarlettReadOnlyPageGuard::IsEnabled()) {
        std::puts("PHASE18 SKIP: RO-guard disabled");
        return 0;
    }
    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto create = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        std::puts("PHASE18 SKIP: native D3D12 device unavailable");
        return 0;
    }
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (inc != sizeof(Bridge::CpuMirrorToken)) {
        std::puts("PHASE18 SKIP: incompatible descriptor increment");
        return 0;
    }

    auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    struct PrivPageAlloc18 {
        uint8_t* ptr = nullptr;
        ~PrivPageAlloc18() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
    };
    const auto allocVirginPages = [&](PrivPageAlloc18& out, size_t numPages, uintptr_t startVa) -> bool {
        const size_t bytes = numPages * 65536u;
        for (uintptr_t va = startVa; va < startVa + 0x40000000ull && !out.ptr; va += 0x1000000ull) {
            bool virgin = true;
            for (size_t i = 0u; i < numPages; ++i) {
                const auto st = roGuard.QueryPageState(static_cast<uint64_t>(va) + i * 65536ull);
                if (st.armed || st.backedOff || st.faultCooldownActive || st.faultCount != 0u) {
                    virgin = false;
                    break;
                }
            }
            if (!virgin) continue;
            out.ptr = static_cast<uint8_t*>(VirtualAlloc(
                reinterpret_cast<void*>(va), bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        }
        if (!out.ptr) {
            out.ptr = static_cast<uint8_t*>(
                VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        }
        return out.ptr != nullptr;
    };

    PrivPageAlloc18 visMem;
    PrivPageAlloc18 cbvPages[3];
    if (!allocVirginPages(visMem, 8u, 0x2000000000ull) ||
        !allocVirginPages(cbvPages[0], 1u, 0x2040000000ull) ||
        !allocVirginPages(cbvPages[1], 1u, 0x2080000000ull) ||
        !allocVirginPages(cbvPages[2], 1u, 0x20C0000000ull)) {
        std::puts("FAIL: PHASE18 VirtualAlloc failed");
        return 1;
    }

    constexpr UINT kVisSlots = static_cast<UINT>((8u * 65536u) / sizeof(Bridge::CpuMirrorToken));
    const UINT64 visBase = reinterpret_cast<UINT64>(visMem.ptr);
    auto srvBacking = ScarlettSrvBackingResolver::Create(device.Get(), nullptr);
    if (!srvBacking) {
        std::puts("FAIL: PHASE18 ScarlettSrvBackingResolver::Create failed");
        return 1;
    }

    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetCbvRestageCallback(
        [](void* ctx, UINT64 addr, UINT bytes, D3D12_CONSTANT_BUFFER_VIEW_DESC& out, Bridge::CbvSnapshotPtr& owner) noexcept {
            return static_cast<ScarlettSrvBackingResolver*>(ctx)->StageConstantBufferView(addr, bytes, out, owner);
        },
        srvBacking.get());

    Bridge::HeapOptions visOpts{};
    visOpts.xboxCpu = {visBase, inc};
    visOpts.xboxGpu = {visBase, inc};
    visOpts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC visHd{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kVisSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> visHeap;
    if (FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap) {
        std::puts("FAIL: PHASE18 visible mirror heap creation failed");
        return 1;
    }

    // Seed 3 independent heap-backed CBV pages and install 6 direct title CBV slots:
    // slots 0 & 1 share (cbvPages[0], 256B) to test same-submit hash dedup;
    // slots 2 & 3 use cbvPages[1]; slots 4 & 5 use cbvPages[2].
    for (int p = 0; p < 3; ++p) {
        const uint32_t seed = 0x18000000u | static_cast<uint32_t>(p + 1);
        std::memcpy(cbvPages[p].ptr, &seed, sizeof(seed));
    }
    const UINT cbvSlots[6]{0u, 1u, 2u, 3u, 4u, 5u};
    const int cbvPageIdx[6]{0, 0, 1, 1, 2, 2};
    for (int i = 0; i < 6; ++i) {
        D3D12_CONSTANT_BUFFER_VIEW_DESC staged{};
        Bridge::CbvSnapshotPtr snap;
        const UINT64 titleAddr = reinterpret_cast<UINT64>(cbvPages[cbvPageIdx[i]].ptr);
        if (FAILED(srvBacking->StageConstantBufferView(titleAddr, 256u, staged, snap)) || !snap ||
            FAILED(bridge.CreateConstantBufferView(
                &staged, {static_cast<SIZE_T>(visBase + UINT64{cbvSlots[i]} * inc)},
                titleAddr, 256u, snap))) {
            std::puts("FAIL: PHASE18 title CBV creation failed");
            return 1;
        }
    }

    // 1. Initial sync establishes mirror sigs/hashes, then 3 clean submits must arm all 3 CBV pages RO.
    (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, false);
    for (int s = 0; s < 3; ++s) {
        const UINT synced = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, false);
        if (synced != 0u) {
            std::printf("FAIL: PHASE18 expected 0 synced on clean pass %d, got %u\n", s, synced);
            return 1;
        }
    }
    if (visHeap->CbvRoArmedCount() != 3u) {
        std::printf("FAIL: PHASE18 expected 3 armed CBV RO pages, got %llu\n",
            static_cast<unsigned long long>(visHeap->CbvRoArmedCount()));
        return 1;
    }
    for (int p = 0; p < 3; ++p) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(cbvPages[p].ptr, &mbi, sizeof(mbi)) == 0u ||
            (mbi.Protect & 0xFFu) != PAGE_READONLY) {
            std::printf("FAIL: PHASE18 cbvPages[%d] not PAGE_READONLY\n", p);
            return 1;
        }
    }

    // 2. Clean 4th submit hits O(1) cold-armed fast exit with 0 synced and pages still RO.
    if (bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, false) != 0u) {
        std::puts("FAIL: PHASE18 clean O(1) pass returned non-zero");
        return 1;
    }

    // 3. Raw CPU write to cbvPages[0] triggers VEH cleanly; next sync refreshes BOTH slots 0 & 1
    //    while cold cbvPages[1..2] remain PAGE_READONLY!
    const uint32_t mutatedWord = 0x18ABCDEFu;
    std::memcpy(cbvPages[0].ptr, &mutatedWord, sizeof(mutatedWord));
    const UINT refreshedShared = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, false);
    if (refreshedShared != 2u) {
        std::printf("FAIL: PHASE18 expected 2 refreshed slots sharing cbvPages[0], got %u\n", refreshedShared);
        return 1;
    }
    for (int p = 1; p < 3; ++p) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(cbvPages[p].ptr, &mbi, sizeof(mbi)) == 0u ||
            (mbi.Protect & 0xFFu) != PAGE_READONLY) {
            std::printf("FAIL: PHASE18 cold cbvPages[%d] lost PAGE_READONLY after cbvPages[0] write\n", p);
            return 1;
        }
    }

    // 4. Erasing both CBV slots referencing cbvPages[2] prunes & disarms cbvPages[2] on next sync.
    if (FAILED(bridge.CreateConstantBufferView(nullptr, {static_cast<SIZE_T>(visBase + 4ull * inc)})) ||
        FAILED(bridge.CreateConstantBufferView(nullptr, {static_cast<SIZE_T>(visBase + 5ull * inc)}))) {
        std::puts("FAIL: PHASE18 CBV erase failed");
        return 1;
    }
    (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kVisSlots, false);
    {
        MEMORY_BASIC_INFORMATION mbi2{};
        if (VirtualQuery(cbvPages[2].ptr, &mbi2, sizeof(mbi2)) == 0u ||
            (mbi2.Protect & 0xFFu) != PAGE_READWRITE ||
            roGuard.QueryPageState(reinterpret_cast<uint64_t>(cbvPages[2].ptr)).armed) {
            std::puts("FAIL: PHASE18 pruned cbvPages[2] was not disarmed back to PAGE_READWRITE");
            return 1;
        }
    }

    // 5. Heap::~Heap() disarms all remaining CBV RO-guarded pages back to PAGE_READWRITE.
    visHeap.reset();
    for (int p = 0; p < 3; ++p) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(cbvPages[p].ptr, &mbi, sizeof(mbi)) == 0u ||
            (mbi.Protect & 0xFFu) != PAGE_READWRITE ||
            roGuard.QueryPageState(reinterpret_cast<uint64_t>(cbvPages[p].ptr)).armed) {
            std::printf("FAIL: PHASE18 Heap::~Heap() left cbvPages[%d] armed/RO\n", p);
            return 1;
        }
    }

    std::puts("PASS: PHASE18 direct-CBV hybrid RO-guard O(1) cold skip, VEH mutation, pruning, and teardown disarm verified");
    return 0;
}

static int TestPhase19TokenInspectCacheAndRoBackoff()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;

    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll
        ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3d12Dll, "D3D12CreateDevice"))
        : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) ||
        !device) {
        std::puts("PHASE19 SKIPPED: native D3D12 device unavailable");
        return 0;
    }

    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        std::puts("FAIL: PHASE19 D3D12 queue/list/fence setup failed");
        return 1;
    }
    HANDLE fenceEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEv) {
        return 1;
    }
    struct EvGuard19 {
        HANDLE h;
        ~EvGuard19() { if (h) CloseHandle(h); }
    } evGuard{fenceEv};
    UINT64 fenceVal = 0ull;

    struct PrivAlloc19 {
        uint8_t* ptr = nullptr;
        ~PrivAlloc19() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
    };
    const auto allocVirgin64k = [](PrivAlloc19& out, uintptr_t hint) -> bool {
        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        for (uintptr_t va = hint; va < hint + 0x10000000ull; va += 0x100000ull) {
            const auto st = roGuard.QueryPageState(static_cast<uint64_t>(va));
            if (st.armed || st.backedOff || st.faultCooldownActive || st.faultCount != 0u) {
                continue;
            }
            out.ptr = static_cast<uint8_t*>(VirtualAlloc(
                reinterpret_cast<void*>(va), 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (out.ptr) {
                return true;
            }
        }
        out.ptr = static_cast<uint8_t*>(VirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        return out.ptr != nullptr;
    };

    // Part A: Per-token TokenInspectCache across partial table mutations (buffer SRV + Texture2D
    // NotBuffer + invalidation on descriptor replacement).
    {
        PrivAlloc19 memA, memB, memC;
        if (!allocVirgin64k(memA, 0x2200000000ull) ||
            !allocVirgin64k(memB, 0x2220000000ull) ||
            !allocVirgin64k(memC, 0x2240000000ull)) {
            std::puts("FAIL: PHASE19 Part A VirtualAlloc failed");
            return 1;
        }
        auto* const wordsA = reinterpret_cast<uint32_t*>(memA.ptr);
        auto* const wordsB = reinterpret_cast<uint32_t*>(memB.ptr);
        auto* const wordsC = reinterpret_cast<uint32_t*>(memC.ptr);
        wordsA[0] = 0x1900A001u;
        wordsB[0] = 0x1900B001u;
        wordsC[0] = 0x1900C001u;

        D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_HEAP_PROPERTIES rbHp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 65536ull, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        D3D12_RESOURCE_DESC rbDesc = bd;
        rbDesc.Width = 256ull;
        D3D12_RESOURCE_DESC texDesc{};
        texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Width = 16ull;
        texDesc.Height = 16u;
        texDesc.DepthOrArraySize = 1u;
        texDesc.MipLevels = 1u;
        texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texDesc.SampleDesc.Count = 1u;
        texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

        ComPtr<ID3D12Resource> bufA, bufB, bufC, tex, rb;
        if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufA.GetAddressOf()))) ||
            FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufB.GetAddressOf()))) ||
            FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufC.GetAddressOf()))) ||
            FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(tex.GetAddressOf()))) ||
            FAILED(device->CreateCommittedResource(&rbHp, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rb.GetAddressOf())))) {
            std::puts("FAIL: PHASE19 Part A resource creation failed");
            return 1;
        }
        struct BufClean19 {
            ID3D12Resource* a;
            ID3D12Resource* b;
            ID3D12Resource* c;
            ID3D12GraphicsCommandList* l;
            ~BufClean19() {
                if (l) ForgetUmaListRefs(l);
                if (a) ForgetUmaRefreshedBuffer(a);
                if (b) ForgetUmaRefreshedBuffer(b);
                if (c) ForgetUmaRefreshedBuffer(c);
            }
        } cleanA{bufA.Get(), bufB.Get(), bufC.Get(), list.Get()};

        auto reg = pc_compat::ScarlettResourceAddressRegistry::Create();
        if (!reg) return 1;
        ComPtr<ID3D12Resource> pA, pB, pC;
        if (FAILED(pc_compat::ScarlettResource::Wrap(bufA.Get(), reinterpret_cast<UINT64>(memA.ptr), 65536ull, true, IID_PPV_ARGS(pA.GetAddressOf()), reg)) ||
            FAILED(pc_compat::ScarlettResource::Wrap(bufB.Get(), reinterpret_cast<UINT64>(memB.ptr), 65536ull, true, IID_PPV_ARGS(pB.GetAddressOf()), reg)) ||
            FAILED(pc_compat::ScarlettResource::Wrap(bufC.Get(), reinterpret_cast<UINT64>(memC.ptr), 65536ull, true, IID_PPV_ARGS(pC.GetAddressOf()), reg))) {
            std::puts("FAIL: PHASE19 Part A ScarlettResource::Wrap failed");
            return 1;
        }

        const UINT inc = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
        std::vector<Bridge::CpuMirrorToken> cpuToks(8u), visToks(8u);
        const UINT64 cpuBase = reinterpret_cast<UINT64>(cpuToks.data());
        const UINT64 visBase = reinterpret_cast<UINT64>(visToks.data());
        Bridge bridge(device.Get());
        bridge.SetCpuCopyMirrorEnabled(true);
        Bridge::HeapOptions cpuOpts{}, visOpts{};
        cpuOpts.xboxCpu = {cpuBase, inc};
        cpuOpts.mirrorXboxCpu = true;
        visOpts.xboxCpu = {visBase, inc};
        visOpts.xboxGpu = {visBase, inc};
        visOpts.mirrorXboxCpu = true;
        D3D12_DESCRIPTOR_HEAP_DESC cpuHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        D3D12_DESCRIPTOR_HEAP_DESC visHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        std::unique_ptr<Bridge::Heap> cpuHeap, visHeap;
        if (FAILED(bridge.CreateHeap(cpuHd, cpuOpts, cpuHeap)) ||
            FAILED(bridge.CreateHeap(visHd, visOpts, visHeap))) {
            std::puts("FAIL: PHASE19 Part A CreateHeap failed");
            return 1;
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC bufSrv{};
        bufSrv.Format = DXGI_FORMAT_R32_TYPELESS;
        bufSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        bufSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        bufSrv.Buffer.NumElements = 16384u;
        bufSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        D3D12_SHADER_RESOURCE_VIEW_DESC texSrv{};
        texSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        texSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        texSrv.Texture2D.MipLevels = 1u;

        // CPU heap: [0]=bufA, [1]=tex, [2]=bufB, [3]=bufC.
        if (FAILED(bridge.CreateShaderResourceView(bufA.Get(), &bufSrv, {static_cast<SIZE_T>(cpuBase + 0ull * inc)})) ||
            FAILED(bridge.CreateShaderResourceView(tex.Get(), &texSrv, {static_cast<SIZE_T>(cpuBase + 1ull * inc)})) ||
            FAILED(bridge.CreateShaderResourceView(bufB.Get(), &bufSrv, {static_cast<SIZE_T>(cpuBase + 2ull * inc)})) ||
            FAILED(bridge.CreateShaderResourceView(bufC.Get(), &bufSrv, {static_cast<SIZE_T>(cpuBase + 3ull * inc)}))) {
            std::puts("FAIL: PHASE19 Part A CreateShaderResourceView failed");
            return 1;
        }
        // Visible table: [0]=bufA, [1]=tex, [2]=bufB.
        bridge.CopyDescriptorsSimple(3u, {static_cast<SIZE_T>(visBase)}, {static_cast<SIZE_T>(cpuBase)}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        const auto submitAndRead3 = [&](UINT64 listId, uint32_t& outA, uint32_t& outB, uint32_t& outC) -> bool {
            list->CopyBufferRegion(rb.Get(), 0ull, bufA.Get(), 0ull, 4ull);
            list->CopyBufferRegion(rb.Get(), 4ull, bufB.Get(), 0ull, 4ull);
            list->CopyBufferRegion(rb.Get(), 8ull, bufC.Get(), 0ull, 4ull);
            if (FAILED(list->Close())) return false;
            UmaBufferPrologueUpload prologue{};
            ID3D12CommandList* execLists[2]{};
            UINT execCount = 0u;
            const UmaSubmittedListKey subKey{list.Get(), listId};
            const HRESULT phr = PrepareTestUmaPrologueForLists(
                device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                std::span<const UmaSubmittedListKey>(&subKey, 1u), prologue);
            if (FAILED(phr)) return false;
            if (prologue.list) {
                execLists[execCount++] = prologue.list.Get();
            }
            execLists[execCount++] = list.Get();
            queue->ExecuteCommandLists(execCount, execLists);
            FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
            ++fenceVal;
            if (FAILED(queue->Signal(fence.Get(), fenceVal))) return false;
            if (fence->GetCompletedValue() < fenceVal) {
                if (FAILED(fence->SetEventOnCompletion(fenceVal, fenceEv))) return false;
                WaitForSingleObject(fenceEv, INFINITE);
            }
            prologue = {};
            if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) return false;
            void* mapped = nullptr;
            D3D12_RANGE rr{0u, 12u};
            if (FAILED(rb->Map(0u, &rr, &mapped)) || !mapped) return false;
            const auto* d = static_cast<const uint32_t*>(mapped);
            outA = d[0];
            outB = d[1];
            outC = d[2];
            D3D12_RANGE wr{0u, 0u};
            rb->Unmap(0u, &wr);
            return true;
        };

        UmaBufferRefreshContext tCtx{};
        tCtx.device = device.Get();
        tCtx.cmdList = list.Get();
        tCtx.listKey = list.Get();
        tCtx.resourceRegistry = reg.get();
        tCtx.deferGpuCopyToPrologue = true;
        tCtx.deferSyncToSubmit = true;

        // Pass 1: initial scan populates TokenInspectCache (bufA, tex=NotBuffer, bufB).
        tCtx.listIdentity = 19001ull;
        tCtx.listGeneration = 1ull;
        (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 3u);
        uint32_t rA = 0u, rB = 0u, rC = 0u;
        if (!submitAndRead3(19001ull, rA, rB, rC) || rA != 0x1900A001u || rB != 0x1900B001u) {
            std::printf("FAIL: PHASE19 Part A pass 1 mismatch (A=0x%08X B=0x%08X)\n", rA, rB);
            return 1;
        }

        // Pass 2: mutate ONLY slot 2 (bufB -> bufC) to force SimpleTableCache miss while
        // unchanged slots 0 (bufA) & 1 (tex) hit TokenInspectCache! Also mutate bufA & bufC contents.
        bridge.CopyDescriptorsSimple(
            1u, {static_cast<SIZE_T>(visBase + 2ull * inc)}, {static_cast<SIZE_T>(cpuBase + 3ull * inc)},
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        wordsA[0] = 0x1900A002u;
        wordsC[0] = 0x1900C002u;
        tCtx.listIdentity = 19002ull;
        tCtx.listGeneration = 2ull;
        (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 3u);
        if (!submitAndRead3(19002ull, rA, rB, rC) || rA != 0x1900A002u || rC != 0x1900C002u) {
            std::printf("FAIL: PHASE19 Part A partial-mutation TokenInspectCache hit mismatch (A=0x%08X C=0x%08X)\n", rA, rC);
            return 1;
        }

        // Pass 3: replace slot 0 in-place with a brand-new SRV for bufB (bumping recordsVersion / bridgeGen)
        // and verify TokenInspectCache invalidates cleanly and refreshes bufB!
        if (FAILED(bridge.CreateShaderResourceView(bufB.Get(), &bufSrv, {static_cast<SIZE_T>(visBase + 0ull * inc)}))) {
            std::puts("FAIL: PHASE19 Part A slot 0 replace failed");
            return 1;
        }
        wordsB[0] = 0x1900B003u;
        tCtx.listIdentity = 19003ull;
        tCtx.listGeneration = 3ull;
        (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 3u);
        if (!submitAndRead3(19003ull, rA, rB, rC) || rB != 0x1900B003u) {
            std::printf("FAIL: PHASE19 Part A post-replace invalidation mismatch (B=0x%08X)\n", rB);
            return 1;
        }
    }

    // Part B: WB RO-guard preserves cleanHashStreak across faultCooldownActive so the very
    // first clean submit after cooldown expires immediately re-arms PAGE_READONLY!
    if (pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
        PrivAlloc19 roMem;
        if (!allocVirgin64k(roMem, 0x2260000000ull)) {
            std::puts("FAIL: PHASE19 Part B VirtualAlloc failed");
            return 1;
        }
        auto* const words = reinterpret_cast<uint32_t*>(roMem.ptr);
        words[0] = 0x19B00001u;

        D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 65536ull, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> defBuf;
        if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf())))) {
            std::puts("FAIL: PHASE19 Part B buffer creation failed");
            return 1;
        }
        struct RoClean19 {
            ID3D12Resource* r;
            ID3D12GraphicsCommandList* l;
            ~RoClean19() {
                if (l) ForgetUmaListRefs(l);
                if (r) ForgetUmaRefreshedBuffer(r);
            }
        } roClean{defBuf.Get(), list.Get()};

        auto reg = pc_compat::ScarlettResourceAddressRegistry::Create();
        if (!reg) return 1;
        ComPtr<ID3D12Resource> proxy;
        const UINT64 baseVa = reinterpret_cast<UINT64>(roMem.ptr);
        if (FAILED(pc_compat::ScarlettResource::Wrap(defBuf.Get(), baseVa, 65536ull, true, IID_PPV_ARGS(proxy.GetAddressOf()), reg))) {
            return 1;
        }

        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.cmdList = list.Get();
        ctx.listKey = list.Get();
        ctx.resourceRegistry = reg.get();
        ctx.deferGpuCopyToPrologue = true;
        ctx.deferSyncToSubmit = true;

        const auto runSubmit = [&](UINT64 listId) -> bool {
            ctx.listIdentity = listId;
            ctx.listGeneration = listId;
            (void)RefreshUmaBufferRange(ctx, defBuf.Get(), baseVa, 65536ull, 0ull, 65536ull);
            if (FAILED(list->Close())) return false;
            UmaBufferPrologueUpload prologue{};
            const UmaSubmittedListKey subKey{list.Get(), listId};
            const HRESULT phr = PrepareTestUmaPrologueForLists(
                device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                std::span<const UmaSubmittedListKey>(&subKey, 1u), prologue);
            if (FAILED(phr)) return false;
            if (prologue.list) {
                ID3D12CommandList* exec[1]{prologue.list.Get()};
                queue->ExecuteCommandLists(1u, exec);
                FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
                ++fenceVal;
                if (FAILED(queue->Signal(fence.Get(), fenceVal))) return false;
                if (fence->GetCompletedValue() < fenceVal) {
                    if (FAILED(fence->SetEventOnCompletion(fenceVal, fenceEv))) return false;
                    WaitForSingleObject(fenceEv, INFINITE);
                }
                prologue = {};
            }
            return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
        };

        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        // Initial upload + 2 clean submits arm PAGE_READONLY.
        if (!runSubmit(19101ull) || !runSubmit(19102ull) || !runSubmit(19103ull) ||
            !roGuard.QueryPageState(baseVa).armed) {
            std::puts("FAIL: PHASE19 Part B failed to arm initial PAGE_READONLY");
            return 1;
        }
        // Trigger 1 VEH fault -> disarms page and activates faultCooldownActive (100ms) with faultBackoff=1.
        words[0] = 0x19B00002u;
        if (!runSubmit(19104ull)) return 1;
        // Run 2 clean submits IMMEDIATELY during cooldown (building cleanHashStreak >= 2 without resetting it!).
        if (!runSubmit(19105ull) || !runSubmit(19106ull)) return 1;
        // Wait past kReArmCooldownMs -> ONE single clean submit must immediately re-arm PAGE_READONLY!
        Sleep(static_cast<DWORD>(pc_compat::ScarlettReadOnlyPageGuard::kReArmCooldownMs + 100ull));
        if (!runSubmit(19107ull)) return 1;
        if (!roGuard.QueryPageState(baseVa).armed) {
            std::puts("FAIL: PHASE19 Part B cleanHashStreak was wiped during cooldown (did not re-arm in 1 submit)");
            return 1;
        }
    }

    std::puts("PASS: PHASE19 TokenInspectCache partial-table mutation/invalidation and RO cooldown cleanHashStreak preservation verified");
    return 0;
}

static int TestPhase20MirrorRoUnarmedFastSkipAndMutation()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;

    if (!pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
        std::puts("PHASE20 SKIPPED: ScarlettReadOnlyPageGuard disabled");
        return 0;
    }

    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll
        ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3d12Dll, "D3D12CreateDevice"))
        : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) ||
        !device) {
        std::puts("PHASE20 SKIPPED: native D3D12 device unavailable");
        return 0;
    }

    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    struct PrivAlloc20 {
        uint8_t* ptr = nullptr;
        ~PrivAlloc20() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
    };
    constexpr UINT kPages = 8u;
    constexpr SIZE_T kBytes = SIZE_T{kPages} * 65536u;
    PrivAlloc20 visMem;
    for (uintptr_t va = 0x2400000000ull; va < 0x2420000000ull; va += 0x100000ull) {
        bool clean = true;
        for (UINT p = 0u; p < kPages; ++p) {
            const auto st = roGuard.QueryPageState(static_cast<uint64_t>(va + SIZE_T{p} * 65536u));
            if (st.armed || st.backedOff || st.faultCooldownActive || st.faultCount != 0u) {
                clean = false;
                break;
            }
        }
        if (!clean) continue;
        visMem.ptr = static_cast<uint8_t*>(VirtualAlloc(
            reinterpret_cast<void*>(va), kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (visMem.ptr) break;
    }
    if (!visMem.ptr) {
        visMem.ptr = static_cast<uint8_t*>(VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    if (!visMem.ptr) {
        std::puts("FAIL: PHASE20 VirtualAlloc failed");
        return 1;
    }

    const UINT inc = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
    const UINT visSlots = static_cast<UINT>(kBytes / sizeof(Bridge::CpuMirrorToken));
    const UINT64 visBase = reinterpret_cast<UINT64>(visMem.ptr);
    std::vector<Bridge::CpuMirrorToken> cpuToks(4u);
    const UINT64 cpuBase = reinterpret_cast<UINT64>(cpuToks.data());

    auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
    if (!registry) {
        std::puts("FAIL: PHASE20 create title address registry");
        return 1;
    }
    Bridge bridge(device.Get(), registry);
    bridge.SetCpuCopyMirrorEnabled(true);
    Bridge::HeapOptions cpuOpts{}, visOpts{};
    cpuOpts.xboxCpu = {cpuBase, inc};
    cpuOpts.mirrorXboxCpu = true;
    visOpts.xboxCpu = {visBase, inc};
    visOpts.xboxGpu = {visBase, inc};
    visOpts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC cpuHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    D3D12_DESCRIPTOR_HEAP_DESC visHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, visSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> cpuHeap, visHeap;
    if (FAILED(bridge.CreateHeap(cpuHd, cpuOpts, cpuHeap)) ||
        FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap) {
        std::puts("FAIL: PHASE20 CreateHeap failed");
        return 1;
    }

    D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> buf0, buf1;
    if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(buf0.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(buf1.GetAddressOf())))) {
        std::puts("FAIL: PHASE20 buffer creation failed");
        return 1;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Buffer.NumElements = 1024u;
    srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    if (FAILED(bridge.CreateShaderResourceView(buf0.Get(), &srvDesc, {static_cast<SIZE_T>(cpuBase + 0ull * inc)})) ||
        FAILED(bridge.CreateShaderResourceView(buf1.Get(), &srvDesc, {static_cast<SIZE_T>(cpuBase + 1ull * inc)}))) {
        std::puts("FAIL: PHASE20 CreateShaderResourceView failed");
        return 1;
    }

    // 8 x 64 KiB = 16,384 title slots -> DirectVisibleCount() == 8,192 (4 full 64 KiB RO blocks).
    const UINT expectedBlocks = static_cast<UINT>(
        (static_cast<SIZE_T>(visHeap->DirectVisibleCount()) * sizeof(Bridge::CpuMirrorToken)) / 65536u);
    if (expectedBlocks < 4u) {
        std::printf("FAIL: PHASE20 unexpected DirectVisibleCount=%u (blocks=%u)\n",
            visHeap->DirectVisibleCount(), expectedBlocks);
        return 1;
    }

    // 1. Initial sync + 2 quiet submits arm all direct-visible mirror blocks -> unarmed list becomes empty.
    (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false);
    for (int s = 0; s < 2; ++s) {
        if (bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false) != 0u) {
            std::printf("FAIL: PHASE20 expected 0 synced on quiet pass %d\n", s);
            return 1;
        }
    }
    if (visHeap->MirrorRoArmedCount() != expectedBlocks || visHeap->MirrorRoUnarmedCount() != 0u) {
        std::printf("FAIL: PHASE20 expected %u armed / 0 unarmed, got %llu / %zu\n",
            expectedBlocks, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
            visHeap->MirrorRoUnarmedCount());
        return 1;
    }

    // 2. Clean submit on 0-iteration O(unarmed) fast path returns 0 and keeps all blocks armed.
    if (bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false) != 0u ||
        visHeap->MirrorRoArmedCount() != expectedBlocks || visHeap->MirrorRoUnarmedCount() != 0u) {
        std::puts("FAIL: PHASE20 0-iteration O(unarmed) fast path failed");
        return 1;
    }

    // 3. Raw CPU memcpy into armed block 0 triggers VEH disarm on block 0.
    std::memcpy(visMem.ptr + 0u * sizeof(Bridge::CpuMirrorToken), &cpuToks[0], sizeof(Bridge::CpuMirrorToken));
    const UINT s3 = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false);
    if (s3 < 1u || visHeap->MirrorRoArmedCount() != (expectedBlocks - 1u) || visHeap->MirrorRoUnarmedCount() != 1u) {
        std::printf("FAIL: PHASE20 block 0 VEH mutation failed (synced=%u armed=%llu unarmed=%zu)\n",
            s3, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
            visHeap->MirrorRoUnarmedCount());
        return 1;
    }

    // 4. Raw CPU memcpy into already-unarmed block 0 (slot 1) MUST be caught by the O(unarmed)
    //    fast path while remaining direct-visible blocks stay PAGE_READONLY armed!
    std::memcpy(visMem.ptr + 1u * sizeof(Bridge::CpuMirrorToken), &cpuToks[1], sizeof(Bridge::CpuMirrorToken));
    const UINT s4 = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false);
    if (s4 < 1u || visHeap->MirrorRoArmedCount() != (expectedBlocks - 1u) || visHeap->MirrorRoUnarmedCount() != 1u) {
        std::printf("FAIL: PHASE20 O(unarmed) fast path missed unarmed block 0 write (synced=%u armed=%llu unarmed=%zu)\n",
            s4, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
            visHeap->MirrorRoUnarmedCount());
        return 1;
    }

    // 5. Raw CPU memcpy into armed block 2 (slot 2 * 2048 = 4096) breaks out of O(unarmed) fast path
    //    via VEH fault, syncs slot 4096, and updates summary to (expectedBlocks - 2) armed / 2 unarmed!
    std::memcpy(visMem.ptr + (2u * 2048u) * sizeof(Bridge::CpuMirrorToken), &cpuToks[0], sizeof(Bridge::CpuMirrorToken));
    const UINT s5 = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false);
    if (s5 < 1u || visHeap->MirrorRoArmedCount() != (expectedBlocks - 2u) || visHeap->MirrorRoUnarmedCount() != 2u) {
        std::printf("FAIL: PHASE20 armed block 2 VEH breakout failed (synced=%u armed=%llu unarmed=%zu)\n",
            s5, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
            visHeap->MirrorRoUnarmedCount());
        return 1;
    }

    // A placed mirror must publish the title's view start to t251, even when the
    // native descriptor starts at zero on a raw alignment shadow.
    auto uavBufferDesc = bd;
    uavBufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> uavBuffer;
    if (FAILED(device->CreateCommittedResource(
            &defHp, D3D12_HEAP_FLAG_NONE, &uavBufferDesc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(uavBuffer.GetAddressOf())))) {
        std::puts("FAIL: PHASE20 view address fixture");
        return 1;
    }
    constexpr UINT64 kTitleBufferVa = 0x2B20000000ull;
    auto uavRegistration = registry->Register(kTitleBufferVa, bd.Width, uavBuffer.Get(), &uavBufferDesc);
    if (!uavRegistration.Valid() || kTitleBufferVa == uavBuffer->GetGPUVirtualAddress()) {
        std::puts("FAIL: PHASE20 distinct title buffer address");
        return 1;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC structuredUav{};
    structuredUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    structuredUav.Buffer.FirstElement = 1u;
    structuredUav.Buffer.NumElements = 64u;
    structuredUav.Buffer.StructureByteStride = 16u;
    D3D12_UNORDERED_ACCESS_VIEW_DESC rawUav{};
    rawUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    rawUav.Format = DXGI_FORMAT_R32_TYPELESS;
    rawUav.Buffer.FirstElement = 3u;
    rawUav.Buffer.NumElements = 64u;
    rawUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    if (FAILED(bridge.CreateUnorderedAccessView(
            uavBuffer.Get(), nullptr, &structuredUav, {static_cast<SIZE_T>(cpuBase + 2ull * inc)})) ||
        FAILED(bridge.CreateUnorderedAccessView(
            uavBuffer.Get(), nullptr, &rawUav, {static_cast<SIZE_T>(cpuBase + 3ull * inc)}))) {
        std::puts("FAIL: PHASE20 create view address descriptors");
        return 1;
    }
    constexpr UINT kViewAddressSlot = 2u;
    const auto publishMirror = [&](const Bridge::CpuMirrorToken& token) {
        std::memcpy(visMem.ptr + kViewAddressSlot * sizeof(token), &token, sizeof(token));
        return bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false) != 0u;
    };
    if (!publishMirror(cpuToks[3])) {
        std::puts("FAIL: PHASE20 mirror before first t251 binding");
        return 1;
    }
    // Graphics may bind t251 before any translated compute dispatch.
    const auto viewAddresses = Bridge::AcquireLiveViewAddressBufferByNativeHeap(visHeap->NativeVisibleHeap());
    if (!viewAddresses) {
        std::puts("FAIL: PHASE20 live view address buffer");
        return 1;
    }
    const auto checkAddress = [&](uint64_t expected) {
        const D3D12_RANGE readRange{kViewAddressSlot * sizeof(uint64_t), (kViewAddressSlot + 1u) * sizeof(uint64_t)};
        void* mapped = nullptr;
        if (FAILED(viewAddresses->Map(0u, &readRange, &mapped)) || !mapped) return false;
        const uint64_t actual = static_cast<const uint64_t*>(mapped)[kViewAddressSlot];
        const D3D12_RANGE noWrite{0u, 0u};
        viewAddresses->Unmap(0u, &noWrite);
        if (actual == expected) return true;
        std::printf("FAIL: PHASE20 view address published %llx expected %llx\n",
            static_cast<unsigned long long>(actual), static_cast<unsigned long long>(expected));
        return false;
    };
    if (!checkAddress(kTitleBufferVa + 12u) ||
        !publishMirror(cpuToks[2]) || !checkAddress(kTitleBufferVa + 16u) ||
        !publishMirror(cpuToks[3]) || !checkAddress(kTitleBufferVa + 12u) ||
        !publishMirror({}) || !checkAddress(0ull)) {
        std::puts("FAIL: PHASE20 placed UAV view address publication");
        return 1;
    }
    std::puts("PASS: PHASE20 mirrored UAV t251 offset, raw shadow source, and cleared slot");

    visHeap.reset();
    for (UINT p = 0u; p < kPages; ++p) {
        if (roGuard.QueryPageState(visBase + uint64_t{p} * 65536ull).armed) {
            std::printf("FAIL: PHASE20 Heap::~Heap() left block %u armed\n", p);
            return 1;
        }
    }

    std::puts("PASS: PHASE20 O(unarmed) mirror RO fast-skip, CRC32C rolling hash, and VEH breakout verified");
    return 0;
}

static int TestPhase21WbAvx2HashAndMirrorFastPath()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    namespace uma_d = pc_compat::d3d12_internal::uma_refresh_detail;

    // Part A: WB AVX2 256-bit hash parity, zero detection, mutation sensitivity, and multi-page block consistency.
    {
        struct PrivBuf21 {
            uint8_t* ptr = nullptr;
            ~PrivBuf21() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
        } mem;
        constexpr size_t kBufBytes = 16384u;
        mem.ptr = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, kBufBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!mem.ptr) {
            std::puts("FAIL: PHASE21 VirtualAlloc failed");
            return 1;
        }
        // Zero buffer must report outHasNonZero == false for both single-page and domain-dispatched WB hash.
        bool nzSingle = true;
        bool nzDomain = true;
        const UINT64 z0 = uma_d::HashAndProbePageWbAvx2(
            reinterpret_cast<const std::byte*>(mem.ptr), 4096u, nzSingle);
        const UINT64 z1 = uma_d::HashAndProbePageForDomain(
            reinterpret_cast<const std::byte*>(mem.ptr), 4096u, nzDomain, true);
        if (nzSingle || nzDomain || z0 != z1) {
            std::printf("FAIL: PHASE21 zero WB hash mismatch (nzSingle=%d nzDomain=%d z0=%llu z1=%llu)\n",
                nzSingle ? 1 : 0, nzDomain ? 1 : 0,
                static_cast<unsigned long long>(z0), static_cast<unsigned long long>(z1));
            return 1;
        }

        // Fill deterministic non-zero pattern and verify alignment + size parity between direct and guarded block hashing.
        for (size_t i = 0u; i < kBufBytes; ++i) {
            mem.ptr[i] = static_cast<uint8_t>((i * 197u + 43u) & 0xFFu);
        }
        const size_t testSizes[]{1u, 7u, 15u, 16u, 31u, 32u, 63u, 64u, 127u, 128u, 129u, 255u, 512u, 4096u};
        const size_t testAligns[]{0u, 1u, 7u, 16u, 31u, 32u};
        for (size_t al : testAligns) {
            for (size_t sz : testSizes) {
                bool nzA = false;
                bool nzB = false;
                const UINT64 hA = uma_d::HashAndProbePageForDomain(
                    reinterpret_cast<const std::byte*>(mem.ptr + al), sz, nzA, true);
                UINT64 hGuarded = 0ull;
                if (!uma_d::HashAndProbeCpuUmaRangeGuarded(
                        reinterpret_cast<UINT64>(mem.ptr + al), sz, hGuarded, nzB, true) ||
                    hA != hGuarded || !nzA || !nzB) {
                    std::printf("FAIL: PHASE21 WB hash parity failed al=%zu sz=%zu\n", al, sz);
                    return 1;
                }
            }
        }
        // Single-byte mutation sensitivity across AVX2 128B / 32B / tail boundaries.
        const size_t mutOffsets[]{0u, 1u, 31u, 32u, 63u, 64u, 127u, 128u, 2048u, 4095u};
        bool nzBase = false;
        const UINT64 hBase = uma_d::HashAndProbePageForDomain(
            reinterpret_cast<const std::byte*>(mem.ptr), 4096u, nzBase, true);
        for (size_t off : mutOffsets) {
            mem.ptr[off] ^= 0x80u;
            bool nzMut = false;
            const UINT64 hMut = uma_d::HashAndProbePageForDomain(
                reinterpret_cast<const std::byte*>(mem.ptr), 4096u, nzMut, true);
            mem.ptr[off] ^= 0x80u;
            if (!nzMut || hMut == hBase) {
                std::printf("FAIL: PHASE21 WB hash missed 1-byte mutation at off=%zu\n", off);
                return 1;
            }
        }
        // Unaligned tail size with (sz % 128) >= 64 and zero tail (e.g. 0x5C0): verify
        // the 32B tail loop never cancels v0 accumulator lanes on offset 4.
        {
            std::array<uint8_t, 0x5C0u> tailBuf{};
            tailBuf[0] = 0xAAu;
            bool nzT0 = false, nzT1 = false;
            const UINT64 hT0 = uma_d::HashAndProbePageForDomain(
                reinterpret_cast<const std::byte*>(tailBuf.data()), tailBuf.size(), nzT0, true);
            tailBuf[4] = 0x77u;
            const UINT64 hT1 = uma_d::HashAndProbePageForDomain(
                reinterpret_cast<const std::byte*>(tailBuf.data()), tailBuf.size(), nzT1, true);
            if (!nzT0 || !nzT1 || hT0 == hT1) {
                std::puts("FAIL: PHASE21 WB AVX2 hash 32B tail loop cancelled v0 at offset 4");
                return 1;
            }
        }
        // Multi-page HashAndProbeBlockPagesGuarded must match page-by-page HashAndProbePageForDomain bit-for-bit.
        UINT64 blkHashes[4]{};
        if (!uma_d::HashAndProbeBlockPagesGuarded(
                reinterpret_cast<UINT64>(mem.ptr), 4u, 137u, true, blkHashes)) {
            std::puts("FAIL: PHASE21 HashAndProbeBlockPagesGuarded failed");
            return 1;
        }
        for (size_t p = 0u; p < 4u; ++p) {
            const size_t pLen = (p == 3u) ? 137u : 4096u;
            bool nzP = false;
            const UINT64 hP = uma_d::HashAndProbePageForDomain(
                reinterpret_cast<const std::byte*>(mem.ptr + p * 4096u), pLen, nzP, true);
            if (blkHashes[p] != hP) {
                std::printf("FAIL: PHASE21 multi-page WB hash mismatch at page=%zu\n", p);
                return 1;
            }
        }
    }

    // Part B: HashCbvCpuBytesDirect bit-exact parity with HashCbvTitleBytes and mutation sensitivity.
    {
        struct PrivCbv21 {
            uint8_t* ptr = nullptr;
            ~PrivCbv21() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
        } cbvMem;
        cbvMem.ptr = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 8192u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!cbvMem.ptr) {
            std::puts("FAIL: PHASE21 CBV VirtualAlloc failed");
            return 1;
        }
        for (size_t i = 0u; i < 8192u; ++i) {
            cbvMem.ptr[i] = static_cast<uint8_t>((i * 73u + 19u) & 0xFFu);
        }
        const UINT64 va = reinterpret_cast<UINT64>(cbvMem.ptr);
        const UINT cbvSizes[]{16u, 48u, 64u, 256u, 1024u, 4096u};
        for (UINT sz : cbvSizes) {
            const uint64_t hTitle = Bridge::HashCbvTitleBytesForTesting(va, sz);
            const uint64_t hDirect = Bridge::HashCbvCpuBytesDirectForTesting(va, va, sz);
            if (hTitle == 0ull || hTitle != hDirect) {
                std::printf("FAIL: PHASE21 HashCbvCpuBytesDirect mismatch sz=%u (title=%llu direct=%llu)\n",
                    sz, static_cast<unsigned long long>(hTitle), static_cast<unsigned long long>(hDirect));
                return 1;
            }
            cbvMem.ptr[sz - 1u] ^= 0x3Cu;
            const uint64_t hMut = Bridge::HashCbvCpuBytesDirectForTesting(va, va, sz);
            cbvMem.ptr[sz - 1u] ^= 0x3Cu;
            if (hMut == 0ull || hMut == hDirect) {
                std::printf("FAIL: PHASE21 HashCbvCpuBytesDirect missed mutation sz=%u\n", sz);
                return 1;
            }
        }
        if (Bridge::HashCbvCpuBytesDirectForTesting(0ull, va, 256u) != 0ull ||
            Bridge::HashCbvCpuBytesDirectForTesting(va, 0x100ull, 256u) != 0ull ||
            Bridge::HashCbvCpuBytesDirectForTesting(va, va, 0u) != 0ull) {
            std::puts("FAIL: PHASE21 HashCbvCpuBytesDirect did not reject invalid inputs");
            return 1;
        }
    }

    // Part C: O(unarmed + forceDirty) mirror RO fast path handles ClearLastSyncedTokenSig on an armed block
    // while keeping all clean armed blocks armed and skipped in O(1).
    if (pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
        const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
        const auto createDevice = d3d12Dll
            ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3d12Dll, "D3D12CreateDevice"))
            : nullptr;
        ComPtr<ID3D12Device> device;
        if (createDevice &&
            SUCCEEDED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) &&
            device) {
            auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
            struct PrivAlloc21 {
                uint8_t* ptr = nullptr;
                ~PrivAlloc21() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
            } visMem;
            constexpr UINT kPages = 8u;
            constexpr SIZE_T kBytes = SIZE_T{kPages} * 65536u;
            for (uintptr_t va = 0x2430000000ull; va < 0x2450000000ull; va += 0x100000ull) {
                bool clean = true;
                for (UINT p = 0u; p < kPages; ++p) {
                    const auto st = roGuard.QueryPageState(static_cast<uint64_t>(va + SIZE_T{p} * 65536u));
                    if (st.armed || st.backedOff || st.faultCooldownActive || st.faultCount != 0u) {
                        clean = false;
                        break;
                    }
                }
                if (!clean) continue;
                visMem.ptr = static_cast<uint8_t*>(VirtualAlloc(
                    reinterpret_cast<void*>(va), kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                if (visMem.ptr) break;
            }
            if (!visMem.ptr) {
                visMem.ptr = static_cast<uint8_t*>(VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            }
            if (!visMem.ptr) {
                std::puts("FAIL: PHASE21 Part C VirtualAlloc failed");
                return 1;
            }
            const UINT inc = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
            const UINT visSlots = static_cast<UINT>(kBytes / sizeof(Bridge::CpuMirrorToken));
            const UINT64 visBase = reinterpret_cast<UINT64>(visMem.ptr);
            std::vector<Bridge::CpuMirrorToken> cpuToks(2u);
            const UINT64 cpuBase = reinterpret_cast<UINT64>(cpuToks.data());

            Bridge bridge(device.Get());
            bridge.SetCpuCopyMirrorEnabled(true);
            Bridge::HeapOptions cpuOpts{}, visOpts{};
            cpuOpts.xboxCpu = {cpuBase, inc};
            cpuOpts.mirrorXboxCpu = true;
            visOpts.xboxCpu = {visBase, inc};
            visOpts.xboxGpu = {visBase, inc};
            visOpts.mirrorXboxCpu = true;
            D3D12_DESCRIPTOR_HEAP_DESC cpuHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
            D3D12_DESCRIPTOR_HEAP_DESC visHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, visSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
            std::unique_ptr<Bridge::Heap> cpuHeap, visHeap;
            D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            ComPtr<ID3D12Resource> buf0;
            if (FAILED(bridge.CreateHeap(cpuHd, cpuOpts, cpuHeap)) ||
                FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap ||
                FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(buf0.GetAddressOf())))) {
                std::puts("FAIL: PHASE21 Part C setup failed");
                return 1;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srvDesc.Buffer.NumElements = 1024u;
            srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            if (FAILED(bridge.CreateShaderResourceView(buf0.Get(), &srvDesc, {static_cast<SIZE_T>(cpuBase)}))) {
                std::puts("FAIL: PHASE21 Part C CreateShaderResourceView failed");
                return 1;
            }
            std::memcpy(visMem.ptr, &cpuToks[0], sizeof(Bridge::CpuMirrorToken));
            // Sync + 2 quiet submits arm all direct-visible blocks.
            (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false);
            (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false);
            (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false);
            const uint64_t armedBefore = visHeap->MirrorRoArmedCount();
            if (armedBefore < 4ull || visHeap->MirrorRoUnarmedCount() != 0u) {
                std::printf("FAIL: PHASE21 Part C expected >=4 armed / 0 unarmed, got %llu / %zu\n",
                    static_cast<unsigned long long>(armedBefore), visHeap->MirrorRoUnarmedCount());
                return 1;
            }
            // Clear token sig on slot 0 (inside armed block 0) -> sets anySigCleared + forceDirtyBits[0].
            // O(unarmed + forceDirty) fast path must re-sync slot 0 while keeping all blocks armed!
            visHeap->ClearLastSyncedTokenSig(0u, true);
            const UINT resynced = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false);
            if (resynced < 1u || visHeap->MirrorRoArmedCount() != armedBefore || visHeap->MirrorRoUnarmedCount() != 0u) {
                std::printf("FAIL: PHASE21 Part C armed forceDirty resync failed (resynced=%u armed=%llu/%llu unarmed=%zu)\n",
                    resynced, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
                    static_cast<unsigned long long>(armedBefore), visHeap->MirrorRoUnarmedCount());
                return 1;
            }
            // Phase 22: targeted fault disarm on armed block 2 must disarm ONLY block 2 and
            // keep all other armed blocks armed via CollectFaultPagesOverlapRangesSince!
            std::memcpy(visMem.ptr + (2u * 2048u) * sizeof(Bridge::CpuMirrorToken),
                &cpuToks[0], sizeof(Bridge::CpuMirrorToken));
            const UINT faultSynced = bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, visSlots, false);
            if (faultSynced < 1u || visHeap->MirrorRoArmedCount() != (armedBefore - 1ull) ||
                visHeap->MirrorRoUnarmedCount() != 1u) {
                std::printf("FAIL: PHASE22 targeted fault disarm failed (synced=%u armed=%llu/%llu unarmed=%zu)\n",
                    faultSynced, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
                    static_cast<unsigned long long>(armedBefore - 1ull), visHeap->MirrorRoUnarmedCount());
                return 1;
            }
            visHeap.reset();

            // Phase 22 Part D: UnalignedRawShadowCache placed-heap sub-alloc + recycled free-list reuse
            // + MakeNullDeferredTexSrvDesc ArraySize=6 / _SRGB neutral texture verification.
            {
                pc_compat::memory::UnalignedRawShadowCache shCache;
                ComPtr<ID3D12Resource> sh1, sh2;
                if (!shCache.GetOrCreate(device.Get(), buf0.Get(), 4ull, 1024ull, false, sh1, false) || !sh1) {
                    std::puts("FAIL: PHASE22 UnalignedRawShadowCache initial placed GetOrCreate failed");
                    return 1;
                }
                ID3D12Resource* const firstPtr = sh1.Get();
                sh1.Reset();
                if (!shCache.ForgetResource(buf0.Get())) {
                    std::puts("FAIL: PHASE22 UnalignedRawShadowCache ForgetResource failed");
                    return 1;
                }
                // Phase 23: soft TrimTo(>0) must preserve placed buffers in freeBuckets_!
                (void)shCache.TrimTo(65536ull);
                if (!shCache.GetOrCreate(device.Get(), buf0.Get(), 20ull, 2048ull, false, sh2, false) || !sh2) {
                    std::puts("FAIL: PHASE22 UnalignedRawShadowCache recycled GetOrCreate failed");
                    return 1;
                }
                const auto shStats = shCache.SnapshotStats();
                if (sh2.Get() != firstPtr || shStats.recycled < 1ull || shStats.placed < 1ull) {
                    std::printf("FAIL: PHASE22/23 UnalignedRawShadowCache recycle failed (same=%d pl=%llu rec=%llu com=%llu)\n",
                        sh2.Get() == firstPtr ? 1 : 0,
                        static_cast<unsigned long long>(shStats.placed),
                        static_cast<unsigned long long>(shStats.recycled),
                        static_cast<unsigned long long>(shStats.committed));
                    return 1;
                }
                sh2.Reset();
                (void)shCache.TrimTo(0ull);

                // Phase 24: verify LIVE ScarlettDescriptorBridge::UnalignedRawBufferShadowPool uses
                // geometric DEFAULT ID3D12Heap CreatePlacedResource (placed >= 2, committed == 0 for <= 4 MiB),
                // recycles across ForgetMirroredResource + soft Trim, and tears down cleanly on Trim(0).
                {
                    ComPtr<ID3D12Resource> liveSh1, liveSh2, liveSh3;
                    if (!bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 4ull, 1024ull, false, liveSh1) || !liveSh1 ||
                        !bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 20ull, 2048ull, false, liveSh2) || !liveSh2) {
                        std::puts("FAIL: PHASE24 live UnalignedRawBufferShadowPool placed Acquire failed");
                        return 1;
                    }
                    const auto stPlaced = bridge.SnapshotUnalignedRawShadowStats();
                    if (stPlaced.placed < 2ull || stPlaced.committed != 0ull) {
                        std::printf("FAIL: PHASE24 live UnalignedRawBufferShadowPool did not use placed heaps (pl=%llu com=%llu)\n",
                            static_cast<unsigned long long>(stPlaced.placed),
                            static_cast<unsigned long long>(stPlaced.committed));
                        return 1;
                    }
                    ID3D12Resource* const p1 = liveSh1.Get();
                    ID3D12Resource* const p2 = liveSh2.Get();
                    liveSh1.Reset();
                    liveSh2.Reset();
                    bridge.ForgetMirroredResource(buf0.Get(), true, false);
                    (void)bridge.TrimUnalignedRawBufferShadows(65536ull);
                    if (!bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 36ull, 4096ull, false, liveSh3) || !liveSh3) {
                        std::puts("FAIL: PHASE24 live UnalignedRawBufferShadowPool recycled Acquire failed");
                        return 1;
                    }
                    const auto stRec = bridge.SnapshotUnalignedRawShadowStats();
                    if ((liveSh3.Get() != p1 && liveSh3.Get() != p2) || stRec.recycled < 1ull || stRec.committed != 0ull) {
                        std::printf("FAIL: PHASE24 live UnalignedRawBufferShadowPool did not recycle placed buffer (rec=%llu com=%llu)\n",
                            static_cast<unsigned long long>(stRec.recycled),
                            static_cast<unsigned long long>(stRec.committed));
                        return 1;
                    }
                    liveSh3.Reset();
                    // Phase 24B: verify non-exclusive (externally held) placed shadow forgotten via
                    // ForgetMirroredResource is retained in shard.detached and recycles once the
                    // external COM ref drops, without leaking its placed heap slot.
                    // Use 100 KiB (128 KiB bucket) so freeBuckets_[1] starts completely empty.
                    {
                        ComPtr<ID3D12Resource> heldSh, recSh;
                        if (!bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 80ull, 100ull * 1024ull, false, heldSh) || !heldSh) {
                            std::puts("FAIL: PHASE24B Acquire heldSh failed");
                            return 1;
                        }
                        ID3D12Resource* const pHeld = heldSh.Get();
                        const auto stBeforeDet = bridge.SnapshotUnalignedRawShadowStats();
                        // Forget while heldSh still holds refcount > 1 (simulates in-flight GPU keepAlive).
                        bridge.ForgetMirroredResource(buf0.Get(), true, false);
                        // Now release external ref so shard.detached reclaims pHeld into freeBuckets_.
                        heldSh.Reset();
                        if (!bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 96ull, 100ull * 1024ull, false, recSh) || !recSh) {
                            std::puts("FAIL: PHASE24B Acquire recSh failed");
                            return 1;
                        }
                        const auto stAfterDet = bridge.SnapshotUnalignedRawShadowStats();
                        if (recSh.Get() != pHeld ||
                            stAfterDet.recycled < stBeforeDet.recycled + 1ull ||
                            stAfterDet.placed != stBeforeDet.placed ||
                            stAfterDet.committed != 0ull) {
                            std::printf("FAIL: PHASE24B non-exclusive placed shadow did not recycle via detached "
                                "(same=%d rec=%llu->%llu pl=%llu->%llu com=%llu)\n",
                                recSh.Get() == pHeld ? 1 : 0,
                                static_cast<unsigned long long>(stBeforeDet.recycled),
                                static_cast<unsigned long long>(stAfterDet.recycled),
                                static_cast<unsigned long long>(stBeforeDet.placed),
                                static_cast<unsigned long long>(stAfterDet.placed),
                                static_cast<unsigned long long>(stAfterDet.committed));
                            return 1;
                        }
                        recSh.Reset();
                    }
                    // Phase 25: verify > 4 MiB (6 MiB) unaligned shadow uses placed heap (8 MiB bucket, 0 committed!).
                    ComPtr<ID3D12Resource> liveSh6M;
                    if (!bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 64ull, 6ull * 1024ull * 1024ull, false, liveSh6M) || !liveSh6M) {
                        std::puts("FAIL: PHASE25 live UnalignedRawBufferShadowPool 6 MiB placed Acquire failed");
                        return 1;
                    }
                    const auto st6M = bridge.SnapshotUnalignedRawShadowStats();
                    if (st6M.placed < stRec.placed + 1ull || st6M.committed != 0ull) {
                        std::printf("FAIL: PHASE25 6 MiB shadow fell back to committed (pl=%llu->%llu com=%llu)\n",
                            static_cast<unsigned long long>(stRec.placed),
                            static_cast<unsigned long long>(st6M.placed),
                            static_cast<unsigned long long>(st6M.committed));
                        return 1;
                    }
                    liveSh6M.Reset();
                    (void)bridge.TrimUnalignedRawBufferShadows(0ull);
                }

                Bridge::DeferredUmaTexMirrorDesc arrSrgb{};
                arrSrgb.viewFmt = DXGI_FORMAT_BC7_UNORM_SRGB;
                arrSrgb.viewDim = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                arrSrgb.expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                arrSrgb.depthOrArray = 6u;
                const D3D12_SHADER_RESOURCE_VIEW_DESC nullArrDesc = Bridge::MakeNullDeferredTexSrvDescForTesting(arrSrgb);
                if (nullArrDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                    nullArrDesc.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DARRAY ||
                    nullArrDesc.Texture2DArray.ArraySize != 6u) {
                    std::printf("FAIL: PHASE22 MakeNullDeferredTexSrvDesc mismatch (fmt=%u arr=%u)\n",
                        static_cast<UINT>(nullArrDesc.Format), nullArrDesc.Texture2DArray.ArraySize);
                    return 1;
                }
                ID3D12Resource* const neutUnorm = bridge.ResolveNeutralDeferredTexResourceForTesting(
                    D3D12_SRV_DIMENSION_TEXTURE2DARRAY, DXGI_FORMAT_R8G8B8A8_UNORM);
                ID3D12Resource* const neutSrgb = bridge.ResolveNeutralDeferredTexResourceForTesting(
                    D3D12_SRV_DIMENSION_TEXTURE2DARRAY, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
                if (!neutUnorm || !neutSrgb || neutUnorm == neutSrgb) {
                    std::puts("FAIL: PHASE22 ResolveNeutralDeferredTexResource UNORM/SRGB parity failed");
                    return 1;
                }
                // Verify EncodeBufferStride preserves VIEW_INTEGER (bit 31) and VIEW_SIGNED (bit 30) with non-zero stride.
                const UINT u16Stride = Bridge::EncodeBufferStride(DXGI_FORMAT_R16G16B16A16_UINT, 8u, false);
                const UINT s16Stride = Bridge::EncodeBufferStride(DXGI_FORMAT_R16G16B16A16_SINT, 8u, false);
                if ((u16Stride & 0x80000000u) == 0u || (u16Stride & 0x40000000u) != 0u ||
                    (s16Stride & 0xC0000000u) != 0xC0000000u) {
                    std::printf("FAIL: PHASE22 EncodeBufferStride lost integer/signed bits (u=0x%08X s=0x%08X)\n",
                        u16Stride, s16Stride);
                    return 1;
                }
            }
        }
    }

    std::puts("PASS: PHASE21/22 WB AVX2 hash, CRC32C CBV, fault-targeted mirrorScan, placed shadow pool, sRGB neutral tex & t252 stride verified");
    return 0;
}

static bool CheckComputeRootSrv(
    pc_compat::d3d12_internal::binding_detail::ComputeRootVaResolveContext& ctx,
    UINT64 titleVa, ID3D12Resource* native, UINT64 remainingBytes, UINT64 nativeOffset = 0ull)
{
    pc_compat::scarlett_compute::ResolvedRootGpuVa out{};
    const bool ok = ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_SRV, out) &&
        out.resource.Get() == native && out.gpuVirtualAddress == native->GetGPUVirtualAddress() + nativeOffset &&
        out.remainingBytes == remainingBytes && !out.isUmaPoolBacked;
    if (!ok) {
        std::printf("  Root SRV got GPUVA=%llX bytes=%llu, expected GPUVA=%llX bytes=%llu\n",
            out.gpuVirtualAddress, out.remainingBytes, native->GetGPUVirtualAddress() + nativeOffset, remainingBytes);
    }
    return ok;
}

static constexpr UINT64 kComputeRootScratchBytes = 4096ull;

static bool CheckComputeRootProjections(ID3D12Device* device, ID3D12Resource* native, UINT64 titleVa)
{
    using namespace pc_compat::d3d12_internal::binding_detail;
    using pc_compat::scarlett_compute::ResolvedRootGpuVa;
    using pc_compat::scarlett_compute::UmaRootBufferPool;
    auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
    constexpr UINT64 kLogicalBytes = 1026ull;
    constexpr UINT64 kNativeOffset = 260ull;
    constexpr UINT64 kZeroOffsetBytes = 512ull;
    const UINT64 zeroOffsetTitleVa = titleVa + 2048ull;
    auto main = registry->RegisterProjectedBuffer(titleVa, kLogicalBytes, native, kNativeOffset);
    auto second = registry->RegisterProjectedBuffer(zeroOffsetTitleVa, kZeroOffsetBytes, native, 0ull);
    if (!main.Valid() || !second.Valid()) return false;

    ComputeRootVaResolveContext ctx{};
    ctx.registry = registry.get();
    ctx.desktopDevice = device;
    UmaRootBufferPool pool(UmaRootBufferPool::kMinTileBytes, 2u * UmaRootBufferPool::kMinTileBytes);
    ctx.umaPool = &pool;
    ResolvedRootGpuVa out{};
    const UINT64 gpuBase = native->GetGPUVirtualAddress();
    // A nonzero backing origin determines desktop CBV alignment, including
    // when the offset relative to the title window is not itself aligned.
    constexpr UINT64 kCbvTitleOffset = 252ull;
    if (!CheckComputeRootSrv(ctx, titleVa, native, kLogicalBytes, kNativeOffset) ||
        !CheckComputeRootSrv(ctx, zeroOffsetTitleVa, native, kZeroOffsetBytes) ||
        !CheckComputeRootSrv(ctx, titleVa + 4ull, native, kLogicalBytes - 4ull, kNativeOffset + 4ull) ||
        !CheckComputeRootSrv(ctx, titleVa, native, kLogicalBytes, kNativeOffset) ||
        ResolveComputeRootGpuVa(&ctx, titleVa + 1024ull, D3D12_ROOT_PARAMETER_TYPE_SRV, out) || !out.hasProjectedBinding ||
        ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_CBV, out) || !out.hasProjectedBinding ||
        !ResolveComputeRootGpuVa(&ctx, titleVa + kCbvTitleOffset, D3D12_ROOT_PARAMETER_TYPE_CBV, out) ||
        out.gpuVirtualAddress != gpuBase + kNativeOffset + kCbvTitleOffset ||
        out.remainingBytes != kLogicalBytes - kCbvTitleOffset) {
        std::printf("  projected root bounds/alignment (gpuVa=%llX remaining=%llu projected=%u)\n",
            out.gpuVirtualAddress, out.remainingBytes, out.hasProjectedBinding ? 1u : 0u);
        return false;
    }

    const bool resolvedUav = ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_UAV, out);
    auto& writes = pc_compat::GpuWrittenResourceTracker::Instance();
    const bool wroteInside = writes.IsRangeWritten(native, kNativeOffset, 4ull);
    const bool wroteBefore = writes.IsRangeWritten(native, 0ull, kNativeOffset);
    const bool wroteAfter = writes.IsRangeWritten(native, kNativeOffset + kLogicalBytes, 4ull);
    const bool correctWriteWindow = resolvedUav && out.gpuVirtualAddress == gpuBase + kNativeOffset &&
        wroteInside && !wroteBefore && !wroteAfter;
    if (!correctWriteWindow) {
        std::printf("  projected root UAV (resolved=%u gpuVa=%llX expected=%llX outside-before=%u inside=%u outside-after=%u)\n",
            resolvedUav ? 1u : 0u, out.gpuVirtualAddress, gpuBase + kNativeOffset,
            wroteBefore ? 1u : 0u, wroteInside ? 1u : 0u, wroteAfter ? 1u : 0u);
        return false;
    }

    // Device-scoped registries start their epochs independently. A resolved
    // address in the previous registry must not survive a switch to this one.
    auto otherRegistry = pc_compat::ScarlettResourceAddressRegistry::Create();
    auto otherMain = otherRegistry->RegisterProjectedBuffer(titleVa, kLogicalBytes, native, kNativeOffset + 512ull);
    auto otherSecond = otherRegistry->RegisterProjectedBuffer(zeroOffsetTitleVa, kZeroOffsetBytes, native, 0ull);
    if (!otherMain.Valid() || !otherSecond.Valid() || otherRegistry->MutationEpoch() != ctx.registryEpoch) return false;
    ctx.registry = otherRegistry.get();
    return CheckComputeRootSrv(ctx, titleVa, native, kLogicalBytes, kNativeOffset + 512ull);
}

static bool CheckInputAssemblerProjections(ID3D12Device* device, ID3D12Resource* native)
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    const auto release = [](void* address) { if (address) VirtualFree(address, 0u, MEM_RELEASE); };
    std::unique_ptr<void, decltype(release)> gpuOnlyTitleVa(
        VirtualAlloc(nullptr, kComputeRootScratchBytes, MEM_RESERVE, PAGE_NOACCESS), release);
    if (!gpuOnlyTitleVa) return false;
    const auto titleVa = reinterpret_cast<UINT64>(gpuOnlyTitleVa.get());
    // Clear any stale ThreadUmaIntervalCache entries from earlier phases' freed MEM_PRIVATE
    // allocations whose VA the OS may hand back to this MEM_RESERVE PAGE_NOACCESS block.
    for (UINT64 off = 0ull; off < kComputeRootScratchBytes; off += 4096ull) {
        pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(titleVa + off);
    }
    constexpr UINT64 kNativeOrigin = 768ull;
    constexpr UINT kWindowBytes = 512u;
    auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
    auto binding = registry->RegisterProjectedBuffer(titleVa, kWindowBytes, native, kNativeOrigin);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> desktop;
    if (!binding.Valid() || FAILED(device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator.Get(), nullptr, IID_PPV_ARGS(&desktop)))) return false;
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(desktop), allocator.Get(), false, nullptr), &ScarlettCommandList::Release);
    if (!list->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return false;
    list->resourceRegistry = registry;

    const UINT64 nativeVa = native->GetGPUVirtualAddress() + kNativeOrigin;
    const D3D12_INDEX_BUFFER_VIEW indices{titleVa + 4ull, 6u, DXGI_FORMAT_R16_UINT};
    ScarlettCommandList::SetIndexBufferX(list.get(), &indices);
    D3D12_INDEX_BUFFER_VIEW resolvedIndices{};
    ID3D12Resource* nativeIndices = nullptr;
    if (FAILED(list->recordingStatus) || !translated_gfx_detail::StageTranslatedIndexBuffer(
            *list, resolvedIndices, &nativeIndices) || nativeIndices != native ||
        resolvedIndices.BufferLocation != nativeVa + 4ull || resolvedIndices.SizeInBytes != indices.SizeInBytes) return false;

    const D3D12_VERTEX_BUFFER_VIEW vertices{titleVa + 4ull, kWindowBytes, sizeof(UINT32)};
    ScarlettCommandList::SetVertexBuffersX(list.get(), 0u, 1u, &vertices);
    pc_compat::translated_shader_cache::TranslatedGraphicsPlan plan{};
    plan.inputElements.push_back({0u, 0u, DXGI_FORMAT_R32_UINT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA});
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> resolvedVertices{};
    UINT first = 0u, count = 0u;
    if (!translated_gfx_detail::StageTranslatedVertexBuffers(*list, plan, resolvedVertices, first, count) ||
        first != 0u || count != 1u || resolvedVertices[0].BufferLocation != nativeVa + 4ull ||
        resolvedVertices[0].SizeInBytes != kWindowBytes - 4u) return false;

    const D3D12_INDEX_BUFFER_VIEW pastEnd{titleVa + kWindowBytes - 2ull, 6u, DXGI_FORMAT_R16_UINT};
    ScarlettCommandList::SetIndexBufferX(list.get(), &pastEnd);
    return list->recordingStatus == E_NOINTERFACE;
}

static bool CheckRegistryRootResolveOptions(
    pc_compat::ScarlettResourceAddressRegistry& registry, UINT64 baseVa, ID3D12Resource* native)
{
    using Registry = pc_compat::ScarlettResourceAddressRegistry;
    constexpr UINT64 kChildOffset = 256ull;
    constexpr UINT64 kChildBytes = 512ull;
    const UINT64 childVa = baseVa + kChildOffset;
    auto childDesc = native->GetDesc();
    // The registry uses the planned buffer width to size a lazy registration.
    childDesc.Width = kChildBytes;
    auto parent = registry.Register(baseVa, kComputeRootScratchBytes, native);
    // A lazy proxy can reach refcount zero before its registration is removed.
    // Deny reference acquisition to exercise that window without a timing race.
    auto retiringProxy = registry.RegisterLazy(childVa, kChildBytes, native, childDesc, nullptr,
        +[](ID3D12Resource*) noexcept { return false; });
    if (!parent.Valid() || !retiringProxy.Valid()) return false;

    Registry::ResolveOptions withReferences{};
    withReferences.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    auto nativeOnly = withReferences;
    nativeOnly.includeProxy = false;
    auto metadataOnly = nativeOnly;
    metadataOnly.includeNative = false;
    auto proxyOnly = withReferences;
    proxyOnly.includeNative = false;

    Registry::SpanMetadata metadata{};
    Registry::ResolvedEntry hit{};
    if (!registry.TryPeekAnyMetadata(childVa, metadata, D3D12_RESOURCE_DIMENSION_BUFFER) ||
        !metadata.exactBase || !registry.ResolveAny(childVa, hit, withReferences) ||
        hit.exactBase || hit.native.Get() != native || hit.offset != kChildOffset) {
        return false;
    }
    if (!registry.ResolveAny(childVa, hit, metadataOnly) || !hit.exactBase ||
        hit.backingBytes != kChildBytes || hit.native || hit.proxy) {
        return false;
    }
    if (!registry.ResolveAny(childVa, hit, nativeOnly) || !hit.exactBase || hit.native || hit.proxy ||
        !registry.ResolveAny(childVa, hit, proxyOnly) || hit.exactBase || hit.native || hit.proxy) {
        return false;
    }

    retiringProxy.Reset();
    auto liveProxy = registry.RegisterLazy(childVa, kChildBytes, native, childDesc);
    return liveProxy.Valid() &&
        registry.ResolveAny(childVa, hit, nativeOnly) && hit.exactBase && !hit.proxy &&
        registry.ResolveAny(childVa, hit, withReferences) && hit.exactBase &&
        hit.proxy.Get() == native && !hit.native && hit.backingBytes == kChildBytes;
}

static bool CheckComputeRootUmaFallback(ID3D12Device* device,
    pc_compat::ScarlettResourceAddressRegistry& registry, ID3D12Resource* native)
{
    using namespace pc_compat::d3d12_internal::binding_detail;
    using namespace pc_compat::scarlett_compute;
    auto release = [](void* p) { if (p) VirtualFree(p, 0u, MEM_RELEASE); };
    std::unique_ptr<void, decltype(release)> scratch(
        VirtualAlloc(nullptr, kComputeRootScratchBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), release);
    if (!scratch) return false;
    const UINT64 titleVa = reinterpret_cast<UINT64>(scratch.get());
    ComputeRootVaResolveContext ctx{};
    ctx.registry = &registry;
    ctx.desktopDevice = device;
    ResolvedRootGpuVa ignored{};
    // Seed an exact negative decision before registering a native resource at
    // this address. The same context must observe both registration changes.
    if (ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_SRV, ignored)) {
        std::puts("FAIL: PHASE26 unregistered SRV resolved without a UMA pool");
        return false;
    }
    {
        auto registered = registry.Register(titleVa, kComputeRootScratchBytes, native);
        if (!registered.Valid() || !CheckComputeRootSrv(ctx, titleVa, native, kComputeRootScratchBytes)) {
            std::puts("FAIL: PHASE26 Compute Root missed the new exact 4 KiB registration");
            return false;
        }
    }
    if (ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_SRV, ignored)) {
        std::puts("FAIL: PHASE26 Compute Root kept the removed registration");
        return false;
    }

    UmaRootBufferPool pool(UmaRootBufferPool::kMinTileBytes, 2u * UmaRootBufferPool::kMinTileBytes);
    ctx.umaPool = &pool;
    const auto checkStagedCbv = [&](uint32_t marker, ResolvedRootGpuVa& out) {
        std::memcpy(scratch.get(), &marker, sizeof(marker));
        if (!ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_CBV, out) ||
            !out.resource || out.isUmaPoolBacked || out.remainingBytes < sizeof(marker)) {
            return false;
        }
        D3D12_HEAP_PROPERTIES props{};
        if (FAILED(out.resource->GetHeapProperties(&props, nullptr)) || props.Type != D3D12_HEAP_TYPE_UPLOAD) {
            return false;
        }
        const auto base = out.resource->GetGPUVirtualAddress();
        if (out.desc.Width < sizeof(marker) || out.gpuVirtualAddress < base ||
            out.gpuVirtualAddress - base > out.desc.Width - sizeof(marker)) {
            return false;
        }
        const SIZE_T offset = static_cast<SIZE_T>(out.gpuVirtualAddress - base);
        const D3D12_RANGE read{offset, offset + sizeof(marker)};
        void* mapped = nullptr;
        if (FAILED(out.resource->Map(0u, &read, &mapped)) || !mapped) return false;
        uint32_t staged = 0u;
        std::memcpy(&staged, static_cast<const uint8_t*>(mapped) + offset, sizeof(staged));
        const D3D12_RANGE noWrite{0u, 0u};
        out.resource->Unmap(0u, &noWrite);
        return staged == marker;
    };
    ResolvedRootGpuVa firstCbv{}, updatedCbv{};
    if (!checkStagedCbv(0x49EDAC71u, firstCbv) || !checkStagedCbv(0x5A0BDB38u, updatedCbv) ||
        firstCbv.gpuVirtualAddress == updatedCbv.gpuVirtualAddress) {
        std::puts("FAIL: PHASE26 Compute Root did not stage both UMA CBV snapshots");
        return false;
    }
    if (!CheckRegistryRootResolveOptions(registry, titleVa, native)) {
        std::puts("FAIL: PHASE26 ResolveAny did not preserve the selected span for each reference option");
        return false;
    }
    return true;
}

static int TestProjectedUmaRefresh()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;

    constexpr UINT64 pageBytes = 4096ull;
    constexpr UINT64 totalBytes = 3u * pageBytes;
    constexpr UINT64 nativeA = 2u * pageBytes;
    constexpr UINT64 nativeB = pageBytes;
    constexpr UINT32 seed = 0x5A26CAFEu;
    const auto check = [](bool ok, const char* message) {
        if (!ok) std::printf("FAIL: PHASE26 projected UMA %s\n", message);
        return ok;
    };
    struct TitlePages {
        void* memory = VirtualAlloc(nullptr, totalBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        ~TitlePages() { if (memory) VirtualFree(memory, 0u, MEM_RELEASE); }
    } title;
    if (!title.memory) return 2;
    const auto titleA = reinterpret_cast<UINT64>(title.memory);
    const auto titleB = titleA + pageBytes;
    const auto titleRetired = titleB + pageBytes;
    auto* const a = reinterpret_cast<UINT32*>(titleA);
    auto* const b = reinterpret_cast<UINT32*>(titleB);
    a[0] = 0xA26A0001u;
    a[2] = 0xBAADC0DEu; // Stale CPU value at the GPU-owned word.
    b[0] = 0xB26B0001u;
    *reinterpret_cast<UINT32*>(titleRetired) = 0xBAADC0DEu;

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return 2;
    const auto makeBuffer = [&](D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES state,
                                ComPtr<ID3D12Resource>& out) {
        const D3D12_HEAP_PROPERTIES heap{heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, totalBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            state, nullptr, IID_PPV_ARGS(&out)));
    };
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    ComPtr<ID3D12Resource> parent, upload, readback;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (!makeBuffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, parent) ||
        !makeBuffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload) ||
        !makeBuffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback) ||
        FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return 2;
    struct RefreshCleanup {
        ID3D12GraphicsCommandList* list;
        ID3D12Resource* native;
        ~RefreshCleanup()
        {
            ForgetUmaListRefs(list);
            ForgetUmaRefreshedBuffer(native);
            GpuWrittenResourceTracker::Instance().ForgetResource(native);
        }
    } cleanup{list.Get(), parent.Get()};

    auto registry = ScarlettResourceAddressRegistry::Create();
    if (!registry) return 2;
    auto viewA = registry->RegisterProjectedBuffer(titleA, pageBytes, parent.Get(), nativeA);
    auto viewB = registry->RegisterProjectedBuffer(titleB, pageBytes, parent.Get(), nativeB);
    auto retired = registry->RegisterProjectedBuffer(titleRetired, pageBytes, parent.Get(), 0ull);
    if (!viewA.Valid() || !viewB.Valid() || !retired.Valid()) return 2;

    UINT64 fenceValue = 0ull;
    const auto submit = [&](UmaBufferPrologueUpload* prologue = nullptr) {
        ID3D12CommandList* lists[]{prologue ? prologue->list.Get() : nullptr, list.Get()};
        const bool hasPrologue = lists[0] != nullptr;
        queue->ExecuteCommandLists(hasPrologue ? 2u : 1u, lists + (hasPrologue ? 0u : 1u));
        if (prologue) FinishUmaBufferPrologueUpload(*prologue, /*nativeExecuted=*/true);
        ++fenceValue;
        return SUCCEEDED(queue->Signal(fence.Get(), fenceValue)) &&
            SUCCEEDED(fence->SetEventOnCompletion(fenceValue, nullptr));
    };
    const auto reset = [&]() {
        return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr));
    };
    void* mapped = nullptr;
    const D3D12_RANGE noAccess{0u, 0u};
    const D3D12_RANGE allBytes{0u, totalBytes};
    if (FAILED(upload->Map(0u, &noAccess, &mapped)) || !mapped) return 2;
    std::fill_n(static_cast<UINT32*>(mapped), totalBytes / sizeof(UINT32), seed);
    upload->Unmap(0u, &allBytes);
    list->CopyBufferRegion(parent.Get(), 0u, upload.Get(), 0u, totalBytes);
    if (FAILED(list->Close()) || !submit() || !reset()) return 2;
    // Keep one word of the GPU-written seed owned by the GPU while refreshing
    // the CPU-owned neighbor in the same guest page.
    auto& tracker = GpuWrittenResourceTracker::Instance();
    tracker.MarkWritten(parent.Get(), nativeA + 8u, nativeA + 12u);

    const auto readWords = [&](UINT32 wantA, UINT32 wantB) {
        if (FAILED(readback->Map(0u, &allBytes, &mapped)) || !mapped) return false;
        const auto* const words = static_cast<const UINT32*>(mapped);
        const auto* const outA = words + nativeA / sizeof(UINT32);
        const auto* const outB = words + nativeB / sizeof(UINT32);
        const bool ok = words[0] == seed && outA[0] == wantA && outA[1] == 0u &&
            outA[2] == seed && outB[0] == wantB &&
            tracker.IsRangeWritten(parent.Get(), nativeA + 8u, sizeof(UINT32));
        if (!ok) std::printf("  native prefix=%08X A=(%08X %08X %08X) B=%08X\n",
                             words[0], outA[0], outA[1], outA[2], outB[0]);
        readback->Unmap(0u, &noAccess);
        return ok;
    };
    std::vector<ComPtr<ID3D12Resource>> transfers;
    UmaBufferRefreshContext refresh{};
    refresh.device = device.Get();
    refresh.resourceRegistry = registry.get();
    refresh.cmdList = list.Get();
    refresh.transferResources = &transfers;
    if (!check(RefreshRegisteredUmaBufferAtVa(refresh, parent.Get(), titleA, pageBytes, viewA.Token()).DidSync(),
               "immediate projected upload")) return 1;
    list->CopyBufferRegion(readback.Get(), 0u, parent.Get(), 0u, totalBytes);
    if (FAILED(list->Close()) || !submit() || !check(readWords(a[0], seed), "immediate GPU readback") || !reset()) return 1;
    transfers.clear();

    a[0] = 0xA26A0002u;
    refresh.deferGpuCopyToPrologue = true;
    refresh.deferSyncToSubmit = true;
    refresh.listKey = list.Get();
    refresh.listIdentity = 26021u;
    refresh.listGeneration = 1u;
    const auto defer = [&](UINT64 titleVa, UINT64 token) {
        return RefreshRegisteredUmaBufferAtVa(refresh, parent.Get(), titleVa, pageBytes, token).status ==
            UmaBufferRefreshStatus::UpToDate;
    };
    if (!check(defer(titleA, viewA.Token()) && defer(titleB, viewB.Token()) &&
               defer(titleRetired, retired.Token()), "record three distinct view tokens")) return 1;
    const UINT64 retiredToken = retired.Token();
    static_cast<void>(retired.Reset());
    auto replacement = registry->RegisterProjectedBuffer(titleRetired, pageBytes, parent.Get(), 0ull);
    if (!check(replacement.Valid() &&
               RefreshRegisteredUmaBufferAtVa(refresh, parent.Get(), titleRetired, pageBytes, retiredToken).status ==
                   UmaBufferRefreshStatus::SkippedInvalid, "reject the replaced token")) return 1;
    list->CopyBufferRegion(readback.Get(), 0u, parent.Get(), 0u, totalBytes);
    if (FAILED(list->Close())) return 2;
    const UmaSubmittedListKey key{list.Get(), refresh.listIdentity};
    UmaBufferPrologueUpload prologue{};
    if (!check(SUCCEEDED(PrepareTestUmaPrologueForLists(device.Get(), qd.Type, std::span(&key, 1u), prologue)) &&
               prologue.copyCount >= 2u, "record both live uploads in the prologue") ||
        !submit(&prologue) || !check(readWords(a[0], b[0]), "deferred GPU readback")) return 1;
    std::puts("PASS: PHASE26 projected UMA immediate and deferred uploads preserve native offsets and GPU ownership");

    // Exercise the ordinary descriptor-table path through the title SRV writer.
    // Two views of A overlap, while B uses the same native backing with a different token.
    if (!reset()) return 2;
    using Bridge = ScarlettDescriptorBridge;
    ScarlettDevice writer{};
    writer.desktop = device;
    writer.resourceRegistry = registry;
    writer.srvBacking = ScarlettSrvBackingResolver::Create(device.Get(), registry);
    writer.descriptors = std::make_shared<Bridge>(device.Get(), registry);
    if (!writer.srvBacking) return 2;
    auto& bridge = *writer.descriptors;
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(63u, 0u);
    constexpr UINT kSlots = 128u;
    constexpr UINT kStart = 80u;
    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    std::array<Bridge::CpuMirrorToken, kSlots> descriptors{};
    const UINT64 heapTitle = reinterpret_cast<UINT64>(descriptors.data());
    const UINT64 tableTitle = heapTitle + UINT64{kStart} * increment;
    Bridge::HeapOptions options{};
    options.xboxCpu = {heapTitle, increment};
    options.xboxGpu = options.xboxCpu;
    options.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (increment != sizeof(Bridge::CpuMirrorToken) || FAILED(bridge.CreateHeap(heapDesc, options, heap)) ||
        !heap || kStart < heap->DirectVisibleCount()) return 2;
    auto resourceInfo = parent->GetDesc();
    resourceInfo.Width = pageBytes;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer = {0u, static_cast<UINT>(pageBytes / sizeof(UINT32)), 0u, D3D12_BUFFER_SRV_FLAG_RAW};
    const auto writeSrv = [&](UINT slot, UINT64 titleVa) {
        static_assert(sizeof(srv) == 0x28u);
        std::array<uint8_t, 64u> payload{};
        std::memcpy(payload.data(), &srv, sizeof(srv));
        std::memcpy(payload.data() + sizeof(srv), &titleVa, sizeof(titleVa));
        ScarlettDevice::WriteShaderResourceViewX(&writer, &resourceInfo, payload.data(),
            static_cast<SIZE_T>(tableTitle + UINT64{slot} * increment));
    };
    writeSrv(0u, titleA);
    writeSrv(1u, titleB);
    srv.Buffer.FirstElement = 4u;
    srv.Buffer.NumElements = 1u;
    writeSrv(2u, titleA);
    D3D12_GPU_DESCRIPTOR_HANDLE tableGpu{};
    ComPtr<Bridge::DynamicTableLease> tableLease;
    if (!check(SUCCEEDED(bridge.ResolveGpuTableForTranslated(
                   tableTitle, 3u, tableGpu, nullptr, nullptr, nullptr, &tableLease, true)) &&
               tableLease && !tableLease->HasUnresolvedSlot(), "publish the projected SRV table")) return 1;

    a[0] = 0xA26A0003u;
    b[0] = 0xB26B0002u;
    refresh.listIdentity = 26022u;
    refresh.listGeneration = 2u;
    const auto beforeTable = SnapshotUmaBufferRefreshStats();
    (void)RefreshTranslatedTableUmaBuffers(refresh, &bridge, tableTitle, 3u);
    const auto firstTable = SnapshotUmaBufferRefreshStats();
    (void)RefreshTranslatedTableUmaBuffers(refresh, &bridge, tableTitle, 3u);
    const auto memoTable = SnapshotUmaBufferRefreshStats();
    if (!check(firstTable.calls == beforeTable.calls + 2u &&
               firstTable.tableRefreshSpans == beforeTable.tableRefreshSpans + 2u &&
               memoTable.tableMemoHits > firstTable.tableMemoHits && memoTable.calls == firstTable.calls,
               "coalesce overlapping views without merging distinct projection tokens")) return 1;

    // A shorter table has a different table digest while reusing A and B's
    // individual inspection entries. Its deferred references replace the first scan.
    refresh.listGeneration = 3u;
    (void)RefreshTranslatedTableUmaBuffers(refresh, &bridge, tableTitle, 2u);
    if (!check(SnapshotUmaBufferRefreshStats().calls == memoTable.calls + 2u,
               "record both projections when reusing individual SRV inspection")) return 1;
    list->CopyBufferRegion(readback.Get(), 0u, parent.Get(), 0u, totalBytes);
    if (FAILED(list->Close())) return 2;
    const UmaSubmittedListKey tableKey{list.Get(), refresh.listIdentity};
    UmaBufferPrologueUpload tableUpload{};
    if (!check(SUCCEEDED(PrepareTestUmaPrologueForLists(
                   device.Get(), qd.Type, std::span(&tableKey, 1u), tableUpload)) &&
               tableUpload.copyCount >= 2u, "record both SRV table uploads") ||
        !submit(&tableUpload) || !check(readWords(a[0], b[0]), "SRV table GPU readback")) return 1;
    std::puts("PASS: PHASE26 projected SRV table memo and coalescing preserve both native upload windows");

    if (!reset()) return 2;
    auto aliasA = registry->RegisterProjectedBuffer(titleA, pageBytes, parent.Get(), nativeA);
    if (!aliasA.Valid() || aliasA.Token() == viewA.Token()) return 2;
    const auto directHandle = [&](UINT slot) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heapTitle + UINT64{slot} * increment)};
    };
    const auto publishDecoded = [&](UINT slot, UINT64 titleVa, UINT64 nativeOffset, UINT64 token) {
        Bridge::PendingRawMaterializeResult view{};
        view.resource = parent;
        view.knownTitleVa = titleVa;
        view.projectionToken = token;
        view.srvDesc = srv;
        view.srvDesc.Buffer.FirstElement = nativeOffset / sizeof(UINT32);
        view.srvDesc.Buffer.NumElements = static_cast<UINT>(pageBytes / sizeof(UINT32));
        view.encodedStride = Bridge::EncodeBufferStride(view.srvDesc.Format, 0u, true);
        return SUCCEEDED(bridge.WriteDecodedBufferView(view, directHandle(slot)));
    };
    // One A view is published directly, another reaches the heap through a
    // staging slot. Their native SRVs and guest addresses are identical.
    if (!check(heap->DirectVisibleCount() > 3u &&
               publishDecoded(1u, titleA, nativeA, viewA.Token()) &&
               publishDecoded(2u, titleB, nativeB, viewB.Token()) &&
               publishDecoded(kStart + 3u, titleA, nativeA, aliasA.Token()),
               "publish direct and staged projected SRVs")) return 1;
    bridge.CopyDescriptorsSimple(1u, directHandle(3u), directHandle(kStart + 3u),
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    constexpr UINT64 frame = 26023u;
    const auto verifyBindless = [&](UINT64 count, UINT32 wantA, UINT32 wantB, const char* message) {
        const auto before = SnapshotUmaBufferRefreshStats();
        (void)RefreshBindlessHeapUmaBuffers(refresh, &bridge, heap->NativeVisibleHeap(), frame);
        const auto after = SnapshotUmaBufferRefreshStats();
        if (!check(after.calls == before.calls + count &&
                   after.bindlessBufferSrvsSeen == before.bindlessBufferSrvsSeen + count, message)) return false;
        list->CopyBufferRegion(readback.Get(), 0u, parent.Get(), 0u, totalBytes);
        if (FAILED(list->Close())) return false;
        const UmaSubmittedListKey bindlessKey{list.Get(), refresh.listIdentity};
        UmaBufferPrologueUpload upload{};
        return check(SUCCEEDED(PrepareTestUmaPrologueForLists(
                         device.Get(), qd.Type, std::span(&bindlessKey, 1u), upload)) &&
                     upload.copyCount >= 1u, message) && submit(&upload) && check(readWords(wantA, wantB), message);
    };
    a[0] = 0xA26A0004u;
    b[0] = 0xB26B0003u;
    refresh.listIdentity = 26024u;
    refresh.listGeneration = 4u;
    if (!verifyBindless(3u, a[0], b[0], "full bindless sweep retains distinct projected tokens") || !reset()) return 1;

    // Replace nothing but the registration token, keeping the same view
    // address, native resource, and native descriptor within the same frame.
    const auto epoch = bridge.BindlessDirectBufferEpoch(heap->NativeVisibleHeap());
    if (!check(publishDecoded(1u, titleA, nativeA, aliasA.Token()) &&
               bridge.BindlessDirectBufferEpoch(heap->NativeVisibleHeap()) != epoch,
               "same-native projected token change marks the direct slot dirty")) return 1;
    const UINT32 lastB = b[0];
    a[0] = 0xA26A0005u;
    b[0] = 0xB26B0004u;
    refresh.listIdentity = 26025u;
    refresh.listGeneration = 5u;
    if (!verifyBindless(1u, a[0], lastB, "same-frame incremental bindless upload uses the new token")) return 1;
    std::puts("PASS: PHASE26 direct-bindless projected SRVs survive full sweep and same-frame token replacement");

    refresh.deferGpuCopyToPrologue = false;
    refresh.deferSyncToSubmit = false;
    refresh.listKey = nullptr;
    refresh.listIdentity = 0ull;
    refresh.listGeneration = 0ull;
    if (!reset()) return 2;
    // Give the GPU another word on the same page. A[2] and A[4] remain
    // unchanged in title memory throughout the protection changes.
    list->CopyBufferRegion(parent.Get(), nativeA + 16u, upload.Get(), 0u, sizeof(UINT32));
    if (FAILED(list->Close()) || !submit() || !reset()) return 2;
    tracker.MarkWritten(parent.Get(), nativeA + 16u, nativeA + 20u);
    const auto refreshA = [&]() {
        return RefreshRegisteredUmaBufferAtVa(refresh, parent.Get(), titleA, pageBytes, aliasA.Token()).DidSync();
    };
    const auto readProtectedWords = [&](UINT32 expected2, UINT32 expected4) {
        list->CopyBufferRegion(readback.Get(), 0u, parent.Get(), 0u, totalBytes);
        if (FAILED(list->Close()) || !submit() || FAILED(readback->Map(0u, &allBytes, &mapped)) || !mapped) return false;
        const auto* const words = static_cast<const UINT32*>(mapped);
        const auto* const outA = words + nativeA / sizeof(UINT32);
        const bool match = words[0] == seed && outA[0] == a[0] && outA[2] == expected2 &&
            outA[4] == expected4 && words[nativeB / sizeof(UINT32)] == lastB;
        if (!match) std::printf("  expected protected words %08X/%08X, read %08X/%08X\n",
                                expected2, expected4, outA[2], outA[4]);
        readback->Unmap(0u, &noAccess);
        return match && reset();
    };
    (void)refreshA();
    if (!check(readProtectedWords(seed, seed) && !refreshA(), "unchanged protection reuses the clipped hash") ||
        !check(tracker.ClearWrittenRange(parent.Get(), nativeA + 8u, nativeA + 12u, totalBytes) &&
                   refreshA() && readProtectedWords(a[2], seed), "release one word and preserve its GPU neighbor") ||
        !check(tracker.ClearWrittenRange(parent.Get(), nativeA + 16u, nativeA + 20u, totalBytes) &&
                   refreshA() && readProtectedWords(a[2], a[4]), "release the last word and upload the unchanged CPU zero")) return 1;
    std::puts("PASS: PHASE26 projected UMA uploads a released word even when the CPU page hash stays the same");

    // Projected CPU byte-run reclaim (#35): GPU owns [nativeA + 8, nativeA + 20).
    // A subsequent CPU write to ONLY a[2] (+8) must upload strictly [8, 12) and
    // reclaim GPU ownership on [8, 12) while leaving GPU sibling [16, 20) intact!
    list->CopyBufferRegion(parent.Get(), nativeA + 8u, upload.Get(), 0u, 12u);
    if (FAILED(list->Close()) || !submit() || !reset()) return 2;
    tracker.MarkWritten(parent.Get(), nativeA + 8u, nativeA + 20u);
    (void)refreshA();
    if (!check(readProtectedWords(seed, seed), "projected reclaim setup preserves both GPU words")) return 1;
    a[2] = 0xCAFE2601u;
    if (!check(refreshA() && readProtectedWords(0xCAFE2601u, seed) &&
               !tracker.IsRangeWritten(parent.Get(), nativeA + 8u, sizeof(UINT32)) &&
               tracker.IsRangeWritten(parent.Get(), nativeA + 16u, sizeof(UINT32)),
               "projected changed_runs reclaims CPU-written word while preserving GPU sibling")) return 1;
    if (!check(tracker.ClearWrittenRange(parent.Get(), nativeA + 16u, nativeA + 20u, totalBytes) &&
               refreshA() && readProtectedWords(0xCAFE2601u, a[4]),
               "restore a[4] after projected changed_runs test")) return 1;
    std::puts("PASS: PHASE26 projected changed_runs reclaims exact CPU-written runs inside GPU-written intervals");

    // Record two CPU publications of the same three bytes. Each must run
    // after its own GPU copy and keep its own source bytes through replay.
    ComPtr<ID3D12CommandAllocator> secondAllocator;
    ComPtr<ID3D12GraphicsCommandList> secondList;
    if (FAILED(TrackWritableBufferUses(*parent.Get())) ||
        FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&secondAllocator))) ||
        FAILED(device->CreateCommandList(0u, qd.Type, secondAllocator.Get(), nullptr, IID_PPV_ARGS(&secondList)))) {
        return 2;
    }
    constexpr UINT64 exactOffset = 9u;
    constexpr UINT64 gpuWordOffset = nativeA + 8u;
    constexpr UINT64 exactNativeOffset = nativeA + exactOffset;
    constexpr size_t exactBytes = 3u;
    std::array<std::byte, exactBytes> firstPayload{std::byte{0x18}, std::byte{0x36}, std::byte{0x54}};
    std::array<std::byte, exactBytes> secondPayload{std::byte{0x29}, std::byte{0x47}, std::byte{0x65}};
    transfers.clear();
    std::vector<ComPtr<ID3D12Resource>> secondTransfers;
    std::vector<WritableBufferOwnershipChange> firstOwnership, secondOwnership;
    refresh.writableBufferOwnership = &firstOwnership;
    tracker.MarkWritten(parent.Get(), gpuWordOffset, gpuWordOffset + sizeof(UINT32));
    if (!check(RecordExplicitCpuBufferUpload(refresh, parent.Get(), retiredToken,
                    titleRetired + exactOffset, exactOffset, firstPayload) == S_FALSE &&
               RecordExplicitCpuBufferUpload(refresh, parent.Get(), aliasA.Token(),
                    titleA + exactOffset, nativeB + exactOffset, firstPayload) == S_FALSE &&
               transfers.empty() && firstOwnership.empty(), "reject retired and mismatched explicit bindings")) return 1;

    const auto recordExact = [&](const UmaBufferRefreshContext& ctx, std::span<const std::byte> bytes) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {parent.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        ctx.cmdList->ResourceBarrier(1u, &barrier);
        ctx.cmdList->CopyBufferRegion(parent.Get(), gpuWordOffset, upload.Get(), 0u, sizeof(UINT32));
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        ctx.cmdList->ResourceBarrier(1u, &barrier);
        if (RecordExplicitCpuBufferUpload(ctx, parent.Get(), aliasA.Token(),
                titleA + exactOffset, exactNativeOffset, bytes) != S_OK) return false;
        ctx.cmdList->CopyBufferRegion(readback.Get(), 0u, parent.Get(), 0u, totalBytes);
        return SUCCEEDED(ctx.cmdList->Close());
    };
    auto secondCtx = refresh;
    secondCtx.cmdList = secondList.Get();
    secondCtx.transferResources = &secondTransfers;
    secondCtx.writableBufferOwnership = &secondOwnership;
    const auto isExactOwnership = [&](const auto& changes) {
        return changes.size() == 1u && changes.front().native == parent.Get() &&
            changes.front().range.begin == exactNativeOffset &&
            changes.front().range.end == exactNativeOffset + exactBytes &&
            changes.front().owner == WritableBufferOwner::CpuUpload;
    };
    if (!check(recordExact(refresh, firstPayload) && recordExact(secondCtx, secondPayload) &&
               isExactOwnership(firstOwnership) && isExactOwnership(secondOwnership) &&
               tracker.IsRangeWritten(parent.Get(), gpuWordOffset, sizeof(UINT32)),
               "record exact inline copies and journal their ranges without changing recorder protection")) return 1;
    firstPayload.fill(std::byte{0});
    secondPayload.fill(std::byte{0});

    const auto checkReplay = [&](ID3D12GraphicsCommandList* recording, UINT32 expected) {
        ID3D12CommandList* const submitted = recording;
        queue->ExecuteCommandLists(1u, &submitted);
        ++fenceValue;
        if (FAILED(queue->Signal(fence.Get(), fenceValue)) ||
            FAILED(fence->SetEventOnCompletion(fenceValue, nullptr)) ||
            FAILED(readback->Map(0u, &allBytes, &mapped)) || !mapped) return false;
        const auto* words = static_cast<const UINT32*>(mapped);
        const auto* outA = words + nativeA / sizeof(UINT32);
        const bool match = words[0] == seed && words[nativeB / sizeof(UINT32)] == lastB &&
            outA[0] == a[0] && outA[2] == expected && outA[4] == a[4];
        if (!match) std::printf("  explicit CPU upload expected %08X, read %08X\n", expected, outA[2]);
        readback->Unmap(0u, &noAccess);
        return match;
    };
    if (!check(checkReplay(secondList.Get(), 0x654729FEu) &&
               checkReplay(list.Get(), 0x543618FEu) &&
               checkReplay(secondList.Get(), 0x654729FEu),
               "reverse and replay explicit CPU copies without overwriting neighboring bytes")) return 1;
    std::puts("PASS: PHASE26 exact CPU uploads preserve projection bounds, GPU order, and replay versions");
    return 0;
}

static int TestProjectedComputeReadback(bool leased = false, bool retireOldPage = false,
    bool protectNeighbor = false)
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;

    constexpr UINT64 pageBytes = 65536ull;
    constexpr UINT64 nativeOrigin = pageBytes;
    constexpr ULONG_PTR peerPages = 2u;
    const ULONG_PTR windowPages = leased ? 3u : (protectNeighbor ? 2u : 1u);
    const UINT64 windowBytes = windowPages * pageBytes;
    const UINT64 nativeBytes = nativeOrigin + windowBytes;
    const UINT64 firstOffset = leased ? 2ull * pageBytes - 8ull :
        (protectNeighbor ? pageBytes - sizeof(UINT32) : 12ull);
    const UINT64 firstNative = nativeOrigin + firstOffset;
    constexpr UINT32 baseline = 0x11223344u;
    constexpr UINT32 cpuCanary = 0xAABBCCDDu;
    constexpr UINT32 gpuWordA = 0xCA223344u;
    constexpr UINT32 gpuWordB = 0xDEADBEEFu;
    constexpr UINT32 gpuHalfWordB = 0x1122BEEFu;
    constexpr UINT32 replacement = 0x1234ABCDu;
    constexpr UINT32 cpuSubword = 0x112233F1u;
    constexpr UINT32 mergedWordA = 0xCA2233F1u;

    // The identity bridge caches exports, so leave this fixture's module loaded.
    HMODULE xmem = GetModuleHandleW(L"xmem.dll");
    if (!xmem) xmem = LoadLibraryW(L"..\\..\\xmem\\build\\xmem.dll");
    if (!xmem) {
        std::puts("BLOCKED: projected compute readback requires the XMem build");
        return 2;
    }
    using AllocFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using FreeFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    const auto allocate = std::bit_cast<AllocFn>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"));
    const auto free = std::bit_cast<FreeFn>(GetProcAddress(xmem, "XMemFreePhysicalPages"));
    const auto map = std::bit_cast<MapFn>(GetProcAddress(xmem, "XMemMapPhysicalPages"));
    const auto reserve = std::bit_cast<XMemVirtualAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    if (!allocate || !free || !map || !reserve) return 2;
    struct PhysicalBacking {
        FreeFn free;
        MapFn map;
        ULONG_PTR windowPages;
        ULONG_PTR pfns[8]{};
        UINT32* title = nullptr;
        UINT32* peer = nullptr;
        UINT32* oldView = nullptr;
        ~PhysicalBacking()
        {
            for (auto* view : {title, oldView}) {
                if (!view) continue;
                map(view, windowPages, nullptr);
                VirtualFree(view, 0u, MEM_RELEASE);
            }
            if (peer) {
                map(peer, peerPages, nullptr);
                VirtualFree(peer, 0u, MEM_RELEASE);
            }
            ULONG_PTR live = 0u;
            for (const auto pfn : pfns) {
                if (pfn) pfns[live++] = pfn;
            }
            if (live) free(live, pfns);
        }
    } backing{free, map, windowPages};
    const ULONG_PTR requested = leased ? 8u : 2u;
    ULONG_PTR allocated = requested;
    if (protectNeighbor) {
        // Separate eager PFNs reproduce the committed fast path. A multi-PFN
        // demand-commit allocation would already require full validation.
        for (auto& pfn : std::span{backing.pfns}.first(2u)) {
            ULONG_PTR single = 1u;
            if (!allocate(0x180ull, &single, &pfn) || single != 1u) return 2;
        }
    } else if (!allocate(0x180ull, &allocated, backing.pfns) || allocated != requested) {
        return 2;
    }
    constexpr DWORD mem64k = 0x20400000u;
    for (UINT64 va = 0x1b60000000ull; va < 0x1b70000000ull && !backing.title; va += 0x1000000ull) {
        backing.title = static_cast<UINT32*>(reserve(reinterpret_cast<void*>(va),
            windowBytes, MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
    }
    ULONG_PTR titlePfns[]{backing.pfns[0], backing.pfns[protectNeighbor ? 1u : 2u], backing.pfns[4]};
    if (!backing.title || !map(backing.title, windowPages, titlePfns)) return 2;
    std::fill_n(backing.title, windowBytes / sizeof(UINT32), baseline);
    if (leased) {
        const auto reservePeer = [&](ULONG_PTR pages) {
            return static_cast<UINT32*>(reserve(nullptr, pages * pageBytes,
                MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
        };
        // The peer projects before the target window and overlaps its first
        // page only. The write window crosses the other two scatter pages.
        backing.peer = reservePeer(peerPages);
        backing.oldView = reservePeer(windowPages);
        ULONG_PTR peerPfns[]{backing.pfns[1], backing.pfns[0]};
        if (!backing.peer || !backing.oldView || !map(backing.peer, peerPages, peerPfns) ||
            !map(backing.oldView, windowPages, titlePfns)) return 2;
        std::fill_n(backing.peer, pageBytes / sizeof(UINT32), baseline);
    }
    auto release = [](void* memory) { if (memory) VirtualFree(memory, 0u, MEM_RELEASE); };
    std::unique_ptr<void, decltype(release)> distractor(
        (leased || protectNeighbor) ? nullptr : VirtualAlloc(nullptr, pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), release);
    if (distractor) {
        std::fill_n(static_cast<UINT32*>(distractor.get()), pageBytes / sizeof(UINT32), cpuCanary);
    } else if (!leased && !protectNeighbor) {
        return 2;
    }

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return 2;
    const D3D12_RESOURCE_DESC nativeDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, nativeBytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    auto titleDesc = nativeDesc;
    titleDesc.Width = windowBytes;
    const auto makeBuffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
        auto desc = nativeDesc;
        if (type == D3D12_HEAP_TYPE_UPLOAD) desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        const D3D12_HEAP_PROPERTIES heap{type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            state, nullptr, IID_PPV_ARGS(&out)));
    };
    const auto registry = ScarlettResourceAddressRegistry::Create();
    ComPtr<ID3D12Resource> native, upload, title, peer, newest;
    const UINT64 titleVa = reinterpret_cast<UINT64>(backing.title);
    if (!registry || !makeBuffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload)) return 2;
    if (leased) {
        const auto family = std::make_shared<ColdWritableBufferFamilies>(*device.Get(), registry);
        ScarlettResourceLazySpec spec{};
        spec.desktopDevice = device.Get();
        spec.nativeDesc = titleDesc;
        spec.plannedHeap = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        spec.mayMaterializeProjectedBuffer = true;
        spec.ctx = family.get();
        spec.owner = family;
        spec.familyFn = [](void* context, ScarlettResource& seed) noexcept {
            return static_cast<ColdWritableBufferFamilies*>(context)->Materialize(seed);
        };
        spec.fn = [](void*, ScarlettResource&, ScarlettResourceMaterialization&) noexcept { return E_FAIL; };
        if (FAILED(ScarlettResource::CreateLazy(spec, titleVa, windowBytes, true,
                IID_PPV_ARGS(&title), registry, &titleDesc))) return 2;
        auto peerDesc = titleDesc;
        peerDesc.Width = peerPages * pageBytes;
        spec.nativeDesc = peerDesc;
        if (FAILED(ScarlettResource::CreateLazy(spec, reinterpret_cast<UINT64>(backing.peer), peerDesc.Width, true,
                IID_PPV_ARGS(&peer), registry, &peerDesc))) return 2;
        auto* const proxy = ScarlettResource::TryFromResource(title.Get());
        native = proxy ? proxy->EnsureNative() : nullptr;
        if (!native || !GetWritableBufferBackingLayout(*native.Get()) || native->GetDesc().Width != nativeBytes) {
            std::puts("FAIL: scatter fixture did not publish a leased native backing");
            return 1;
        }
    } else if (!makeBuffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, native) ||
        FAILED(ScarlettResource::Wrap(native.Get(), titleVa, windowBytes, true,
            IID_PPV_ARGS(&title), registry, &titleDesc, {}, nativeOrigin)) ||
        (distractor && FAILED(ScarlettResource::Wrap(native.Get(), reinterpret_cast<UINT64>(distractor.get()),
            windowBytes, true, IID_PPV_ARGS(&newest), registry, &titleDesc, {}, 0ull)))) return 2;
    struct TrackerCleanup {
        ID3D12Resource* native;
        ~TrackerCleanup() { GpuWrittenResourceTracker::Instance().ForgetResource(native); }
    } cleanup{native.Get()};
    ScarlettResourceAddressRegistry::SpanMetadata expected{};
    if (!registry->TryPeekBufferMetadataAtAddress(native.Get(), titleVa, expected)) return 2;
    if (leased) {
        // An exact VA match alone cannot certify this later registration.
        // It names the leased backing at a different native origin.
        if (FAILED(ScarlettResource::Wrap(native.Get(), titleVa, windowBytes, true,
            IID_PPV_ARGS(&newest), registry, &titleDesc, {}, 0ull))) return 2;
    }

    void* mapped = nullptr;
    const D3D12_RANGE noRead{};
    if (FAILED(upload->Map(0u, &noRead, &mapped)) || !mapped) return 2;
    const UINT32 uploads[]{baseline, baseline, baseline, baseline, gpuWordA, gpuWordB};
    std::memcpy(mapped, uploads, sizeof(uploads));
    const D3D12_RANGE written{0u, sizeof(uploads)};
    upload->Unmap(0u, &written);

    using CompatQueue = std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)>;
    const auto makeQueue = [&](D3D12_COMMAND_LIST_TYPE type) -> CompatQueue {
        const D3D12_COMMAND_QUEUE_DESC desc{type};
        ComPtr<ID3D12CommandQueue> queue;
        if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)))) {
            return CompatQueue(nullptr, &ScarlettCommandQueue::Release);
        }
        return CompatQueue(new ScarlettCommandQueue{
            GetScarlettCommandQueueVTable(), 0u, 1u, type, std::move(queue), {}},
            &ScarlettCommandQueue::Release);
    };
    auto producer = makeQueue(D3D12_COMMAND_LIST_TYPE_COMPUTE);
    auto consumer = makeQueue(D3D12_COMMAND_LIST_TYPE_DIRECT);
    ComPtr<ID3D12Fence> published, done, gpuGate;
    if (!producer || !consumer ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&published))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpuGate)))) return 2;

    for (UINT64 phase = 1ull; phase <= 2ull; ++phase) {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> desktop;
        if (FAILED(device->CreateCommandAllocator(producer->gdkxQueueType, IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0u, producer->gdkxQueueType,
                allocator.Get(), nullptr, IID_PPV_ARGS(&desktop)))) return 2;
        using CompatList = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>;
        CompatList list(new ScarlettCommandList(std::move(desktop), allocator.Get(), false, nullptr),
            &ScarlettCommandList::Release);
        if (!list->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return 2;
        list->resourceRegistry = registry;
        const auto gpuCopy = [&](UINT64 destination, UINT64 source, UINT64 bytes) {
            D3D12_RESOURCE_BARRIER transition{};
            transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            transition.Transition = {native.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
            list->desktop->ResourceBarrier(1u, &transition);
            list->desktop->CopyBufferRegion(native.Get(), destination, upload.Get(), source, bytes);
            std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
            list->desktop->ResourceBarrier(1u, &transition);
        };
        if (protectNeighbor) {
            auto* const first = backing.title + firstOffset / sizeof(UINT32);
            first[0] = baseline;
            struct RestoreProtection {
                void* page;
                DWORD old = 0u;
                ~RestoreProtection()
                {
                    DWORD ignored = 0u;
                    if (old) VirtualProtect(page, pageBytes, old, &ignored);
                }
            } protection{first + 1};
            // Two GPU writes share the same declared UAV span. The first pass
            // changes only the writable DWORD; the second changes both.
            const bool changeNeighbor = phase == 2ull;
            ID3D12Resource* resources[]{native.Get()};
            gpuCopy(firstNative, 0ull, 2u * sizeof(UINT32));
            const ComputeBufferAliasWriter crossing{native.Get(), firstNative, firstNative + 2u * sizeof(UINT32)};
            PrepareSelectiveComputeUavReadbacks(list.get(), {&crossing, 1u}, resources);
            const auto reads = RecordedPlacedBufferReadbacks(list.get());
            if (reads.size() != 1u || reads[0].selectiveRegistrationToken != expected.token ||
                reads[0].SelectiveNativeOffset() != firstNative ||
                reads[0].rowBytes != 2u * sizeof(UINT32)) return 1;
            const UINT64 changedBytes = changeNeighbor ? 2u * sizeof(UINT32) : sizeof(UINT32);
            gpuCopy(firstNative, 16ull, changedBytes);
            if (FAILED(ScarlettCommandList::Close(list.get()))) return 1;
            if (FAILED(producer->desktop->Wait(gpuGate.Get(), phase))) return 2;
            GpuWrittenResourceTracker::Instance().MarkWritten(native.Get(), firstNative, firstNative + changedBytes);
            void* commands[]{list.get()};
            queue_sync_detail::ExecuteCommandListsSynchronousDispatch(producer.get(), 1u, commands, 0ull, 0u);
            // CPU protection changes after submission, independently of the
            // runtime's WriteWatch guard and before the GPU can complete.
            const BOOL protectedPage = VirtualProtect(protection.page, pageBytes, PAGE_READONLY, &protection.old);
            if (FAILED(gpuGate->Signal(phase)) || !protectedPage || protection.old != PAGE_READWRITE) return 2;
            if (!list->translatedReadbackFence) return 2;
            const auto publicationStatus = queue_sync_detail::QueueWritebackTimeline::Instance().FindPublicationStatus(
                list->translatedReadbackFence.Get());
            if (!publicationStatus) return 2;
            const HRESULT publication = WaitForFenceProgress(list->translatedReadbackFence.Get(),
                list->translatedReadbackValue, 5000u, device.Get(), publicationStatus.get());
            const bool fenceSignaled = list->translatedReadbackFence->GetCompletedValue() >= list->translatedReadbackValue;
            MEMORY_BASIC_INFORMATION neighborInfo{};
            if (!VirtualQuery(protection.page, &neighborInfo, sizeof(neighborInfo))) return 2;
            const bool publicationExpected = changeNeighbor
                ? publication == HRESULT_FROM_WIN32(ERROR_NOACCESS) && !fenceSignaled && first[0] == baseline
                : publication == S_OK && fenceSignaled && first[0] == gpuWordA;
            std::printf("protected neighbor phase %llu: publication=0x%08lx signaled=%u words=%08x/%08x protect=0x%lx\n",
                phase, static_cast<unsigned long>(publication), static_cast<unsigned>(fenceSignaled),
                first[0], first[1], static_cast<unsigned long>(neighborInfo.Protect));
            if (!publicationExpected || first[1] != baseline || neighborInfo.Protect != PAGE_READONLY) {
                std::puts("FAIL: publication did not preserve the late read-only XMem neighbor and writable prefix");
                return 1;
            }
            if (changeNeighbor) {
                std::puts("PASS: bounded Compute publishes a writable prefix and rejects cross-page writes after CPU protection changes");
                return 0;
            }
            continue;
        }
        const UINT64 gpuWindowBytes = leased ? 16ull : 10ull;
        const UINT64 secondWriteOffset = leased ? 12ull : 8ull;
        gpuCopy(firstNative, 0ull, gpuWindowBytes);
        const ComputeBufferAliasWriter firstWriter{native.Get(), firstNative, firstNative + (leased ? 16ull : 8ull)};
        ID3D12Resource* resources[]{native.Get()};
        PrepareSelectiveComputeUavReadbacks(list.get(), {&firstWriter, 1u}, resources);
        gpuCopy(firstNative + 4ull, 16ull, 4ull);
        const ComputeBufferAliasWriter secondWriter{native.Get(), firstNative + 4ull, firstNative + gpuWindowBytes};
        PrepareSelectiveComputeUavReadbacks(list.get(), {&secondWriter, 1u}, resources);
        gpuCopy(firstNative + secondWriteOffset, 20ull, leased ? 4ull : 2ull);
        const auto writes = RecordedPlacedBufferReadbacks(list.get());
        const auto matches = [&](const PlacedBufferReadback& write, UINT64 token, UINT64 nativeOffset,
                                 UINT64 titleOffset, UINT bytes) {
            return write.selectiveRegistrationToken == token && write.SelectiveNativeOffset() == nativeOffset &&
                write.destinationOffset == titleOffset && write.rowBytes == bytes;
        };
        const bool exactRecords = leased ?
            (writes.size() == 1u && matches(writes[0], expected.token, firstNative, firstOffset, 16u)) :
            (writes.size() == 2u && matches(writes[0], expected.token, firstNative, firstOffset, 8u) &&
             matches(writes[1], expected.token, firstNative + 8ull, firstOffset + 8ull, 2u));
        if (!exactRecords) {
            std::printf("FAIL: projected Compute captured %zu records for the wrong token/range\n", writes.size());
            return 1;
        }
        if (FAILED(ScarlettCommandList::Close(list.get()))) return 1;
        const bool remapping = phase == 2ull;
        const bool expectRetired = remapping && retireOldPage;
        auto* originalWords = backing.title + firstOffset / sizeof(UINT32);
        if (remapping && leased) {
            // Erase the first pass's writes so only the queued second GPU
            // differential can fill the old physical pages.
            std::fill_n(backing.oldView, windowBytes / sizeof(UINT32), baseline);
        }
        originalWords[0] = cpuCanary;
        originalWords[1] = cpuSubword;
        if (leased) {
            originalWords[2] = cpuCanary;
        }
        if (remapping && FAILED(producer->desktop->Wait(gpuGate.Get(), 1ull))) return 2;
        GpuWrittenResourceTracker::Instance().MarkWritten(native.Get(), firstNative, firstNative + gpuWindowBytes);
        void* commands[]{list.get()};
        if (remapping) {
            queue_sync_detail::ExecuteCommandListsSynchronousDispatch(producer.get(), 1u, commands, 0ull, 0u);
            auto* replacementPfns = backing.pfns + (leased ? 5u : 1u);
            const bool replaced = map(backing.title, windowPages, nullptr) &&
                map(backing.title, windowPages, replacementPfns);
            if (replaced) std::fill_n(backing.title, windowBytes / sizeof(UINT32), replacement);
            // Retire only the second changed page while the readback remains
            // queued. The earlier changed byte is still backed by a live PFN.
            ULONG_PTR* const retiredPfn = backing.pfns + 4u;
            const bool retired = replaced && expectRetired && free(1u, retiredPfn);
            if (retired) *retiredPfn = 0u;
            if (FAILED(gpuGate->Signal(1ull)) || !replaced || (expectRetired && !retired)) return 2;
        } else {
            ScarlettCommandQueue::ExecuteCommandListsX(producer.get(), 1u, commands, 0ull, 0u);
        }
        if (expectRetired) {
            const auto publicationStatus = queue_sync_detail::QueueWritebackTimeline::Instance().FindPublicationStatus(
                list->translatedReadbackFence.Get());
            if (!publicationStatus || !list->translatedReadbackFence ||
                WaitForFenceProgress(list->translatedReadbackFence.Get(), list->translatedReadbackValue,
                    5000u, device.Get(), publicationStatus.get()) != HRESULT_FROM_WIN32(ERROR_RETRY) ||
                list->translatedReadbackFence->GetCompletedValue() >= list->translatedReadbackValue) {
                std::puts("FAIL: leased Compute failed publication fence did not expose the retired PFN");
                return 1;
            }
        } else if (FAILED(ScarlettCommandQueue::Signal(producer.get(), published.Get(), phase)) ||
            FAILED(ScarlettCommandQueue::Wait(consumer.get(), published.Get(), phase)) ||
            FAILED(ScarlettCommandQueue::Signal(consumer.get(), done.Get(), phase)) ||
            WaitForFenceProgress(done.Get(), phase, 5000u, device.Get()) != S_OK) {
            std::puts("FAIL: projected Compute cross-queue publication fence");
            return 1;
        }

        const auto* oldBytes = remapping ? backing.oldView : backing.title;
        if (oldBytes) {
            const auto* words = oldBytes + firstOffset / sizeof(UINT32);
            const bool expectedWrites = expectRetired
                ? words[-1] == baseline && words[0] == cpuCanary && words[1] == cpuSubword
                : words[-1] == baseline && words[0] == cpuCanary &&
                words[1] == mergedWordA && (leased ?
                    words[2] == cpuCanary && words[3] == gpuWordB && words[4] == baseline :
                    words[2] == gpuHalfWordB && words[3] == baseline);
            if (!expectedWrites) {
                std::printf("FAIL: projected Compute original physical bytes in phase %llu\n", phase);
                return 1;
            }
        }
        if (remapping && !std::all_of(backing.title, backing.title + windowBytes / sizeof(UINT32),
                [](UINT32 word) { return word == replacement; })) {
            std::printf("FAIL: projected Compute publication wrote unexpected bytes in phase %llu\n", phase);
            return 1;
        }
        if (GpuWrittenResourceTracker::Instance().QueryOwnership(native.Get()).readbackPublishEpoch != 0ull ||
            (!leased && static_cast<const UINT32*>(distractor.get())[firstOffset / sizeof(UINT32)] != cpuCanary)) return 1;
    }

    if (retireOldPage) {
        std::puts("PASS: leased Compute rejects all changes and leaves the publication fence unsignaled on PFN retirement");
    } else if (leased) {
        std::puts("PASS: projected Compute publishes into old scatter PFNs and preserves replacement and CPU gap bytes");
    } else {
        std::puts("PASS: projected Compute publishes a sub-DWORD tail, preserves CPU byte changes and rejects a remapped window");
    }
    return 0;
}

static int TestProjectedBufferCopies()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    constexpr UINT64 pageBytes = 65536ull;
    constexpr UINT64 nativeBytes = 3ull * pageBytes;
    constexpr UINT64 sourceBase = pageBytes;
    constexpr UINT64 destBase = 2ull * pageBytes;
    constexpr UINT64 logicalBytes = pageBytes - 2ull;
    constexpr std::byte untouched{0xCDu};
    const auto release = [](void* p) { if (p) VirtualFree(p, 0u, MEM_RELEASE); };
    std::unique_ptr<void, decltype(release)> titleMemory(
        VirtualAlloc(nullptr, 3ull * pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), release);
    if (!titleMemory) return 2;
    auto* const titleSource = static_cast<std::byte*>(titleMemory.get());
    auto* const titleDest = titleSource + pageBytes;
    auto* const titleShiftedDest = titleDest + pageBytes;
    std::fill_n(titleSource, 2ull * pageBytes, untouched);

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return 2;
    D3D12_RESOURCE_DESC nativeDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, nativeBytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    D3D12_RESOURCE_DESC titleDesc = nativeDesc;
    titleDesc.Width = logicalBytes;
    const auto makeBuffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
        const D3D12_HEAP_PROPERTIES heap{type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &nativeDesc,
            state, nullptr, IID_PPV_ARGS(&out)));
    };
    ComPtr<ID3D12Resource> parent, upload, readback, src, dst;
    auto registry = ScarlettResourceAddressRegistry::Create();
    if (!registry || !makeBuffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, parent) ||
        !makeBuffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload) ||
        !makeBuffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback) ||
        FAILED(ScarlettResource::Wrap(parent.Get(), reinterpret_cast<UINT64>(titleSource), pageBytes,
            true, IID_PPV_ARGS(&src), registry, &titleDesc, {}, sourceBase)) ||
        FAILED(ScarlettResource::Wrap(parent.Get(), reinterpret_cast<UINT64>(titleDest), pageBytes,
            true, IID_PPV_ARGS(&dst), registry, &titleDesc, {}, destBase))) return 2;
    struct DeferredView {
        ID3D12Resource* native;
        UINT64 origin;
    };
    DeferredView lazySource{parent.Get(), sourceBase};
    DeferredView lazyDest{parent.Get(), destBase};
    DeferredView lazyProbe{parent.Get(), nativeBytes - logicalBytes + 1ull};
    const auto makeLazyView = [&](std::byte* title, const D3D12_RESOURCE_DESC& desc,
                                 DeferredView& view, ComPtr<ID3D12Resource>& out) {
        out.Reset();
        ScarlettResourceLazySpec spec{};
        spec.desktopDevice = device.Get();
        spec.nativeDesc = desc;
        spec.plannedHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        spec.mayMaterializeProjectedBuffer = true;
        spec.ctx = &view;
        spec.fn = [](void* context, ScarlettResource&, ScarlettResourceMaterialization& result) noexcept {
            const auto& deferred = *static_cast<const DeferredView*>(context);
            result.native = deferred.native;
            result.nativeBufferOrigin = deferred.origin;
            return S_OK;
        };
        return SUCCEEDED(ScarlettResource::CreateLazy(spec, reinterpret_cast<UINT64>(title), pageBytes,
            true, IID_PPV_ARGS(&out), registry, &desc));
    };
    auto& ownership = GpuWrittenResourceTracker::Instance();
    struct FixtureCleanup {
        GpuWrittenResourceTracker& ownership;
        ID3D12Resource* resource;
        ~FixtureCleanup() { ownership.ForgetResource(resource); }
    } cleanup{ownership, parent.Get()};
    ownership.ForgetResource(parent.Get());
    if (src->GetDesc().Width != logicalBytes || dst->GetDesc().Width != logicalBytes) return 1;

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    const D3D12_COMMAND_QUEUE_DESC queueDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    if (FAILED(device->CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return 2;
    UINT64 fenceValue = 0ull;
    const auto submit = [&](ID3D12GraphicsCommandList* list) {
        ID3D12CommandList* lists[]{list};
        queue->ExecuteCommandLists(1u, lists);
        ++fenceValue;
        return SUCCEEDED(queue->Signal(fence.Get(), fenceValue)) &&
            SUCCEEDED(fence->SetEventOnCompletion(fenceValue, nullptr));
    };
    ComPtr<ID3D12GraphicsCommandList> seed;
    if (FAILED(device->CreateCommandList(0u, queueDesc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&seed)))) return 2;
    std::vector<std::byte> expected(nativeBytes);
    for (size_t i = 0; i < expected.size(); ++i) {
        expected[i] = static_cast<std::byte>((37u + 43u * (i / pageBytes) + (i & 63u) + (i / 256u)) & 255u);
    }
    void* mapped = nullptr;
    const D3D12_RANGE noBytes{0u, 0u};
    const D3D12_RANGE allBytes{0u, nativeBytes};
    if (FAILED(upload->Map(0u, &noBytes, &mapped)) || !mapped) return 2;
    std::memcpy(mapped, expected.data(), expected.size());
    upload->Unmap(0u, &allBytes);
    seed->CopyBufferRegion(parent.Get(), 0ull, upload.Get(), 0ull, nativeBytes);
    if (FAILED(seed->Close()) || !submit(seed.Get())) return 2;
    ownership.MarkWritten(parent.Get(), sourceBase, sourceBase + logicalBytes);

    using CompatList = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>;
    const auto beginCompatList = [&]() -> CompatList {
        ComPtr<ID3D12GraphicsCommandList> desktop;
        CompatList list(nullptr, &ScarlettCommandList::Release);
        if (FAILED(allocator->Reset()) || FAILED(device->CreateCommandList(0u, queueDesc.Type,
                allocator.Get(), nullptr, IID_PPV_ARGS(&desktop)))) return list;
        list.reset(new ScarlettCommandList(std::move(desktop), allocator.Get(), false, nullptr));
        if (!list->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) {
            list.reset();
            return list;
        }
        list->resourceRegistry = registry;
        return list;
    };
    const auto verifyCopy = [&](bool whole, UINT64 guestOffset, UINT64 bytes) {
        std::fill_n(titleDest, pageBytes, untouched);
        auto list = beginCompatList();
        if (!list) return false;
        if (whole) {
            ScarlettCommandList::CopyResourceX(list.get(), dst.Get(), src.Get());
        } else {
            ScarlettCommandList::CopyBufferRegionX(list.get(), dst.Get(), guestOffset, src.Get(), guestOffset, bytes);
        }
        list->desktop->CopyBufferRegion(readback.Get(), 0ull, parent.Get(), 0ull, nativeBytes);
        if (FAILED(ScarlettCommandList::Close(list.get())) || !submit(list->desktop.Get())) return false;
        std::memcpy(expected.data() + destBase + guestOffset, expected.data() + sourceBase + guestOffset,
            static_cast<size_t>(bytes));
        if (FAILED(readback->Map(0u, &allBytes, &mapped)) || !mapped) return false;
        const bool gpuMatches = std::memcmp(mapped, expected.data(), expected.size()) == 0;
        readback->Unmap(0u, &noBytes);
        if (!gpuMatches) return false;
        const auto writes = RecordedPlacedBufferReadbacks(list.get());
        if (writes.size() != 1u || writes.front().destinationOffset != guestOffset ||
            FAILED(writes.front().Publish())) return false;
        return std::memcmp(titleDest + guestOffset, expected.data() + destBase + guestOffset,
                   static_cast<size_t>(bytes)) == 0 &&
            std::all_of(titleDest + guestOffset + bytes, titleDest + pageBytes,
                [](std::byte value) { return value == untouched; }) &&
            std::all_of(titleDest, titleDest + guestOffset, [](std::byte value) { return value == untouched; });
    };
    if (!verifyCopy(false, 4ull, 6ull) || !verifyCopy(true, 0ull, logicalBytes)) {
        std::puts("FAIL: projected buffer copies crossed logical or native boundaries");
        return 1;
    }
    std::puts("PASS: CopyBufferRegion and CopyResource use projected GPU offsets and publish to the original title window");

    // The shared native buffer already owns GPU data even when these views
    // have never materialized. Copy must not stage the stale title mirror.
    for (const bool whole : {false, true}) {
        if (!makeLazyView(titleSource, titleDesc, lazySource, src) ||
            !makeLazyView(titleDest, titleDesc, lazyDest, dst)) return 2;
        if (!verifyCopy(whole, whole ? 0ull : 36ull, whole ? logicalBytes : 8ull) ||
            !ScarlettResource::TryFromResource(src.Get())->HasBufferProjection() ||
            !ScarlettResource::TryFromResource(dst.Get())->HasBufferProjection()) {
            std::puts("FAIL: first Copy of a lazy buffer used the planned allocation instead of its projection");
            return 1;
        }
    }

    ComPtr<ID3D12Resource> rootView;
    if (!makeLazyView(titleShiftedDest, titleDesc, lazyProbe, rootView)) return 2;
    const UINT64 probeTitle = reinterpret_cast<UINT64>(titleShiftedDest);
    const auto* const rootProxy = ScarlettResource::TryFromResource(rootView.Get());
    ScarlettResourceAddressRegistry::SpanMetadata before{};
    ScarlettResourceAddressRegistry::SpanMetadata after{};
    if (!rootProxy || !registry->TryPeekAnyMetadata(probeTitle, before) ||
        ScarlettResource::Unwrap(rootView.Get()) || rootProxy->IsMaterialized() ||
        !registry->TryPeekAnyMetadata(probeTitle, after) || after.token != before.token ||
        after.hasNative || after.backingBytes != pageBytes) {
        std::puts("FAIL: native projection overrun changed the deferred address entry");
        return 1;
    }
    lazyProbe.origin = sourceBase;
    pc_compat::d3d12_internal::binding_detail::ComputeRootVaResolveContext rootContext{};
    rootContext.registry = registry.get();
    rootContext.desktopDevice = device.Get();
    if (!CheckComputeRootSrv(rootContext, probeTitle + 16ull, parent.Get(),
                             logicalBytes - 16ull, sourceBase + 16ull) ||
        !registry->TryPeekAnyMetadata(probeTitle, after) || after.token != before.token ||
        !after.isProjectedBuffer || after.backingBytes != logicalBytes ||
        registry->TryPeekAnyMetadata(probeTitle + logicalBytes, after)) {
        std::puts("FAIL: lazy projected root did not publish the exact native and logical range");
        return 1;
    }
    rootView.Reset();
    std::puts("PASS: lazy buffer projections publish exact offsets, discard allocation padding, and retry after failure");

    constexpr UINT titlePitch = 256u;
    constexpr UINT width = 4u;
    constexpr UINT height = 4u;
    constexpr UINT pixelBytes = 4u;
    constexpr UINT rowBytes = 2u * pixelBytes;
    constexpr DXGI_FORMAT format = DXGI_FORMAT_R32_UINT;
    constexpr UINT64 footprintSpan = (height - 1u) * titlePitch + width * pixelBytes;
    const D3D12_RESOURCE_DESC texDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, width, height, 1u, 1u,
        format, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES texHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                       D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    ComPtr<ID3D12Resource> texture;
    if (FAILED(device->CreateCommittedResource(&texHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)))) return 2;
    ownership.ForgetResource(texture.Get());
    FixtureCleanup textureCleanup{ownership, texture.Get()};
    constexpr UINT64 shiftedDestBase = destBase + 256ull;
    auto shiftedDesc = titleDesc;
    shiftedDesc.Width -= shiftedDestBase - destBase;
    ComPtr<ID3D12Resource> shiftedDest;
    DeferredView deferredShiftedDest{parent.Get(), shiftedDestBase};
    if (!makeLazyView(titleShiftedDest, shiftedDesc, deferredShiftedDest, shiftedDest)) return 2;
    D3D12_TEXTURE_COPY_LOCATION texLoc{};
    texLoc.pResource = texture.Get();
    texLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const auto footprint = [&](ID3D12Resource* resource, UINT64 offset) {
        D3D12_TEXTURE_COPY_LOCATION location{};
        location.pResource = resource;
        location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        location.PlacedFootprint = {offset, {format, width, height, 1u, titlePitch}};
        return location;
    };
    D3D12_RESOURCE_BARRIER textureBarrier{};
    textureBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    textureBarrier.Transition = {texture.Get(), 0u, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    const D3D12_BOX uploadBox{1u, 1u, 0u, 3u, 3u, 1u};
    const D3D12_BOX downloadBox{0u, 0u, 0u, 2u, 2u, 1u};
    const auto verifyTextureCopy = [&](UINT64 guestOffset, bool gpuSource,
        ID3D12Resource* destWindow, UINT64 destOrigin, std::byte* titleWindow) {
        ownership.ForgetResource(parent.Get());
        const UINT64 nativeSourceOffset = sourceBase + guestOffset;
        const UINT64 firstRow = guestOffset + titlePitch + pixelBytes;
        if (gpuSource) {
            for (UINT row = 0u; row < 2u; ++row) {
                const UINT64 nativeRow = sourceBase + firstRow + row * titlePitch;
                ownership.MarkWritten(parent.Get(), nativeRow, nativeRow + rowBytes);
            }
        } else {
            // GPU ownership of row padding must leave the title texels on the CPU path.
            ownership.MarkWritten(parent.Get(), nativeSourceOffset + 64u, nativeSourceOffset + 68u);
            for (UINT64 byte = 0u; byte < footprintSpan; ++byte) {
                titleSource[guestOffset + byte] = static_cast<std::byte>((91u + byte * 7u + byte / titlePitch) & 255u);
            }
        }
        std::fill_n(titleWindow, pageBytes, untouched);
        auto list = beginCompatList();
        if (!list) return false;
        const auto upload = footprint(src.Get(), guestOffset);
        const auto download = footprint(destWindow, guestOffset);
        ScarlettCommandList::CopyTextureRegionX(list.get(), &texLoc, 0u, 0u, 0u, &upload, &uploadBox);
        list->desktop->ResourceBarrier(1u, &textureBarrier);
        ScarlettCommandList::CopyTextureRegionX(list.get(), &download, 1u, 1u, 0u, &texLoc, &downloadBox);
        auto restoreTexture = textureBarrier;
        std::swap(restoreTexture.Transition.StateBefore, restoreTexture.Transition.StateAfter);
        list->desktop->ResourceBarrier(1u, &restoreTexture);
        list->desktop->CopyBufferRegion(readback.Get(), 0ull, parent.Get(), 0ull, nativeBytes);
        if (FAILED(ScarlettCommandList::Close(list.get())) || !submit(list->desktop.Get())) return false;

        std::vector<std::byte> expectedTitle(pageBytes, untouched);
        for (UINT row = 0u; row < 2u; ++row) {
            const UINT64 titleRow = firstRow + row * titlePitch;
            const UINT64 nativeRow = destOrigin + titleRow;
            if (!ownership.IsRangeWritten(parent.Get(), nativeRow, rowBytes) ||
                ownership.IsRangeWritten(parent.Get(), nativeRow - 1u, 1u) ||
                ownership.IsRangeWritten(parent.Get(), nativeRow + rowBytes, 1u)) return false;
            const auto* sourceRow = gpuSource ? expected.data() + sourceBase + titleRow : titleSource + titleRow;
            std::memcpy(expected.data() + nativeRow, sourceRow, rowBytes);
            std::memcpy(expectedTitle.data() + titleRow, sourceRow, rowBytes);
        }
        if (FAILED(readback->Map(0u, &allBytes, &mapped)) || !mapped) return false;
        const bool gpuMatches = std::memcmp(mapped, expected.data(), expected.size()) == 0;
        readback->Unmap(0u, &noBytes);
        const auto writes = RecordedPlacedBufferReadbacks(list.get());
        const bool needsRepack = (destOrigin + guestOffset) % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT != 0ull;
        return gpuMatches && writes.size() == 1u && writes.front().destinationOffset == firstRow &&
            static_cast<bool>(writes.front().scratch) == needsRepack && writes.front().Publish() == S_OK &&
            std::memcmp(titleWindow, expectedTitle.data(), expectedTitle.size()) == 0;
    };
    // Repacks are needed for a valid Gen9 offset of 256 or a translated native offset of 768.
    if (!makeLazyView(titleSource, titleDesc, lazySource, src) ||
        !makeLazyView(titleDest, titleDesc, lazyDest, dst)) return 2;
    if (!verifyTextureCopy(512ull, true, dst.Get(), destBase, titleDest) ||
        !verifyTextureCopy(256ull, false, dst.Get(), destBase, titleDest) ||
        !verifyTextureCopy(512ull, true, shiftedDest.Get(), shiftedDestBase, titleShiftedDest)) {
        std::puts("FAIL: projected texture copies corrupted a row, padding or a neighboring window");
        return 1;
    }
    const auto rejectsTextureCopy = [&](UINT64 guestOffset, HRESULT reason) {
        auto rejected = beginCompatList();
        if (!rejected) return false;
        const auto location = footprint(src.Get(), guestOffset);
        ScarlettCommandList::CopyTextureRegionX(rejected.get(), &texLoc, 0u, 0u, 0u, &location, &uploadBox);
        if (FAILED(rejected->desktop->Close())) return false;
        return rejected->recordingStatus == reason;
    };
    if (!rejectsTextureCopy(logicalBytes & ~255ull, E_INVALIDARG)) {
        std::puts("FAIL: projected texture footprint escaped the logical source window");
        return 1;
    }
    ownership.ForgetResource(parent.Get());
    const UINT64 partialRow = sourceBase + 512ull + titlePitch + pixelBytes;
    ownership.MarkWritten(parent.Get(), partialRow, partialRow + pixelBytes);
    if (!rejectsTextureCopy(512ull, DXGI_ERROR_UNSUPPORTED)) {
        std::puts("FAIL: projected texture source must not guess between mixed CPU and GPU bytes");
        return 1;
    }
    std::puts("PASS: projected texture copies preserve native and title rows across desktop repacking");
    return 0;
}

static int TestPhase26RootRefreshAndOverlappingBufferAliases(bool rootLookupOnly = false)
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll
        ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3d12Dll, "D3D12CreateDevice"))
        : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) ||
        !device) {
        std::puts("PHASE26 SKIPPED: native D3D12 device unavailable");
        return 0;
    }

    // 1. Verify ScarlettResourceAddressRegistry::HasOverlappingBufferAlias &
    // CollectOverlappingBufferAliases find the parent pool even when the smaller
    // child buffer is the newest exact-base entry (the bug that dropped aliasCopies).
    auto makeBuf = [&](UINT64 bytes, D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES initState,
                       D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) -> ComPtr<ID3D12Resource> {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heapType;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = flags;
        ComPtr<ID3D12Resource> res;
        (void)device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, initState, nullptr, IID_PPV_ARGS(res.GetAddressOf()));
        return res;
    };

    constexpr UINT64 kPoolBytes = 6ull * 1024ull * 1024ull;
    constexpr UINT64 kChildOff = 128ull * 1024ull;
    constexpr UINT64 kChildBytes = 256ull * 1024ull;
    void* const backingMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kPoolBytes), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!backingMem) {
        std::puts("FAIL: PHASE26 VirtualAlloc failed");
        return 1;
    }
    const UINT64 baseVa = reinterpret_cast<UINT64>(backingMem);
    auto parentBuf = makeBuf(kPoolBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
    auto childBuf = makeBuf(kChildBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
    auto siblingBuf = makeBuf(kChildBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
    if (!parentBuf || !childBuf || !siblingBuf) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::puts("FAIL: PHASE26 buffer creation failed");
        return 1;
    }

    auto reg = pc_compat::ScarlettResourceAddressRegistry::Create();
    ComPtr<ID3D12Resource> parentProxy;
    if (FAILED(pc_compat::ScarlettResource::Wrap(
            parentBuf.Get(), baseVa, kPoolBytes, true, IID_PPV_ARGS(&parentProxy), reg))) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        return 1;
    }
    auto childReg = reg->Register(baseVa + kChildOff, kChildBytes, childBuf.Get());
    binding_detail::ComputeRootVaResolveContext parentFirst{};
    parentFirst.registry = reg.get();
    binding_detail::ComputeRootVaResolveContext childFirst{};
    childFirst.registry = reg.get();
    const UINT64 childVa = baseVa + kChildOff;
    const bool exactRootsMatch = CheckComputeRootSrv(parentFirst, baseVa, parentBuf.Get(), kPoolBytes) &&
        CheckComputeRootSrv(parentFirst, childVa, childBuf.Get(), kChildBytes) &&
        CheckComputeRootSrv(childFirst, childVa, childBuf.Get(), kChildBytes) &&
        CheckComputeRootSrv(childFirst, baseVa, parentBuf.Get(), kPoolBytes);
    auto siblingReg = reg->Register(baseVa + kChildOff, kChildBytes, siblingBuf.Get());
    if (!exactRootsMatch || !CheckComputeRootSrv(parentFirst, childVa, siblingBuf.Get(), kChildBytes)) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::puts("FAIL: PHASE26 Compute Root did not preserve exact child selection across cache order or registration changes");
        return 1;
    }
    auto rootScratchBuf = makeBuf(kComputeRootScratchBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
    if (!rootScratchBuf) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::puts("FAIL: PHASE26 exact Compute Root buffer creation failed");
        return 1;
    }
    if (!CheckComputeRootUmaFallback(device.Get(), *reg, rootScratchBuf.Get())) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        return 1;
    }
    auto projectedRootBuf = makeBuf(kComputeRootScratchBytes, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (!projectedRootBuf) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        return 1;
    }
    // Test buffers created directly on the desktop device bypass the shim's
    // native resource retirement hook and can reuse earlier fixture addresses.
    pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(projectedRootBuf.Get());
    struct ProjectedFixtureCleanup {
        ID3D12Resource* buffer;
        ~ProjectedFixtureCleanup()
        {
            ForgetUmaRefreshedBuffer(buffer);
            pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(buffer);
        }
    } projectionCleanup{projectedRootBuf.Get()};
    if (!CheckComputeRootProjections(device.Get(), projectedRootBuf.Get(), childVa)) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::puts("FAIL: PHASE26 Compute Root lost the native projection or crossed its logical window");
        return 1;
    }
    if (!CheckInputAssemblerProjections(device.Get(), projectedRootBuf.Get())) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::puts("FAIL: PHASE26 IA lost the native projection or crossed its logical window");
        return 1;
    }
    if (rootLookupOnly) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::puts("PASS: Compute Root exact address selection, Root and IA projections, registry changes and UMA CBV staging");
        return 0;
    }

    if (!reg->HasOverlappingBufferAlias(baseVa + kChildOff, kChildBytes, siblingBuf.Get()) ||
        !reg->HasOverlappingBufferAlias(baseVa + kChildOff, kChildBytes, childBuf.Get()) ||
        !reg->HasOverlappingBufferAlias(baseVa, kPoolBytes, parentBuf.Get()) ||
        !reg->HasOverlappingBufferAlias(baseVa + kChildOff, kChildBytes, nullptr) ||
        reg->HasOverlappingBufferAlias(baseVa + kPoolBytes + 65536ull, kChildBytes, nullptr)) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::puts("FAIL: PHASE26 HasOverlappingBufferAlias missed parent/child/sibling/nullptr alias");
        return 1;
    }

    std::vector<pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry> aliases;
    const HRESULT collectHr = reg->CollectOverlappingBufferAliases(
        baseVa + kChildOff, kChildBytes, siblingBuf.Get(), aliases);
    bool sawParent = false;
    bool sawChild = false;
    for (const auto& a : aliases) {
        if (a.native.Get() == parentBuf.Get()) sawParent = true;
        if (a.native.Get() == childBuf.Get()) sawChild = true;
        if (a.native.Get() == siblingBuf.Get()) {
            VirtualFree(backingMem, 0u, MEM_RELEASE);
            std::puts("FAIL: PHASE26 CollectOverlappingBufferAliases returned excluded self");
            return 1;
        }
    }
    if (FAILED(collectHr) || aliases.size() != 2u || !sawParent || !sawChild) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::printf("FAIL: PHASE26 CollectOverlappingBufferAliases hr=0x%08lX found=%zu sawParent=%d sawChild=%d\n",
                    static_cast<DWORD>(collectHr), aliases.size(), sawParent ? 1 : 0, sawChild ? 1 : 0);
        return 1;
    }

    // A native buffer can have two live VA registrations. Keep both offsets
    // visible to the physical alias planner even though the object is shared.
    {
        using Registry = pc_compat::ScarlettResourceAddressRegistry;
        const UINT64 secondChildVa = childVa + kChildBytes;
        auto secondChild = reg->Register(secondChildVa, kChildBytes, childBuf.Get());
        struct AliasQuery {
            UINT64 base;
            ID3D12Resource* source;
            std::vector<Registry::ResolvedEntry> entries;
        } query{baseVa, parentBuf.Get()};
        const auto visit = [](const Registry::BufferAliasReadView& view, void* context) noexcept -> HRESULT {
            auto& q = *static_cast<AliasQuery*>(context);
            std::vector<Registry::SpanMetadata> bindings;
            const HRESULT hr = view.CollectBufferMetadataByNative(q.source, bindings);
            if (FAILED(hr)) return hr;
            if (bindings.size() != 1u || bindings.front().baseAddress != q.base) return E_FAIL;
            return view.CollectOverlappingBufferAliases(
                q.base, bindings.front().backingBytes, q.source, q.entries);
        };
        const HRESULT viewHr = reg->WithBufferAliasReadView(visit, &query);
        const auto hasChildAt = [&](UINT64 va) {
            return std::count_if(query.entries.begin(), query.entries.end(), [&](const auto& entry) {
                return entry.native.Get() == childBuf.Get() && entry.baseAddress == va && entry.token != 0ull;
            }) == 1;
        };
        if (FAILED(viewHr) || query.entries.size() != 3u || !hasChildAt(childVa) || !hasChildAt(secondChildVa)) {
            VirtualFree(backingMem, 0u, MEM_RELEASE);
            std::puts("FAIL: PHASE26 registry snapshot lost a live VA for the same native alias");
            return 1;
        }
    }

    // A small UAV can overlap many independently backed views of a parent pool.
    // Verify that the registry returns every distinct native resource, not a fixed
    // number of the earliest registrations.
    std::vector<ComPtr<ID3D12Resource>> extraBuffers;
    std::vector<pc_compat::ScarlettResourceAddressRegistry::Registration> extraRegs;
    for (UINT i = 0; i < 10u; ++i) {
        auto extra = makeBuf(65536ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
        if (!extra) {
            VirtualFree(backingMem, 0u, MEM_RELEASE);
            std::puts("FAIL: PHASE26 additional alias allocation");
            return 1;
        }
        extraRegs.push_back(reg->Register(baseVa + kChildOff + (i % 4u) * 65536ull,
                                           65536ull, extra.Get()));
        extraBuffers.push_back(std::move(extra));
    }
    aliases.clear();
    const HRESULT collectAllHr = reg->CollectOverlappingBufferAliases(
        baseVa + kChildOff, kChildBytes, siblingBuf.Get(), aliases);
    for (const auto& extra : extraBuffers) {
        if (std::none_of(aliases.begin(), aliases.end(),
                [&](const auto& a) { return a.native.Get() == extra.Get(); })) {
            VirtualFree(backingMem, 0u, MEM_RELEASE);
            std::puts("FAIL: PHASE26 overlapping alias lost beyond eight targets");
            return 1;
        }
    }
    if (FAILED(collectAllHr) || aliases.size() != 12u) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::printf("FAIL: PHASE26 expected 12 distinct aliases, got %zu\n", aliases.size());
        return 1;
    }

    // A large reserved UMA range can have only a small allocation near its end.
    // Reserve VA without committing a 300 MiB host allocation.
    constexpr UINT64 kWideBytes = 320ull * 1024ull * 1024ull;
    void* wideVa = VirtualAlloc(nullptr, static_cast<SIZE_T>(kWideBytes), MEM_RESERVE, PAGE_NOACCESS);
    if (!wideVa) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::puts("FAIL: PHASE26 wide VA reservation");
        return 1;
    }
    {
        const UINT64 wideBase = reinterpret_cast<UINT64>(wideVa);
        auto farReg = reg->Register(wideBase + 300ull * 1024ull * 1024ull, kChildBytes, childBuf.Get());
        aliases.clear();
        if (!reg->HasOverlappingBufferAlias(wideBase, kWideBytes, parentBuf.Get()) ||
            FAILED(reg->CollectOverlappingBufferAliases(wideBase, kWideBytes, parentBuf.Get(), aliases)) ||
            aliases.size() != 1u || aliases[0].native.Get() != childBuf.Get()) {
            VirtualFree(wideVa, 0u, MEM_RELEASE);
            VirtualFree(backingMem, 0u, MEM_RELEASE);
            std::puts("FAIL: PHASE26 distant small alias in wide VA span");
            return 1;
        }
    }
    VirtualFree(wideVa, 0u, MEM_RELEASE);

    // 2. Verify RefreshRegisteredUmaBufferAtVa with requestedBytes=0 refreshes past the
    // old 1..2 MiB kUnsizedRootStripeBytes cutoff (data at offset 3.5 MiB must upload!).
    constexpr UINT64 kProbeOffset = 3ull * 1024ull * 1024ull + 512ull * 1024ull;
    constexpr uint32_t kMagic = 0x5A26C0DEu;
    std::memcpy(static_cast<uint8_t*>(backingMem) + kProbeOffset, &kMagic, sizeof(kMagic));

    // Force Map to publish a newer private VA. An existing root or IA binding
    // still addresses the original title allocation and must refresh from it.
    DWORD oldProtect = 0u;
    if (!VirtualProtect(backingMem, 65536u, PAGE_READONLY, &oldProtect)) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        return 1;
    }
    void* privateBacking = nullptr;
    const HRESULT mapHr = parentProxy->Map(0u, nullptr, &privateBacking);
    DWORD ignoredProtect = 0u;
    const bool restored = VirtualProtect(backingMem, 65536u, oldProtect, &ignoredProtect) != FALSE;
    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata newest{};
    if (!restored || FAILED(mapHr) || !privateBacking || privateBacking == backingMem ||
        !reg->TryPeekByNativeMetadata(parentBuf.Get(), newest) ||
        newest.baseAddress != reinterpret_cast<UINT64>(privateBacking) || !newest.hasOtherNativeBindings) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::puts("FAIL: PHASE26 Map must publish a private binding before the original VA refresh");
        return 1;
    }
    parentProxy->Unmap(0u, nullptr);

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    auto rbBuf = makeBuf(256ull, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) ||
        !rbBuf) {
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::puts("FAIL: PHASE26 D3D12 queue/list setup failed");
        return 1;
    }

    std::vector<ComPtr<ID3D12Resource>> transfers;
    UmaBufferRefreshContext ctx{};
    ctx.device = device.Get();
    ctx.cmdList = list.Get();
    ctx.transferResources = &transfers;
    ctx.resourceRegistry = reg.get();
    ctx.isInPlace = false;
    ctx.deferSyncToSubmit = false;
    const auto refreshRes = RefreshRegisteredUmaBufferAtVa(
        ctx, parentBuf.Get(), baseVa + 65536ull, /*requestedBytes=*/0ull);

    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = parentBuf.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1u, &b);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, parentBuf.Get(), kProbeOffset, sizeof(kMagic));
    if (FAILED(list->Close())) {
        ForgetUmaRefreshedBuffer(parentBuf.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(parentBuf.Get());
        VirtualFree(backingMem, 0u, MEM_RELEASE);
        std::puts("FAIL: PHASE26 list->Close failed");
        return 1;
    }
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1u, lists);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    (void)queue->Signal(fence.Get(), 1ull);
    if (fence->GetCompletedValue() < 1ull && ev) {
        (void)fence->SetEventOnCompletion(1ull, ev);
        WaitForSingleObject(ev, 5000u);
    }
    if (ev) CloseHandle(ev);

    uint32_t readBackVal = 0u;
    void* mapped = nullptr;
    const D3D12_RANGE readRange{0u, sizeof(readBackVal)};
    if (SUCCEEDED(rbBuf->Map(0u, &readRange, &mapped)) && mapped) {
        std::memcpy(&readBackVal, mapped, sizeof(readBackVal));
        const D3D12_RANGE noWrite{0u, 0u};
        rbBuf->Unmap(0u, &noWrite);
    }
    // Exercise the actual post-dispatch alias propagation recorder, not just
    // the registry lookup. Feed a GPU buffer write into the same path and read
    // every overlapping backing on the GPU. Cover large-parent -> children
    // and small-child -> parent/siblings separately.
    auto upload = makeBuf(kChildBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto aliasReadback = makeBuf(256ull, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    const auto transitionAlias = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES before,
                                     D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        list->ResourceBarrier(1u, &barrier);
    };
    const auto submitAliasVerification = [&](UINT64 fenceValue, std::span<const UINT32> expected) {
        if (FAILED(list->Close())) return false;
        queue->ExecuteCommandLists(1u, lists);
        if (FAILED(queue->Signal(fence.Get(), fenceValue))) return false;
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!done) return false;
        bool completed = fence->GetCompletedValue() >= fenceValue;
        if (!completed && SUCCEEDED(fence->SetEventOnCompletion(fenceValue, done))) {
            completed = WaitForSingleObject(done, 5000u) == WAIT_OBJECT_0;
        }
        CloseHandle(done);
        if (!completed || FAILED(device->GetDeviceRemovedReason())) return false;
        void* actual = nullptr;
        const D3D12_RANGE bytes{0u, expected.size_bytes()};
        if (FAILED(aliasReadback->Map(0u, &bytes, &actual)) || !actual) return false;
        const bool same = std::memcmp(actual, expected.data(), bytes.End) == 0;
        const D3D12_RANGE noWrite{};
        aliasReadback->Unmap(0u, &noWrite);
        return same;
    };
    auto verifyPropagation = [&](ID3D12Resource* writer, UINT64 writerOffset,
                                 UINT32 seed, UINT64 fenceValue) -> bool {
        if (!upload || !aliasReadback || fence->GetCompletedValue() < fenceValue - 1ull ||
            FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) return false;

        void* data = nullptr;
        const D3D12_RANGE noRead{0u, 0u};
        if (FAILED(upload->Map(0u, &noRead, &data)) || !data) return false;
        auto* words = static_cast<UINT32*>(data);
        for (UINT64 i = 0; i < kChildBytes / sizeof(UINT32); ++i) {
            words[i] = seed + static_cast<UINT32>(i);
        }
        const D3D12_RANGE written{0u, static_cast<SIZE_T>(kChildBytes)};
        upload->Unmap(0u, &written);

        ComPtr<ID3D12GraphicsCommandList> nativeCopy = list;
        std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> compatList(
            new ScarlettCommandList(std::move(nativeCopy), alloc.Get(), false, nullptr),
            &ScarlettCommandList::Release);
        compatList->resourceRegistry = reg;
        const ComputeBufferAliasWriter writerRange{writer, writerOffset, writerOffset + kChildBytes};
        std::vector<ComputeBufferAliasCopy> copies;
        if (writer == parentBuf.Get()) {
            const ComputeBufferAliasWriter isolated{writer, 0ull, sizeof(UINT32)};
            if (FAILED(PrepareComputeUavCrossAliasCopies(compatList.get(), std::span(&isolated, 1u), copies)) ||
                !copies.empty()) return false;
        }
        if (FAILED(PrepareComputeUavCrossAliasCopies(compatList.get(), std::span(&writerRange, 1u), copies))) {
            return false;
        }
        transitionAlias(writer, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(writer, writerOffset, upload.Get(), 0u, kChildBytes);
        transitionAlias(writer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        PropagateSelectiveComputeUavCrossAliases(compatList.get(), copies);

        std::vector<UINT32> expected;
        auto sample = [&](ID3D12Resource* res, UINT64 localOff, UINT64 sourceOff) {
            transitionAlias(res, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyBufferRegion(aliasReadback.Get(), expected.size() * sizeof(UINT32),
                                   res, localOff, sizeof(UINT32));
            transitionAlias(res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            expected.push_back(seed + static_cast<UINT32>(sourceOff / sizeof(UINT32)));
        };
        if (writer != parentBuf.Get()) {
            sample(parentBuf.Get(), kChildOff, 0ull);
            sample(parentBuf.Get(), kChildOff + kChildBytes - sizeof(UINT32),
                   kChildBytes - sizeof(UINT32));
        }
        if (writer != siblingBuf.Get()) {
            sample(siblingBuf.Get(), 0ull, 0ull);
            sample(siblingBuf.Get(), kChildBytes - sizeof(UINT32), kChildBytes - sizeof(UINT32));
        }
        sample(childBuf.Get(), 0ull, 0ull);
        sample(childBuf.Get(), kChildBytes - sizeof(UINT32), kChildBytes - sizeof(UINT32));
        for (UINT i = 0; i < extraBuffers.size(); ++i) {
            const UINT64 off = (i % 4u) * 65536ull;
            sample(extraBuffers[i].Get(), 0ull, off);
            sample(extraBuffers[i].Get(), 65536ull - sizeof(UINT32), off + 65536ull - sizeof(UINT32));
        }
        return submitAliasVerification(fenceValue, expected);
    };

    const bool largeWriterOk = verifyPropagation(parentBuf.Get(), kChildOff, 0x26A00000u, 2ull);
    const bool smallWriterOk = largeWriterOk &&
        verifyPropagation(siblingBuf.Get(), 0ull, 0x26B00000u, 3ull);
    auto& p26GpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
    ForgetUmaRefreshedBuffer(parentBuf.Get());
    p26GpuTracker.ForgetResource(parentBuf.Get());
    ForgetUmaRefreshedBuffer(childBuf.Get());
    p26GpuTracker.ForgetResource(childBuf.Get());
    ForgetUmaRefreshedBuffer(siblingBuf.Get());
    p26GpuTracker.ForgetResource(siblingBuf.Get());
    for (const auto& extra : extraBuffers) {
        ForgetUmaRefreshedBuffer(extra.Get());
        p26GpuTracker.ForgetResource(extra.Get());
    }
    aliases.clear();
    extraRegs.clear();
    parentProxy.Reset();
    childReg = {};
    siblingReg = {};
    transfers.clear();
    VirtualFree(backingMem, 0u, MEM_RELEASE);

    if (!largeWriterOk || !smallWriterOk) {
        std::printf("FAIL: PHASE26 GPU alias propagation (large=%d small=%d)\n",
                    largeWriterOk ? 1 : 0, smallWriterOk ? 1 : 0);
        return 1;
    }
    if (!refreshRes.recordedGpuCopy || readBackVal != kMagic) {
        std::printf("FAIL: PHASE26 original VA refresh after Map failed (recorded=%d got=0x%08X want=0x%08X)\n",
                    refreshRes.recordedGpuCopy ? 1 : 0, readBackVal, kMagic);
        return 1;
    }
    std::puts("PASS: PHASE26 original unsized root refresh after Map, 12-alias lookup, wide-span lookup, and bidirectional GPU alias propagation");
    return 0;
}

static int TestPhase26MultiWriterAliases()
{
    using namespace pc_compat::d3d12_internal;
    using pc_compat::translated_detail::CreateDefaultBuffer;
    using pc_compat::translated_detail::MakeTransitionBarrier;
    using Microsoft::WRL::ComPtr;

    constexpr UINT64 kChildOffset = 64ull * 1024ull;
    constexpr UINT64 kChildBytes = 64ull * 1024ull;
    constexpr UINT64 kSiblingNativeOffset = kChildOffset;
    constexpr UINT64 kChildNativeOffset = 2ull * kChildOffset;
    constexpr UINT32 kFirstValue = 0x26A12345u;
    constexpr UINT32 kSecondValue = 0x26B45678u;
    constexpr UINT32 kThirdValue = 0x26C789ABu;
    constexpr UINT32 kFourthValue = 0x26DABCEDu;
    constexpr UINT32 expected[]{
        kFirstValue, kSecondValue, kThirdValue, kFourthValue,
        kFirstValue, kSecondValue, kThirdValue, kFourthValue,
        kFirstValue, kSecondValue, kThirdValue, kFourthValue};
    constexpr char shader[] =
        "RWBuffer<uint> first : register(u0);\n"
        "RWBuffer<uint> second : register(u1);\n"
        "RWBuffer<uint> third : register(u2);\n"
        "RWBuffer<uint> fourth : register(u3);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "    first[0] = 0x26A12345u; second[0] = 0x26B45678u;\n"
        "    third[0] = 0x26C789ABu; fourth[0] = 0x26DABCEDu;\n"
        "}\n";

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) {
        std::puts("PHASE26-MULTI BLOCKED: native D3D12 device unavailable");
        return 2;
    }
    ComPtr<ID3D12Resource> parent, sibling, child;
    if (FAILED(CreateDefaultBuffer(device.Get(), kChildOffset + kChildBytes, true, parent)) ||
        FAILED(CreateDefaultBuffer(device.Get(), kSiblingNativeOffset + kChildBytes, true, sibling)) ||
        FAILED(CreateDefaultBuffer(device.Get(), kChildNativeOffset + kChildBytes, false, child))) {
        std::puts("FAIL: PHASE26-MULTI create alias buffers");
        return 1;
    }
    constexpr SIZE_T kTitleBytes = kChildOffset + kChildBytes;
    struct TitleBacking {
        void* ptr;
        ~TitleBacking() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
    } titleBacking{VirtualAlloc(nullptr, kTitleBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)};
    if (!titleBacking.ptr) return 1;
    const UINT64 titleVa = reinterpret_cast<UINT64>(titleBacking.ptr);
    auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
    ComPtr<ID3D12Resource> parentProxy;
    const auto parentDesc = parent->GetDesc();
    if (FAILED(pc_compat::ScarlettResource::Wrap(parent.Get(), titleVa, kTitleBytes, true,
            IID_PPV_ARGS(&parentProxy), registry, &parentDesc))) return 1;
    const UINT64 childTitleVa = titleVa + kChildOffset;
    // One projection names the parent's existing bytes. The other backings
    // store those same guest bytes at independent native offsets.
    auto parentSliceReg = registry->RegisterProjectedBuffer(childTitleVa, kChildBytes, parent.Get(), kChildOffset);
    auto siblingReg = registry->RegisterProjectedBuffer(childTitleVa, kChildBytes, sibling.Get(), kSiblingNativeOffset);
    auto childReg = registry->RegisterProjectedBuffer(childTitleVa, kChildBytes, child.Get(), kChildNativeOffset);
    if (!parentSliceReg.Valid() || !siblingReg.Valid() || !childReg.Valid()) {
        std::puts("FAIL: PHASE26-MULTI register title alias ranges");
        return 1;
    }

    // The production Map fallback publishes a newer private CPU address for
    // the same native buffer. The older title VA must still propagate writes.
    DWORD oldProtect = 0u;
    if (!VirtualProtect(titleBacking.ptr, kChildOffset, PAGE_READONLY, &oldProtect)) return 1;
    void* shadow = nullptr;
    const HRESULT mapHr = parentProxy->Map(0u, nullptr, &shadow);
    DWORD ignoredProtect = 0u;
    if (!VirtualProtect(titleBacking.ptr, kChildOffset, oldProtect, &ignoredProtect)) return 1;
    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata latest{};
    if (FAILED(mapHr) || !shadow || shadow == titleBacking.ptr ||
        !registry->TryPeekByNativeMetadata(parent.Get(), latest) ||
        latest.baseAddress != reinterpret_cast<UINT64>(shadow) || !latest.hasOtherNativeBindings) {
        std::puts("FAIL: PHASE26-MULTI Map must publish a second binding for the same native buffer");
        return 1;
    }
    parentProxy->Unmap(0u, nullptr);

    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4u, 0u, 0u, 0u};
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {1u, &range};
    D3D12_ROOT_SIGNATURE_DESC rsDesc{1u, &param, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    std::vector<uint8_t> bytecode;
    ComPtr<ID3D12RootSignature> root;
    if (!CompileTestHlsl(shader, "phase26_alias_writers.hlsl", bytecode) ||
        !SerializeOracleRootSignature(device.Get(), rsDesc, root)) {
        std::puts("FAIL: PHASE26-MULTI create compute shader and root signature");
        return 1;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    D3D12_HEAP_PROPERTIES readbackHeap{};
    readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
    readbackHeap.CreationNodeMask = 1u;
    readbackHeap.VisibleNodeMask = 1u;
    auto readbackDesc = child->GetDesc();
    readbackDesc.Width = sizeof(expected);
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> native;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))) ||
        FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap))) ||
        FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &readbackDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) ||
        FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(),
            IID_PPV_ARGS(&native))) || FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        std::puts("FAIL: PHASE26-MULTI create GPU test state");
        return 1;
    }

    ComPtr<ID3D12GraphicsCommandList> nativeCopy = native;
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(nativeCopy), allocator.Get(), false, nullptr),
        &ScarlettCommandList::Release);
    list->resourceRegistry = registry;
    const ComputeBufferAliasWriter ambiguous[]{{parent.Get()}, {sibling.Get()}};
    std::vector<ComputeBufferAliasCopy> copies;
    ComputeBufferAliasFailure failure{};
    {
        auto conflictingBinding = registry->Register(titleVa + kChildOffset, kChildBytes, parent.Get());
        const ComputeBufferAliasWriter writer{parent.Get(), kChildOffset, kChildOffset + sizeof(UINT32)};
        if (!conflictingBinding.Valid() ||
            PrepareComputeUavCrossAliasCopies(list.get(), std::span(&writer, 1u), copies, &failure) !=
                DXGI_ERROR_UNSUPPORTED || !copies.empty() || !failure.reason ||
            std::strcmp(failure.reason, "same-native-offset-conflict") != 0 ||
            failure.peer.resource != parent.Get() || failure.peer.begin != 0ull) {
            std::puts("FAIL: PHASE26-MULTI same native at mismatched offsets must reject the write");
            return 1;
        }
    }
    // The parent's first DWORD has no peers. Later writes in this same
    // recording hit the aliased child range, with all generations unchanged.
    const ComputeBufferAliasWriter isolated[]{{parent.Get(), 0ull, sizeof(UINT32)},
                                               {sibling.Get(), 0ull, sizeof(UINT32)}};
    if (FAILED(PrepareComputeUavCrossAliasCopies(list.get(), isolated, copies, &failure)) ||
        !copies.empty() || failure.reason) {
        std::puts("FAIL: PHASE26-MULTI writes outside the child span must have no alias copies");
        return 1;
    }
    if (PrepareComputeUavCrossAliasCopies(list.get(), ambiguous, copies, &failure) != DXGI_ERROR_UNSUPPORTED ||
        !copies.empty() || !failure.reason || std::strcmp(failure.reason, "destination-writer") != 0 ||
        failure.writer.resource != parent.Get() || failure.peer.resource != sibling.Get()) {
        std::puts("FAIL: PHASE26-MULTI ambiguous overlap did not report both writers with an empty plan");
        return 1;
    }

    // The parent writes two adjacent DWORDs and one after a gap. The sibling
    // writes into the gap in the same Dispatch, so a spanning copy loses data.
    const ComputeBufferAliasWriter disjoint[]{
        {parent.Get(), kChildOffset, kChildOffset + sizeof(UINT32)},
        {parent.Get(), kChildOffset + sizeof(UINT32), kChildOffset + 2u * sizeof(UINT32)},
        {sibling.Get(), kSiblingNativeOffset + 2u * sizeof(UINT32), kSiblingNativeOffset + 3u * sizeof(UINT32)},
        {parent.Get(), kChildOffset + 3u * sizeof(UINT32), kChildOffset + 4u * sizeof(UINT32)}};
    if (FAILED(PrepareComputeUavCrossAliasCopies(list.get(), disjoint, copies, &failure)) ||
        copies.empty() || failure.reason) {
        std::puts("FAIL: PHASE26-MULTI disjoint views were not admitted for propagation");
        return 1;
    }
    const auto childPrefix = std::find_if(copies.begin(), copies.end(), [&](const auto& copy) {
        return copy.source == parent.Get() && copy.destination.Get() == child.Get() &&
            copy.dstOffset == kChildNativeOffset;
    });
    if (childPrefix == copies.end() || childPrefix->srcOffset != kChildOffset ||
        childPrefix->bytes != 2u * sizeof(UINT32)) {
        std::puts("FAIL: PHASE26-MULTI adjacent copies must merge without spanning the other writer");
        return 1;
    }
    auto handle = heap->GetCPUDescriptorHandleForHeapStart();
    const UINT descriptorStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R32_UINT;
    view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    view.Buffer.NumElements = 1u;
    for (const auto& writer : disjoint) {
        view.Buffer.FirstElement = writer.begin / sizeof(UINT32);
        device->CreateUnorderedAccessView(writer.resource, nullptr, &view, handle);
        handle.ptr += descriptorStep;
    }
    ID3D12Resource* const gpuWriters[]{parent.Get(), sibling.Get()};
    for (auto* writer : gpuWriters) {
        const auto barrier = MakeTransitionBarrier(
            writer, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        native->ResourceBarrier(1u, &barrier);
    }
    ID3D12DescriptorHeap* const heaps[]{heap.Get()};
    native->SetDescriptorHeaps(1u, heaps);
    native->SetComputeRootSignature(root.Get());
    native->SetComputeRootDescriptorTable(0u, heap->GetGPUDescriptorHandleForHeapStart());
    native->Dispatch(1u, 1u, 1u);
    for (auto* writer : gpuWriters) {
        const auto barrier = MakeTransitionBarrier(
            writer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        native->ResourceBarrier(1u, &barrier);
    }
    PropagateSelectiveComputeUavCrossAliases(list.get(), copies);

    ID3D12Resource* const readers[]{parent.Get(), sibling.Get(), child.Get()};
    constexpr UINT64 offsets[]{kChildOffset, kSiblingNativeOffset, kChildNativeOffset};
    constexpr UINT64 kReadBytes = 4u * sizeof(UINT32);
    for (size_t i = 0u; i < std::size(readers); ++i) {
        auto barrier = MakeTransitionBarrier(readers[i], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        native->ResourceBarrier(1u, &barrier);
        native->CopyBufferRegion(readback.Get(), i * kReadBytes, readers[i], offsets[i], kReadBytes);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        native->ResourceBarrier(1u, &barrier);
    }
    if (FAILED(native->Close())) return 1;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!done) return 1;
    ID3D12CommandList* const submitted[]{native.Get()};
    queue->ExecuteCommandLists(1u, submitted);
    const bool completed = SUCCEEDED(queue->Signal(fence.Get(), 1ull)) &&
        SUCCEEDED(fence->SetEventOnCompletion(1ull, done)) && WaitForSingleObject(done, 5000u) == WAIT_OBJECT_0;
    CloseHandle(done);
    if (!completed || FAILED(device->GetDeviceRemovedReason())) return 1;
    const D3D12_RANGE read{0u, sizeof(expected)};
    void* mapped = nullptr;
    if (FAILED(readback->Map(0u, &read, &mapped)) || !mapped) return 1;
    const bool same = std::memcmp(mapped, expected, sizeof(expected)) == 0;
    const D3D12_RANGE noWrite{};
    readback->Unmap(0u, &noWrite);
    if (!same) {
        std::puts("FAIL: PHASE26-MULTI both GPU writers must survive in all three backings");
        return 1;
    }
    std::puts("PASS: PHASE26-MULTI both GPU writers survive with projected offsets and a newer Map binding");
    return 0;
}

static int TestProjectedBufferViewPublication(bool pointerViews = false)
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using pc_compat::ScarlettResource;
    using pc_compat::ScarlettResourceLazySpec;
    using pc_compat::ScarlettResourceMaterialization;
    using pc_compat::d3d12_internal::ScarlettDevice;
    using pc_compat::d3d12_internal::ResourceLifecycleState;
    using pc_compat::translated_detail::CreateDefaultBuffer;
    using pc_compat::translated_detail::MakeTransitionBarrier;
    using Microsoft::WRL::ComPtr;

    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> backing, samples;
    constexpr UINT kBackingBytes = 128u;
    constexpr UINT kSampleBytes = 16u;
    constexpr UINT64 kLogicalBytes = 16u;
    if (!CreateOracleD3D12Device(device) ||
        FAILED(CreateDefaultBuffer(device.Get(), kBackingBytes, true, backing)) ||
        FAILED(CreateDefaultBuffer(device.Get(), kSampleBytes, true, samples))) {
        std::puts("PROJECTED-VIEW BLOCKED: D3D12 buffer setup");
        return 2;
    }

    auto release = [](void* p) { if (p) VirtualFree(p, 0u, MEM_RELEASE); };
    std::unique_ptr<void, decltype(release)> titleMemory(
        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), release);
    ScarlettDevice writer{};
    writer.desktop = device;
    writer.resourceRegistry = pc_compat::ScarlettResourceAddressRegistry::Create();
    writer.srvBacking = pc_compat::ScarlettSrvBackingResolver::Create(device.Get(), writer.resourceRegistry);
    writer.descriptors = std::make_shared<Bridge>(device.Get(), writer.resourceRegistry);
    if (!titleMemory || !writer.resourceRegistry || !writer.srvBacking) return 2;
    const auto lifecycle = std::make_shared<ResourceLifecycleState>();
    lifecycle->descriptors = writer.descriptors;
    const pc_compat::ScarlettResourceDestroyHook destroyHook{&ScarlettDevice::OnScarlettResourceDestroyed,
                                                           lifecycle, nullptr};
    const UINT64 srcTitle = reinterpret_cast<UINT64>(titleMemory.get());
    const UINT64 dstTitle = srcTitle + 256u;
    const UINT64 srcAliasTitle = srcTitle + 512u;
    const UINT64 shortTitle = srcTitle + 768u;
    using Registration = pc_compat::ScarlettResourceAddressRegistry::Registration;
    Registration src, dst, srcAlias, shortView;
    ComPtr<ID3D12Resource> srcPointer, dstPointer, aliasPointer, shortPointer;
    ComPtr<ID3D12Resource> counterPointer, counterAliasPointer, counterBacking;
    const auto wrap = [&](ID3D12Resource* native, UINT64 title, UINT64 width, UINT64 origin,
                          ComPtr<ID3D12Resource>& out) {
        auto logicalDesc = native->GetDesc();
        logicalDesc.Width = width;
        return SUCCEEDED(ScarlettResource::Wrap(native, title, width, true, IID_PPV_ARGS(&out),
            writer.resourceRegistry, &logicalDesc, destroyHook, origin));
    };
    struct LazyWindow { ID3D12Resource* native; UINT64 origin; };
    LazyWindow deferredDst{backing.Get(), 64u}, deferredAlias{backing.Get(), 32u};
    const auto makeLazy = [&](UINT64 title, LazyWindow& window, ComPtr<ID3D12Resource>& out) {
        ScarlettResourceLazySpec spec{};
        spec.desktopDevice = device.Get();
        spec.nativeDesc = backing->GetDesc();
        spec.nativeDesc.Width = kLogicalBytes;
        spec.plannedHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        spec.mayMaterializeProjectedBuffer = true;
        spec.ctx = &window;
        spec.fn = [](void* ctx, ScarlettResource&, ScarlettResourceMaterialization& materialized) noexcept {
            const auto& window = *static_cast<const LazyWindow*>(ctx);
            materialized.native = window.native;
            materialized.nativeBufferOrigin = window.origin;
            return S_OK;
        };
        return SUCCEEDED(ScarlettResource::CreateLazy(spec, title, kLogicalBytes, true, IID_PPV_ARGS(&out),
            writer.resourceRegistry, &spec.nativeDesc, destroyHook));
    };
    if (pointerViews) {
        if (FAILED(CreateDefaultBuffer(device.Get(), 8192u, true, counterBacking)) ||
            !wrap(backing.Get(), srcTitle, kLogicalBytes, 32u, srcPointer) ||
            !wrap(backing.Get(), shortTitle, 8u, 0u, shortPointer) ||
            !wrap(counterBacking.Get(), shortTitle + 256u, sizeof(UINT), 4096u, counterPointer) ||
            !wrap(counterBacking.Get(), shortTitle + 512u, sizeof(UINT), 4096u, counterAliasPointer) ||
            !makeLazy(dstTitle, deferredDst, dstPointer) || !makeLazy(srcAliasTitle, deferredAlias, aliasPointer)) return 2;
    } else {
        src = writer.resourceRegistry->RegisterProjectedBuffer(srcTitle, kLogicalBytes, backing.Get(), 32u);
        dst = writer.resourceRegistry->RegisterProjectedBuffer(dstTitle, kLogicalBytes, backing.Get(), 64u);
        srcAlias = writer.resourceRegistry->RegisterProjectedBuffer(srcAliasTitle, kLogicalBytes, backing.Get(), 32u);
        shortView = writer.resourceRegistry->RegisterProjectedBuffer(shortTitle, 8u, backing.Get(), 0u);
        if (!src.Valid() || !dst.Valid() || !srcAlias.Valid() || !shortView.Valid()) return 2;
    }

    auto& bridge = *writer.descriptors;
    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    constexpr UINT kLogicalSlots = 128u;
    constexpr UINT kTableSlot = 80u;
    constexpr UINT kViewCount = 5u;
    std::array<Bridge::CpuMirrorToken, kLogicalSlots> tokens{};
    const UINT64 heapTitleBase = reinterpret_cast<UINT64>(tokens.data());
    Bridge::HeapOptions options{};
    options.xboxCpu = {heapTitleBase, increment};
    options.xboxGpu = {heapTitleBase, increment};
    options.mirrorXboxCpu = true;
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(63u, 0u);
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kLogicalSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (increment != sizeof(Bridge::CpuMirrorToken) ||
        FAILED(bridge.CreateHeap(heapDesc, options, heap)) || !heap || kTableSlot < heap->DirectVisibleCount()) {
        std::puts("PROJECTED-VIEW BLOCKED: mirrored overflow heap setup");
        return 2;
    }
    ID3D12Resource* const addresses =
        bridge.AcquireLiveViewAddressBufferForNativeHeap(heap->NativeVisibleHeap());
    if (!addresses) return 2;

    const UINT64 tableTitle = heapTitleBase + UINT64{kTableSlot} * increment;
    const auto writeView = [&](const auto& view, UINT relativeSlot, UINT64 titleVa, UINT64 bytes) {
        // The GDKX payload puts title VA after the desktop descriptor.
        static_assert(sizeof(view) == 0x28u);
        auto resourceInfo = backing->GetDesc();
        resourceInfo.Width = bytes;
        std::array<uint8_t, 64u> payload{};
        std::memcpy(payload.data(), &view, sizeof(view));
        std::memcpy(payload.data() + 0x28u, &titleVa, sizeof(titleVa));
        const SIZE_T destination = static_cast<SIZE_T>(tableTitle + UINT64{relativeSlot} * increment);
        if constexpr (std::is_same_v<std::remove_cvref_t<decltype(view)>, D3D12_SHADER_RESOURCE_VIEW_DESC>) {
            ScarlettDevice::WriteShaderResourceViewX(&writer, &resourceInfo, payload.data(), destination);
        } else {
            ScarlettDevice::WriteUnorderedAccessViewX(&writer, &resourceInfo, payload.data(), destination);
        }
    };
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_UINT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    const auto cpuSlot = [&](UINT slot) -> D3D12_CPU_DESCRIPTOR_HANDLE {
        return {static_cast<SIZE_T>(tableTitle + UINT64{slot} * increment)};
    };
    if (pointerViews) {
        srv.Buffer = {2u, 2u, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
        if (FAILED(bridge.CreateShaderResourceView(srcPointer.Get(), &srv, cpuSlot(0u), true))) return 1;
        {
            // Registration tokens are local to a bridge. Sharing the desktop
            // device and allocation does not make the title windows equivalent.
            const auto foreignRegistry = pc_compat::ScarlettResourceAddressRegistry::Create();
            ComPtr<ID3D12Resource> foreign;
            auto foreignDesc = backing->GetDesc();
            foreignDesc.Width = kLogicalBytes;
            if (!foreignRegistry || FAILED(ScarlettResource::Wrap(backing.Get(), srcTitle, kLogicalBytes,
                    true, IID_PPV_ARGS(&foreign), foreignRegistry, &foreignDesc, {}, 0ull))) return 2;
            auto* const foreignProxy = ScarlettResource::TryFromResource(foreign.Get());
            auto* const localProxy = ScarlettResource::TryFromResource(srcPointer.Get());
            if (!foreignProxy || !localProxy ||
                foreignProxy->BufferProjectionToken() != localProxy->BufferProjectionToken()) return 2;
            const HRESULT foreignHr = bridge.CreateShaderResourceView(foreign.Get(), &srv, cpuSlot(8u));
            if (foreignHr != E_INVALIDARG) {
                std::printf("FAIL: pointer SRV selected a foreign title window with a colliding token (hr=0x%08lX)\n",
                    static_cast<DWORD>(foreignHr));
                return 1;
            }
        }
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.Buffer = {0u, 4u, 0u, D3D12_BUFFER_SRV_FLAG_RAW};
        if (FAILED(bridge.CreateShaderResourceView(srcPointer.Get(), &srv, cpuSlot(1u)))) return 1;
        // The native origin is not divisible by the 12-byte stride. This
        // structured view must bind the same first byte through a raw view.
        srv.Format = DXGI_FORMAT_UNKNOWN;
        srv.Buffer = {0u, 1u, 12u, D3D12_BUFFER_SRV_FLAG_NONE};
        if (FAILED(bridge.CreateShaderResourceView(aliasPointer.Get(), &srv, cpuSlot(2u)))) return 1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_UINT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer = {2u, 2u, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
        if (FAILED(bridge.CreateUnorderedAccessView(dstPointer.Get(), nullptr, &uav, cpuSlot(3u)))) return 1;
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.Buffer = {0u, 4u, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_RAW};
        if (FAILED(bridge.CreateUnorderedAccessView(dstPointer.Get(), nullptr, &uav, cpuSlot(4u)))) return 1;
        uav.Buffer.NumElements = 2u;
        if (FAILED(bridge.CreateUnorderedAccessView(shortPointer.Get(), nullptr, &uav, cpuSlot(5u)))) return 1;
        uav.Buffer.NumElements = 3u;
        if (bridge.CreateUnorderedAccessView(shortPointer.Get(), nullptr, &uav, cpuSlot(5u)) != E_INVALIDARG) {
            std::puts("FAIL: pointer UAV exposed bytes beyond the title buffer");
            return 1;
        }
        uav.Format = DXGI_FORMAT_UNKNOWN;
        uav.Buffer = {0u, 1u, 4u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
        if (FAILED(bridge.CreateUnorderedAccessView(dstPointer.Get(), counterPointer.Get(), &uav, cpuSlot(6u)))) return 1;
        const auto counterToken = tokens[kTableSlot + 6u];
        if (dstPointer->GetDesc().Width != kLogicalBytes ||
            !ScarlettResource::Unwrap(dstPointer.Get()) || !ScarlettResource::Unwrap(aliasPointer.Get())) return 1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC actual{};
        ComPtr<ID3D12Resource> resource;
        bool hasCounter = false;
        if (bridge.InspectCpuMirrorUav(counterToken, actual, resource, &hasCounter) !=
                Bridge::UavMirrorInspection::Resource || !hasCounter || resource.Get() != backing.Get() ||
            actual.Buffer.FirstElement != 16ull || actual.Buffer.CounterOffsetInBytes != 4096ull ||
            actual.Buffer.StructureByteStride != 4u) {
            std::puts("FAIL: pointer UAV counter lost its independent projection");
            return 1;
        }
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.Buffer = {1u, 1u, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_RAW};
        if (FAILED(bridge.CreateUnorderedAccessView(dstPointer.Get(), nullptr, &uav, cpuSlot(7u)))) return 1;
    } else {
        srv.Buffer = {1u, 2u, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
        writeView(srv, 0u, srcTitle + 4u, kLogicalBytes);
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.Buffer = {0u, 4u, 0u, D3D12_BUFFER_SRV_FLAG_RAW};
        writeView(srv, 1u, srcTitle, kLogicalBytes);
        writeView(srv, 2u, srcAliasTitle, kLogicalBytes);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_UINT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer = {2u, 2u, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
        writeView(uav, 3u, dstTitle, kLogicalBytes);
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.Buffer = {0u, 4u, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_RAW};
        writeView(uav, 4u, dstTitle, kLogicalBytes);
        uav.Buffer.NumElements = 3u;
        writeView(uav, 5u, shortTitle, 8u);
        uav.Format = DXGI_FORMAT_UNKNOWN;
        uav.Buffer = {0u, 1u, 4u, D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT, D3D12_BUFFER_UAV_FLAG_NONE};
        writeView(uav, 6u, dstTitle, kLogicalBytes);
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.Buffer = {0u, 1u, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_RAW};
        writeView(uav, 7u, dstTitle + 4u, kLogicalBytes);

        for (UINT slot = 0u; slot <= 7u; ++slot) {
            if (!Bridge::IsPendingRawToken(tokens[kTableSlot + slot])) return 1;
        }
        for (UINT slot = 5u; slot <= 6u; ++slot) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC invalid{};
            ComPtr<ID3D12Resource> invalidResource;
            if (bridge.InspectCpuMirrorUav(tokens[kTableSlot + slot], invalid, invalidResource) !=
                    Bridge::UavMirrorInspection::Unresolved) {
                std::puts("FAIL: PROJECTED-VIEW accepted a logical overrun or an encoded counter");
                return 1;
            }
        }
    }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    ComPtr<Bridge::DynamicTableLease> lease;
    if (FAILED(bridge.ResolveGpuTableForTranslated(
            tableTitle, kViewCount, gpu, nullptr, nullptr, nullptr, &lease, true)) ||
        !lease || lease->Count() != kViewCount || lease->HasUnresolvedSlot() || !lease->UavShadows().empty()) {
        std::puts("FAIL: PROJECTED-VIEW native projected table resolution");
        return 1;
    }

    // The same physical source range can appear under two distinct title addresses.
    const std::array<uint64_t, kViewCount> expectedVa{srcTitle + 8u, srcTitle, srcAliasTitle, dstTitle + 8u, dstTitle};
    const UINT64 srcToken = pointerViews ? ScarlettResource::TryFromResource(srcPointer.Get())->BufferProjectionToken() : src.Token();
    const UINT64 dstToken = pointerViews ? ScarlettResource::TryFromResource(dstPointer.Get())->BufferProjectionToken() : dst.Token();
    const UINT64 aliasToken = pointerViews ? ScarlettResource::TryFromResource(aliasPointer.Get())->BufferProjectionToken() : srcAlias.Token();
    const std::array<UINT64, kViewCount> expectedToken{srcToken, srcToken, aliasToken, dstToken, dstToken};
    const std::array<UINT64, kViewCount> expectedSpan{8ull, kLogicalBytes, pointerViews ? 12u : kLogicalBytes, 8ull, kLogicalBytes};
    for (UINT slot = 0u; slot < kViewCount; ++slot) {
        Bridge::CpuMirrorToken realToken = tokens[kTableSlot + slot];
        UINT64 titleVa = 0ull, projectionToken = 0ull, spanBytes = 0ull;
        if ((!pointerViews && !bridge.ResolvePendingRawTokenForExternal(tokens[kTableSlot + slot], realToken)) ||
            !bridge.TryInspectCpuMirrorBufferProjection(realToken, titleVa, projectionToken, spanBytes) ||
            titleVa != expectedVa[slot] || projectionToken != expectedToken[slot] || spanBytes != expectedSpan[slot]) {
            std::puts("FAIL: PROJECTED-VIEW mirrored view lost logical address or size");
            return 1;
        }
    }

    // An unaligned writable raw range must copy back exactly the projected bytes.
    constexpr UINT kShadowSlot = 7u;
    D3D12_GPU_DESCRIPTOR_HANDLE shadowGpu{};
    ComPtr<Bridge::DynamicTableLease> shadowLease;
    if (FAILED(bridge.ResolveGpuTableForTranslated(tableTitle + UINT64{kShadowSlot} * increment,
            1u, shadowGpu, nullptr, nullptr, nullptr, &shadowLease, true)) ||
        !shadowLease || shadowLease->HasUnresolvedSlot() || shadowLease->UavShadows().size() != 1u) {
        std::puts("FAIL: PROJECTED-VIEW missing unaligned UAV range shadow");
        return 1;
    }
    const auto& shadow = shadowLease->UavShadows().front();
    if (shadow.readOnly || shadow.sourceNativeResource.Get() != backing.Get() ||
        shadow.srcByteOffset != 68ull || shadow.copyByteSize != 4ull ||
        shadow.projection.titleVa != dstTitle + 4u || shadow.projection.token != dstToken) {
        std::puts("FAIL: PROJECTED-VIEW unaligned UAV shadow covers the wrong bytes");
        return 1;
    }

    static constexpr char readSource[] =
        "Buffer<uint> typed : register(t0);\n"
        "ByteAddressBuffer raw : register(t1);\n"
        "ByteAddressBuffer aliasView : register(t2);\n"
        "RWByteAddressBuffer output : register(u0);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "    output.Store3(0, uint3(typed[0], raw.Load(0), aliasView.Load(0)));\n"
        "}\n";
    static constexpr char writeSource[] =
        "RWBuffer<uint> typed : register(u0);\n"
        "RWByteAddressBuffer raw : register(u1);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "    typed[0] = 0x0C0FFEE0u; raw.Store(0, 0xA55AC33Cu);\n"
        "}\n";
    const auto makePipeline = [&](const char* shader, D3D12_DESCRIPTOR_RANGE_TYPE rangeType, UINT count,
                                  ComPtr<ID3D12RootSignature>& root, ComPtr<ID3D12PipelineState>& pso) {
        const D3D12_DESCRIPTOR_RANGE range{rangeType, count, 0u, 0u, 0u};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {1u, &range};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        const D3D12_ROOT_SIGNATURE_DESC desc{
            rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? 2u : 1u, params, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        std::vector<uint8_t> bytecode;
        if (!CompileOracleCs50(shader, bytecode) || !SerializeOracleRootSignature(device.Get(), desc, root)) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = root.Get();
        psoDesc.CS = {bytecode.data(), bytecode.size()};
        return SUCCEEDED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso)));
    };
    ComPtr<ID3D12RootSignature> readerRoot, writerRoot;
    ComPtr<ID3D12PipelineState> readerPso, writerPso;
    if (!makePipeline(readSource, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3u, readerRoot, readerPso) ||
        !makePipeline(writeSource, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2u, writerRoot, writerPso)) return 2;

    constexpr UINT kReadbackBytes = kBackingBytes + kSampleBytes + kViewCount * sizeof(uint64_t);
    const auto makeTransfer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, UINT bytes,
                                  ComPtr<ID3D12Resource>& resource) {
        D3D12_HEAP_PROPERTIES props{};
        props.Type = type;
        props.CreationNodeMask = props.VisibleNodeMask = 1u;
        auto desc = backing->GetDesc();
        desc.Width = bytes;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        return SUCCEEDED(device->CreateCommittedResource(
            &props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource)));
    };
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12Resource> upload, readback;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (!makeTransfer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, kBackingBytes, upload) ||
        !makeTransfer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, kReadbackBytes, readback) ||
        FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), readerPso.Get(),
            IID_PPV_ARGS(&list))) || FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return 2;
    }
    std::array<uint32_t, kBackingBytes / sizeof(uint32_t)> expected{};
    for (UINT i = 0; i < expected.size(); ++i) expected[i] = 0xa0010000u + i;
    const std::array<uint32_t, 3u> expectedSamples{expected[10], expected[8], expected[8]};
    void* mapped = nullptr;
    const D3D12_RANGE noRead{}, backingRange{0u, kBackingBytes};
    if (FAILED(upload->Map(0u, &noRead, &mapped)) || !mapped) return 2;
    std::memcpy(mapped, expected.data(), kBackingBytes);
    upload->Unmap(0u, &backingRange);
    expected[16] = 0xA55AC33Cu;
    expected[18] = 0x0C0FFEE0u;

    const auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        const auto barrier = MakeTransitionBarrier(resource, before, after);
        list->ResourceBarrier(1u, &barrier);
    };
    transition(backing.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(backing.Get(), 0u, upload.Get(), 0u, kBackingBytes);
    transition(backing.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(samples.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* const heaps[]{heap->NativeVisibleHeap()};
    list->SetDescriptorHeaps(1u, heaps);
    list->SetComputeRootSignature(readerRoot.Get());
    list->SetComputeRootDescriptorTable(0u, gpu);
    list->SetComputeRootUnorderedAccessView(1u, samples->GetGPUVirtualAddress());
    list->Dispatch(1u, 1u, 1u);
    transition(backing.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetPipelineState(writerPso.Get());
    list->SetComputeRootSignature(writerRoot.Get());
    list->SetComputeRootDescriptorTable(0u, {gpu.ptr + UINT64{3u} * increment});
    list->Dispatch(1u, 1u, 1u);
    transition(backing.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(samples.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), 0u, backing.Get(), 0u, kBackingBytes);
    list->CopyBufferRegion(readback.Get(), kBackingBytes, samples.Get(), 0u, sizeof(expectedSamples));
    list->CopyBufferRegion(readback.Get(), kBackingBytes + kSampleBytes, addresses,
        UINT64{lease->BaseIndex()} * sizeof(uint64_t), sizeof(expectedVa));
    if (FAILED(list->Close())) return 2;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!done) return 2;
    ID3D12CommandList* const lists[]{list.Get()};
    queue->ExecuteCommandLists(1u, lists);
    const bool completed = SUCCEEDED(queue->Signal(fence.Get(), 1ull)) &&
        SUCCEEDED(fence->SetEventOnCompletion(1ull, done)) && WaitForSingleObject(done, 5000u) == WAIT_OBJECT_0;
    CloseHandle(done);
    if (!completed || FAILED(device->GetDeviceRemovedReason())) return 1;
    const D3D12_RANGE read{0u, kReadbackBytes};
    mapped = nullptr;
    if (FAILED(readback->Map(0u, &read, &mapped)) || !mapped) return 2;
    const auto* bytes = static_cast<const uint8_t*>(mapped);
    const bool backingMatch = std::memcmp(bytes, expected.data(), kBackingBytes) == 0;
    const bool samplesMatch = std::memcmp(bytes + kBackingBytes, expectedSamples.data(), sizeof(expectedSamples)) == 0;
    const bool addressesMatch = std::memcmp(bytes + kBackingBytes + kSampleBytes, expectedVa.data(), sizeof(expectedVa)) == 0;
    readback->Unmap(0u, &noRead);
    if (!backingMatch || !samplesMatch || !addressesMatch) {
        std::printf("FAIL: PROJECTED-VIEW GPU backing=%d samples=%d title addresses=%d\n",
            backingMatch, samplesMatch, addressesMatch);
        return 1;
    }
    if (pointerViews) {
        // Eager descriptors for two title registrations map to the same native
        // bytes. Retiring one registration cannot invalidate the sibling.
        srv.Format = DXGI_FORMAT_R32_UINT;
        srv.Buffer = {0u, 4u, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
        constexpr auto viewHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        const D3D12_DESCRIPTOR_HEAP_DESC stagingDesc{viewHeapType, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        std::unique_ptr<Bridge::Heap> stagingHeap;
        if (FAILED(bridge.CreateHeap(stagingDesc, {}, stagingHeap))) return 2;
        const D3D12_CPU_DESCRIPTOR_HANDLE stagingSlot{stagingHeap->CpuStart()};
        const UINT64 aliasSlot = heapTitleBase + increment;
        const UINT64 copiedSlot = heapTitleBase + 4ull * increment;
        if (FAILED(bridge.CreateShaderResourceView(srcPointer.Get(), &srv, {static_cast<SIZE_T>(heapTitleBase)})) ||
            FAILED(bridge.CreateShaderResourceView(aliasPointer.Get(), &srv, {static_cast<SIZE_T>(aliasSlot)})) ||
            FAILED(bridge.CreateShaderResourceView(srcPointer.Get(), &srv, stagingSlot)) ||
            FAILED(bridge.CopyDescriptorsSimple(1u, {static_cast<SIZE_T>(copiedSlot)}, stagingSlot, viewHeapType))) return 2;
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        for (UINT slot : {2u, 3u}) {
            if (FAILED(bridge.CreateShaderResourceView(aliasPointer.Get(), &srv,
                {static_cast<SIZE_T>(heapTitleBase + UINT64{slot} * increment)}))) return 2;
        }
        D3D12_GPU_DESCRIPTOR_HANDLE resolved{};
        if (FAILED(bridge.ResolveGpu(copiedSlot, 1u, resolved, nullptr, true))) return 2;
        const auto retiredToken = tokens[0];
        const auto survivingToken = tokens[1];
        srcPointer.Reset();
        D3D12_CPU_DESCRIPTOR_HANDLE resolvedCpu{};
        UINT64 titleVa = 0ull, token = 0ull, spanBytes = 0ull;
        if (bridge.ResolveGpu(heapTitleBase, 1u, resolved, nullptr, true) != E_NOTIMPL ||
            bridge.ResolveGpu(copiedSlot, 1u, resolved, nullptr, true) != E_NOTIMPL ||
            bridge.ResolveCpu(viewHeapType, stagingSlot.ptr, 1u, resolvedCpu, true) != E_NOTIMPL ||
            bridge.TryInspectCpuMirrorBufferProjection(retiredToken, titleVa, token, spanBytes) ||
            FAILED(bridge.ResolveGpu(aliasSlot, 3u, resolved, nullptr, true)) ||
            !bridge.TryInspectCpuMirrorBufferProjection(survivingToken, titleVa, token, spanBytes) ||
            titleVa != srcAliasTitle || spanBytes != kLogicalBytes) {
            std::puts("FAIL: projected SRV retirement did not isolate the exact registration");
            return 1;
        }
        // Exercise the surviving direct descriptors after both retired slots
        // and the shader-opaque source have been cleared.
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), readerPso.Get()))) return 2;
        transition(backing.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(samples.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->SetDescriptorHeaps(1u, heaps);
        list->SetComputeRootSignature(readerRoot.Get());
        list->SetComputeRootDescriptorTable(0u, resolved);
        list->SetComputeRootUnorderedAccessView(1u, samples->GetGPUVirtualAddress());
        list->Dispatch(1u, 1u, 1u);
        transition(samples.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback.Get(), 0u, samples.Get(), 0u, sizeof(expectedSamples));
        if (FAILED(list->Close())) return 2;
        const std::unique_ptr<void, decltype(&CloseHandle)> aliasDone(
            CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
        if (!aliasDone) return 2;
        queue->ExecuteCommandLists(1u, lists);
        if (FAILED(queue->Signal(fence.Get(), 2ull)) || FAILED(fence->SetEventOnCompletion(2ull, aliasDone.get())) ||
            WaitForSingleObject(aliasDone.get(), 5000u) != WAIT_OBJECT_0 || FAILED(device->GetDeviceRemovedReason())) return 1;
        const D3D12_RANGE aliasRead{0u, sizeof(expectedSamples)};
        if (FAILED(readback->Map(0u, &aliasRead, &mapped)) || !mapped) return 2;
        const std::array<uint32_t, 3u> expectedAlias{expected[8], expected[8], expected[8]};
        const bool aliasMatch = std::memcmp(mapped, expectedAlias.data(), sizeof(expectedAlias)) == 0;
        readback->Unmap(0u, &noRead);
        if (!aliasMatch) {
            std::puts("FAIL: retiring a projected SRV changed the sibling GPU bytes");
            return 1;
        }
        std::puts("PASS: retirement invalidates the projected SRV, CPU staging copies, and mirror token while the sibling reads correctly");

        // The two UAVs have identical hardware descriptors, including the
        // counter offset. Their counters belong to different title registrations.
        constexpr UINT retiredCounterSlot = 5u, survivingCounterSlot = 6u, lazyCounterSlot = 7u;
        const auto directSlot = [heapTitleBase, increment](UINT slot) noexcept {
            return D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heapTitleBase + UINT64{slot} * increment)};
        };
        D3D12_UNORDERED_ACCESS_VIEW_DESC counterView{};
        counterView.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        counterView.Buffer = {0u, 4u, sizeof(UINT), 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
        ComPtr<ID3D12Resource> lazyCounterData;
        if (!makeLazy(shortTitle + 768u, deferredDst, lazyCounterData) ||
            FAILED(bridge.CreateUnorderedAccessView(dstPointer.Get(), counterPointer.Get(),
                &counterView, directSlot(retiredCounterSlot))) ||
            FAILED(bridge.CreateUnorderedAccessView(dstPointer.Get(), counterAliasPointer.Get(),
                &counterView, directSlot(survivingCounterSlot))) ||
            FAILED(bridge.CreateUnorderedAccessView(lazyCounterData.Get(), counterPointer.Get(),
                &counterView, directSlot(lazyCounterSlot))) || !ScarlettResource::Unwrap(lazyCounterData.Get()) ||
            FAILED(bridge.ResolveGpu(directSlot(lazyCounterSlot).ptr, 1u, resolved, nullptr, true))) return 2;
        const auto retiredCounter = tokens[retiredCounterSlot];
        const auto survivingCounter = tokens[survivingCounterSlot];
        const auto lazyCounter = tokens[lazyCounterSlot];
        counterPointer.Reset();
        D3D12_UNORDERED_ACCESS_VIEW_DESC actualCounter{};
        ComPtr<ID3D12Resource> counterViewResource;
        if (bridge.ResolveGpu(directSlot(retiredCounterSlot).ptr, 1u, resolved, nullptr, true) != E_NOTIMPL ||
            bridge.ResolveGpu(directSlot(lazyCounterSlot).ptr, 1u, resolved, nullptr, true) != E_NOTIMPL ||
            bridge.InspectCpuMirrorUav(retiredCounter, actualCounter, counterViewResource) != Bridge::UavMirrorInspection::Unresolved ||
            bridge.InspectCpuMirrorUav(lazyCounter, actualCounter, counterViewResource) != Bridge::UavMirrorInspection::Unresolved ||
            FAILED(bridge.ResolveGpu(directSlot(survivingCounterSlot).ptr, 1u, resolved, nullptr, true)) ||
            bridge.InspectCpuMirrorUav(survivingCounter, actualCounter, counterViewResource) != Bridge::UavMirrorInspection::Resource ||
            actualCounter.Buffer.CounterOffsetInBytes != 4096ull) {
            std::puts("FAIL: projected counter retirement did not isolate the counter registration");
            return 1;
        }

        static constexpr char counterSource[] =
            "RWStructuredBuffer<uint> output : register(u0);\n"
            "[numthreads(1,1,1)] void main() { output[output.IncrementCounter()] = 0xc001c0d3u; }\n";
        ComPtr<ID3D12RootSignature> counterRoot;
        ComPtr<ID3D12PipelineState> counterPso;
        if (!makePipeline(counterSource, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, counterRoot, counterPso) ||
            FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), counterPso.Get()))) return 2;
        const D3D12_RANGE counterWord{0u, sizeof(UINT)};
        if (FAILED(upload->Map(0u, &noRead, &mapped)) || !mapped) return 2;
        *static_cast<UINT*>(mapped) = 0u;
        upload->Unmap(0u, &counterWord);
        transition(counterBacking.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(counterBacking.Get(), 4096u, upload.Get(), 0u, sizeof(UINT));
        transition(counterBacking.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(backing.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->SetDescriptorHeaps(1u, heaps);
        list->SetComputeRootSignature(counterRoot.Get());
        list->SetComputeRootDescriptorTable(0u, resolved);
        list->Dispatch(1u, 1u, 1u);
        transition(counterBacking.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(backing.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback.Get(), 0u, counterBacking.Get(), 4096u, sizeof(UINT));
        list->CopyBufferRegion(readback.Get(), sizeof(UINT), backing.Get(), 64u, sizeof(UINT));
        if (FAILED(list->Close())) return 2;
        queue->ExecuteCommandLists(1u, lists);
        if (FAILED(queue->Signal(fence.Get(), 3ull)) || FAILED(fence->SetEventOnCompletion(3ull, aliasDone.get())) ||
            WaitForSingleObject(aliasDone.get(), 5000u) != WAIT_OBJECT_0 || FAILED(device->GetDeviceRemovedReason())) return 1;
        const std::array<uint32_t, 2u> expectedCounter{1u, 0xc001c0d3u};
        const D3D12_RANGE counterRead{0u, sizeof(expectedCounter)};
        if (FAILED(readback->Map(0u, &counterRead, &mapped)) || !mapped) return 2;
        const bool counterMatch = std::memcmp(mapped, expectedCounter.data(), sizeof(expectedCounter)) == 0;
        readback->Unmap(0u, &noRead);
        if (!counterMatch) {
            std::puts("FAIL: surviving counter increments at the wrong native byte offset");
            return 1;
        }
        std::puts("PASS: retiring a projected UAV counter clears eager and lazy views, and the sibling counter still increments on GPU");
    }
    std::printf("PASS: projected %s views preserve native byte ranges and distinct title addresses\n",
        pointerViews ? "resource pointer" : "address descriptor");
    return 0;
}

static int TestMirroredEagerStridePublication()
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;

    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> buffer;
    if (!CreateOracleD3D12Device(device) ||
        FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device.Get(), 64u, true, buffer))) {
        std::puts("EAGER-STRIDE BLOCKED: D3D12 buffer setup");
        return 2;
    }

    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    constexpr UINT kLogicalSlots = 128u;
    constexpr UINT kTitleSlot = 80u;
    std::array<Bridge::CpuMirrorToken, kLogicalSlots> tokens{};
    const UINT64 titleBase = reinterpret_cast<UINT64>(tokens.data());
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(63u, 0u);
    Bridge::HeapOptions options{};
    options.xboxCpu = {titleBase, increment};
    options.xboxGpu = {titleBase, increment};
    options.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kLogicalSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (increment != sizeof(Bridge::CpuMirrorToken) ||
        FAILED(bridge.CreateHeap(heapDesc, options, heap)) || !heap || kTitleSlot < heap->DirectVisibleCount()) {
        std::puts("EAGER-STRIDE BLOCKED: mirrored overflow heap setup");
        return 2;
    }

    // Each pair has identical desktop RAW descriptors on the same buffer.
    // Use a separate aligned range to exercise both publication orders for SRV and UAV.
    std::array<ComPtr<Bridge::DynamicTableLease>, 8u> leases;
    std::array<uint32_t, 8u> expected{};
    for (UINT i = 0u; i < leases.size(); ++i) {
        const UINT pair = i / 2u;
        const bool raw = (i & 1u) == (pair & 1u);
        const DXGI_FORMAT format = raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN;
        const UINT stride = raw ? 0u : 4u;
        const UINT64 titleHandle = titleBase + UINT64{kTitleSlot + i} * increment;
        const D3D12_CPU_DESCRIPTOR_HANDLE cpu{static_cast<SIZE_T>(titleHandle)};
        HRESULT hr = E_FAIL;
        if (pair < 2u) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = format;
            srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Buffer = {UINT64{pair} * 4u, 4u, stride, raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE};
            hr = bridge.CreateShaderResourceView(buffer.Get(), &srv, cpu);
        } else {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = format;
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer = {UINT64{pair} * 4u, 4u, stride, 0ull,
                raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE};
            hr = bridge.CreateUnorderedAccessView(buffer.Get(), nullptr, &uav, cpu);
        }
        expected[i] = raw ? 1u : 4u;
        const auto& token = tokens[kTitleSlot + i];
        if (FAILED(hr) || token.magic != Bridge::kCpuMirrorTokenMagic || token.view.encodedStride != expected[i]) {
            std::printf("FAIL: EAGER-STRIDE title descriptor publication at fixture slot %u\n", i);
            return 1;
        }
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        UINT count = 0u;
        if (FAILED(bridge.ResolveGpuTableForTranslated(
                titleHandle, 1u, gpu, nullptr, nullptr, nullptr, &leases[i], true, false, {}, &count)) ||
            !leases[i] || count != 1u) {
            std::printf("FAIL: EAGER-STRIDE mirrored lease creation at fixture slot %u\n", i);
            return 1;
        }
    }

    ID3D12Resource* const strides = bridge.AcquireLiveStrideBufferForNativeHeap(heap->NativeVisibleHeap());
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_READBACK;
    props.CreationNodeMask = props.VisibleNodeMask = 1u;
    auto desc = buffer->GetDesc();
    desc.Width = sizeof(expected);
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (!strides ||
        FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&readback))) ||
        FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            IID_PPV_ARGS(&list))) || FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        std::puts("EAGER-STRIDE BLOCKED: GPU readback setup");
        return 2;
    }
    for (size_t i = 0u; i < leases.size(); ++i) {
        list->CopyBufferRegion(readback.Get(), i * sizeof(uint32_t), strides,
            UINT64{leases[i]->BaseIndex()} * sizeof(uint32_t), sizeof(uint32_t));
    }
    if (FAILED(list->Close())) return 2;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!done) return 2;
    ID3D12CommandList* const submitted[]{list.Get()};
    queue->ExecuteCommandLists(1u, submitted);
    const bool completed = SUCCEEDED(queue->Signal(fence.Get(), 1ull)) &&
        SUCCEEDED(fence->SetEventOnCompletion(1ull, done)) && WaitForSingleObject(done, 5000u) == WAIT_OBJECT_0;
    CloseHandle(done);
    if (!completed || FAILED(device->GetDeviceRemovedReason())) return 1;
    void* mapped = nullptr;
    const D3D12_RANGE read{0u, sizeof(expected)}, noWrite{};
    if (FAILED(readback->Map(0u, &read, &mapped)) || !mapped) return 2;
    decltype(expected) actual{};
    std::memcpy(actual.data(), mapped, sizeof(actual));
    readback->Unmap(0u, &noWrite);
    for (size_t i = 0u; i < expected.size(); ++i) {
        if (actual[i] != expected[i]) {
            std::printf("FAIL: EAGER-STRIDE GPU lease slot %zu: got %u expected %u\n", i, actual[i], expected[i]);
            return 1;
        }
    }
    std::puts("PASS: eager SRV/UAV leases publish independent RAW and structured strides");
    return 0;
}

static int CheckCapacityRetainedSrvGpuReadback(
    ID3D12Device* device, ID3D12DescriptorHeap* heap, D3D12_GPU_DESCRIPTOR_HANDLE table,
    ID3D12Resource* strides, UINT strideSlot, const std::array<uint32_t, 3u>& expected)
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::translated_detail::CreateDefaultBuffer;
    using pc_compat::translated_detail::MakeTransitionBarrier;

    static constexpr char shader[] =
        "ByteAddressBuffer source : register(t0);\n"
        "RWByteAddressBuffer result : register(u0);\n"
        "[numthreads(1,1,1)] void main() { result.Store2(0, uint2(source.Load(0), source.Load(12))); }\n";
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 0u, 0u};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1u, &range};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{2u, params, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    std::vector<uint8_t> bytecode;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    if (!CompileOracleCs50(shader, bytecode) || !SerializeOracleRootSignature(device, rootDesc, root)) {
        std::puts("MIRROR-SRV-CAPACITY BLOCKED: GPU oracle shader or root signature setup");
        return 2;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};

    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12Resource> result, readback;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    constexpr UINT64 kSampleBytes = 2u * sizeof(uint32_t);
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))) ||
        FAILED(CreateDefaultBuffer(device, kSampleBytes, true, result)) ||
        FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(),
            IID_PPV_ARGS(&list))) || FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        std::puts("MIRROR-SRV-CAPACITY BLOCKED: GPU oracle dispatch setup");
        return 2;
    }
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_READBACK;
    props.CreationNodeMask = props.VisibleNodeMask = 1u;
    auto desc = result->GetDesc();
    desc.Width = sizeof(expected);
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)))) return 2;

    auto barrier = MakeTransitionBarrier(result.Get(), D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(1u, &barrier);
    list->SetDescriptorHeaps(1u, &heap);
    list->SetComputeRootSignature(root.Get());
    list->SetComputeRootDescriptorTable(0u, table);
    list->SetComputeRootUnorderedAccessView(1u, result->GetGPUVirtualAddress());
    list->Dispatch(1u, 1u, 1u);
    barrier = MakeTransitionBarrier(result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1u, &barrier);
    list->CopyBufferRegion(readback.Get(), 0u, result.Get(), 0u, kSampleBytes);
    list->CopyBufferRegion(readback.Get(), kSampleBytes, strides, UINT64{strideSlot} * sizeof(uint32_t),
        sizeof(uint32_t));
    if (FAILED(list->Close())) return 2;
    ID3D12CommandList* const submitted[]{list.Get()};
    queue->ExecuteCommandLists(1u, submitted);
    if (FAILED(queue->Signal(fence.Get(), 1ull)) ||
        pc_compat::WaitForFenceProgress(fence.Get(), 1ull, 5000u, device) != S_OK) {
        std::puts("FAIL: MIRROR-SRV-CAPACITY GPU oracle did not complete");
        return 1;
    }
    const D3D12_RANGE read{0u, sizeof(expected)}, noWrite{};
    void* mapped = nullptr;
    if (FAILED(readback->Map(0u, &read, &mapped)) || !mapped) return 2;
    std::array<uint32_t, 3u> actual{};
    std::memcpy(actual.data(), mapped, sizeof(actual));
    readback->Unmap(0u, &noWrite);
    if (actual != expected) {
        std::printf("FAIL: MIRROR-SRV-CAPACITY GPU words %08x/%08x stride %u, expected %08x/%08x stride %u\n",
            actual[0], actual[1], actual[2], expected[0], expected[1], expected[2]);
        return 1;
    }
    return 0;
}

static int TestMirroredEagerSrvCapacity()
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;
    using pc_compat::translated_detail::CreateDefaultBuffer;

    // Records are distributed across 64 shards, each with a 16,384-slot
    // eviction threshold. Allow hash distribution headroom and stop at verified reuse.
    constexpr UINT kShardCount = 64u;
    constexpr UINT kPressureViewLimit = kShardCount * (16384u + 2048u);
    constexpr UINT kLogicalSlots = 128u;
    constexpr UINT kOverflowSlot = 80u;
    constexpr auto kHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    constexpr UINT kFirstElement = 4u;
    constexpr UINT kElementCount = 4u;
    constexpr std::array<uint32_t, 3u> expected{0x6422a61bu, 0x780a9c36u, 1u};
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> pressure, source;
    if (!CreateOracleD3D12Device(device) ||
        FAILED(CreateDefaultBuffer(device.Get(), UINT64{kPressureViewLimit} * sizeof(uint32_t), true, pressure))) {
        std::puts("MIRROR-SRV-CAPACITY BLOCKED: D3D12 device or pressure buffer setup");
        return 2;
    }
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_UPLOAD;
    props.CreationNodeMask = props.VisibleNodeMask = 1u;
    auto sourceDesc = pressure->GetDesc();
    sourceDesc.Width = 16u * sizeof(uint32_t);
    sourceDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &sourceDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&source)))) return 2;
    const D3D12_RANGE noRead{}, sourceRange{0u, static_cast<SIZE_T>(sourceDesc.Width)};
    void* mapped = nullptr;
    if (FAILED(source->Map(0u, &noRead, &mapped)) || !mapped) return 2;
    std::array<uint32_t, 16u> words{};
    words[kFirstElement] = expected[0];
    words[kFirstElement + kElementCount - 1u] = expected[1];
    std::memcpy(mapped, words.data(), sizeof(words));
    source->Unmap(0u, &sourceRange);

    std::array<Bridge::CpuMirrorToken, kLogicalSlots> titleSlots{};
    const UINT64 titleBase = reinterpret_cast<UINT64>(titleSlots.data());
    const UINT increment = device->GetDescriptorHandleIncrementSize(kHeapType);
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(63u, 0u);
    Bridge::HeapOptions options{};
    options.xboxCpu = {titleBase, increment};
    options.xboxGpu = {titleBase, increment};
    options.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        kHeapType, kLogicalSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (increment != sizeof(Bridge::CpuMirrorToken) ||
        FAILED(bridge.CreateHeap(heapDesc, options, heap)) || !heap || kOverflowSlot < heap->DirectVisibleCount()) {
        std::puts("MIRROR-SRV-CAPACITY BLOCKED: mirrored overflow heap setup");
        return 2;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer = {kFirstElement, kElementCount, 0u, D3D12_BUFFER_SRV_FLAG_RAW};
    if (FAILED(bridge.CreateShaderResourceView(source.Get(), &srv, {static_cast<SIZE_T>(titleBase)})) ||
        titleSlots[0].magic != Bridge::kCpuMirrorTokenMagic || Bridge::IsPendingRawToken(titleSlots[0]) ||
        !titleSlots[0].view.recordId || titleSlots[0].view.encodedStride != expected[2]) {
        std::puts("FAIL: MIRROR-SRV-CAPACITY original eager RAW SRV publication");
        return 1;
    }
    // The title can keep the exact 32 bytes in ordinary memory after it clears
    // the original descriptor. No table has resolved this token yet.
    std::array<std::byte, sizeof(Bridge::CpuMirrorToken)> savedBytes{};
    std::memcpy(savedBytes.data(), &titleSlots[0], savedBytes.size());
    const UINT shard = static_cast<UINT>(titleSlots[0].view.contentHash) & (kShardCount - 1u);
    bridge.Invalidate(kHeapType, static_cast<SIZE_T>(titleBase), 1u);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = 1u;
    const auto pressureDesc = pressure->GetDesc();
    Bridge::CpuMirrorToken scratch{}, firstUavInShard{};
    bool recycled = false;
    for (UINT i = 0; i < kPressureViewLimit; ++i) {
        // A unique, in-bounds view per write exercises the real record store
        // while the same loose CPU slot avoids allocating a million heap slots.
        uav.Buffer.FirstElement = i;
        if (FAILED(bridge.CreateUnorderedAccessView(pressure.Get(), nullptr, &uav,
                {reinterpret_cast<SIZE_T>(&scratch)}, &pressureDesc)) ||
            scratch.magic != Bridge::kCpuMirrorTokenMagic || !scratch.view.recordId) {
            std::printf("FAIL: MIRROR-SRV-CAPACITY pressure UAV publication at view %u\n", i);
            return 1;
        }
        if ((scratch.view.contentHash & (kShardCount - 1u)) != shard) continue;
        if (!firstUavInShard.view.recordId) firstUavInShard = scratch;
        if (scratch.view.recordId == firstUavInShard.view.recordId &&
            scratch.kindAndGen != firstUavInShard.kindAndGen) {
            recycled = true;
            std::printf("MIRROR-SRV-CAPACITY shard %u recycled UAV record %u after %u writes\n",
                shard, scratch.view.recordId, i + 1u);
            break;
        }
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC inspectedUav{};
    ComPtr<ID3D12Resource> inspected;
    if (!recycled ||
        bridge.InspectCpuMirrorUav(firstUavInShard, inspectedUav, inspected) != Bridge::UavMirrorInspection::Unresolved ||
        bridge.InspectCpuMirrorUav(scratch, inspectedUav, inspected) != Bridge::UavMirrorInspection::Resource ||
        inspected.Get() != pressure.Get() || inspectedUav.Buffer.FirstElement != uav.Buffer.FirstElement) {
        std::puts("FAIL: MIRROR-SRV-CAPACITY missing same-shard capacity eviction or stale generation rejection");
        return 1;
    }

    // This first copy back into a title heap has no bridge-maintained native
    // view at its destination, so the dynamic lease must use the saved token.
    auto& copied = titleSlots[kOverflowSlot];
    std::memcpy(&copied, savedBytes.data(), savedBytes.size());
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    ComPtr<Bridge::DynamicTableLease> lease;
    UINT count = 0u;
    const HRESULT resolveHr = bridge.ResolveGpuTableForTranslated(titleBase + UINT64{kOverflowSlot} * increment,
        1u, gpu, nullptr, nullptr, nullptr, &lease, true, false, {}, &count);
    D3D12_SHADER_RESOURCE_VIEW_DESC inspectedSrv{};
    inspected.Reset();
    bridge.InspectCpuMirrorSrv(copied, inspectedSrv, inspected);
    const bool viewMatches = inspected.Get() == source.Get() && inspectedSrv.Format == srv.Format &&
        inspectedSrv.ViewDimension == srv.ViewDimension &&
        inspectedSrv.Shader4ComponentMapping == srv.Shader4ComponentMapping &&
        inspectedSrv.Buffer.FirstElement == srv.Buffer.FirstElement &&
        inspectedSrv.Buffer.NumElements == srv.Buffer.NumElements &&
        inspectedSrv.Buffer.StructureByteStride == srv.Buffer.StructureByteStride &&
        inspectedSrv.Buffer.Flags == srv.Buffer.Flags;
    const bool unresolved = lease && lease->HasUnresolvedSlot();
    if (FAILED(resolveHr) || !lease || count != 1u || unresolved || !viewMatches) {
        std::printf("FAIL: MIRROR-SRV-CAPACITY copied SRV record %u resolve=0x%08lx lease=%d count=%u unresolved=%d view=%d\n",
            copied.view.recordId, static_cast<unsigned long>(resolveHr), static_cast<bool>(lease), count,
            unresolved, viewMatches);
        return 1;
    }
    ID3D12DescriptorHeap* const visible = heap->NativeVisibleHeap();
    ID3D12Resource* const strides = bridge.AcquireLiveStrideBufferForNativeHeap(visible);
    if (!strides) {
        std::puts("FAIL: MIRROR-SRV-CAPACITY missing GPU stride buffer");
        return 1;
    }
    const int gpuResult = CheckCapacityRetainedSrvGpuReadback(
        device.Get(), visible, gpu, strides, lease->BaseIndex(), expected);
    if (gpuResult != 0) return gpuResult;

    lease.Reset();
    bridge.ForgetMirroredResource(source.Get(), true, false);
    inspected.Reset();
    bridge.InspectCpuMirrorSrv(copied, inspectedSrv, inspected);
    if (inspected) {
        std::puts("FAIL: MIRROR-SRV-CAPACITY copied SRV stayed valid after source retirement");
        return 1;
    }
    std::puts("PASS: eager SRV survived shard capacity in copied CPU bytes, resolved to a GPU lease, and retired");
    return 0;
}

static int TestShadowUavSlotPublication(bool bindWithClear)
{
    using namespace pc_compat::d3d12_internal;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;
    using pc_compat::ScarlettResource;
    using pc_compat::ScarlettResourceLazySpec;
    using pc_compat::ScarlettResourceMaterialization;
    using pc_compat::translated_detail::CreateDefaultBuffer;
    using pc_compat::translated_detail::MakeTransitionBarrier;

    constexpr UINT kStride = 12u;
    constexpr UINT64 kCounterOffset = D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT;
    constexpr UINT kMainWrite = 0x8b33f72du;
    constexpr UINT kRawWrite = 0x654b234du;
    ComPtr<ID3D12Device> device;
    std::array<ComPtr<ID3D12Resource>, 2u> sources, counters;
    if (!CreateOracleD3D12Device(device)) return 2;
    for (size_t slot = 0u; slot < sources.size(); ++slot) {
        if (FAILED(CreateDefaultBuffer(device.Get(), 64u, false, sources[slot])) ||
            FAILED(CreateDefaultBuffer(device.Get(), kCounterOffset + sizeof(UINT), true, counters[slot]))) return 2;
    }

    const auto sourceDesc = sources[1]->GetDesc();
    ScarlettResourceLazySpec spec{};
    spec.ctx = sources[1].Get();
    spec.desktopDevice = device.Get();
    spec.nativeDesc = sourceDesc;
    spec.estBytes = sourceDesc.Width;
    spec.initialState = D3D12_RESOURCE_STATE_COMMON;
    spec.plannedHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    spec.fn = +[](void* ctx, ScarlettResource&, ScarlettResourceMaterialization& result) noexcept -> HRESULT {
        result.native = static_cast<ID3D12Resource*>(ctx);
        return S_OK;
    };
    ComPtr<ID3D12Resource> lazy;
    if (FAILED(ScarlettResource::CreateLazy(
            spec, 0x22000000ull, sourceDesc.Width, true, &sourceDesc, nullptr, lazy.GetAddressOf()))) return 2;
    auto* proxy = ScarlettResource::TryFromResource(lazy.Get());
    if (!proxy || proxy->IsMaterialized()) return 2;

    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    std::array<Bridge::CpuMirrorToken, 128u> titleSlots{};
    const UINT64 titleBase = reinterpret_cast<UINT64>(titleSlots.data());
    const auto bridgeOwner = std::make_shared<Bridge>(device.Get());
    auto& bridge = *bridgeOwner;
    // Exercise the persistent native records with no CPU token lookup.
    bridge.SetCpuCopyMirrorEnabled(false);
    bridge.SetTranslatedHeapLayout(63u, 64u);
    Bridge::HeapOptions options{};
    options.xboxCpu = {titleBase, increment};
    options.xboxGpu = {titleBase, increment};
    std::unique_ptr<Bridge::Heap> heap;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, static_cast<UINT>(titleSlots.size()),
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    if (FAILED(bridge.CreateHeap(heapDesc, options, heap)) || !heap || !heap->HasRawTwinSlot(1u)) return 2;

    // A structured view with a counter stays structured. Its 12-byte start
    // makes the RAW twin use a different, offset-zero native resource.
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_UNKNOWN;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer = {1ull, 2u, kStride, kCounterOffset, D3D12_BUFFER_UAV_FLAG_NONE};
    if (FAILED(bridge.CreateUnorderedAccessView(
            sources[0].Get(), counters[0].Get(), &uav, {static_cast<SIZE_T>(titleBase)})) ||
        FAILED(bridge.RecordLazyUnorderedAccessView(
            proxy, counters[1].Get(), &uav, {static_cast<SIZE_T>(titleBase + increment)})) ||
        proxy->IsMaterialized() || proxy->EnsureNative() != sources[1].Get()) {
        std::puts("FAIL: shadow UAV eager publication or lazy setup");
        return 1;
    }
    // Materialize through the native staging path before resolving the live heap.
    D3D12_CPU_DESCRIPTOR_HANDLE staging{};
    if (FAILED(bridge.ResolveCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            static_cast<SIZE_T>(titleBase + increment), 1u, staging)) || !staging.ptr) return 1;
    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, 2u> gpu{};
    std::array<std::vector<Bridge::UavShadowEntry>, 2u> shadows;
    for (UINT slot = 0u; slot < gpu.size(); ++slot) {
        if (FAILED(bridge.ResolveGpu(titleBase + UINT64{slot} * increment, 1u, gpu[slot], nullptr, true)) ||
            bridge.CollectUavShadowsForGpuRange(gpu[slot], 1u, shadows[slot]) != 2u) {
            std::printf("FAIL: shadow UAV slot %u did not publish both backings\n", slot);
            return 1;
        }
        const auto& main = shadows[slot][0];
        const auto& raw = shadows[slot][1];
        if (main.sourceNativeResource.Get() != sources[slot].Get() || main.rawTwin || !raw.rawTwin ||
            raw.sourceNativeResource.Get() != main.shadowResource.Get() ||
            raw.shadowResource.Get() == main.shadowResource.Get() || raw.srcByteOffset != kStride) {
            std::printf("FAIL: shadow UAV slot %u bound the wrong RAW shadow source\n", slot);
            return 1;
        }
    }

    static constexpr char shader[] =
        "RWStructuredBuffer<uint3> values : register(u0);\n"
        "RWByteAddressBuffer raw : register(u1);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "    values[values.IncrementCounter()] = uint3(0x8b33f72d, 0, 0);\n"
        "    raw.Store(4, 0x654b234d);\n"
        "}\n";
    const D3D12_DESCRIPTOR_RANGE ranges[]{
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0u, 0u},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 1u, 0u, heap->RawViewsBase()},
    };
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {static_cast<UINT>(std::size(ranges)), ranges};
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{1u, &param, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> root;
    std::vector<uint8_t> bytecode;
    if (!CompileOracleCs50(shader, bytecode) || !SerializeOracleRootSignature(device.Get(), rootDesc, root)) return 2;

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence, gate;
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))) ||
        FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(),
            IID_PPV_ARGS(&list))) || FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)))) {
        return 2;
    }

    constexpr UINT kClearWord = 0x89df7821u;
    const std::array<UINT, 7u> expected{
        1u, kMainWrite, kRawWrite, 1u, kMainWrite, kRawWrite, bindWithClear ? kClearWord : 0u};
    const auto makeTransfer = [&](D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES state,
                                  UINT64 width, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES props{};
        props.Type = heapType;
        props.CreationNodeMask = props.VisibleNodeMask = 1u;
        auto desc = sourceDesc;
        desc.Width = width;
        return device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out));
    };
    ComPtr<ID3D12Resource> upload, readback;
    if (FAILED(makeTransfer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(UINT), upload)) ||
        FAILED(makeTransfer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, sizeof(expected), readback))) return 2;
    const SIZE_T measuredBytes = sizeof(expected) - (bindWithClear ? 0u : sizeof(UINT));
    const D3D12_RANGE emptyRange{}, uintRange{0u, sizeof(UINT)}, resultRange{0u, measuredBytes};
    void* mapped = nullptr;
    if (FAILED(upload->Map(0u, &emptyRange, &mapped)) || !mapped) return 2;
    *static_cast<UINT*>(mapped) = 0u;
    upload->Unmap(0u, &uintRange);

    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> titleQueue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, D3D12_COMMAND_LIST_TYPE_DIRECT, queue, {}},
        &ScarlettCommandQueue::Release);
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> titleList(
        new ScarlettCommandList(ComPtr<ID3D12GraphicsCommandList>(list), allocator.Get(), false, bridgeOwner),
        &ScarlettCommandList::Release);
    if (!titleList->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return 2;
    std::unique_ptr<ScarlettDescriptorHeap, decltype(&ScarlettDescriptorHeap::Release)> titleHeap(
        new ScarlettDescriptorHeap{GetScarlettDescriptorHeapVTable(), {}, 0u, {}, bridgeOwner, std::move(heap)},
        &ScarlettDescriptorHeap::Release);
    auto* const heapOwner = reinterpret_cast<IUnknown*>(titleHeap.get());
    ComPtr<ID3D12Resource> cleared;
    if (bindWithClear) {
        if (FAILED(CreateDefaultBuffer(device.Get(), 64u, true, cleared))) return 2;
        D3D12_UNORDERED_ACCESS_VIEW_DESC clearDesc{};
        clearDesc.Format = DXGI_FORMAT_R32_UINT;
        clearDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        clearDesc.Buffer.NumElements = 16u;
        const UINT64 clearSlot = titleBase + 2ull * increment;
        const D3D12_CPU_DESCRIPTOR_HANDLE clearCpu{static_cast<SIZE_T>(clearSlot)};
        if (FAILED(bridge.CreateUnorderedAccessView(cleared.Get(), nullptr, &clearDesc, clearCpu))) return 2;
        const auto toUav = MakeTransitionBarrier(cleared.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1u, &toUav);
        const UINT clearValues[]{kClearWord, 0u, 0u, 0u};
        cmdlist_core_detail::VTableClearUnorderedAccessViewUintX(
            titleList.get(), {clearSlot}, clearCpu, cleared.Get(), clearValues, 0u, nullptr);
        if (titleList->activeDesktopDescriptorHeapCount != 1u ||
            titleList->activeDesktopDescriptorHeaps[0] != titleHeap->Visible()) {
            std::puts("FAIL: UAV clear did not install the implicit title view heap");
            return 1;
        }
    } else {
        void* const heaps[]{titleHeap.get()};
        ScarlettCommandList::SetDescriptorHeapsX(titleList.get(), 1u, heaps);
    }
    titleHeap.reset();
    D3D12_GPU_DESCRIPTOR_HANDLE recordedHeap{};
    if (FAILED(titleList->recordingStatus) ||
        FAILED(bridge.ResolveGpu(titleBase, 1u, recordedHeap, nullptr, true)) || recordedHeap.ptr != gpu[0].ptr) {
        std::puts("FAIL: releasing the title heap discarded a recorded descriptor");
        return 1;
    }
    list->SetComputeRootSignature(root.Get());
    for (UINT slot = 0u; slot < gpu.size(); ++slot) {
        auto* const counter = counters[slot].Get();
        auto* const main = shadows[slot][0].shadowResource.Get();
        auto* const raw = shadows[slot][1].shadowResource.Get();
        auto barrier = MakeTransitionBarrier(counter, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1u, &barrier);
        list->CopyBufferRegion(counter, kCounterOffset, upload.Get(), 0u, sizeof(UINT));
        const D3D12_RESOURCE_BARRIER toUav[]{
            MakeTransitionBarrier(counter, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            MakeTransitionBarrier(main, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            MakeTransitionBarrier(raw, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        };
        list->ResourceBarrier(static_cast<UINT>(std::size(toUav)), toUav);
        list->SetComputeRootDescriptorTable(0u, gpu[slot]);
        list->Dispatch(1u, 1u, 1u);
        const std::array<ID3D12Resource*, 3u> resources{counter, main, raw};
        constexpr std::array<UINT64, 3u> offsets{kCounterOffset, kStride, sizeof(UINT)};
        for (UINT i = 0u; i < resources.size(); ++i) {
            barrier = MakeTransitionBarrier(
                resources[i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(1u, &barrier);
            list->CopyBufferRegion(readback.Get(), (slot * resources.size() + i) * sizeof(UINT),
                                   resources[i], offsets[i], sizeof(UINT));
        }
    }
    if (bindWithClear) {
        cmdlist_core_detail::FlushPendingBarriersIfAny(titleList.get());
        const auto toCopy = MakeTransitionBarrier(cleared.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1u, &toCopy);
        list->CopyBufferRegion(readback.Get(), measuredBytes - sizeof(UINT), cleared.Get(), 0u, sizeof(UINT));
    }
    if (FAILED(ScarlettCommandList::Close(titleList.get()))) return 2;
    const std::unique_ptr<void, decltype(&CloseHandle)> done(
        CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    if (!done || FAILED(queue->Wait(gate.Get(), 1ull))) return 2;
    void* const lists[]{titleList.get()};
    ScarlettCommandQueue::ExecuteCommandListsX(titleQueue.get(), 1u, lists, 0ull, 0u);
    DrainOrderedAsyncSubmitLaneForGlobalSync();
    titleList.reset();
    // With the writer gated, only the accepted submission owns the title
    // heap. Retain it again for the counter retirement assertions below.
    ComPtr<IUnknown> retainedHeap;
    if (SUCCEEDED(bridge.ResolveGpu(titleBase, 1u, recordedHeap, nullptr, true)) && recordedHeap.ptr == gpu[0].ptr) {
        retainedHeap = heapOwner;
    }
    const HRESULT released = gate->Signal(1ull);
    if (FAILED(released) || !retainedHeap) {
        std::puts("FAIL: submitting the list did not retain its logical descriptor heap");
        return 1;
    }
    const bool completed = SUCCEEDED(queue->Signal(fence.Get(), 1ull)) &&
        SUCCEEDED(fence->SetEventOnCompletion(1ull, done.get())) &&
        WaitForSingleObject(done.get(), 5000u) == WAIT_OBJECT_0;
    if (!completed || FAILED(device->GetDeviceRemovedReason())) return 1;
    if (FAILED(readback->Map(0u, &resultRange, &mapped)) || !mapped) return 2;
    std::array<UINT, expected.size()> actual{};
    std::memcpy(actual.data(), mapped, measuredBytes);
    readback->Unmap(0u, &emptyRange);
    for (size_t word = 0u; word < actual.size(); ++word) {
        if (actual[word] != expected[word]) {
            std::printf("FAIL: shadow UAV GPU word %zu got 0x%08x, expected 0x%08x\n",
                        word, actual[word], expected[word]);
            return 1;
        }
    }

    for (UINT slot = 0u; slot < gpu.size(); ++slot) {
        // Retire the eager view by its original backing even though the native
        // descriptor points at a shadow. The second view must keep working.
        const bool retireShadowSource = slot == 0u && !bindWithClear;
        bridge.ForgetMirroredResource(retireShadowSource ? sources[slot].Get() : counters[slot].Get());
        D3D12_GPU_DESCRIPTOR_HANDLE resolved{};
        if (bridge.ResolveGpu(titleBase + UINT64{slot} * increment, 1u, resolved, nullptr, true) != E_NOTIMPL ||
            bridge.CollectUavShadowsForGpuRange(gpu[slot], 1u, shadows[slot]) != 0u) {
            std::printf("FAIL: retiring %s did not invalidate shadow UAV slot %u\n",
                        retireShadowSource ? "the source backing" : "the counter", slot);
            return 1;
        }
        if (slot == 0u && (FAILED(bridge.ResolveGpu(titleBase + increment, 1u, resolved, nullptr, true)) ||
                          resolved.ptr != gpu[1].ptr)) {
            std::puts("FAIL: retiring an eager UAV dependency invalidated the unrelated lazy UAV");
            return 1;
        }
    }
    if (FAILED(titleQueue->submission.Drain())) return 2;
    retainedHeap.Reset();
    if (bridge.ResolveGpu(titleBase, 1u, recordedHeap) != E_INVALIDARG) {
        std::puts("FAIL: retiring the last submission left the title heap registered");
        return 1;
    }
    std::printf("PASS: %s title heap retains shadow UAV, RAW backing, and counter metadata through GPU retirement\n",
                bindWithClear ? "implicitly bound via UAV clear" : "explicitly bound");
    return 0;
}

static int TestMirroredRawUavTailAliasing()
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;
    using pc_compat::translated_detail::CreateDefaultBuffer;
    using pc_compat::translated_detail::MakeTransitionBarrier;

    ComPtr<ID3D12Device> device;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport{DXGI_FORMAT_R16_UINT};
    if (!CreateOracleD3D12Device(device) ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport, sizeof(formatSupport))) ||
        (formatSupport.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) == 0u ||
        (formatSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0u) {
        std::puts("ARCH-07 BLOCKED: D3D12 R16_UINT typed UAV store unavailable");
        return 2;
    }

    // The view begins at an aligned nonzero offset and ends with a half DWORD.
    // The backing also has bytes outside the view to catch an incorrect base
    // address or an accidental write to the other half of the final DWORD.
    constexpr UINT kViewStart = 16u;
    constexpr UINT kViewElements = 25u;
    constexpr UINT kViewBytes = kViewElements * sizeof(uint16_t);
    constexpr UINT kBufferBytes = 80u;
    constexpr uint8_t kProof = 0x03u;
    constexpr uint8_t kTailBit = 1u << (((kViewBytes & ~3u) % 32u) / 4u);
    static_assert(kTailBit == 0x10u);
    ComPtr<ID3D12Resource> buffer, upload, readback;
    if (FAILED(CreateDefaultBuffer(device.Get(), kBufferBytes, true, buffer))) return 2;
    const auto createTransferBuffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
                                          ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES props{};
        props.Type = type;
        props.CreationNodeMask = props.VisibleNodeMask = 1u;
        auto desc = buffer->GetDesc();
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        return SUCCEEDED(device->CreateCommittedResource(
            &props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out)));
    };
    if (!createTransferBuffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload) ||
        !createTransferBuffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback)) {
        std::puts("ARCH-07 BLOCKED: D3D12 transfer buffer creation failed");
        return 2;
    }

    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (increment != sizeof(Bridge::CpuMirrorToken)) {
        std::puts("ARCH-07 BLOCKED: incompatible CPU-mirror descriptor increment");
        return 2;
    }
    constexpr UINT kLogicalSlots = 128u;
    constexpr UINT kViewLimit = 63u;
    constexpr UINT kRawBase = 64u;
    constexpr UINT kTitleSlot = 80u;
    std::array<Bridge::CpuMirrorToken, kLogicalSlots> tokens{};
    const UINT64 titleBase = reinterpret_cast<UINT64>(tokens.data());
    const UINT64 titleHandle = titleBase + UINT64{kTitleSlot} * increment;
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(kViewLimit, kRawBase);
    Bridge::HeapOptions options{};
    options.xboxCpu = {titleBase, increment};
    options.xboxGpu = {titleBase, increment};
    options.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kLogicalSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (FAILED(bridge.CreateHeap(heapDesc, options, heap)) || !heap || !heap->HasRawTwins() ||
        kTitleSlot < heap->DirectVisibleCount()) {
        std::puts("ARCH-07 BLOCKED: mirrored overflow heap with raw twins unavailable");
        return 2;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC typed{};
    typed.Format = DXGI_FORMAT_R16_UINT;
    typed.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    typed.Buffer.FirstElement = kViewStart / sizeof(uint16_t);
    typed.Buffer.NumElements = kViewElements;
    if (FAILED(bridge.CreateUnorderedAccessView(buffer.Get(), nullptr, &typed, {static_cast<SIZE_T>(titleHandle)}))) {
        std::puts("FAIL: ARCH-07 typed UAV write");
        return 1;
    }
    const auto resolve = [&](uint8_t mask, D3D12_GPU_DESCRIPTOR_HANDLE& gpu,
                             ComPtr<Bridge::DynamicTableLease>& lease) {
        UINT span = 0u;
        return SUCCEEDED(bridge.ResolveGpuTableForTranslated(
            titleHandle, 1u, gpu, nullptr, nullptr, nullptr, &lease, true, false, {}, &span, 1u, mask)) &&
            lease && span == 1u && gpu.ptr != 0ull && heap->HasRawTwinSlot(lease->BaseIndex());
    };
    const auto hasWritableShadow = [&](const Bridge::DynamicTableLease& lease) {
        return std::any_of(lease.UavShadows().begin(), lease.UavShadows().end(), [&](const auto& entry) {
            return entry.shadowResource && entry.sourceNativeResource.Get() == buffer.Get() &&
                entry.srcByteOffset == kViewStart && entry.copyByteSize == kViewBytes && !entry.readOnly;
        });
    };

    D3D12_GPU_DESCRIPTOR_HANDLE ordinaryGpu{}, unsafeGpu{}, provenGpu{}, ordinaryAfterGpu{};
    ComPtr<Bridge::DynamicTableLease> ordinary, unsafe, proven, ordinaryAfter;
    if (!resolve(0u, ordinaryGpu, ordinary) || !hasWritableShadow(*ordinary.Get())) {
        std::puts("FAIL: ARCH-07 a missing proof must retain the writable raw shadow");
        return 1;
    }
    {
        D3D12_GPU_DESCRIPTOR_HANDLE reusedGpu{};
        ComPtr<Bridge::DynamicTableLease> reused;
        if (!resolve(0u, reusedGpu, reused) || reused.Get() != ordinary.Get() || reusedGpu.ptr != ordinaryGpu.ptr) {
            std::puts("FAIL: ARCH-07 the control leases must be eligible for active sharing");
            return 1;
        }
    }
    if (!resolve(kProof | kTailBit, unsafeGpu, unsafe) || !hasWritableShadow(*unsafe.Get())) {
        std::puts("FAIL: ARCH-07 a proof covering the partial tail must retain the writable raw shadow");
        return 1;
    }
    if (!resolve(kProof, provenGpu, proven) || !proven->UavShadows().empty() ||
        provenGpu.ptr == ordinaryGpu.ptr || provenGpu.ptr == unsafeGpu.ptr ||
        !resolve(0u, ordinaryAfterGpu, ordinaryAfter) || ordinaryAfterGpu.ptr == provenGpu.ptr ||
        !hasWritableShadow(*ordinaryAfter.Get()) || !hasWritableShadow(*ordinary.Get())) {
        std::puts("FAIL: ARCH-07 the proven lease must bypass the shadow and stay isolated from ordinary leases");
        return 1;
    }

    // Relative raw offsets 4 and 32 are the only raw accesses. The typed
    // writes exercise a separate DWORD and the valid half of the final one.
    static constexpr char shader[] =
        "RWBuffer<uint> typed : register(u0);\n"
        "RWByteAddressBuffer raw : register(u1);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "    typed[0] = 0xA1D2u; typed[1] = 0xB2C3u; typed[24] = 0xE3F4u;\n"
        "    uint before; raw.InterlockedAdd(4u, 7u, before);\n"
        "    raw.Store(32u, before ^ 0xfeed1234u);\n"
        "}\n";
    D3D12_DESCRIPTOR_RANGE ranges[]{
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0u, 0u},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 1u, 0u, heap->RawViewsBase()},
    };
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {static_cast<UINT>(std::size(ranges)), ranges};
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{1u, &param, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    std::vector<uint8_t> bytecode;
    ComPtr<ID3D12RootSignature> root;
    if (!CompileOracleCs50(shader, bytecode) || !SerializeOracleRootSignature(device.Get(), rootDesc, root)) {
        std::puts("ARCH-07 BLOCKED: compute shader or root signature creation failed");
        return 2;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))) ||
        FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(),
            IID_PPV_ARGS(&list))) || FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        std::puts("ARCH-07 BLOCKED: D3D12 dispatch setup failed");
        return 2;
    }

    std::array<uint32_t, kBufferBytes / sizeof(uint32_t)> expected{};
    for (UINT i = 0u; i < expected.size(); ++i) expected[i] = 0xcc800000u + i * 0x00010001u;
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0u, 0u};
    if (FAILED(upload->Map(0u, &noRead, &mapped)) || !mapped) return 2;
    std::memcpy(mapped, expected.data(), kBufferBytes);
    const D3D12_RANGE dataRange{0u, kBufferBytes};
    upload->Unmap(0u, &dataRange);
    constexpr UINT kFirstDword = kViewStart / sizeof(uint32_t);
    expected[kFirstDword] = 0xB2C3A1D2u;
    expected[kFirstDword + 8u] = expected[kFirstDword + 1u] ^ 0xfeed1234u;
    expected[kFirstDword + 1u] += 7u;
    constexpr UINT kTailDword = (kViewStart + kViewBytes - sizeof(uint16_t)) / sizeof(uint32_t);
    expected[kTailDword] = (expected[kTailDword] & 0xffff0000u) | 0xE3F4u;

    auto barrier = MakeTransitionBarrier(buffer.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(1u, &barrier);
    list->CopyBufferRegion(buffer.Get(), 0u, upload.Get(), 0u, kBufferBytes);
    barrier = MakeTransitionBarrier(buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(1u, &barrier);
    ID3D12DescriptorHeap* const heaps[]{heap->NativeVisibleHeap()};
    list->SetDescriptorHeaps(1u, heaps);
    list->SetComputeRootSignature(root.Get());
    list->SetComputeRootDescriptorTable(0u, provenGpu);
    list->Dispatch(1u, 1u, 1u);
    barrier = MakeTransitionBarrier(buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1u, &barrier);
    list->CopyBufferRegion(readback.Get(), 0u, buffer.Get(), 0u, kBufferBytes);
    if (FAILED(list->Close())) return 2;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!done) return 2;
    ID3D12CommandList* const lists[]{list.Get()};
    queue->ExecuteCommandLists(1u, lists);
    const bool completed = SUCCEEDED(queue->Signal(fence.Get(), 1ull)) &&
        SUCCEEDED(fence->SetEventOnCompletion(1ull, done)) && WaitForSingleObject(done, 5000u) == WAIT_OBJECT_0;
    CloseHandle(done);
    if (!completed || FAILED(device->GetDeviceRemovedReason())) {
        std::puts("FAIL: ARCH-07 GPU work did not complete");
        return 1;
    }
    mapped = nullptr;
    if (FAILED(readback->Map(0u, &dataRange, &mapped)) || !mapped) return 2;
    decltype(expected) actual{};
    std::memcpy(actual.data(), mapped, kBufferBytes);
    readback->Unmap(0u, &noRead);
    for (UINT i = 0u; i < expected.size(); ++i) {
        if (actual[i] != expected[i]) {
            std::printf("FAIL: ARCH-07 GPU byte %u: got 0x%08X expected 0x%08X\n",
                i * static_cast<UINT>(sizeof(uint32_t)), actual[i], expected[i]);
            return 1;
        }
    }
    std::puts("PASS: ARCH-07 typed and raw writes share the native buffer and preserve the partial tail");
    return 0;
}

static int TestRootPoolConcurrentRetirement()
{
    using namespace pc_compat::scarlett_compute;
    using Microsoft::WRL::ComPtr;
    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = dll
        ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(dll, "D3D12CreateDevice"))
        : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) ||
        !device) {
        std::puts("ROOT-RETIRE SKIPPED: native D3D12 device unavailable");
        return 0;
    }
    constexpr UINT64 tile = UmaRootBufferPool::kMinTileBytes;
    constexpr size_t count = 8u;
    std::array<void*, count> blocks{};
    struct BlockGuard {
        std::array<void*, count>& blocks;
        ~BlockGuard() { for (auto* p : blocks) if (p) VirtualFree(p, 0, MEM_RELEASE); }
    } guard{blocks};
    for (auto& p : blocks) {
        p = VirtualAlloc(nullptr, static_cast<SIZE_T>(tile), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) return 1;
    }
    UmaRootBufferPool pool(tile, 2u * tile);
    std::atomic<bool> start{false};
    std::atomic<unsigned> successes{0}, invalid{0};
    std::array<std::thread, 4> workers;
    for (size_t t = 0; t < workers.size(); ++t) {
        workers[t] = std::thread([&, t] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            for (size_t i = 0; i < 48; ++i) {
                ResolvedRootGpuVa out{};
                const auto va = reinterpret_cast<UINT64>(blocks[(i + t) % count]);
                if (!pool.Resolve(device.Get(), va, D3D12_ROOT_PARAMETER_TYPE_SRV, out)) continue;
                successes.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::yield();
                // A resolved binding must own its resource even if another thread evicts it.
                if (!out.resource || !out.gpuVirtualAddress || !out.remainingBytes ||
                    out.gpuVirtualAddress < out.resource->GetGPUVirtualAddress() ||
                    out.gpuVirtualAddress - out.resource->GetGPUVirtualAddress() >= out.resource->GetDesc().Width) {
                    invalid.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& thread : workers) thread.join();
    const auto stats = pool.GetStats();
    const bool ok = successes.load() >= 48u && invalid.load() == 0 && stats.evictions > 0;
    std::printf("%s: ROOT-RETIRE concurrent lookup successes=%u invalid=%u evictions=%llu\n",
                ok ? "PASS" : "FAIL", successes.load(), invalid.load(),
                static_cast<unsigned long long>(stats.evictions));
    return ok ? 0 : 1;
}

static int TestUniformQuadSampleMask()
{
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::translated_gfx_detail;
    namespace cache = pc_compat::translated_shader_cache;
    using Registry = pc_compat::scarlett_pipeline::GraphicsPipelineRegistry;
    using Microsoft::WRL::ComPtr;

    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    const auto serializeRoot = dll ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(dll, "D3D12SerializeRootSignature")) : nullptr;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3D12RootSignature> root;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    std::vector<uint8_t> vs;
    if (!createDevice || !serializeRoot ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) ||
        FAILED(serializeRoot(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, nullptr)) ||
        FAILED(device->CreateRootSignature(0u, rootBlob->GetBufferPointer(),
                                         rootBlob->GetBufferSize(), IID_PPV_ARGS(&root))) ||
        !CompileTestHlsl("float4 main(uint v : SV_VertexID) : SV_Position {"
                         "return float4(float(v & 1u), float(v >> 1u), 0, 1); }",
                         "sample_mask_vs.hlsl", vs, "vs_5_0")) {
        std::puts("QUAD-MASK BLOCKED: native PSO fixture unavailable");
        return 2;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root.Get();
    desc.VS = {vs.data(), vs.size()};
    desc.SampleMask = 0u;
    desc.SampleDesc = {1u, 0u};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    ComPtr<ID3D12PipelineState> baked;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> native;
    if (FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&baked))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                         nullptr, IID_PPV_ARGS(&native)))) {
        std::puts("QUAD-MASK BLOCKED: baked PSO or command list creation failed");
        return 2;
    }

    const auto registry = std::make_shared<Registry>();
    Registry::Registration registration;
    const void* titlePso = &registration;
    const auto plan = cache::PackCache::CloneGraphicsPlanWithFixedState({}, desc, false);
    if (!plan || FAILED(registry->RegisterCreatedPipeline(titlePso, nullptr, root.Get(), root.Get(),
                                                          registration)) ||
        FAILED(registry->AttachTranslatedOverlay(titlePso, baked.Get(), root.Get(), plan))) {
        return 2;
    }
    const auto binding = registry->Find(titlePso);
    if (!binding || !binding->translatedOverlay.Slot()) {
        return 2;
    }
    unsigned variantCreates = 0;
    binding->translatedOverlay.Slot()->SetTargetVariantFactory(
        [&](const Registry::TranslatedOverlay& base, const Registry::GraphicsTargetSignature& sig)
            -> std::shared_ptr<const Registry::TranslatedOverlay> {
            if (!sig.sampleMaskOverride || sig.sampleCount != 1u) return {};
            ++variantCreates;
            auto variant = std::make_shared<Registry::TranslatedOverlay>();
            auto maskedDesc = desc;
            maskedDesc.SampleMask = *sig.sampleMaskOverride;
            if (FAILED(device->CreateGraphicsPipelineState(&maskedDesc, IID_PPV_ARGS(&variant->pipeline)))) {
                return {};
            }
            variant->root = root;
            variant->plan = cache::PackCache::CloneGraphicsPlanWithFixedState(*base.plan, maskedDesc, false);
            return variant;
        });

    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(native), allocator.Get(), false, nullptr),
        &ScarlettCommandList::Release);
    const auto* vtable = GetScarlettCommandListVTable(true, true, false);
    if (!list->stream.Initialize(vtable, 64u)) return 2;
    list->pipelineRegistry = registry;
    using BindFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, const void*);
    using MaskFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, UINT64);
    const auto bind = std::bit_cast<BindFn>(vtable[0xC8 / sizeof(FARPROC)]);
    const auto setMask = std::bit_cast<MaskFn>(vtable[0x470 / sizeof(FARPROC)]);
    bind(list.get(), titlePso);
    setMask(list.get(), UINT64_MAX);
    const auto masked = ResolveDemandedGraphicsPipeline(*list, *binding);
    if (list->graphicsRecording.Active() != binding || !masked.pipeline ||
        masked.pipeline == baked.Get() || !masked.plan || masked.plan->sampleMask != 1u ||
        ResolveDemandedGraphicsPipeline(*list, *binding, true).pipeline != masked.pipeline) {
        std::puts("FAIL: QUAD-MASK full dynamic coverage did not replace baked zero");
        return 1;
    }
    setMask(list.get(), 0x000000000000FFFFull);
    if (ResolveDemandedGraphicsPipeline(*list, *binding).pipeline != baked.Get()) {
        std::puts("FAIL: QUAD-MASK nonuniform coverage leaked the previous native override");
        return 1;
    }
    setMask(list.get(), UINT64_MAX);
    if (ResolveDemandedGraphicsPipeline(*list, *binding).pipeline != masked.pipeline ||
        variantCreates != 1u) {
        std::puts("FAIL: QUAD-MASK identical effective coverage missed the variant cache");
        return 1;
    }
    bind(list.get(), titlePso);
    if (ResolveDemandedGraphicsPipeline(*list, *binding).pipeline != baked.Get() ||
        FAILED(ScarlettCommandList::Close(list.get()))) {
        std::puts("FAIL: QUAD-MASK title PSO rebind did not restore baked coverage");
        return 1;
    }
    std::puts("PASS: QUAD-MASK title state, full override, variant reuse, and baked rebind");
    return 0;
}

// Phase 27 (#131): Verify deferred buffer MarkWritten prevents premature recording-time
// carve-out of CPU zero-init across concurrent lists, and >4 MiB non-projected ring
// wraparound reclaims strictly CPU-overwritten byte runs while preserving untouched GPU bytes.
static int TestPhase27DeferredGpuWriteAndLargeRingReclaim()
{
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    if (!createDevice) return 0;

    ComPtr<ID3D12Device> device;
    if (FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        return 0;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    struct EvtGuard { HANDLE h; ~EvtGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};
    if (!fenceEvt ||
        FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 1;
    }

    constexpr UINT64 kRingBytes = 6ull * 1024ull * 1024ull; // > 4 MiB non-projected frame ring
    constexpr UINT64 kUavOff = 256ull;
    constexpr UINT64 kUavBytes = 256ull;
    constexpr UINT64 kSiblingPageOff = 8192ull;   // page 2 inside same 64 KiB RO block 0
    constexpr UINT64 kBlock1PageOff = 65536ull;   // page 16 (first page of 64 KiB RO block 1)
    constexpr UINT64 kReadbackBytes = 12288ull;   // 3 x 4 KiB pages for Steps 0..5
    void* cpuMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kRingBytes),
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0u, MEM_RELEASE); } } memGuard{cpuMem};
    if (!cpuMem) return 1;
    auto* words = static_cast<uint32_t*>(cpuMem);
    // CPU pre-dispatch zero-init {0, 1, 1, 0} inside [256, 512) + neighbor header at [0, 4).
    words[0] = 0x12340001u;
    words[kUavOff / 4u + 0u] = 0u;
    words[kUavOff / 4u + 1u] = 1u;
    words[kUavOff / 4u + 2u] = 1u;
    words[kUavOff / 4u + 3u] = 0u;

    auto makeBuf = [&](D3D12_HEAP_TYPE heapType, UINT64 bytes, D3D12_RESOURCE_STATES st,
                       D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& out) -> bool {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heapType;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr,
            IID_PPV_ARGS(out.GetAddressOf())));
    };

    ComPtr<ID3D12Resource> defBuf, rbBuf, gpuSrcBuf;
    if (!makeBuf(D3D12_HEAP_TYPE_DEFAULT, kRingBytes, D3D12_RESOURCE_STATE_COMMON,
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, defBuf) ||
        !makeBuf(D3D12_HEAP_TYPE_READBACK, kReadbackBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                 D3D12_RESOURCE_FLAG_NONE, rbBuf) ||
        !makeBuf(D3D12_HEAP_TYPE_UPLOAD, 4096ull, D3D12_RESOURCE_STATE_GENERIC_READ,
                 D3D12_RESOURCE_FLAG_NONE, gpuSrcBuf)) {
        return 1;
    }
    {
        void* p = nullptr;
        D3D12_RANGE rr{0u, 0u};
        if (FAILED(gpuSrcBuf->Map(0u, &rr, &p)) || !p) return 1;
        auto* gpuWords = static_cast<uint32_t*>(p);
        gpuWords[0] = 0xBF800000u; // stale -1.0f
        gpuWords[1] = 0x00000005u; // simulated GPU InterlockedAdd result at [256, 260)
        gpuWords[2] = 0x00000007u; // simulated GPU result at [384, 388)
        gpuSrcBuf->Unmap(0u, nullptr);
    }

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
            IID_PPV_ARGS(list.GetAddressOf())))) {
        return 1;
    }
    const UINT64 titleBase = reinterpret_cast<UINT64>(cpuMem);
    auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
    const void* const listKeyA = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x270001u));
    const void* const listKeyB = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x270002u));
    ForgetUmaListRefs(listKeyA);
    ForgetUmaListRefs(listKeyB);
    ForgetUmaRefreshedBuffer(defBuf.Get());
    gpuTracker.ForgetResource(defBuf.Get());
    pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(titleBase, kRingBytes);
    struct Cleanup {
        ID3D12Resource* res;
        const void* keyA;
        const void* keyB;
        ~Cleanup() {
            ForgetUmaListRefs(keyA);
            ForgetUmaListRefs(keyB);
            if (res) {
                ForgetUmaRefreshedBuffer(res);
                pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(res);
            }
        }
    } cleanup{defBuf.Get(), listKeyA, listKeyB};

    UINT64 fenceVal = 0ull;
    auto execAndReadBytes = [&](const UmaSubmittedListKey* keys, size_t keyCount,
                                bool publishDeferredWrites, uint32_t* outWords, size_t copyBytes) -> bool {
        UmaBufferPrologueUpload prologue{};
        const HRESULT phr = (keyCount > 0u)
            ? PrepareTestUmaPrologueForLists(
                  device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                  std::span<const UmaSubmittedListKey>(keys, keyCount), prologue)
            : S_FALSE;
        if (FAILED(phr)) return false;
        if (publishDeferredWrites && keyCount > 0u) {
            PublishDeferredGpuWritesForLists(
                device.Get(), std::span<const UmaSubmittedListKey>(keys, keyCount));
        }
        ID3D12CommandList* batch[2]{};
        UINT n = 0u;
        if (prologue.list) batch[n++] = prologue.list.Get();
        batch[n++] = list.Get();
        queue->ExecuteCommandLists(n, batch);
        if (prologue.list) FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        prologue = {};
        void* mapped = nullptr;
        D3D12_RANGE rr{0u, copyBytes};
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return false;
        std::memcpy(outWords, mapped, copyBytes);
        D3D12_RANGE wr{0u, 0u};
        rbBuf->Unmap(0u, &wr);
        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
    };

    // Seed VRAM [256, 260) with stale float 0xBF800000 so we prove CPU zero-init overwrites it!
    list->CopyBufferRegion(defBuf.Get(), kUavOff, gpuSrcBuf.Get(), 0ull, 4ull);
    {
        D3D12_RESOURCE_BARRIER bSeed{};
        bSeed.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bSeed.Transition = {defBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1u, &bSeed);
    }
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4096ull);
    if (FAILED(list->Close())) return 1;
    std::vector<uint32_t> pageWords(static_cast<size_t>(kReadbackBytes / 4ull), 0u);
    if (!execAndReadBytes(nullptr, 0u, false, pageWords.data(), 4096u) || pageWords[kUavOff / 4u] != 0xBF800000u) {
        std::printf("FAIL: PHASE27 seed stale VRAM failed (got=0x%08X)\n", pageWords[kUavOff / 4u]);
        return 1;
    }

    // Step 1: List A records deferred UMA ref + deferred GPU UAV write on [256, 512) (NOT submitted yet!).
    UmaBufferRefreshContext ctxA{};
    ctxA.device = device.Get();
    ctxA.cmdList = list.Get();
    ctxA.listKey = listKeyA;
    ctxA.listIdentity = 2701ull;
    ctxA.listGeneration = 1ull;
    ctxA.deferGpuCopyToPrologue = true;
    ctxA.deferSyncToSubmit = true;
    (void)RefreshUmaBufferRange(ctxA, defBuf.Get(), titleBase, kRingBytes, 0ull, 4096ull);
    RecordListDeferredGpuWriteRange(device.Get(), listKeyA, 2701ull, 1ull,
        defBuf.Get(), kUavOff, kUavOff + kUavBytes);
    const bool prematurelyWritten = gpuTracker.IsRangeWritten(defBuf.Get(), kUavOff, kUavBytes);
    const bool hasIntraOverlap = HasListDeferredGpuWriteOverlap(
        listKeyA, 2701ull, 1ull, defBuf.Get(), kUavOff, kUavBytes);
    if (prematurelyWritten || !hasIntraOverlap) {
        std::printf(
            "FAIL: PHASE27 deferred write prematurely marked global tracker or missed intra-list overlap (written=%u overlap=%u)\n",
            prematurelyWritten ? 1u : 0u, hasIntraOverlap ? 1u : 0u);
        return 1;
    }

    // Step 2: Earlier List B submits BEFORE List A -> MUST upload CPU {0, 1, 1, 0} over stale 0xBF800000!
    UmaBufferRefreshContext ctxB = ctxA;
    ctxB.listKey = listKeyB;
    ctxB.listIdentity = 2702ull;
    (void)RefreshUmaBufferRange(ctxB, defBuf.Get(), titleBase, kRingBytes, 0ull, 4096ull);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4096ull);
    if (FAILED(list->Close())) return 1;
    const UmaSubmittedListKey keyB{listKeyB, 2702ull};
    if (!execAndReadBytes(&keyB, 1u, true, pageWords.data(), 4096u) ||
        pageWords[kUavOff / 4u + 0u] != 0u || pageWords[kUavOff / 4u + 1u] != 1u ||
        pageWords[kUavOff / 4u + 2u] != 1u) {
        std::printf("FAIL: PHASE27 earlier batch carved out pre-dispatch CPU zero-init (got=0x%08X,%u,%u)\n",
            pageWords[kUavOff / 4u + 0u], pageWords[kUavOff / 4u + 1u], pageWords[kUavOff / 4u + 2u]);
        return 1;
    }

    // Step 3: List A submits -> publishes [256, 512) GPU-written, and GPU writes 5 & 7.
    list->CopyBufferRegion(defBuf.Get(), kUavOff, gpuSrcBuf.Get(), 4ull, 4ull);
    list->CopyBufferRegion(defBuf.Get(), kUavOff + 128ull, gpuSrcBuf.Get(), 8ull, 4ull);
    D3D12_RESOURCE_BARRIER b0{};
    b0.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b0.Transition = {defBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1u, &b0);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4096ull);
    if (FAILED(list->Close())) return 1;
    const UmaSubmittedListKey keyA{listKeyA, 2701ull};
    if (!execAndReadBytes(&keyA, 1u, true, pageWords.data(), 4096u) ||
        !gpuTracker.IsRangeWritten(defBuf.Get(), kUavOff, kUavBytes) ||
        pageWords[kUavOff / 4u] != 5u || pageWords[(kUavOff + 128ull) / 4u] != 7u) {
        std::printf("FAIL: PHASE27 List A publish failed (got=%u,%u written=%u)\n",
            pageWords[kUavOff / 4u], pageWords[(kUavOff + 128ull) / 4u],
            gpuTracker.IsRangeWritten(defBuf.Get(), kUavOff, kUavBytes) ? 1u : 0u);
        return 1;
    }

    // Step 4: Sibling 4 KiB page protection inside a coarse 64 KiB VEH RO fault:
    // CPU writes page 2 (offset 8192) on the same RO-armed 64 KiB block 0 -> page 2 uploads,
    // while untouched page 0 keeps GPU's 5 and 7 intact with zero clobber!
    words[kSiblingPageOff / 4u] = 0xCAFEBABEu;
    ctxB.listGeneration = 2ull;
    (void)RefreshUmaBufferRange(ctxB, defBuf.Get(), titleBase, kRingBytes, 0ull, kReadbackBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, kReadbackBytes);
    if (FAILED(list->Close())) return 1;
    if (!execAndReadBytes(&keyB, 1u, false, pageWords.data(), static_cast<size_t>(kReadbackBytes)) ||
        pageWords[kSiblingPageOff / 4u] != 0xCAFEBABEu ||
        pageWords[kUavOff / 4u] != 5u ||
        pageWords[(kUavOff + 128ull) / 4u] != 7u ||
        !gpuTracker.IsRangeWritten(defBuf.Get(), kUavOff, kUavBytes)) {
        std::printf("FAIL: PHASE27 sibling 4K page VEH write clobbered untouched GPU page 0 (sib=0x%08X w64=%u w96=%u wr=%u)\n",
            pageWords[kSiblingPageOff / 4u], pageWords[kUavOff / 4u], pageWords[(kUavOff + 128ull) / 4u],
            gpuTracker.IsRangeWritten(defBuf.Get(), kUavOff, kUavBytes) ? 1u : 0u);
        return 1;
    }

    // Step 4B (Bug #1A-3): Partial 4 KiB page CPU-half write on an unarmed backoff block!
    // Block 0 is now in faultBackoff > 0 (roUnarmedWindow == true). Writing ONLY the CPU half
    // [0, 4) of page 0 while leaving GPU-written [256, 512) untouched MUST upload [0, 256) via
    // AppendPageExcludingGpuWritten without clobbering GPU's 5 & 7 or clearing GpuWritten!
    words[0] = 0x11223344u;
    ctxB.listGeneration = 201ull;
    (void)RefreshUmaBufferRange(ctxB, defBuf.Get(), titleBase, kRingBytes, 0ull, kReadbackBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4096ull);
    if (FAILED(list->Close())) return 1;
    if (!execAndReadBytes(&keyB, 1u, false, pageWords.data(), 4096u) ||
        pageWords[0] != 0x11223344u ||
        pageWords[kUavOff / 4u] != 5u ||
        pageWords[(kUavOff + 128ull) / 4u] != 7u ||
        !gpuTracker.IsRangeWritten(defBuf.Get(), kUavOff, kUavBytes)) {
        std::printf("FAIL: PHASE27 Step 4B Partial-4K CPU-half write clobbered GPU half (w0=0x%08X w64=%u w96=%u wr=%u)\n",
            pageWords[0], pageWords[kUavOff / 4u], pageWords[(kUavOff + 128ull) / 4u],
            gpuTracker.IsRangeWritten(defBuf.Get(), kUavOff, kUavBytes) ? 1u : 0u);
        return 1;
    }

    // Step 5: Ring wraparound full-4 KiB reclaim & 0.0f DWORD preservation (Bug #1A-1 Failure B):
    // CPU writes +1.0f at [256, 260) and 0.0f at [384, 388) (matching prior CPU zero while VRAM
    // holds stale GPU 7) -> FULL 4 KiB page 0 uploads (NO Swiss-cheese skip of 0.0f!) and
    // GpuWrittenResourceTracker reclaims page 0 completely!
    words[kUavOff / 4u] = 0x3F800000u;
    words[(kUavOff + 128ull) / 4u] = 0x00000000u;
    ctxB.listGeneration = 3ull;
    (void)RefreshUmaBufferRange(ctxB, defBuf.Get(), titleBase, kRingBytes, 0ull, kReadbackBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4096ull);
    if (FAILED(list->Close())) return 1;
    if (!execAndReadBytes(&keyB, 1u, false, pageWords.data(), 4096u) ||
        pageWords[kUavOff / 4u] != 0x3F800000u ||
        pageWords[(kUavOff + 128ull) / 4u] != 0x00000000u ||
        gpuTracker.IsRangeWritten(defBuf.Get(), 0ull, 4096ull)) {
        std::printf("FAIL: PHASE27 ring wraparound full-4K reclaim dropped 0.0f DWORD or leaked gpuWritten (w64=0x%08X w96=0x%08X wr=%u)\n",
            pageWords[kUavOff / 4u], pageWords[(kUavOff + 128ull) / 4u],
            gpuTracker.IsRangeWritten(defBuf.Get(), 0ull, 4096ull) ? 1u : 0u);
        return 1;
    }

    // Step 6: Unbounded gpuWhole (0..UINT64_MAX) first CPU VEH write on an unhashed >4 MiB
    // page (Bug #1A-1 Failure A): arm block 1 (offset 65536) while gpuWhole protects stale GPU
    // 0xBF800000 at [65540, 65544), then perform the FIRST CPU write {10.0f, 0.0f} -> must
    // upload immediately on the first refresh (never silently absorbed/dropped!) while untouched
    // virgin-zero sibling page 17 ([69632, 73728)) stays GPU-owned.
    list->CopyBufferRegion(defBuf.Get(), kBlock1PageOff + 4ull, gpuSrcBuf.Get(), 0ull, 4ull);
    {
        D3D12_RESOURCE_BARRIER b1{};
        b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b1.Transition = {defBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1u, &b1);
    }
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), kBlock1PageOff, 4096ull);
    if (FAILED(list->Close())) return 1;
    if (!execAndReadBytes(nullptr, 0u, false, pageWords.data(), 4096u) || pageWords[1] != 0xBF800000u) {
        std::printf("FAIL: PHASE27 block 1 seed failed (got=0x%08X)\n", pageWords[1]);
        return 1;
    }
    gpuTracker.MarkWritten(defBuf.Get(), 0ull, UINT64_MAX);
    ctxB.listGeneration = 4ull;
    (void)RefreshUmaBufferRange(ctxB, defBuf.Get(), titleBase, kRingBytes, kBlock1PageOff, 4096ull);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), kBlock1PageOff, 4096ull);
    if (FAILED(list->Close())) return 1;
    if (!execAndReadBytes(&keyB, 1u, false, pageWords.data(), 4096u) || pageWords[1] != 0xBF800000u) {
        std::printf("FAIL: PHASE27 gpuWhole arm clobbered block 1 GPU bytes (got=0x%08X)\n", pageWords[1]);
        return 1;
    }
    words[kBlock1PageOff / 4u + 0u] = 0x41200000u; // +10.0f (triggers VEH RO fault on block 1)
    words[kBlock1PageOff / 4u + 1u] = 0x00000000u; // 0.0f overwriting stale GPU 0xBF800000
    ctxB.listGeneration = 5ull;
    (void)RefreshUmaBufferRange(ctxB, defBuf.Get(), titleBase, kRingBytes, kBlock1PageOff, 4096ull);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), kBlock1PageOff, 4096ull);
    if (FAILED(list->Close())) return 1;
    if (!execAndReadBytes(&keyB, 1u, false, pageWords.data(), 4096u) ||
        pageWords[0] != 0x41200000u ||
        pageWords[1] != 0x00000000u ||
        gpuTracker.IsRangeWritten(defBuf.Get(), kBlock1PageOff, 4096ull) ||
        !gpuTracker.IsRangeWritten(defBuf.Get(), kBlock1PageOff + 4096ull, 4096ull)) {
        std::printf(
            "FAIL: PHASE27 gpuWhole first VEH CPU write dropped or clobbered virgin sibling (w0=0x%08X w1=0x%08X wr16=%u wr17=%u)\n",
            pageWords[0], pageWords[1],
            gpuTracker.IsRangeWritten(defBuf.Get(), kBlock1PageOff, 4096ull) ? 1u : 0u,
            gpuTracker.IsRangeWritten(defBuf.Get(), kBlock1PageOff + 4096ull, 4096ull) ? 1u : 0u);
        return 1;
    }

    std::puts("PASS: PHASE27 deferred GPU write publication and >4MiB full-4K reclaim verified");
    return 0;
}

// PHASE29: Verifies Bug #1A-4 (UmaRootBufferPool never evicts GPU-written entries during LRU
// pressure) and Bug #1A-5 (WriteWatch readback pre/post drain prevents stale N-1 self-reupload
// while preserving genuine CPU writes).
static int TestPhase29RootPoolGpuEvictionAndWriteWatchReadback()
{
    using namespace pc_compat::d3d12_internal;
    using pc_compat::scarlett_compute::ResolvedRootGpuVa;
    using pc_compat::scarlett_compute::UmaRootBufferPool;
    using Microsoft::WRL::ComPtr;

    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) ||
        !device) {
        std::puts("SKIP: PHASE29 no D3D12 device");
        return 0;
    }

    // Part A (Bug #1A-4): UmaRootBufferPool LRU eviction MUST skip GPU-written UAV entries.
    {
        constexpr UINT64 kTile = UmaRootBufferPool::kMinTileBytes;
        void* blkA = VirtualAlloc(nullptr, static_cast<SIZE_T>(kTile), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        void* blkB = VirtualAlloc(nullptr, static_cast<SIZE_T>(kTile), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        void* blkC = VirtualAlloc(nullptr, static_cast<SIZE_T>(kTile), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        struct TriGuard {
            void* a; void* b; void* c;
            ~TriGuard() {
                if (a) VirtualFree(a, 0, MEM_RELEASE);
                if (b) VirtualFree(b, 0, MEM_RELEASE);
                if (c) VirtualFree(c, 0, MEM_RELEASE);
            }
        } triGuard{blkA, blkB, blkC};
        if (!blkA || !blkB || !blkC) return 1;

        UmaRootBufferPool pool(kTile, 2ull * kTile);
        const UINT64 vaA = reinterpret_cast<UINT64>(blkA);
        const UINT64 vaB = reinterpret_cast<UINT64>(blkB);
        const UINT64 vaC = reinterpret_cast<UINT64>(blkC);

        ID3D12Resource* resAPtr = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVaA = 0ull;
        {
            ResolvedRootGpuVa outA{};
            if (!pool.Resolve(device.Get(), vaA, D3D12_ROOT_PARAMETER_TYPE_UAV, outA) || !outA.resource) {
                std::puts("FAIL: PHASE29 Part A UAV resolve A failed");
                return 1;
            }
            resAPtr = outA.resource.Get();
            gpuVaA = outA.gpuVirtualAddress;
        }
        {
            ResolvedRootGpuVa outB{};
            if (!pool.Resolve(device.Get(), vaB, D3D12_ROOT_PARAMETER_TYPE_SRV, outB) || !outB.resource) {
                std::puts("FAIL: PHASE29 Part A SRV resolve B failed");
                return 1;
            }
        }
        // Resolving C exceeds 2*kTile: A is OLDER (lower lastUsedSeq) than B,
        // but A is GPU-written while B is read-only SRV -> B MUST be evicted and A MUST survive!
        {
            ResolvedRootGpuVa outC{};
            if (!pool.Resolve(device.Get(), vaC, D3D12_ROOT_PARAMETER_TYPE_UAV, outC) || !outC.resource) {
                std::puts("FAIL: PHASE29 Part A UAV resolve C failed");
                return 1;
            }
        }
        ResolvedRootGpuVa checkA{};
        if (!pool.Resolve(device.Get(), vaA, D3D12_ROOT_PARAMETER_TYPE_SRV, checkA) ||
            checkA.resource.Get() != resAPtr || checkA.gpuVirtualAddress != gpuVaA) {
            std::puts("FAIL: PHASE29 Part A GPU-written root UAV entry A was evicted under LRU pressure");
            return 1;
        }
    }

    // Part B (Bug #1A-5): WriteWatch readback PreDrain + Publish + NoteGpuReadbackLandedIntoTitleRange
    // MUST NOT re-upload stale readback bytes back to GPU on next refresh, while a genuine CPU write
    // before readback MUST still upload.
    {
        constexpr UINT64 kBufBytes = 4096ull;
        void* wwMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kBufBytes),
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        struct WwGuard { void* p; ~WwGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } wwGuard{wwMem};
        if (!wwMem) return 1;
        auto* words = static_cast<uint32_t*>(wwMem);
        words[0] = 0x11111111u;

        D3D12_HEAP_PROPERTIES defHeap{};
        defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kBufBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> defBuf;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf()))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                IID_PPV_ARGS(list.GetAddressOf())))) {
            return 1;
        }
        struct ForgetBufGuard {
            ID3D12Resource* res = nullptr;
            ~ForgetBufGuard() { if (res) ForgetUmaRefreshedBuffer(res); }
        } forgetBuf{defBuf.Get()};
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());
        pc_compat::ScarlettWriteWatchJournal wwJournal(/*allowNativeFallback=*/true);
        std::vector<ComPtr<ID3D12Resource>> transferRes;
        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.cmdList = list.Get();
        ctx.transferResources = &transferRes;
        ctx.writeWatchJournal = &wwJournal;
        const UINT64 va = reinterpret_cast<UINT64>(wwMem);

        // Initial landing -> Synced
        const auto rInit = RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (rInit.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::printf("FAIL: PHASE29 Part B initial sync failed (status=%u)\n", static_cast<unsigned>(rInit.status));
            return 1;
        }
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(defBuf.Get(), 0ull, kBufBytes);

        // Simulate GPU->CPU readback landing on a clean WriteWatch buffer:
        // PreDrain -> memcpy into MEM_WRITE_WATCH -> NoteGpuReadbackLandedIntoTitleRange.
        if (!PreDrainXmemWriteWatchForReadback(defBuf.Get(), va, kBufBytes)) {
            std::puts("FAIL: PHASE29 Part B PreDrainXmemWriteWatchForReadback returned false for NativeWriteWatch");
            return 1;
        }
        words[0] = 0x22222222u; // Simulated readback Publish() memcpy
        NoteGpuReadbackLandedIntoTitleRange(defBuf.Get(), va, kBufBytes);

        // Next refresh MUST be UpToDate (0 stale self-reuploads) and MUST keep GpuWritten intact!
        const auto rAfterRb = RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (rAfterRb.status != UmaBufferRefreshStatus::UpToDate ||
            !pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0ull, kBufBytes)) {
            std::printf("FAIL: PHASE29 Part B readback self-reupload fired (status=%u wr=%u)\n",
                static_cast<unsigned>(rAfterRb.status),
                pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0ull, kBufBytes) ? 1u : 0u);
            return 1;
        }

        // Genuine CPU write BEFORE a readback MUST still upload (PreDrain detects prior dirty!).
        words[0] = 0x44444444u;
        if (!PreDrainXmemWriteWatchForReadback(defBuf.Get(), va, kBufBytes)) {
            return 1;
        }
        NoteGpuReadbackLandedIntoTitleRange(defBuf.Get(), va, kBufBytes);
        const auto rCpuWrite = RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (rCpuWrite.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::printf("FAIL: PHASE29 Part B genuine prior CPU write was swallowed (status=%u)\n",
                static_cast<unsigned>(rCpuWrite.status));
            return 1;
        }
        static_cast<void>(list->Close());
    }

    std::puts("PASS: PHASE29 UmaRootBufferPool GPU-written eviction protection and WriteWatch readback self-drain verified");
    return 0;
}

namespace pc_compat::scarlett_compute {
UINT64 SweepIdleUmaRootPoolsToBudget(bool trimActiveToBudget, UINT64 pressureTargetBytes = 0ull) noexcept;
} // namespace pc_compat::scarlett_compute

static int TestPhase30R14UmaCoherencyFixes()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return 2;

    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 2;
    }
    UINT64 fenceVal = 0ull;
    const auto waitQueue = [&]() -> bool {
        ++fenceVal;
        return SUCCEEDED(queue->Signal(fence.Get(), fenceVal)) &&
            SUCCEEDED(fence->SetEventOnCompletion(fenceVal, nullptr));
    };
    const auto makeBuf = [&](UINT64 bytes, D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES state,
                             ComPtr<ID3D12Resource>& out) -> bool {
        const D3D12_HEAP_PROPERTIES hp{heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
            state, nullptr, IID_PPV_ARGS(out.GetAddressOf())));
    };

    // Part A (Bug #1A-6): List 2 records deferred SRV refresh BEFORE List 1 submits its deferred UAV write.
    // List 1 submits first -> PublishDeferredGpuWritesForLists flips initialWasGpuWritten -> List 2 submits
    // second and MUST NOT clobber List 1's GPU output with stale CPU bytes.
    {
        constexpr UINT64 kBytes = 8192ull;
        void* cpuMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kBytes), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } mg{cpuMem};
        if (!cpuMem) return 1;
        auto* cpuWords = static_cast<uint32_t*>(cpuMem);
        cpuWords[0] = 0x10101010u; // Stale CPU value that must NOT overwrite GPU output

        ComPtr<ID3D12Resource> defBuf, upBuf, rbBuf;
        ComPtr<ID3D12CommandAllocator> alloc1, alloc2;
        ComPtr<ID3D12GraphicsCommandList> list1, list2;
        if (!makeBuf(kBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, defBuf) ||
            !makeBuf(kBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upBuf) ||
            !makeBuf(kBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, rbBuf) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(alloc1.GetAddressOf()))) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(alloc2.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, alloc1.Get(), nullptr, IID_PPV_ARGS(list1.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, alloc2.Get(), nullptr, IID_PPV_ARGS(list2.GetAddressOf())))) {
            return 2;
        }
        struct CleanA {
            ID3D12Resource* r;
            const void* l1;
            const void* l2;
            ~CleanA()
            {
                ForgetUmaListRefs(l1);
                ForgetUmaListRefs(l2);
                ForgetUmaRefreshedBuffer(r);
                GpuWrittenResourceTracker::Instance().ForgetResource(r);
            }
        } cleanA{defBuf.Get(), list1.Get(), list2.Get()};
        ForgetUmaRefreshedBuffer(defBuf.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());

        void* mapped = nullptr;
        const D3D12_RANGE none{0u, 0u};
        const D3D12_RANGE all{0u, static_cast<SIZE_T>(kBytes)};
        if (FAILED(upBuf->Map(0u, &none, &mapped)) || !mapped) return 2;
        std::fill_n(static_cast<uint32_t*>(mapped), kBytes / 4u, 0xBEEFCAFEu);
        upBuf->Unmap(0u, &all);

        // List 2 records deferred SRV ref while tracker is still CpuOwned (freezes initialWasGpuWritten=false).
        UmaBufferRefreshContext ctx2{};
        ctx2.device = device.Get();
        ctx2.cmdList = list2.Get();
        ctx2.listKey = list2.Get();
        ctx2.listIdentity = 30002ull;
        ctx2.listGeneration = 1ull;
        ctx2.deferGpuCopyToPrologue = true;
        ctx2.deferSyncToSubmit = true;
        (void)RefreshUmaBufferRange(ctx2, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBytes, 0ull, kBytes);
        list2->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 16ull);
        if (FAILED(list2->Close())) return 2;

        // List 1 records GPU write (0xBEEFCAFE) + deferred GPU write registration and submits FIRST.
        list1->CopyBufferRegion(defBuf.Get(), 0ull, upBuf.Get(), 0ull, kBytes);
        RecordListDeferredGpuWriteRange(device.Get(), list1.Get(), 30001ull, 1ull, defBuf.Get(), 0ull, UINT64_MAX);
        if (FAILED(list1->Close())) return 2;
        ID3D12CommandList* l1Arr[] = {list1.Get()};
        queue->ExecuteCommandLists(1u, l1Arr);
        const UmaSubmittedListKey key1{list1.Get(), 30001ull};
        PublishDeferredGpuWritesForLists(device.Get(), std::span(&key1, 1u));
        if (!waitQueue()) return 2;

        // List 2 submits SECOND: prologue MUST NOT upload stale CPU 0x10101010 over List 1's 0xBEEFCAFE!
        const UmaSubmittedListKey key2{list2.Get(), 30002ull};
        UmaBufferPrologueUpload prologue{};
        const HRESULT phr = PrepareTestUmaPrologueForLists(device.Get(), qd.Type, std::span(&key2, 1u), prologue);
        if (FAILED(phr) || prologue.copyCount != 0u) {
            std::printf("FAIL: PHASE30 Part A stale SRV list wiped earlier GPU UAV batch (hr=0x%08lX copies=%llu)\n",
                static_cast<unsigned long>(phr), static_cast<unsigned long long>(prologue.copyCount));
            return 1;
        }
        ID3D12CommandList* l2Arr[] = {list2.Get()};
        queue->ExecuteCommandLists(1u, l2Arr);
        FinishUmaBufferPrologueUpload(prologue, true);
        if (!waitQueue()) return 2;

        if (FAILED(rbBuf->Map(0u, &all, &mapped)) || !mapped) return 2;
        const uint32_t gotWord = *static_cast<const uint32_t*>(mapped);
        rbBuf->Unmap(0u, &none);
        if (gotWord != 0xBEEFCAFEu) {
            std::printf("FAIL: PHASE30 Part A GPU readback clobbered (got=0x%08X want=0xBEEFCAFE)\n", gotWord);
            return 1;
        }
    }

    // Part B (Bug #1A-7 & R15 projected 80B struct guard): On a real 64 KiB RO-guarded
    // projected buffer, genuine VEH CPU writes at [+8..+48) and [+72..+76) MUST upload
    // strictly changed 4-byte runs WITHOUT bridging/clobbering the 24-byte GPU-written
    // gap [+48..+72), keeping dirtySlices and pendingGpuClears 1:1 synchronized.
    {
        constexpr UINT64 kBlock = 65536ull;
        constexpr UINT64 kPage = 4096ull;
        constexpr UINT32 kGpuSeed = 0x5A26CAFEu;
        void* cpuMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kBlock), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } mg{cpuMem};
        if (!cpuMem) return 1;
        const UINT64 titleVa = reinterpret_cast<UINT64>(cpuMem);
        auto* words = static_cast<uint32_t*>(cpuMem);

        ComPtr<ID3D12Resource> parent, upBuf, rbBuf;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (!makeBuf(kBlock, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, parent) ||
            !makeBuf(kBlock, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upBuf) ||
            !makeBuf(kPage, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, rbBuf) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
            return 2;
        }
        struct CleanB {
            ID3D12Resource* r;
            ~CleanB()
            {
                ForgetUmaRefreshedBuffer(r);
                GpuWrittenResourceTracker::Instance().ForgetResource(r);
            }
        } cleanB{parent.Get()};
        ForgetUmaRefreshedBuffer(parent.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(parent.Get());

        auto registry = ScarlettResourceAddressRegistry::Create();
        if (!registry) return 2;
        auto view = registry->RegisterProjectedBuffer(titleVa, kBlock, parent.Get(), 0ull);
        if (!view.Valid()) return 2;

        void* mapped = nullptr;
        const D3D12_RANGE none{0u, 0u};
        const D3D12_RANGE allBlock{0u, static_cast<SIZE_T>(kBlock)};
        const D3D12_RANGE allPage{0u, static_cast<SIZE_T>(kPage)};
        if (FAILED(upBuf->Map(0u, &none, &mapped)) || !mapped) return 2;
        std::fill_n(static_cast<uint32_t*>(mapped), kBlock / 4u, kGpuSeed);
        upBuf->Unmap(0u, &allBlock);
        list->CopyBufferRegion(parent.Get(), 0ull, upBuf.Get(), 0ull, kBlock);
        if (FAILED(list->Close())) return 2;
        ID3D12CommandList* initArr[] = {list.Get()};
        queue->ExecuteCommandLists(1u, initArr);
        if (!waitQueue() || FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) return 2;

        // Mark page 0 GPU-written (non-whole so projected view lands and arms RO-guard cleanly).
        auto& tracker = GpuWrittenResourceTracker::Instance();
        tracker.MarkWritten(parent.Get(), 0ull, kPage);
        std::vector<ComPtr<ID3D12Resource>> transfers;
        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.resourceRegistry = registry.get();
        ctx.cmdList = list.Get();
        ctx.transferResources = &transfers;
        (void)RefreshRegisteredUmaBufferAtVa(ctx, parent.Get(), titleVa, kBlock, view.Token());

        // CPU writes an 80-byte struct with non-zero fields at [+8..+48) and [+72..+76) around
        // an untouched 24-byte GPU-written gap at [+48..+72). The 64 KiB VEH RO-guard fires and
        // MUST upload ONLY [+8..+48) and [+72..+76) while preserving GPU bytes & GPU ownership on [+48..+72).
        for (size_t idx = 2u; idx < 12u; ++idx) words[idx] = 0x11111111u;
        words[18] = 0x22222222u;
        const auto rStruct = RefreshRegisteredUmaBufferAtVa(ctx, parent.Get(), titleVa, kBlock, view.Token());
        list->CopyBufferRegion(rbBuf.Get(), 0ull, parent.Get(), 0ull, kPage);
        if (FAILED(list->Close())) return 2;
        ID3D12CommandList* runArr[] = {list.Get()};
        queue->ExecuteCommandLists(1u, runArr);
        if (!waitQueue()) return 2;

        if (!rStruct.DidSync()) {
            std::printf("FAIL: PHASE30 Part B projected struct refresh did not sync (status=%u)\n",
                static_cast<unsigned>(rStruct.status));
            return 1;
        }
        if (FAILED(rbBuf->Map(0u, &allPage, &mapped)) || !mapped) {
            std::puts("FAIL: PHASE30 Part B readback Map failed");
            return 2;
        }
        const auto* outWords = static_cast<const uint32_t*>(mapped);
        const bool gapStillGpuOwned = tracker.IsRangeWritten(parent.Get(), 48ull, 24ull);
        const bool okStruct =
            outWords[2] == 0x11111111u &&
            outWords[12] == kGpuSeed &&
            outWords[17] == kGpuSeed &&
            outWords[18] == 0x22222222u &&
            outWords[32] == kGpuSeed &&
            gapStillGpuOwned;
        if (!okStruct) {
            std::printf("FAIL: PHASE30 Part B projected 24B GPU gap clobbered or dropped ownership "
                "(w2=%08X w12=%08X w17=%08X w18=%08X w32=%08X gpuGap=%u)\n",
                outWords[2], outWords[12], outWords[17], outWords[18], outWords[32],
                gapStillGpuOwned ? 1u : 0u);
            rbBuf->Unmap(0u, &none);
            return 1;
        }
        rbBuf->Unmap(0u, &none);
    }

    // Part C (Bug #1A-8b + #1A-9): Unaligned tail 4 KiB OS page shared with an adjacent CPU allocation
    // MUST NOT clobber a GPU-written WriteWatch buffer when only the neighbor allocation is dirtied
    // (both aligned-start tail slot 1 and unaligned-start penultimate straddling slot 2),
    // while genuine CPU writes inside those pages MUST still upload.
    {
        constexpr UINT64 kAllocBytes = 8192ull;
        constexpr UINT64 kBufBytes = 0x15C0ull; // Shares OS 4 KiB page [0x1000..0x2000) with sibling [0x15C0..0x2000)
        void* wwMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kAllocBytes),
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        struct WwGuard { void* p; ~WwGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } wwGuard{wwMem};
        if (!wwMem) return 1;
        auto* bytes = static_cast<uint8_t*>(wwMem);
        bytes[0x1000] = 0xAAu;

        ComPtr<ID3D12Resource> defBuf;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (!makeBuf(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, defBuf) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
            return 2;
        }
        struct CleanC {
            ID3D12Resource* r;
            ~CleanC()
            {
                ForgetUmaRefreshedBuffer(r);
                GpuWrittenResourceTracker::Instance().ForgetResource(r);
            }
        } cleanC{defBuf.Get()};
        ForgetUmaRefreshedBuffer(defBuf.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());

        ScarlettWriteWatchJournal wwJournal(/*allowNativeFallback=*/true);
        std::vector<ComPtr<ID3D12Resource>> transfers;
        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.cmdList = list.Get();
        ctx.transferResources = &transfers;
        ctx.writeWatchJournal = &wwJournal;
        const UINT64 va = reinterpret_cast<UINT64>(wwMem);

        if (RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes).status !=
            UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::puts("FAIL: PHASE30 Part C initial sync failed");
            return 1;
        }
        GpuWrittenResourceTracker::Instance().MarkWritten(defBuf.Get(), 0ull, kBufBytes);

        // Dirty ONLY the neighbor allocation past kBufBytes on the shared OS page [0x1000..0x2000).
        // Neither virgin demand-zero page 0 (Bug #1A-9) nor shared tail page 1 (Bug #1A-8b)
        // may clobber GPU-written bytes.
        bytes[0x1800] = 0x55u;
        const auto rNeighbor = RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (rNeighbor.DidSync() ||
            !GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0ull, 0x1000ull) ||
            !GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x1000ull, 0x5C0ull)) {
            std::printf("FAIL: PHASE30 Part C neighbor dirty or demand-zero page clobbered GPU-written buffer "
                "(status=%u wr0=%u wr1=%u)\n",
                static_cast<unsigned>(rNeighbor.status),
                GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0ull, 0x1000ull) ? 1u : 0u,
                GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x1000ull, 0x5C0ull) ? 1u : 0u);
            return 1;
        }

        // Genuine CPU write INSIDE [0x1000..0x15C0) MUST detect hash change and upload!
        bytes[0x1004] = 0x77u;
        const auto rRealWrite = RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (rRealWrite.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::printf("FAIL: PHASE30 Part C genuine tail CPU write was missed (status=%u)\n",
                static_cast<unsigned>(rRealWrite.status));
            return 1;
        }
        static_cast<void>(list->Close());
    }

    // Part C2 (Bug #1A-8b slot 2): Unaligned start (+0x5B0) AND unaligned end (span=0x2008) where
    // penultimate buffer page p=1 ([0x1000..0x2000) -> VA [0x15B0..0x25B0)) straddles the shared
    // tail OS page 0x2000. Dirtying only the neighbor past titleEnd (0x2800) MUST NOT clobber
    // either p=1 (slot 2) or p=2 (slot 1)!
    {
        constexpr UINT64 kAllocBytes = 12288ull;
        constexpr UINT64 kStartOff = 0x5B0ull;
        constexpr UINT64 kBufBytes = 0x2008ull;
        void* wwMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kAllocBytes),
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        struct WwGuard2 { void* p; ~WwGuard2() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } wwGuard2{wwMem};
        if (!wwMem) return 1;
        auto* bytes = static_cast<uint8_t*>(wwMem);
        bytes[kStartOff + 0x1000] = 0xCCu;
        bytes[kStartOff + 0x2000] = 0xDDu;

        ComPtr<ID3D12Resource> defBuf;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (!makeBuf(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, defBuf) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
            return 2;
        }
        struct CleanC2 {
            ID3D12Resource* r;
            ~CleanC2()
            {
                ForgetUmaRefreshedBuffer(r);
                GpuWrittenResourceTracker::Instance().ForgetResource(r);
            }
        } cleanC2{defBuf.Get()};
        ForgetUmaRefreshedBuffer(defBuf.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());

        ScarlettWriteWatchJournal wwJournal(/*allowNativeFallback=*/true);
        std::vector<ComPtr<ID3D12Resource>> transfers;
        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.cmdList = list.Get();
        ctx.transferResources = &transfers;
        ctx.writeWatchJournal = &wwJournal;
        const UINT64 va = reinterpret_cast<UINT64>(wwMem) + kStartOff;

        if (RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes).status !=
            UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::puts("FAIL: PHASE30 Part C2 initial sync failed");
            return 1;
        }
        GpuWrittenResourceTracker::Instance().MarkWritten(defBuf.Get(), 0ull, kBufBytes);

        // Dirty ONLY the neighbor past titleEnd (kStartOff + kBufBytes = 0x25B8) inside OS page 0x2000.
        bytes[0x2800] = 0x99u;
        const auto rNeighbor = RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (rNeighbor.DidSync() ||
            !GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x1000ull, 0x1000ull) ||
            !GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x2000ull, 0x8ull)) {
            std::printf("FAIL: PHASE30 Part C2 unaligned-start penultimate tail page clobbered "
                "(status=%u wr1=%u wr2=%u)\n",
                static_cast<unsigned>(rNeighbor.status),
                GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x1000ull, 0x1000ull) ? 1u : 0u,
                GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x2000ull, 0x8ull) ? 1u : 0u);
            return 1;
        }

        // Genuine CPU write inside penultimate page p=1 MUST upload cleanly!
        bytes[kStartOff + 0x1004] = 0xEEu;
        const auto rReal = RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (rReal.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::printf("FAIL: PHASE30 Part C2 genuine penultimate page CPU write missed (status=%u)\n",
                static_cast<unsigned>(rReal.status));
            return 1;
        }
        static_cast<void>(list->Close());
    }

    // Part D (R15 UAV width clamping): Unbounded raw UAV descriptors (NumElements = 0x3FFFFFFF)
    // MUST clamp to nativeResourceWidth so < 64 MiB dedicated UAV buffers publish GPU-written
    // ranges cleanly, while >= 64 MiB shared pools are NOT blindly marked whole-buffer GPU-written.
    {
        constexpr UINT64 kSmallUavBytes = 5ull * 1024ull * 1024ull;
        constexpr UINT64 kLargePoolBytes = 64ull * 1024ull * 1024ull;
        ComPtr<ID3D12Resource> smallUav, largePool;
        if (!makeBuf(kSmallUavBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, smallUav) ||
            !makeBuf(kLargePoolBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, largePool)) {
            return 2;
        }
        const void* dummyListKey = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x3000D000ull));
        struct CleanD {
            ID3D12Resource* a;
            ID3D12Resource* b;
            const void* key;
            ~CleanD()
            {
                ForgetUmaListRefs(key);
                GpuWrittenResourceTracker::Instance().ForgetResource(a);
                GpuWrittenResourceTracker::Instance().ForgetResource(b);
            }
        } cleanD{smallUav.Get(), largePool.Get(), dummyListKey};
        GpuWrittenResourceTracker::Instance().ForgetResource(smallUav.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(largePool.Get());

        D3D12_UNORDERED_ACCESS_VIEW_DESC unboundedRaw{};
        unboundedRaw.Format = DXGI_FORMAT_R32_TYPELESS;
        unboundedRaw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        unboundedRaw.Buffer.FirstElement = 0ull;
        unboundedRaw.Buffer.NumElements = 0x3FFFFFFFu;
        unboundedRaw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;

        RecordListDeferredGpuUavWrite(device.Get(), dummyListKey, 30009ull, 1ull, smallUav.Get(), &unboundedRaw);
        RecordListDeferredGpuUavWrite(device.Get(), dummyListKey, 30009ull, 1ull, largePool.Get(), &unboundedRaw);
        const UmaSubmittedListKey keyD{dummyListKey, 30009ull};
        PublishDeferredGpuWritesForLists(device.Get(), std::span(&keyD, 1u));

        const bool smallMarked = GpuWrittenResourceTracker::Instance().IsRangeWritten(smallUav.Get(), 0ull, kSmallUavBytes);
        const bool largeMarked = GpuWrittenResourceTracker::Instance().IsRangeWritten(largePool.Get(), 0ull, kLargePoolBytes);
        if (!smallMarked || largeMarked) {
            std::printf("FAIL: PHASE30 Part D UAV width clamp mismatch (smallMarked=%u largeMarked=%u)\n",
                smallMarked ? 1u : 0u, largeMarked ? 1u : 0u);
            return 1;
        }
    }

    // Part E (R15 ListDeferredBucket generation parity):
    // Mixing cpuCopyMutationEpoch into ctx.listGeneration MUST NOT mismatch raw recordingGeneration
    // passed by RecordListDeferredGpuWriteRange / HasListDeferredGpuWriteOverlap, nor wipe earlier
    // deferred UMA refs or GPU writes on the same open command list. Also verify submitted-list
    // recordingGeneration filtering prevents stale Gen-1 writes from leaking into an empty Gen-2.
    {
        constexpr UINT64 kBufBytes = 4096ull;
        void* rawCpuA = VirtualAlloc(nullptr, static_cast<SIZE_T>(kBufBytes),
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        void* rawCpuB = VirtualAlloc(nullptr, static_cast<SIZE_T>(kBufBytes),
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        if (!rawCpuA || !rawCpuB) {
            if (rawCpuA) VirtualFree(rawCpuA, 0u, MEM_RELEASE);
            if (rawCpuB) VirtualFree(rawCpuB, 0u, MEM_RELEASE);
            return 2;
        }
        auto* wordsA = static_cast<uint32_t*>(rawCpuA);
        auto* wordsB = static_cast<uint32_t*>(rawCpuB);
        std::memset(rawCpuA, 0, static_cast<size_t>(kBufBytes));
        std::memset(rawCpuB, 0, static_cast<size_t>(kBufBytes));
        wordsA[0] = 0x13572468u;
        wordsB[0] = 0x24681357u;
        const UINT64 vaA = static_cast<UINT64>(reinterpret_cast<uintptr_t>(rawCpuA));
        const UINT64 vaB = static_cast<UINT64>(reinterpret_cast<uintptr_t>(rawCpuB));

        ComPtr<ID3D12Resource> bufA, bufB, uavBuf, rbE;
        ComPtr<ID3D12CommandAllocator> allocE;
        ComPtr<ID3D12GraphicsCommandList> listE;
        if (!makeBuf(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, bufA) ||
            !makeBuf(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, bufB) ||
            !makeBuf(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, uavBuf) ||
            !makeBuf(kBufBytes * 2ull, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, rbE) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(allocE.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, allocE.Get(), nullptr, IID_PPV_ARGS(listE.GetAddressOf())))) {
            VirtualFree(rawCpuA, 0u, MEM_RELEASE);
            VirtualFree(rawCpuB, 0u, MEM_RELEASE);
            return 2;
        }
        const void* keyE = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x3000E000ull));
        struct CleanE {
            ID3D12Resource* a;
            ID3D12Resource* b;
            ID3D12Resource* u;
            const void* key;
            void* memA;
            void* memB;
            ~CleanE()
            {
                ForgetUmaListRefs(key);
                ForgetUmaRefreshedBuffer(a);
                ForgetUmaRefreshedBuffer(b);
                GpuWrittenResourceTracker::Instance().ForgetResource(a);
                GpuWrittenResourceTracker::Instance().ForgetResource(b);
                GpuWrittenResourceTracker::Instance().ForgetResource(u);
                VirtualFree(memA, 0u, MEM_RELEASE);
                VirtualFree(memB, 0u, MEM_RELEASE);
            }
        } cleanE{bufA.Get(), bufB.Get(), uavBuf.Get(), keyE, rawCpuA, rawCpuB};
        GpuWrittenResourceTracker::Instance().ForgetResource(bufA.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(bufB.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(uavBuf.Get());

        constexpr UINT64 kRecGen1 = 1ull;
        constexpr UINT64 kIdentityE = 30010ull;
        UmaBufferRefreshContext ctxE{};
        ctxE.device = device.Get();
        ctxE.cmdList = listE.Get();
        ctxE.listKey = keyE;
        ctxE.listIdentity = kIdentityE;
        ctxE.listGeneration = (kRecGen1 * 0x9E3779B185EBCA87ull) ^ 0ull;
        ctxE.listRecordingGeneration = kRecGen1;
        ctxE.deferGpuCopyToPrologue = true;
        ctxE.deferSyncToSubmit = true;
        (void)RefreshUmaBufferRange(ctxE, bufA.Get(), vaA, kBufBytes, 0ull, kBufBytes);
        // Interleaved UAV write passes raw recordingGeneration (must NOT wipe bufA ref).
        RecordListDeferredGpuWriteRange(
            device.Get(), keyE, kIdentityE, kRecGen1, uavBuf.Get(), 0ull, 256ull);
        // Simulated mid-list CopyBufferRegion bumps cpuCopyMutationEpoch (must NOT wipe bufA ref or uavBuf write).
        ctxE.listGeneration = (kRecGen1 * 0x9E3779B185EBCA87ull) ^ 1ull;
        (void)RefreshUmaBufferRange(ctxE, bufB.Get(), vaB, kBufBytes, 0ull, kBufBytes);

        const bool overlapAfterSrv = HasListDeferredGpuWriteOverlap(
            keyE, kIdentityE, kRecGen1, uavBuf.Get(), 0ull, 64ull);
        if (!overlapAfterSrv) {
            std::puts("FAIL: PHASE30 Part E subsequent SRV ref wiped deferred GPU write overlap");
            return 1;
        }
        // Submitting with Gen-2 (empty list after Reset) must NOT leak Gen-1 gpuWrites or refs.
        const UmaSubmittedListKey staleGenKey{keyE, kIdentityE, 2ull};
        PublishDeferredGpuWritesForLists(device.Get(), std::span(&staleGenKey, 1u));
        if (GpuWrittenResourceTracker::Instance().IsRangeWritten(uavBuf.Get(), 0ull, 256ull)) {
            std::puts("FAIL: PHASE30 Part E stale Gen-1 GPU write leaked into Gen-2 submit");
            return 1;
        }

        const UmaSubmittedListKey gen1Key{keyE, kIdentityE, kRecGen1};
        UmaBufferPrologueUpload prologueE{};
        if (PrepareTestUmaPrologueForLists(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                std::span(&gen1Key, 1u), prologueE) != S_OK || !prologueE.list) {
            FinishUmaBufferPrologueUpload(prologueE, false);
            std::puts("FAIL: PHASE30 Part E prologue missing after interleaved UAV write and cpuCopyMutationEpoch");
            return 1;
        }
        listE->CopyBufferRegion(rbE.Get(), 0ull, bufA.Get(), 0ull, kBufBytes);
        listE->CopyBufferRegion(rbE.Get(), kBufBytes, bufB.Get(), 0ull, kBufBytes);
        if (FAILED(listE->Close())) {
            FinishUmaBufferPrologueUpload(prologueE, false);
            return 2;
        }
        ID3D12CommandList* execListsE[]{prologueE.list.Get(), listE.Get()};
        queue->ExecuteCommandLists(2u, execListsE);
        FinishUmaBufferPrologueUpload(prologueE, true);
        PublishDeferredGpuWritesForLists(device.Get(), std::span(&gen1Key, 1u));
        if (!waitQueue()) return 2;
        void* mappedE = nullptr;
        const D3D12_RANGE rdE{0u, static_cast<SIZE_T>(kBufBytes * 2ull)};
        if (FAILED(rbE->Map(0u, &rdE, &mappedE)) || !mappedE) return 2;
        const uint32_t gotA = static_cast<const uint32_t*>(mappedE)[0];
        const uint32_t gotB = static_cast<const uint32_t*>(mappedE)[kBufBytes / 4ull];
        const D3D12_RANGE noWrE{0u, 0u};
        rbE->Unmap(0u, &noWrE);
        const bool uavMarkedGen1 = GpuWrittenResourceTracker::Instance().IsRangeWritten(uavBuf.Get(), 0ull, 256ull);
        if (gotA != 0x13572468u || gotB != 0x24681357u || !uavMarkedGen1) {
            std::printf("FAIL: PHASE30 Part E mixed listGeneration preservation failed (gotA=0x%08X gotB=0x%08X uav=%u)\n",
                gotA, gotB, uavMarkedGen1 ? 1u : 0u);
            return 1;
        }
    }

    // Part F (R16 dom=2 interior-page content-hash guard + no >256 MiB StampGlobal storm):
    // Unaligned 32 KiB + 8 B (0x8008, 9 pages) MEM_WRITE_WATCH buffer (exact geometry of GTA6
    // cs=9053aec6 ped skinning buffers) seeded with GPU output 0xBEEFCAFE across interior pages
    // p=1..6 MUST NOT be clobbered by (1) >256 MiB InvalidateUmaBufferPoolRanges (must not bump
    // radix GlobalEpoch), (2) identical CPU rewrites on p=1..6 triggering kernel GetWriteWatch,
    // or (3) coarse MarkDirectStorageDirtyRange. A genuine CPU write on p=3 MUST upload 0xCAFE1234
    // and clear GpuWritten on p=3 while leaving p=1,2,4,5,6 intact at 0xBEEFCAFE.
    {
        constexpr UINT64 kAllocBytes = 40960ull;
        constexpr UINT64 kStartOff = 0x400ull;
        constexpr UINT64 kBufBytes = 0x8008ull; // 9 buffer pages (p=0..8); interior pages are p=1..6
        void* wwMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kAllocBytes),
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        struct WwGuardF { void* p; ~WwGuardF() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } wwGuardF{wwMem};
        if (!wwMem) return 1;
        auto* bytes = static_cast<uint8_t*>(wwMem);
        bytes[kStartOff + 0x0000] = 0x11u;
        // Leave p=1,2,4,5,6 all-zero in CPU RAM; put non-zero baseline 0x11223344 in p=3.
        const uint32_t kInitialP3 = 0x11223344u;
        std::memcpy(bytes + kStartOff + 0x3000, &kInitialP3, sizeof(kInitialP3));
        bytes[kStartOff + 0x8000] = 0x22u;

        ComPtr<ID3D12Resource> defBuf, upBuf, rbBuf;
        ComPtr<ID3D12CommandAllocator> allocF;
        ComPtr<ID3D12GraphicsCommandList> listF;
        if (!makeBuf(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, defBuf) ||
            !makeBuf(kBufBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upBuf) ||
            !makeBuf(kBufBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, rbBuf) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(allocF.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, allocF.Get(), nullptr, IID_PPV_ARGS(listF.GetAddressOf())))) {
            return 2;
        }
        struct CleanF {
            ID3D12Resource* r;
            ~CleanF()
            {
                ForgetUmaRefreshedBuffer(r);
                GpuWrittenResourceTracker::Instance().ForgetResource(r);
            }
        } cleanF{defBuf.Get()};
        ForgetUmaRefreshedBuffer(defBuf.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());

        constexpr uint32_t kGpuSentinel = 0xBEEFCAFEu;
        {
            void* upMap = nullptr;
            const D3D12_RANGE noRd{0u, 0u};
            if (FAILED(upBuf->Map(0u, &noRd, &upMap)) || !upMap) return 2;
            auto* upWords = static_cast<uint32_t*>(upMap);
            for (size_t i = 0u; i < static_cast<size_t>(kBufBytes / 4ull); ++i) {
                upWords[i] = kGpuSentinel;
            }
            upBuf->Unmap(0u, nullptr);
        }

        const auto readPageWords = [&](std::array<uint32_t, 7>& outWords) -> bool {
            if (FAILED(allocF->Reset()) || FAILED(listF->Reset(allocF.Get(), nullptr))) return false;
            listF->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, kBufBytes);
            if (FAILED(listF->Close())) return false;
            ID3D12CommandList* exec[]{listF.Get()};
            queue->ExecuteCommandLists(1u, exec);
            if (!waitQueue()) return false;
            void* rbMap = nullptr;
            const D3D12_RANGE rd{0u, static_cast<SIZE_T>(kBufBytes)};
            if (FAILED(rbBuf->Map(0u, &rd, &rbMap)) || !rbMap) return false;
            for (size_t p = 0u; p < 7u; ++p) {
                std::memcpy(&outWords[p], static_cast<const uint8_t*>(rbMap) + (p << 12u), sizeof(uint32_t));
            }
            const D3D12_RANGE noWr{0u, 0u};
            rbBuf->Unmap(0u, &noWr);
            return true;
        };

        ScarlettWriteWatchJournal wwJournal(/*allowNativeFallback=*/true);
        std::vector<ComPtr<ID3D12Resource>> transfers;
        UmaBufferRefreshContext ctxF{};
        ctxF.device = device.Get();
        ctxF.cmdList = listF.Get();
        ctxF.transferResources = &transfers;
        ctxF.writeWatchJournal = &wwJournal;
        const UINT64 va = reinterpret_cast<UINT64>(wwMem) + kStartOff;

        // 1. Initial sync seeds per-4KiB subPageHashes across all 9 pages (including zero interior pages).
        if (RefreshUmaBufferRange(ctxF, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes).status !=
            UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::puts("FAIL: PHASE30 Part F initial sync failed");
            return 1;
        }
        if (FAILED(listF->Close())) return 2;
        {
            ID3D12CommandList* exec[]{listF.Get()};
            queue->ExecuteCommandLists(1u, exec);
            if (!waitQueue()) return 2;
        }
        transfers.clear();

        // 2. Simulate GPU compute shader writing 0xBEEFCAFE across the entire buffer and marking GpuWritten.
        if (FAILED(allocF->Reset()) || FAILED(listF->Reset(allocF.Get(), nullptr))) return 2;
        listF->CopyBufferRegion(defBuf.Get(), 0ull, upBuf.Get(), 0ull, kBufBytes);
        if (FAILED(listF->Close())) return 2;
        {
            ID3D12CommandList* exec[]{listF.Get()};
            queue->ExecuteCommandLists(1u, exec);
            if (!waitQueue()) return 2;
        }
        GpuWrittenResourceTracker::Instance().MarkWritten(defBuf.Get(), 0ull, kBufBytes);

        // 3a. > 256 MiB range-bounded InvalidateUmaBufferPoolRanges MUST NOT bump radix GlobalEpoch.
        const uint64_t globalEpBefore = UmaPageEpochRadix::SharedInstance().GlobalEpoch();
        const std::pair<UINT64, UINT64> bigPoolRange{0x3000000000ull, 0x3020000000ull}; // 512 MiB
        InvalidateUmaBufferPoolRanges(&bigPoolRange, 1u);
        const uint64_t globalEpAfter = UmaPageEpochRadix::SharedInstance().GlobalEpoch();
        if (globalEpAfter != globalEpBefore) {
            std::printf("FAIL: PHASE30 Part F 512 MiB InvalidateUmaBufferPoolRanges bumped GlobalEpoch (%llu -> %llu)\n",
                static_cast<unsigned long long>(globalEpBefore),
                static_cast<unsigned long long>(globalEpAfter));
            return 1;
        }

        // 3b. Rewrite identical CPU bytes on interior pages p=1..6 (triggers real kernel GetWriteWatch
        //     dirty bits) + coarse MarkDirectStorageDirtyRange covering the buffer.
        for (size_t p = 1u; p <= 6u; ++p) {
            const uint32_t sameVal = (p == 3u) ? kInitialP3 : 0u;
            std::memcpy(bytes + kStartOff + (p << 12u), &sameVal, sizeof(sameVal));
        }
        MarkDirectStorageDirtyRange(va, kBufBytes);

        if (FAILED(allocF->Reset()) || FAILED(listF->Reset(allocF.Get(), nullptr))) return 2;
        const auto rSpurious = RefreshUmaBufferRange(ctxF, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (FAILED(listF->Close())) return 2;
        if (rSpurious.DidSync()) {
            ID3D12CommandList* exec[]{listF.Get()};
            queue->ExecuteCommandLists(1u, exec);
            static_cast<void>(waitQueue());
        }
        transfers.clear();
        std::array<uint32_t, 7> wordsAfterSpurious{};
        if (!readPageWords(wordsAfterSpurious)) return 2;
        bool spuriousOk = !rSpurious.DidSync();
        for (size_t p = 1u; p <= 6u; ++p) {
            if (wordsAfterSpurious[p] != kGpuSentinel ||
                !GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), UINT64{p} << 12u, 4096ull)) {
                spuriousOk = false;
            }
        }
        if (!spuriousOk) {
            std::printf("FAIL: PHASE30 Part F spurious interior WriteWatch/DS dirty clobbered GPU output "
                "(status=%u p1=0x%08X p3=0x%08X p6=0x%08X)\n",
                static_cast<unsigned>(rSpurious.status),
                wordsAfterSpurious[1], wordsAfterSpurious[3], wordsAfterSpurious[6]);
            return 1;
        }

        // 4. Genuine CPU write (0xCAFE1234) on interior page p=3 MUST upload to GPU and reclaim GpuWritten
        //    on p=3 ONLY, leaving p=1,2,4,5,6 untouched at 0xBEEFCAFE and still GpuWritten.
        constexpr uint32_t kCpuReclaim = 0xCAFE1234u;
        std::memcpy(bytes + kStartOff + 0x3000, &kCpuReclaim, sizeof(kCpuReclaim));
        if (FAILED(allocF->Reset()) || FAILED(listF->Reset(allocF.Get(), nullptr))) return 2;
        const auto rReal = RefreshUmaBufferRange(ctxF, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (FAILED(listF->Close())) return 2;
        {
            ID3D12CommandList* exec[]{listF.Get()};
            queue->ExecuteCommandLists(1u, exec);
            if (!waitQueue()) return 2;
        }
        transfers.clear();
        std::array<uint32_t, 7> wordsAfterReal{};
        if (!readPageWords(wordsAfterReal)) return 2;
        bool realOk = (rReal.status == UmaBufferRefreshStatus::SyncedDefaultHeap) &&
            (wordsAfterReal[3] == kCpuReclaim) &&
            !GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x3000ull, 4096ull);
        for (size_t p = 1u; p <= 6u; ++p) {
            if (p == 3u) continue;
            if (wordsAfterReal[p] != kGpuSentinel ||
                !GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), UINT64{p} << 12u, 4096ull)) {
                realOk = false;
            }
        }
        if (!realOk) {
            std::printf("FAIL: PHASE30 Part F genuine interior CPU write failed "
                "(status=%u p1=0x%08X p3=0x%08X p6=0x%08X wr3=%u)\n",
                static_cast<unsigned>(rReal.status),
                wordsAfterReal[1], wordsAfterReal[3], wordsAfterReal[6],
                GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x3000ull, 4096ull) ? 1u : 0u);
            return 1;
        }
    }

    // Part G (R16 direct-bindless evicted buffer SRV revival):
    // When a direct-bindless buffer SRV is evicted via ForgetMirroredResource(slab, true, false)
    // (simulating UmaBufferSlabPool dynamic slab detach), SyncPlacedMirroredHeaps(..., false)
    // MUST revive it directly into kSlotStateNative without requiring any dynamic root-table copy
    // and independently of texture-only allowDeferredUmaTex=false, then drain its hint bit cleanly.
    {
        using Bridge = pc_compat::ScarlettDescriptorBridge;
        constexpr UINT kNumSlots = 512u;
        constexpr UINT kSlotDirect = 180u;
        constexpr UINT64 kBufBytes = 4096ull;
        constexpr UINT kMirrorStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
        const SIZE_T mirrorBytes = SIZE_T{kNumSlots} * kMirrorStride;
        void* rawMirror = VirtualAlloc(nullptr, mirrorBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        struct MirrorGuardG { void* p; ~MirrorGuardG() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } mgG{rawMirror};
        if (!rawMirror) return 2;
        auto* const tokens = static_cast<Bridge::CpuMirrorToken*>(rawMirror);
        const SIZE_T visBase = reinterpret_cast<SIZE_T>(tokens);

        ComPtr<ID3D12Resource> slab1, slab2;
        if (!makeBuf(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, slab1) ||
            !makeBuf(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, slab2)) {
            return 2;
        }
        struct EvictDecoderG {
            ID3D12Resource* activeBuf = nullptr;
        } decoderG{slab1.Get()};

        Bridge bridge(device.Get());
        bridge.SetCpuCopyMirrorEnabled(true);
        bridge.SetPendingRawMaterializeCallback(
            [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
               Bridge::PendingRawMaterializeResult& out) noexcept {
                auto& d = *static_cast<EvictDecoderG*>(context);
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                if (req.isUav || !d.activeBuf || req.viewLen < sizeof(srv)) return false;
                std::memcpy(&srv, req.viewBytes, sizeof(srv));
                if (srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return false;
                out.ok = true;
                out.isUav = false;
                out.resource = d.activeBuf;
                out.resourceIsNativeUnwrapped = true;
                out.srvDesc = srv;
                return true;
            }, &decoderG);

        Bridge::HeapOptions visOpts{};
        visOpts.xboxCpu = {visBase, kMirrorStride};
        visOpts.xboxGpu = {visBase, kMirrorStride};
        visOpts.mirrorXboxCpu = true;
        D3D12_DESCRIPTOR_HEAP_DESC visHd{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kNumSlots,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        std::unique_ptr<Bridge::Heap> visHeap;
        if (FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap ||
            kSlotDirect >= visHeap->DirectVisibleCount()) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part G CreateHeap failed");
            return 1;
        }
        ID3D12DescriptorHeap* const visibleNative = visHeap->NativeVisibleHeap();

        D3D12_RESOURCE_DESC dummyResDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kBufBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv{};
        rawSrv.Format = DXGI_FORMAT_R32_TYPELESS;
        rawSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        rawSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        rawSrv.Buffer.FirstElement = 0ull;
        rawSrv.Buffer.NumElements = static_cast<UINT>(kBufBytes / 4ull);
        rawSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

        Bridge::CpuMirrorToken looseTok{};
        if (FAILED(bridge.StagePendingRawWrite(
                reinterpret_cast<SIZE_T>(&looseTok), false,
                &dummyResDesc, static_cast<uint8_t>(sizeof(dummyResDesc)),
                &rawSrv, static_cast<uint8_t>(sizeof(rawSrv)))) ||
            !Bridge::IsPendingRawToken(looseTok)) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part G StagePendingRawWrite failed");
            return 1;
        }
        std::memcpy(&tokens[kSlotDirect], &looseTok, sizeof(looseTok));
        (void)bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kNumSlots, /*allowDeferredUmaTex=*/false);
        Bridge::DirectSlotInspection info{};
        if (!bridge.InspectDirectVisibleSlot(visibleNative, kSlotDirect, info) ||
            info.slotState != Bridge::DirectSlotInspection::kSlotStateNative ||
            info.resource.Get() != slab1.Get()) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part G initial direct-bindless sync failed (state=%u res=%p)\n",
                static_cast<unsigned>(info.slotState), static_cast<void*>(info.resource.Get()));
            return 1;
        }

        // Simulate dynamic slab detach -> ForgetMirroredResource(slab1, true, false) stamps
        // ComputeEvictedTokenSig + NULL slot + SetEvictedDirectBufSlotHint(kSlotDirect).
        decoderG.activeBuf = slab2.Get();
        bridge.ForgetMirroredResource(slab1.Get(), /*allowComDeref=*/true, /*enqueueRebind=*/false);
        if (!bridge.InspectDirectVisibleSlot(visibleNative, kSlotDirect, info) ||
            info.slotState != Bridge::DirectSlotInspection::kSlotStateUninitialized ||
            info.resource != nullptr) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part G eviction did not clear direct slot (state=%u res=%p)\n",
                static_cast<unsigned>(info.slotState), static_cast<void*>(info.resource.Get()));
            return 1;
        }

        // SyncPlacedMirroredHeaps with allowDeferredUmaTex=false MUST revive the evicted
        // direct-bindless buffer slot to slab2 with zero root-table copy, and steady-state
        // subsequent sync MUST return 0 (hint bit cleared, zero livelock).
        const UINT revived = bridge.SyncPlacedMirroredHeaps(
            nullptr, nullptr, kNumSlots, /*allowDeferredUmaTex=*/false);
        const bool inspectedAfter = bridge.InspectDirectVisibleSlot(visibleNative, kSlotDirect, info);
        const UINT steady = bridge.SyncPlacedMirroredHeaps(
            nullptr, nullptr, kNumSlots, /*allowDeferredUmaTex=*/false);
        bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
        if (revived == 0u || !inspectedAfter ||
            info.slotState != Bridge::DirectSlotInspection::kSlotStateNative ||
            info.resource.Get() != slab2.Get() || steady != 0u) {
            std::printf("FAIL: PHASE30 Part G direct-bindless revival failed "
                "(revived=%u steady=%u state=%u res=%p exp=%p)\n",
                revived, steady, static_cast<unsigned>(info.slotState),
                static_cast<void*>(info.resource.Get()), static_cast<void*>(slab2.Get()));
            return 1;
        }
    }

    // Part H (R17 UmaRootBufferPool backward MEM_MAPPED + 4 KiB RO-guard split walk):
    // When descending root-SRV resolves start inside a 4 KiB PAGE_READONLY protection split
    // within a multi-view scatter-mapped MEM_MAPPED island (distinct AllocationBases per 64 KiB
    // view, bounded by MEM_RESERVE holes), UmaRootBufferPool MUST walk both backward and forward
    // across all contiguous 64 KiB views and map the entire 256 KiB island in ONE single L1 buffer
    // (misses == 1, activeBuffers == 1, boundsRecoveries == 0).
    {
        using VirtualAlloc2Fn = PVOID(WINAPI*)(
            HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
        using MapViewOfFile3Fn = PVOID(WINAPI*)(
            HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
        const HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
        const auto fnVirtualAlloc2 = kb
            ? reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kb, "VirtualAlloc2"))
            : nullptr;
        const auto fnMapViewOfFile3 = kb
            ? reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kb, "MapViewOfFile3"))
            : nullptr;
        if (fnVirtualAlloc2 && fnMapViewOfFile3) {
            constexpr SIZE_T kViewBytes = 65536u;
            constexpr SIZE_T kTotalViews = 6u; // [0]=hole, [1..4]=mapped 256 KiB island, [5]=hole
            constexpr SIZE_T kTotalBytes = kTotalViews * kViewBytes;
            HANDLE sec = CreateFileMappingW(
                INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u,
                static_cast<DWORD>(4u * kViewBytes), nullptr);
            struct SecGuardH { HANDLE h = nullptr; ~SecGuardH() { if (h) CloseHandle(h); } } secGuard{sec};
            if (!sec) return 2;

            MEM_ADDRESS_REQUIREMENTS addrReq{};
            addrReq.Alignment = 1ull * 1024ull * 1024ull;
            MEM_EXTENDED_PARAMETER extParam{};
            extParam.Type = MemExtendedParameterAddressRequirements;
            extParam.Pointer = &addrReq;
            auto* const basePtr = static_cast<uint8_t*>(fnVirtualAlloc2(
                GetCurrentProcess(), nullptr, kTotalBytes,
                MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, &extParam, 1u));
            if (!basePtr) return 2;
            struct IslandGuardH {
                uint8_t* base = nullptr;
                bool mapped[kTotalViews]{};
                SIZE_T splitCount = 0u;
                ~IslandGuardH() {
                    if (!base) return;
                    for (SIZE_T i = 0u; i < splitCount; ++i) {
                        if (mapped[i]) UnmapViewOfFile(base + i * kViewBytes);
                        else VirtualFree(base + i * kViewBytes, 0u, MEM_RELEASE);
                    }
                    if (splitCount < kTotalViews) {
                        if (mapped[splitCount]) UnmapViewOfFile(base + splitCount * kViewBytes);
                        else VirtualFree(base + splitCount * kViewBytes, 0u, MEM_RELEASE);
                    }
                }
            } islandGuard{basePtr};

            for (SIZE_T i = 0u; i + 1u < kTotalViews; ++i) {
                if (!VirtualFree(basePtr + i * kViewBytes, kViewBytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
                    return 2;
                }
                islandGuard.splitCount = i + 1u;
            }
            for (SIZE_T i = 1u; i <= 4u; ++i) {
                void* v = fnMapViewOfFile3(
                    sec, GetCurrentProcess(), basePtr + i * kViewBytes,
                    static_cast<ULONG64>((i - 1u) * kViewBytes), kViewBytes,
                    MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0u);
                if (v != basePtr + i * kViewBytes) return 2;
                islandGuard.mapped[i] = true;
            }
            std::memset(basePtr + 1u * kViewBytes, 0x5A, 4u * kViewBytes);
            DWORD oldProt = 0u;
            if (!VirtualProtect(basePtr + 0x3D000u, 4096u, PAGE_READONLY, &oldProt)) {
                return 2;
            }

            pc_compat::scarlett_compute::UmaRootBufferPool pool(
                1ull * 1024ull * 1024ull, 64ull * 1024ull * 1024ull);
            const UINT64 baseVa = reinterpret_cast<UINT64>(basePtr);
            pc_compat::scarlett_compute::ResolvedRootGpuVa r1{}, r2{}, r3{}, r4{};
            const bool ok1 = pool.Resolve(device.Get(), baseVa + 0x3D450ull, D3D12_ROOT_PARAMETER_TYPE_SRV, r1);
            const bool ok2 = pool.Resolve(device.Get(), baseVa + 0x260E0ull, D3D12_ROOT_PARAMETER_TYPE_SRV, r2);
            const bool ok3 = pool.Resolve(device.Get(), baseVa + 0x10000ull, D3D12_ROOT_PARAMETER_TYPE_SRV, r3);
            const bool ok4 = pool.Resolve(device.Get(), baseVa + 0x4E000ull, D3D12_ROOT_PARAMETER_TYPE_SRV, r4);
            const auto stats = pool.GetStats();
            const UINT64 rem3 = r3.remainingBytes;
            const UINT64 rem4 = r4.remainingBytes;
            const bool sameRes = ok1 && ok2 && ok3 && ok4 &&
                r1.resource && r1.resource.Get() == r2.resource.Get() &&
                r1.resource.Get() == r3.resource.Get() && r1.resource.Get() == r4.resource.Get();
            const bool exactSpan = sameRes &&
                rem3 == 4ull * kViewBytes &&
                rem4 == 0x2000ull &&
                (r1.gpuVirtualAddress - r3.gpuVirtualAddress) == 0x2D450ull &&
                (r2.gpuVirtualAddress - r3.gpuVirtualAddress) == 0x160E0ull;
            VirtualProtect(basePtr + 0x3D000u, 4096u, PAGE_READWRITE, &oldProt);
            r1 = {};
            r2 = {};
            r3 = {};
            r4 = {};
            // Exercise SweepIdleUmaRootPoolsToBudget on a registered 1 MiB runtime pool cleanly.
            (void)pc_compat::scarlett_compute::SweepIdleUmaRootPoolsToBudget(true);
            if (!exactSpan || stats.misses != 1ull || stats.activeBuffers != 1ull || stats.boundsRecoveries != 0ull) {
                std::printf("FAIL: PHASE30 Part H backward MEM_MAPPED/RO-split walk fragmented "
                    "(ok=%u%u%u%u same=%u rem3=0x%llX rem4=0x%llX misses=%llu active=%llu bounds=%llu)\n",
                    ok1 ? 1u : 0u, ok2 ? 1u : 0u, ok3 ? 1u : 0u, ok4 ? 1u : 0u, sameRes ? 1u : 0u,
                    static_cast<unsigned long long>(rem3),
                    static_cast<unsigned long long>(rem4),
                    static_cast<unsigned long long>(stats.misses),
                    static_cast<unsigned long long>(stats.activeBuffers),
                    static_cast<unsigned long long>(stats.boundsRecoveries));
                return 1;
            }
        }
    }

    // Part I (R18+R19 UmaRootBufferPool uavNeedsSplitOfSrv disjoint suffix, firstSrvCpuVa clamp,
    // and real-GPU RefreshCpuUpdatedSrvRange dstBaseOff coherency):
    // When a pure-SRV resolve at +0x10000 walks backward to cover [+0x00000, +0x40000), a
    // subsequent UAV resolve at +0x08000 (< +0x10000) MUST:
    //   1) receive a disjoint ID3D12Resource* clamped to [+0x08000, +0x10000) (not swallowing +0x10000);
    //   2) preserve the disjoint pure-SRV suffix [+0x10000, +0x40000) reusing the original SRV resource;
    //   3) refresh CPU writes into suffixEntry at its exact GPU dstBaseOff (+0x10000) without
    //      clobbering prefixEntry at resource offset 0 (verified via real GPU CopyBufferRegion readback!);
    //   4) keep activeBytes exact across Clear().
    {
        constexpr SIZE_T kTileBytes = 256u * 1024u;
        constexpr SIZE_T kAllocBytes = 2u * kTileBytes;
        void* rawMem = VirtualAlloc(nullptr, kAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        struct MemGuardI { void* p; ~MemGuardI() { if (p) VirtualFree(p, 0u, MEM_RELEASE); } } mgI{rawMem};
        if (!rawMem) return 2;
        std::memset(rawMem, 0x3C, kAllocBytes);
        const UINT64 baseVa = (reinterpret_cast<UINT64>(rawMem) + (kTileBytes - 1ull)) & ~(kTileBytes - 1ull);
        auto* const baseBytes = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(baseVa));
        constexpr uint32_t kPrefixSentinel = 0x11223344u;
        constexpr uint32_t kSuffixInit = 0x55667788u;
        constexpr uint32_t kSuffixUpdated = 0xCAFEBABEu;
        std::memcpy(baseBytes + 0x00000u, &kPrefixSentinel, sizeof(kPrefixSentinel));
        std::memcpy(baseBytes + 0x10000u, &kSuffixInit, sizeof(kSuffixInit));

        pc_compat::scarlett_compute::UmaRootBufferPool pool(
            kTileBytes, 4ull * 1024ull * 1024ull);
        pc_compat::scarlett_compute::ResolvedRootGpuVa srv1{}, uav1{}, srv2{}, srvPre{};
        const bool okSrv1 = pool.Resolve(device.Get(), baseVa + 0x10000ull, D3D12_ROOT_PARAMETER_TYPE_SRV, srv1);
        const auto statsAfterSrv = pool.GetStats();
        const bool okUav1 = pool.Resolve(device.Get(), baseVa + 0x08000ull, D3D12_ROOT_PARAMETER_TYPE_UAV, uav1);
        // Mutate suffix CPU memory AFTER split and resolve suffixEntry -> RefreshCpuUpdatedSrvRange
        // MUST upload kSuffixUpdated to resource offset +0x10000 (NOT offset 0!).
        std::memcpy(baseBytes + 0x10000u, &kSuffixUpdated, sizeof(kSuffixUpdated));
        MarkDirectStorageDirtyRange(baseVa + 0x10000ull, 4096ull);
        const bool okSrv2 = pool.Resolve(device.Get(), baseVa + 0x10000ull, D3D12_ROOT_PARAMETER_TYPE_SRV, srv2);
        const bool okPre = pool.Resolve(device.Get(), baseVa + 0x02000ull, D3D12_ROOT_PARAMETER_TYPE_SRV, srvPre);
        const auto statsAfterSplit = pool.GetStats();

        const bool disjointOk = okSrv1 && okUav1 && okSrv2 && okPre &&
            srv1.resource && uav1.resource && srv2.resource && srvPre.resource &&
            uav1.resource.Get() != srv1.resource.Get() &&
            srv2.resource.Get() == srv1.resource.Get() &&
            srvPre.resource.Get() == srv1.resource.Get() &&
            uav1.remainingBytes == 0x8000ull &&
            srv2.gpuVirtualAddress == srv1.gpuVirtualAddress &&
            srv2.remainingBytes == srv1.remainingBytes &&
            statsAfterSplit.activeBuffers == 3ull &&
            statsAfterSplit.activeBytes == (statsAfterSrv.activeBytes + uav1.desc.Width);
        if (!disjointOk) {
            std::printf("FAIL: PHASE30 Part I uavNeedsSplitOfSrv suffix preservation failed "
                "(ok=%u%u%u%u uav!=srv:%u srv2==srv1:%u uavRem=0x%llX srv2Rem=0x%llX srv1Rem=0x%llX "
                "bufs=%llu bytes=%llu expBytes=%llu)\n",
                okSrv1 ? 1u : 0u, okUav1 ? 1u : 0u, okSrv2 ? 1u : 0u, okPre ? 1u : 0u,
                (uav1.resource.Get() != srv1.resource.Get()) ? 1u : 0u,
                (srv2.resource.Get() == srv1.resource.Get()) ? 1u : 0u,
                static_cast<unsigned long long>(uav1.remainingBytes),
                static_cast<unsigned long long>(srv2.remainingBytes),
                static_cast<unsigned long long>(srv1.remainingBytes),
                static_cast<unsigned long long>(statsAfterSplit.activeBuffers),
                static_cast<unsigned long long>(statsAfterSplit.activeBytes),
                static_cast<unsigned long long>(statsAfterSrv.activeBytes + uav1.desc.Width));
            return 1;
        }
        // Real-GPU readback oracle: verify prefix offset 0 is STILL kPrefixSentinel (not clobbered!)
        // and suffix offset +0x10000 received kSuffixUpdated!
        ComPtr<ID3D12Resource> rbI;
        ComPtr<ID3D12CommandAllocator> allocI;
        ComPtr<ID3D12GraphicsCommandList> listI;
        if (!makeBuf(64ull, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, rbI) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(allocI.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, allocI.Get(), nullptr, IID_PPV_ARGS(listI.GetAddressOf())))) {
            return 2;
        }
        const UINT64 sufDstOff = srv2.gpuVirtualAddress - srv1.resource->GetGPUVirtualAddress();
        listI->CopyBufferRegion(rbI.Get(), 0ull, srv1.resource.Get(), 0ull, sizeof(uint32_t));
        listI->CopyBufferRegion(rbI.Get(), 16ull, srv1.resource.Get(), sufDstOff, sizeof(uint32_t));
        if (FAILED(listI->Close())) return 2;
        {
            ID3D12CommandList* exec[]{listI.Get()};
            queue->ExecuteCommandLists(1u, exec);
            if (!waitQueue()) return 2;
        }
        void* rbMappedI = nullptr;
        const D3D12_RANGE rdI{0u, 32u};
        const D3D12_RANGE wrNoneI{0u, 0u};
        if (FAILED(rbI->Map(0u, &rdI, &rbMappedI)) || !rbMappedI) return 2;
        uint32_t gotPrefix = 0u, gotSuffix = 0u;
        std::memcpy(&gotPrefix, static_cast<const uint8_t*>(rbMappedI) + 0u, sizeof(gotPrefix));
        std::memcpy(&gotSuffix, static_cast<const uint8_t*>(rbMappedI) + 16u, sizeof(gotSuffix));
        rbI->Unmap(0u, &wrNoneI);
        if (gotPrefix != kPrefixSentinel || gotSuffix != kSuffixUpdated) {
            std::printf("FAIL: PHASE30 Part I suffix RefreshCpuUpdatedSrvRange dstBaseOff mismatch "
                "(prefix=0x%08X exp=0x%08X suffix=0x%08X exp=0x%08X sufDstOff=0x%llX)\n",
                gotPrefix, kPrefixSentinel, gotSuffix, kSuffixUpdated,
                static_cast<unsigned long long>(sufDstOff));
            return 1;
        }
        srv1 = {};
        uav1 = {};
        srv2 = {};
        srvPre = {};
        pool.Clear();
        if (pool.GetStats().activeBytes != 0ull) {
            std::puts("FAIL: PHASE30 Part I pool.Clear() left nonzero activeBytes");
            return 1;
        }
    }

    // Part J (R20 #341/#344): Command-list retention release regression oracle.
    //   J3) Closed list holding transferResources + computeRecording.retainedObjects_
    //       (even with zero dynamicTableLeases) MUST release both on allocator Reset()
    //       via SwapAndReleaseClosedListLeases BEFORE list->Reset().
    //   J1) Compute-only list (dirty=kDirtyCompute, no kDirtyTransfers) MUST release
    //       transferResources on list->Reset().
    //   J2) Pure-graphics list (dirty=kDirtyGraphicsRec|kDirtyDrawOrIndirect, no kDirtyCompute,
    //       null ActiveTitlePso/ActiveTitleRoot) MUST release computeRecording.retainedObjects_
    //       on list->Reset().
    {
        using namespace pc_compat::d3d12_internal;
        using namespace pc_compat::d3d12_internal::cmdlist_core_detail;
        ComPtr<ID3D12Resource> resA, resB, resC1, resC2;
        ComPtr<ID3D12CommandAllocator> nativeAllocJ, wrappedAllocJ;
        ComPtr<ID3D12GraphicsCommandList> nativeListJ;
        if (!makeBuf(256ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, resA) ||
            !makeBuf(256ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, resB) ||
            !makeBuf(256ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, resC1) ||
            !makeBuf(256ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, resC2) ||
            FAILED(device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(nativeAllocJ.GetAddressOf()))) ||
            FAILED(pc_compat::ScarlettCommandAllocator::Wrap(
                nativeAllocJ.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(wrappedAllocJ.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(
                0u, D3D12_COMMAND_LIST_TYPE_DIRECT, nativeAllocJ.Get(), nullptr,
                IID_PPV_ARGS(nativeListJ.GetAddressOf())))) {
            return 2;
        }
        std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> scListJ(
            new (std::nothrow) ScarlettCommandList(
                std::move(nativeListJ), wrappedAllocJ.Get(), false, nullptr),
            &ScarlettCommandList::Release);
        if (!scListJ ||
            !scListJ->stream.Initialize(GetScarlettCommandListVTable(true, true, false), 64u)) {
            return 2;
        }
        auto* const listVtbl = reinterpret_cast<ID3D12GraphicsCommandList*>(scListJ.get());

        // J3: Allocator reset reclaims transferResources + computeRecording.retainedObjects_ on closed list.
        scListJ->transferResources.push_back(resC1);
        if (!scListJ->computeRecording.RetainExternalObject(resC2.Get())) {
            return 2;
        }
        if (pc_compat::pool_core::IsComExclusivelyOwned(resC1.Get()) ||
            pc_compat::pool_core::IsComExclusivelyOwned(resC2.Get())) {
            std::puts("FAIL: PHASE30 Part J3 resources were not retained before Close");
            return 1;
        }
        if (FAILED(ScarlettCommandList::Close(scListJ.get())) ||
            FAILED(wrappedAllocJ->Reset())) {
            std::puts("FAIL: PHASE30 Part J3 Close or wrapped allocator Reset failed");
            return 1;
        }
        if (!scListJ->transferResources.empty() ||
            scListJ->computeRecording.HasRetainedObjects() ||
            !pc_compat::pool_core::IsComExclusivelyOwned(resC1.Get()) ||
            !pc_compat::pool_core::IsComExclusivelyOwned(resC2.Get())) {
            std::printf("FAIL: PHASE30 Part J3 allocator Reset did not release closed-list retained objects "
                "(transfers=%zu hasComp=%u exclC1=%u exclC2=%u)\n",
                scListJ->transferResources.size(),
                scListJ->computeRecording.HasRetainedObjects() ? 1u : 0u,
                pc_compat::pool_core::IsComExclusivelyOwned(resC1.Get()) ? 1u : 0u,
                pc_compat::pool_core::IsComExclusivelyOwned(resC2.Get()) ? 1u : 0u);
            return 1;
        }

        // J1: Compute-only dirty mask (kDirtyCompute without kDirtyTransfers) clears transferResources on Reset().
        if (FAILED(listVtbl->Reset(nativeAllocJ.Get(), nullptr))) {
            std::puts("FAIL: PHASE30 Part J1 initial Reset failed");
            return 1;
        }
        MarkListDirty(scListJ.get(), kDirtyCompute);
        scListJ->transferResources.push_back(resA);
        if (pc_compat::pool_core::IsComExclusivelyOwned(resA.Get())) {
            std::puts("FAIL: PHASE30 Part J1 resA was not retained");
            return 1;
        }
        if (FAILED(ScarlettCommandList::Close(scListJ.get())) ||
            FAILED(listVtbl->Reset(nativeAllocJ.Get(), nullptr))) {
            std::puts("FAIL: PHASE30 Part J1 Close/Reset failed");
            return 1;
        }
        if (!scListJ->transferResources.empty() ||
            !pc_compat::pool_core::IsComExclusivelyOwned(resA.Get())) {
            std::printf("FAIL: PHASE30 Part J1 compute-only Reset leaked transferResources "
                "(transfers=%zu exclA=%u)\n",
                scListJ->transferResources.size(),
                pc_compat::pool_core::IsComExclusivelyOwned(resA.Get()) ? 1u : 0u);
            return 1;
        }

        // J2: Pure-graphics dirty mask (no kDirtyCompute, null ActiveTitlePso/ActiveTitleRoot)
        // clears computeRecording.retainedObjects_ on Reset().
        MarkListDirty(scListJ.get(), kDirtyGraphicsRec | kDirtyDrawOrIndirect);
        if (!scListJ->computeRecording.RetainExternalObject(resB.Get())) {
            return 2;
        }
        if (pc_compat::pool_core::IsComExclusivelyOwned(resB.Get()) ||
            scListJ->computeRecording.ActiveTitlePso() != nullptr ||
            scListJ->computeRecording.ActiveTitleRoot() != nullptr) {
            std::puts("FAIL: PHASE30 Part J2 preconditions failed");
            return 1;
        }
        if (FAILED(ScarlettCommandList::Close(scListJ.get())) ||
            FAILED(listVtbl->Reset(nativeAllocJ.Get(), nullptr))) {
            std::puts("FAIL: PHASE30 Part J2 Close/Reset failed");
            return 1;
        }
        if (scListJ->computeRecording.HasRetainedObjects() ||
            !pc_compat::pool_core::IsComExclusivelyOwned(resB.Get())) {
            std::printf("FAIL: PHASE30 Part J2 pure-graphics Reset leaked computeRecording.retainedObjects_ "
                "(hasComp=%u exclB=%u)\n",
                scListJ->computeRecording.HasRetainedObjects() ? 1u : 0u,
                pc_compat::pool_core::IsComExclusivelyOwned(resB.Get()) ? 1u : 0u);
            return 1;
        }
        (void)ScarlettCommandList::Close(scListJ.get());
    }

    std::puts("PASS: PHASE30 R15..R20 UMA coherency, dom=2 subPageHashes, direct-bindless revival, backward MEM_MAPPED walk, UAV-SRV split suffix GPU readback, and cmdlist Reset/allocator retention release verified");
    return 0;
}

static int TestPhase28DirectBindlessMidClMaterialization()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using pc_compat::GpuWrittenResourceTracker;
    using pc_compat::ScarlettResource;
    using pc_compat::ScarlettResourceLazySpec;
    using pc_compat::ScarlettResourceMaterialization;
    using pc_compat::translated_detail::CreateDefaultBuffer;
    using pc_compat::translated_detail::MakeTransitionBarrier;

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return 2;

    constexpr UINT kNumSlots = 512u;
    constexpr UINT kSlotLazyA = 150u;
    constexpr UINT kSlotRebindB = 152u;
    constexpr UINT64 kCompactBytes = 256ull * 1024ull;
    constexpr UINT64 kTitleVaA = 0x814A205660ull;
    constexpr UINT64 kTitleVaB = 0x814A405660ull;
    constexpr UINT32 kMagic0 = 0xCAFE1234u;
    constexpr UINT32 kMagic1 = 0xBEEF5678u;

    auto freeMemory = [](void* p) noexcept { if (p) VirtualFree(p, 0u, MEM_RELEASE); };
    const UINT nativeInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    constexpr UINT kMirrorStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
    const SIZE_T mirrorBytes = SIZE_T{kNumSlots} * kMirrorStride;
    std::unique_ptr<void, decltype(freeMemory)> memory(
        VirtualAlloc(nullptr, mirrorBytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE),
        freeMemory);
    if (!memory) return 2;
    auto* const tokens = static_cast<Bridge::CpuMirrorToken*>(memory.get());
    const SIZE_T visBase = reinterpret_cast<SIZE_T>(tokens);

    ComPtr<ID3D12Resource> zeroFallbackBuf;
    ComPtr<ID3D12Resource> nativeBufB;
    ComPtr<ID3D12Resource> outBuf;
    ComPtr<ID3D12Resource> readbackBuf;
    if (FAILED(CreateDefaultBuffer(device.Get(), kCompactBytes, false, zeroFallbackBuf)) ||
        FAILED(CreateDefaultBuffer(device.Get(), kCompactBytes, true, nativeBufB)) ||
        FAILED(CreateDefaultBuffer(device.Get(), 256ull, true, outBuf))) {
        return 2;
    }
    {
        const D3D12_HEAP_PROPERTIES rbProps{
            D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC rbDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 256ull, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        if (FAILED(device->CreateCommittedResource(
                &rbProps, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(&readbackBuf)))) {
            return 2;
        }
    }

    struct Phase28Decoder {
        ID3D12Resource* fallbackBuf = nullptr;
        ID3D12Resource* liveBuf = nullptr;
        ID3D12Resource* uavBuf = nullptr;
        UINT64 titleVa = 0ull;
    } decoder{zeroFallbackBuf.Get(), nullptr, nullptr, kTitleVaB};

    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetPendingRawMaterializeCallback(
        [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
           Bridge::PendingRawMaterializeResult& out) noexcept {
            auto& d = *static_cast<Phase28Decoder*>(context);
            if (req.isUav) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                if (!d.uavBuf || req.viewLen < sizeof(uav)) return false;
                std::memcpy(&uav, req.viewBytes, sizeof(uav));
                if (uav.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) return false;
                out.ok = true;
                out.isUav = true;
                out.resource = d.uavBuf;
                out.resourceIsNativeUnwrapped = true;
                out.uavDesc = uav;
                return true;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            if (req.viewLen < sizeof(srv)) return false;
            std::memcpy(&srv, req.viewBytes, sizeof(srv));
            if (srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return false;
            out.ok = true;
            out.resource = d.liveBuf ? d.liveBuf : d.fallbackBuf;
            out.resourceIsNativeUnwrapped = true;
            out.srvDesc = srv;
            out.umaFallbackBufTitleVa = d.liveBuf ? 0ull : d.titleVa;
            return true;
        }, &decoder);

    Bridge::HeapOptions opts{};
    opts.xboxCpu = opts.xboxGpu = {visBase, kMirrorStride};
    opts.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kNumSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> visHeap;
    if (FAILED(bridge.CreateHeap(heapDesc, opts, visHeap)) || !visHeap ||
        visHeap->DirectVisibleCount() <= kSlotRebindB) {
        std::puts("FAIL: PHASE28 visible heap creation failed");
        return 1;
    }
    ID3D12DescriptorHeap* const visibleNative = visHeap->NativeVisibleHeap();
    if (!visibleNative) return 2;

    // Path A fixture: unmaterialized lazy >= 256 KiB ALLOW_UNORDERED_ACCESS buffer bound directly at slot 150.
    D3D12_RESOURCE_DESC lazyDesc{};
    lazyDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    lazyDesc.Width = kCompactBytes;
    lazyDesc.Height = 1u;
    lazyDesc.DepthOrArraySize = 1u;
    lazyDesc.MipLevels = 1u;
    lazyDesc.Format = DXGI_FORMAT_UNKNOWN;
    lazyDesc.SampleDesc.Count = 1u;
    lazyDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    lazyDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ScarlettResourceLazySpec lazySpec{};
    lazySpec.ctx = device.Get();
    lazySpec.fn = [](void* rawCtx, ScarlettResource& self, ScarlettResourceMaterialization& result) noexcept -> HRESULT {
        auto* dev = static_cast<ID3D12Device*>(rawCtx);
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        const D3D12_RESOURCE_DESC d = self.PlannedNativeDesc();
        return dev->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(result.native.GetAddressOf()));
    };
    lazySpec.desktopDevice = device.Get();
    lazySpec.nativeDesc = lazyDesc;
    lazySpec.plannedHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    lazySpec.estBytes = kCompactBytes;
    lazySpec.initialState = D3D12_RESOURCE_STATE_COMMON;

    ComPtr<ID3D12Resource> lazyBufA;
    if (FAILED(ScarlettResource::CreateLazy(
            lazySpec, kTitleVaA, kCompactBytes, true, &lazyDesc, nullptr, lazyBufA.GetAddressOf())) ||
        !lazyBufA) {
        std::puts("FAIL: PHASE28 CreateLazy buffer A failed");
        return 1;
    }
    ScarlettResource* const proxyA = ScarlettResource::TryFromResource(lazyBufA.Get());
    if (!proxyA || proxyA->IsMaterialized()) {
        std::puts("FAIL: PHASE28 lazyBufA unexpectedly materialized at creation");
        return 1;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv{};
    rawSrv.Format = DXGI_FORMAT_R32_TYPELESS;
    rawSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    rawSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    rawSrv.Buffer.FirstElement = 0ull;
    rawSrv.Buffer.NumElements = static_cast<UINT>(kCompactBytes / 4ull);
    rawSrv.Buffer.StructureByteStride = 0u;
    rawSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

    const D3D12_CPU_DESCRIPTOR_HANDLE slotAHandle{visBase + SIZE_T{kSlotLazyA} * kMirrorStride};
    if (FAILED(bridge.CreateShaderResourceView(lazyBufA.Get(), &rawSrv, slotAHandle))) {
        std::puts("FAIL: PHASE28 CreateShaderResourceView on lazyBufA failed");
        return 1;
    }
    Bridge::DirectSlotInspection infoA{};
    if (!bridge.InspectDirectVisibleSlot(visibleNative, kSlotLazyA, infoA) ||
        proxyA->IsMaterialized() ||
        infoA.slotState != Bridge::DirectSlotInspection::kSlotStateLazyPlaceholder ||
        !infoA.hasLazySrv || infoA.resource != nullptr ||
        !bridge.HasAnyShaderVisibleDirectWork()) {
        std::printf("FAIL: PHASE28 slot 150 pre-mat state wrong (state=%u lazy=%u res=%p work=%u)\n",
            static_cast<unsigned>(infoA.slotState), infoA.hasLazySrv ? 1u : 0u,
            static_cast<void*>(infoA.resource.Get()),
            bridge.HasAnyShaderVisibleDirectWork() ? 1u : 0u);
        return 1;
    }

    // Path B fixture: pre-registration WriteShaderResourceViewX token copied via CPU memcpy to slot 152.
    Bridge::CpuMirrorToken rawTokB{};
    if (FAILED(bridge.StagePendingRawWrite(
            reinterpret_cast<SIZE_T>(&rawTokB), false,
            &lazyDesc, static_cast<uint8_t>(sizeof(lazyDesc)),
            &rawSrv, static_cast<uint8_t>(sizeof(rawSrv)))) ||
        !Bridge::IsPendingRawToken(rawTokB)) {
        std::puts("FAIL: PHASE28 StagePendingRawWrite loose token failed");
        return 1;
    }
    std::memcpy(&tokens[kSlotRebindB], &rawTokB, sizeof(rawTokB));
    (void)bridge.SyncPlacedMirroredHeaps(
        &DeferredMirrorTestDecoder::QueryWatch, &DeferredMirrorTestDecoder::HasWatch,
        kNumSlots, /*allowDeferredUmaTex=*/false);
    Bridge::DirectSlotInspection infoB{};
    if (!bridge.InspectDirectVisibleSlot(visibleNative, kSlotRebindB, infoB) ||
        infoB.slotState != Bridge::DirectSlotInspection::kSlotStateNative ||
        infoB.resource.Get() != zeroFallbackBuf.Get()) {
        std::printf("FAIL: PHASE28 slot 152 did not bind zero UMA fallback initially (state=%u res=%p)\n",
            static_cast<unsigned>(infoB.slotState), static_cast<void*>(infoB.resource.Get()));
        return 1;
    }

    // Calling MaterializeDirtyForVisibleHeap BEFORE producer runs must NOT materialize lazyBufA
    // and must populate TLS cleanObservations cleanly (returning 0).
    if (bridge.MaterializeDirtyForVisibleHeap(visibleNative) != 0u || proxyA->IsMaterialized()) {
        std::puts("FAIL: PHASE28 MaterializeDirtyForVisibleHeap prematurely materialized lazyBufA");
        return 1;
    }

    // Build two tiny CS 5.0 shaders: writer (simulates CS_BatchCullMeshlets) and reader (simulates direct-bindless draw).
    static constexpr char kWriteCs[] =
        "RWByteAddressBuffer dst : register(u0);"
        "[numthreads(1,1,1)] void main() { dst.Store(0, 0xCAFE1234u); dst.Store(4, 0xBEEF5678u); }";
    static constexpr char kReadCs[] =
        "ByteAddressBuffer src : register(t0); RWByteAddressBuffer dst : register(u0);"
        "[numthreads(1,1,1)] void main() { dst.Store(0, src.Load(0)); dst.Store(4, src.Load(4)); }";

    D3D12_ROOT_PARAMETER writeParam{};
    writeParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    const D3D12_ROOT_SIGNATURE_DESC writeRsDesc{1u, &writeParam, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};

    const D3D12_DESCRIPTOR_RANGE readRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 0u, 0u};
    D3D12_ROOT_PARAMETER readParams[2]{};
    readParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    readParams[0].DescriptorTable = {1u, &readRange};
    readParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    const D3D12_ROOT_SIGNATURE_DESC readRsDesc{2u, readParams, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};

    std::vector<uint8_t> writeBc, readBc;
    ComPtr<ID3D12RootSignature> writeRs, readRs;
    if (!CompileOracleCs50(kWriteCs, writeBc) || !CompileOracleCs50(kReadCs, readBc) ||
        !SerializeOracleRootSignature(device.Get(), writeRsDesc, writeRs) ||
        !SerializeOracleRootSignature(device.Get(), readRsDesc, readRs)) {
        return 2;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC writePsoDesc{};
    writePsoDesc.pRootSignature = writeRs.Get();
    writePsoDesc.CS = {writeBc.data(), writeBc.size()};
    D3D12_COMPUTE_PIPELINE_STATE_DESC readPsoDesc{};
    readPsoDesc.pRootSignature = readRs.Get();
    readPsoDesc.CS = {readBc.data(), readBc.size()};

    ComPtr<ID3D12PipelineState> writePso, readPso;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    const D3D12_COMMAND_QUEUE_DESC qDesc{};
    if (FAILED(device->CreateComputePipelineState(&writePsoDesc, IID_PPV_ARGS(&writePso))) ||
        FAILED(device->CreateComputePipelineState(&readPsoDesc, IID_PPV_ARGS(&readPso))) ||
        FAILED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return 2;
    }

    // Record ONE single command list:
    // 1. Producer materializes lazyBufA via EnsureNative(), publishes live nativeBufB via NotifyTitleVaResourceCreated,
    //    and dispatches writeCs into both UAV buffers followed by UAV barriers.
    ID3D12Resource* const nativeBufA = proxyA->EnsureNative();
    if (!nativeBufA) {
        std::puts("FAIL: PHASE28 proxyA->EnsureNative() failed");
        return 1;
    }
    decoder.liveBuf = nativeBufB.Get();
    const UINT vaInvalidated = bridge.NotifyTitleVaResourceCreated(kTitleVaB, kCompactBytes);
    if (vaInvalidated == 0u || !bridge.HasAnyShaderVisibleDirectWork()) {
        std::printf("FAIL: PHASE28 NotifyTitleVaResourceCreated missed slot 152 (inv=%u work=%u)\n",
            vaInvalidated, bridge.HasAnyShaderVisibleDirectWork() ? 1u : 0u);
        return 1;
    }

    D3D12_RESOURCE_BARRIER initBarriers[3]{
        MakeTransitionBarrier(nativeBufA, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        MakeTransitionBarrier(nativeBufB.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        MakeTransitionBarrier(outBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
    };
    list->ResourceBarrier(3u, initBarriers);
    list->SetComputeRootSignature(writeRs.Get());
    list->SetPipelineState(writePso.Get());
    list->SetComputeRootUnorderedAccessView(0u, nativeBufA->GetGPUVirtualAddress());
    list->Dispatch(1u, 1u, 1u);
    list->SetComputeRootUnorderedAccessView(0u, nativeBufB->GetGPUVirtualAddress());
    list->Dispatch(1u, 1u, 1u);

    D3D12_RESOURCE_BARRIER uavToSrv[2]{
        MakeTransitionBarrier(nativeBufA, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        MakeTransitionBarrier(nativeBufB.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
    };
    list->ResourceBarrier(2u, uavToSrv);

    // 2. Consumer on the SAME command list calls MaterializeDirtyForVisibleHeap(visibleNative).
    //    TLS cleanObservations MUST invalidate on both lazyResourcesMaterialized and vaRebindDirtySlots_,
    //    upgrading BOTH slot 150 (lazy SRV) and slot 152 (copied pending-raw vaRebind) in the live GPU heap!
    const UINT upgradedNow = bridge.MaterializeDirtyForVisibleHeap(visibleNative);
    if (upgradedNow < 2u) {
        std::printf("FAIL: PHASE28 mid-CL MaterializeDirtyForVisibleHeap upgraded=%u (expected >= 2)\n", upgradedNow);
        return 1;
    }
    if (!bridge.InspectDirectVisibleSlot(visibleNative, kSlotLazyA, infoA) ||
        infoA.slotState != Bridge::DirectSlotInspection::kSlotStateNative ||
        infoA.hasLazySrv || infoA.resource.Get() != nativeBufA) {
        std::printf("FAIL: PHASE28 slot 150 not upgraded to nativeBufA (state=%u lazy=%u res=%p exp=%p)\n",
            static_cast<unsigned>(infoA.slotState), infoA.hasLazySrv ? 1u : 0u,
            static_cast<void*>(infoA.resource.Get()), static_cast<void*>(nativeBufA));
        return 1;
    }
    if (!bridge.InspectDirectVisibleSlot(visibleNative, kSlotRebindB, infoB) ||
        infoB.slotState != Bridge::DirectSlotInspection::kSlotStateNative ||
        infoB.resource.Get() != nativeBufB.Get()) {
        std::printf("FAIL: PHASE28 slot 152 not rebound to nativeBufB (state=%u res=%p exp=%p)\n",
            static_cast<unsigned>(infoB.slotState), static_cast<void*>(infoB.resource.Get()),
            static_cast<void*>(nativeBufB.Get()));
        return 1;
    }

    // Path C: dirtySlots_ on direct-visible slot must wake HasAnyShaderVisibleDirectWork and flush mid-CL.
    visHeap->MarkSlotDirtyForTest(kSlotLazyA);
    if (!bridge.HasAnyShaderVisibleDirectWork() ||
        bridge.MaterializeDirtyForVisibleHeap(visibleNative) < 1u ||
        bridge.MaterializeDirtyForVisibleHeap(visibleNative) != 0u) {
        std::puts("FAIL: PHASE28 direct-visible dirtySlots_ flush or steady-state clean cache failed");
        return 1;
    }

    // Dispatch readCs directly against live visibleNative slots 150 and 152 on the SAME command list.
    ID3D12DescriptorHeap* const bindHeaps[]{visibleNative};
    list->SetDescriptorHeaps(1u, bindHeaps);
    list->SetComputeRootSignature(readRs.Get());
    list->SetPipelineState(readPso.Get());
    const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = visibleNative->GetGPUDescriptorHandleForHeapStart();
    list->SetComputeRootDescriptorTable(0u, {gpuStart.ptr + UINT64{kSlotLazyA} * nativeInc});
    list->SetComputeRootUnorderedAccessView(1u, outBuf->GetGPUVirtualAddress());
    list->Dispatch(1u, 1u, 1u);
    list->SetComputeRootDescriptorTable(0u, {gpuStart.ptr + UINT64{kSlotRebindB} * nativeInc});
    list->SetComputeRootUnorderedAccessView(1u, outBuf->GetGPUVirtualAddress() + 16ull);
    list->Dispatch(1u, 1u, 1u);

    auto outToCopy = MakeTransitionBarrier(outBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1u, &outToCopy);
    list->CopyBufferRegion(readbackBuf.Get(), 0ull, outBuf.Get(), 0ull, 64ull);
    if (FAILED(list->Close())) return 2;

    HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!evt) return 2;
    ID3D12CommandList* const execLists[]{list.Get()};
    queue->ExecuteCommandLists(1u, execLists);
    const bool waited = SUCCEEDED(queue->Signal(fence.Get(), 1ull)) &&
        SUCCEEDED(fence->SetEventOnCompletion(1ull, evt)) &&
        WaitForSingleObject(evt, 10000u) == WAIT_OBJECT_0;
    CloseHandle(evt);
    if (!waited) {
        std::puts("FAIL: PHASE28 GPU fence wait failed");
        return 1;
    }

    UINT32 outWords[16]{};
    void* mapped = nullptr;
    const D3D12_RANGE readRangeMap{0u, sizeof(outWords)};
    const D3D12_RANGE noWrite{};
    if (FAILED(readbackBuf->Map(0u, &readRangeMap, &mapped)) || !mapped) return 2;
    std::memcpy(outWords, mapped, sizeof(outWords));
    readbackBuf->Unmap(0u, &noWrite);

    // Path D (#196): Direct-visible buffer UAVs (pending-raw CommitPendingResultToNativeSlot and
    // mirrored SyncDirectMirroredSlot) MUST mark GpuWrittenResourceTracker so subsequent UMA refreshes
    // never clobber direct-bindless GPU skinning outputs, while dynamic-pool table leases keep
    // recording-time buffer UAV marking deferred to submit-time PublishedUavBindings (Phase 27).
    auto& gpuTracker = GpuWrittenResourceTracker::Instance();
    ComPtr<ID3D12Resource> directPendUavBuf;
    ComPtr<ID3D12Resource> directMirrUavBuf;
    ComPtr<ID3D12Resource> dynLeaseUavBuf;
    if (FAILED(CreateDefaultBuffer(device.Get(), kCompactBytes, true, directPendUavBuf)) ||
        FAILED(CreateDefaultBuffer(device.Get(), kCompactBytes, true, directMirrUavBuf)) ||
        FAILED(CreateDefaultBuffer(device.Get(), kCompactBytes, true, dynLeaseUavBuf))) {
        return 2;
    }
    gpuTracker.ForgetResource(directPendUavBuf.Get());
    gpuTracker.ForgetResource(directMirrUavBuf.Get());
    gpuTracker.ForgetResource(dynLeaseUavBuf.Get());

    D3D12_UNORDERED_ACCESS_VIEW_DESC rawUavDesc{};
    rawUavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    rawUavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    rawUavDesc.Buffer.FirstElement = 0ull;
    rawUavDesc.Buffer.NumElements = static_cast<UINT>(kCompactBytes / 4ull);
    rawUavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;

    // D1: Direct-visible pending-raw UAV slot -> CommitPendingResultToNativeSlot marks GpuWritten.
    constexpr UINT kSlotDirectPendUav = 154u;
    decoder.uavBuf = directPendUavBuf.Get();
    if (FAILED(bridge.StagePendingRawWrite(
            visBase + SIZE_T{kSlotDirectPendUav} * kMirrorStride, true,
            &lazyDesc, static_cast<uint8_t>(sizeof(lazyDesc)),
            &rawUavDesc, static_cast<uint8_t>(sizeof(rawUavDesc)))) ||
        !bridge.HasAnyShaderVisibleDirectWork() ||
        bridge.MaterializeDirtyForVisibleHeap(visibleNative) == 0u ||
        !gpuTracker.IsRangeWritten(directPendUavBuf.Get(), 0ull, kCompactBytes)) {
        std::puts("FAIL: PHASE28 D1 direct-visible pending-raw buffer UAV was not marked GpuWritten");
        gpuTracker.ForgetResource(directPendUavBuf.Get());
        gpuTracker.ForgetResource(directMirrUavBuf.Get());
        gpuTracker.ForgetResource(dynLeaseUavBuf.Get());
        return 1;
    }

    // D2: Direct-visible mirrored UAV slot -> SyncDirectMirroredSlot marks GpuWritten.
    constexpr UINT kSlotDirectMirrSrc = 155u;
    constexpr UINT kSlotDirectMirrDst = 156u;
    if (FAILED(bridge.CreateUnorderedAccessView(
            directMirrUavBuf.Get(), nullptr, &rawUavDesc,
            {visBase + SIZE_T{kSlotDirectMirrSrc} * kMirrorStride}))) {
        std::puts("FAIL: PHASE28 D2 CreateUnorderedAccessView failed");
        return 1;
    }
    gpuTracker.ForgetResource(directMirrUavBuf.Get());
    tokens[kSlotDirectMirrDst] = tokens[kSlotDirectMirrSrc];
    if (bridge.SyncPlacedMirroredHeaps(nullptr, nullptr, kNumSlots, true) == 0u ||
        !gpuTracker.IsRangeWritten(directMirrUavBuf.Get(), 0ull, kCompactBytes)) {
        std::puts("FAIL: PHASE28 D2 direct-visible mirrored buffer UAV was not marked GpuWritten");
        gpuTracker.ForgetResource(directPendUavBuf.Get());
        gpuTracker.ForgetResource(directMirrUavBuf.Get());
        gpuTracker.ForgetResource(dynLeaseUavBuf.Get());
        return 1;
    }

    // D3: Dynamic-pool table lease UAV -> recording-time mark stays deferred, PublishedUavBindings populated.
    constexpr UINT kSlotDynLeaseUav = 260u;
    Bridge::CpuMirrorToken looseDynUavTok{};
    if (FAILED(bridge.CreateUnorderedAccessView(
            dynLeaseUavBuf.Get(), nullptr, &rawUavDesc,
            {reinterpret_cast<SIZE_T>(&looseDynUavTok)})) ||
        looseDynUavTok.magic != Bridge::kCpuMirrorTokenMagic) {
        std::puts("FAIL: PHASE28 D3 loose CreateUnorderedAccessView failed");
        return 1;
    }
    tokens[kSlotDynLeaseUav] = looseDynUavTok;
    gpuTracker.ForgetResource(dynLeaseUavBuf.Get());
    D3D12_GPU_DESCRIPTOR_HANDLE dynGpu{};
    ID3D12DescriptorHeap* dynOutHeap = nullptr;
    UINT dynHeapIndex = 0u;
    D3D12_DESCRIPTOR_HEAP_TYPE dynHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    ComPtr<Bridge::DynamicTableLease> dynLease;
    const HRESULT dynHr = bridge.ResolveGpuTableForTranslated(
        visBase + SIZE_T{kSlotDynLeaseUav} * kMirrorStride, 1u,
        dynGpu, &dynOutHeap, &dynHeapIndex, &dynHeapType, &dynLease);
    const bool dynPublished = dynLease && dynLease->HasPublishedUavBindings() &&
        !dynLease->PublishedUavBindings().empty() &&
        dynLease->PublishedUavBindings()[0].resource == dynLeaseUavBuf.Get();
    if (FAILED(dynHr) || !dynPublished ||
        gpuTracker.IsRangeWritten(dynLeaseUavBuf.Get(), 0ull, kCompactBytes)) {
        std::printf("FAIL: PHASE28 D3 dynamic-lease buffer UAV defer check failed (hr=0x%08lX pub=%u premature=%u)\n",
            static_cast<unsigned long>(dynHr), dynPublished ? 1u : 0u,
            gpuTracker.IsRangeWritten(dynLeaseUavBuf.Get(), 0ull, kCompactBytes) ? 1u : 0u);
        gpuTracker.ForgetResource(directPendUavBuf.Get());
        gpuTracker.ForgetResource(directMirrUavBuf.Get());
        gpuTracker.ForgetResource(dynLeaseUavBuf.Get());
        return 1;
    }
    dynLease.Reset();
    gpuTracker.ForgetResource(directPendUavBuf.Get());
    gpuTracker.ForgetResource(directMirrUavBuf.Get());
    gpuTracker.ForgetResource(dynLeaseUavBuf.Get());

    bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
    gpuTracker.ForgetResource(nativeBufA);
    gpuTracker.ForgetResource(nativeBufB.Get());
    gpuTracker.ForgetResource(zeroFallbackBuf.Get());
    gpuTracker.ForgetResource(outBuf.Get());

    if (outWords[0] != kMagic0 || outWords[1] != kMagic1 ||
        outWords[4] != kMagic0 || outWords[5] != kMagic1) {
        std::printf("FAIL: PHASE28 GPU readback mismatch (slot150=0x%08X,0x%08X slot152=0x%08X,0x%08X)\n",
            outWords[0], outWords[1], outWords[4], outWords[5]);
        return 1;
    }
    std::puts("PASS: PHASE28 direct-bindless mid-CL lazy SRV upgrade, vaRebindDirty drain, dirtySlots flush, direct-UAV GpuWritten marking, and GPU readback verified");
    return 0;
}

int main(int argc, char** argv)
{
    using TableCache = pc_compat::d3d12_internal::uma_refresh_detail::ThreadLocalScratch;
    std::printf("SimpleTableCache storage: %zu bytes/thread; entry %zu bytes (radix=%zu bytes)\n",
        sizeof(TableCache::tableCache), sizeof(TableCache::SimpleTableCacheEntry),
        pc_compat::UmaPageEpochRadix::SharedInstance().EstimatedMemoryBytes());
    if (argc == 2 && std::strcmp(argv[1], "--root-retirement") == 0) return TestRootPoolConcurrentRetirement();
    if (argc == 2 && std::strcmp(argv[1], "--root-exact-lookup") == 0)
        return TestPhase26RootRefreshAndOverlappingBufferAliases(true);
    if (argc == 2 && std::strcmp(argv[1], "--gpu-alias-multi-writer") == 0)
        return TestPhase26MultiWriterAliases();
    if (argc == 2 && std::strcmp(argv[1], "--projected-buffer-copy") == 0)
        return TestProjectedBufferCopies();
    if (argc == 2 && std::strcmp(argv[1], "--projected-compute-readback") == 0)
        return TestProjectedComputeReadback();
    if (argc == 2 && std::strcmp(argv[1], "--leased-compute-readback") == 0)
        return TestProjectedComputeReadback(true);
    if (argc == 2 && std::strcmp(argv[1], "--leased-compute-retired") == 0)
        return TestProjectedComputeReadback(true, true);
    if (argc == 2 && std::strcmp(argv[1], "--compute-readback-protected-neighbor") == 0)
        return TestProjectedComputeReadback(false, false, true);
    if (argc == 2 && std::strcmp(argv[1], "--raw-uav-tail-alias") == 0)
        return TestMirroredRawUavTailAliasing();
    if (argc == 2 && std::strcmp(argv[1], "--shadow-uav-publication") == 0)
        return TestShadowUavSlotPublication(false);
    if (argc == 2 && std::strcmp(argv[1], "--implicit-clear-heap-retention") == 0)
        return TestShadowUavSlotPublication(true);
    if (argc == 2 && std::strcmp(argv[1], "--eager-stride-publication") == 0)
        return TestMirroredEagerStridePublication();
    if (argc == 2 && std::strcmp(argv[1], "--mirror-eager-srv-capacity") == 0)
        return TestMirroredEagerSrvCapacity();
    if (argc == 2 && std::strcmp(argv[1], "--projected-buffer-view") == 0)
        return TestProjectedBufferViewPublication();
    if (argc == 2 && std::strcmp(argv[1], "--projected-pointer-view") == 0)
        return TestProjectedBufferViewPublication(true);
    if (argc == 2 && std::strcmp(argv[1], "--quad-sample-mask") == 0) return TestUniformQuadSampleMask();
    if (argc == 2 && std::strcmp(argv[1], "--mirror-write-watch") == 0)
        return TestMirroredHeapWriteWatchRecovery();
    if (argc == 2 && std::strcmp(argv[1], "--mirror-deferred-replacement") == 0)
        return TestDeferredMirrorRawReplacement();
    if (argc == 2 && std::strcmp(argv[1], "--pending-raw-lease-eviction") == 0)
        return TestPendingRawActiveLeaseEviction();
    if (argc == 2 && std::strcmp(argv[1], "--concurrent-wide-table-publication") == 0)
        return TestConcurrentWideTablePublication();
    if (const int quadMask = TestUniformQuadSampleMask(); quadMask != 0) return quadMask;
    if (const int rootRetire = TestRootPoolConcurrentRetirement(); rootRetire != 0) return rootRetire;
    if (argc == 2 && std::strcmp(argv[1], "--backing-retirement") == 0) {
        const int binding = TestNativeBackingRetirement();
        return binding == 0 ? TestNativeSlotSubmissionRetirement() : binding;
    }
    if (argc == 2 && std::strcmp(argv[1], "--projected-uma") == 0) return TestProjectedUmaRefresh();
    if (argc == 2 && std::strcmp(argv[1], "--arena-retirement") == 0)
        return TestNativeSlotSubmissionRetirement(true);
    if (argc == 2 && std::strcmp(argv[1], "--physical-srv") == 0) return TestPhysicalSrvBacking();
    if (argc == 2 && std::strcmp(argv[1], "--sparse-mirror") == 0) return TestSparseMirrorRecordSlots();
    if (argc == 2 && std::strcmp(argv[1], "--lazy-view-lease") == 0) return TestLazyDirectVisibleMaterialization();
    if (const int sparse = TestSparseMirrorRecordSlots(); sparse != 0) return sparse;
    if (const int physical = TestPhysicalSrvBacking(); physical != 0) return physical;
    if (const int window = TestWindowedSrvBacking(); window != 0) return window;
    if (argc == 2 && std::strcmp(argv[1], "--windowed-srv") == 0) return 0;
    if (const int backing = TestNativeBackingRetirement(); backing != 0) return backing;
    if (const int slots = TestNativeSlotSubmissionRetirement(); slots != 0) return slots;
    if (const int arenas = TestNativeSlotSubmissionRetirement(true); arenas != 0) return arenas;
    if (argc == 2 && std::strcmp(argv[1], "--cbv-wrap-oracle") == 0) {
        const int root = TestConcurrentCbvGpuReadback(true);
        return root == 0 ? TestConcurrentCbvGpuReadback(true, true) : root;
    }
    if (argc == 2 && std::strcmp(argv[1], "--cbv-first-touch-oracle") == 0)
        return TestConcurrentCbvGpuReadback(false);
    if (argc == 2 && std::strcmp(argv[1], "--bug-a-teardown") == 0)
        return TestBugADeviceTeardownComCleanup();
    if (argc == 2 && std::strcmp(argv[1], "--bug-b-compute") == 0)
        return TestBugBComputePsoFailClosedAndIndirectGpuOracle();
    if (argc == 2 && std::strcmp(argv[1], "--bug-d-depth") == 0)
        return TestBugDDepthTwinsAndCrossQueueGpuOracles();
    if (argc == 2 && std::strcmp(argv[1], "--phase28-direct-bindless") == 0)
        return TestPhase28DirectBindlessMidClMaterialization();
    const int cbvGpu = TestConcurrentCbvGpuReadback(true);
    if (cbvGpu != 0) return cbvGpu;
    const int cbvTables = TestConcurrentCbvGpuReadback(true, true);
    if (cbvTables != 0) return cbvTables;
    const int uma = TestUmaMemo();
    const int xmemUma = TestXMemUmaMemo();
    const int uma03 = TestUmaSpanCoalescing();
    const int desc02 = TestGfxSharedTableScan();
    const int uav01 = TestPostDispatchUavBarriers();
    const int lazyVis = TestLazyDirectVisibleMaterialization();
    const int prologue = TestDeferredUmaPrologueCrossListAndQueue();
    const int hotSubRo = TestHotSubPagePartialSliceRoReArm();
    const int wcStream = TestWcStreamingReadAndHash();
    const int descShare = TestHalfViewAndCrossThreadCbvActiveSharing();
    const int bugA = TestBugADeviceTeardownComCleanup();
    const int bugB = TestBugBComputePsoFailClosedAndIndirectGpuOracle();
    const int bugD = TestBugDDepthTwinsAndCrossQueueGpuOracles();
    const int phase6b = TestPhase6bGpuRoClipAndSelectiveUavReadback();
    const int phase7aRing = TestPhase7aPartialRangeLargeRingAndReplay();
    const int phase7aDs = TestPhase7aDirectStorageWakeupAndGpuWrittenReclaim();
    const int phase9aGpu = TestPhase9aGpuWrittenPreservationAndReadbackSelfEpoch();
    const int phase10aRo = TestPhase10aReadFailureRetryAndAdaptiveRoBackoff();
    const int phase11aRoot = TestPhase11aRootBufferScatterViewsAndRefresh();
    const int phase12a = TestPhase12aSiblingDisarmNoClobberAndLargeRingQuiescent();
    const int phase13a = TestPhase13aFastWbHashLargeWwRingAndTableCache();
    const int phase14 = TestPhase14UmaTableCacheRoSubsetAndAvx2();
    const int phase16 = TestPhase16MirrorCbvIndexAndRoGuard();
    if (const int mirrorWatch = TestMirroredHeapWriteWatchRecovery(); mirrorWatch != 0) return mirrorWatch;
    if (const int deferredMirror = TestDeferredMirrorRawReplacement(); deferredMirror != 0) return deferredMirror;
    if (const int pendingRawLease = TestPendingRawActiveLeaseEviction(); pendingRawLease != 0) return pendingRawLease;
    if (const int wideTable = TestConcurrentWideTablePublication(); wideTable != 0) return wideTable;
    const int phase17 = TestPhase17DeferredPendingRoArmAndCbvHash();
    const int phase18 = TestPhase18DirectCbvRoGuardColdSkipAndMutation();
    const int phase19 = TestPhase19TokenInspectCacheAndRoBackoff();
    const int phase20 = TestPhase20MirrorRoUnarmedFastSkipAndMutation();
    const int phase21 = TestPhase21WbAvx2HashAndMirrorFastPath();
    if (const int projectedUma = TestProjectedUmaRefresh(); projectedUma != 0) return projectedUma;
    if (const int projectedCopy = TestProjectedBufferCopies(); projectedCopy != 0) return projectedCopy;
    const int phase26 = TestPhase26RootRefreshAndOverlappingBufferAliases();
    const int phase27 = TestPhase27DeferredGpuWriteAndLargeRingReclaim();
    const int phase28 = TestPhase28DirectBindlessMidClMaterialization();
    const int phase29 = TestPhase29RootPoolGpuEvictionAndWriteWatchReadback();
    const int phase30 = TestPhase30R14UmaCoherencyFixes();
    const int multiAlias = TestPhase26MultiWriterAliases();
    if (uma != 0 || xmemUma != 0 || uma03 != 0 || desc02 != 0 || uav01 != 0 || lazyVis != 0 || prologue != 0 || hotSubRo != 0 || wcStream != 0 || descShare != 0 || bugA != 0 || bugB != 0 || bugD != 0 || phase6b != 0 || phase7aRing != 0 || phase7aDs != 0 || phase9aGpu != 0 || phase10aRo != 0 || phase11aRoot != 0 || phase12a != 0 || phase13a != 0 || phase14 != 0 || phase16 != 0 || phase17 != 0 || phase18 != 0 || phase19 != 0 || phase20 != 0 || phase21 != 0 || phase26 != 0 || phase27 != 0 || phase28 != 0 || phase29 != 0 || phase30 != 0) {
        std::printf("FAIL: binding/UMA regressions (UMA-01=%d XMEM-UMA=%d UMA-03=%d DESC-02=%d UAV-01=%d LAZY-VIS=%d PROLOGUE=%d HOTSUB-RO=%d WC-STREAM=%d DESC-SHARE=%d BUG-A=%d BUG-B=%d BUG-D=%d PHASE6B=%d PHASE7A-RING=%d PHASE7A-DS=%d PHASE9A-GPU=%d PHASE10A-RO=%d PHASE11A-ROOT=%d PHASE12A=%d PHASE13A=%d PHASE14=%d PHASE16=%d PHASE17=%d PHASE18=%d PHASE19=%d PHASE20=%d PHASE21=%d PHASE26=%d PHASE27=%d PHASE28=%d PHASE29=%d PHASE30=%d)\n",
            uma, xmemUma, uma03, desc02, uav01, lazyVis, prologue, hotSubRo, wcStream, descShare, bugA, bugB, bugD, phase6b, phase7aRing, phase7aDs, phase9aGpu, phase10aRo, phase11aRoot, phase12a, phase13a, phase14, phase16, phase17, phase18, phase19, phase20, phase21, phase26, phase27, phase28, phase29, phase30);
        return 1;
    }
    if (multiAlias != 0) return multiAlias;
    if (const int shadowUav = TestShadowUavSlotPublication(false); shadowUav != 0) return shadowUav;
    if (const int implicitClear = TestShadowUavSlotPublication(true); implicitClear != 0) return implicitClear;
    if (const int rawUavTail = TestMirroredRawUavTailAliasing(); rawUavTail != 0) return rawUavTail;
    if (const int eagerStride = TestMirroredEagerStridePublication(); eagerStride != 0) return eagerStride;
    if (const int projectedView = TestProjectedBufferViewPublication(); projectedView != 0) return projectedView;
    if (const int projectedPointer = TestProjectedBufferViewPublication(true); projectedPointer != 0) return projectedPointer;
    std::puts("PASS: binding/UMA coherency, span coalescing, graphics scans, and post-dispatch UAV barriers");
    return 0;
}
