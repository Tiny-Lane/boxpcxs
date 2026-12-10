#include "../integration/uma_coherency_common.h"
#include "../fixtures/uma_prologue_readback_fixture.h"
#include "p02_r09_uma_access_oracles.h"
#include "p07_registry_stress_oracle.h"

// Behavioral coverage: UMA memoization (Win32 & XMem WriteWatch), span
// coalescing, WC streaming hash parity, windowed/physical SRV backing,
// >4 MiB ring partial-range replay, DirectStorage wakeup reclaim, WB hash
// and SimpleTableCache, and out-of-order deferred GPU-write journal +
// generation parity (formerly Phase 7A, 13A, 14, and Phase 30 Parts A/E/F).

namespace pc_compat::uma_coherency_test {
namespace {

// Parameterized Win32 vs XMem WriteWatch UMA memoization and GPU readback oracle.
int RunUmaMemoOracle(XMemVirtualAllocFn allocateXmem = nullptr)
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
    test_fixtures::ScopedHandle eventGuard{fenceEvent};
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
    using QueryStatus = ScarlettWriteWatchJournal::QueryStatus;
    const auto initialStatus = journal.QueryDirtySubPagesDetailed(
        const_cast<uint32_t*>(memory), bytes, 0ull, dirty, wwEpoch);
    if (initialStatus != QueryStatus::Ok) {
        std::printf("UMA-01 BLOCKED: initial write-watch sample failed, status=%u\n",
                    static_cast<unsigned>(initialStatus));
        return 2;
    }
    const uint32_t stripe = journal.ComputeStripeMask(static_cast<uintptr_t>(titleVa), bytes);
    const uint64_t stripeBefore = journal.StripeDirtyEpochSum(stripe);
    memory[0] = 0x55667788u;
    uint64_t observed = wwEpoch;
    const auto dirtyStatus = journal.QueryDirtySubPagesDetailed(
        const_cast<uint32_t*>(memory), bytes, wwEpoch, dirty, observed);
    if (dirtyStatus != QueryStatus::Ok ||
        dirty.empty() || journal.StripeDirtyEpochSum(stripe) == stripeBefore) {
        std::printf("UMA-01 BLOCKED: no new write-watch dirty event observed, status=%u\n",
                    static_cast<unsigned>(dirtyStatus));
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

// XMem WriteWatch entry for RunUmaMemoOracle.
int RunXMemUmaMemoOracle()
{
    // XMem is a separately built module, as in the page-directory integration tests.
    const HMODULE xmem = AcquirePinnedXMemModuleForTest();
    if (!xmem) {
        return ReturnTestSkip("DEMO-PERF-01 XMem build unavailable");
    }
    const auto allocate = std::bit_cast<XMemVirtualAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    if (!allocate) {
        return ReturnTestBlocked("DEMO-PERF-01 XMemVirtualAlloc export missing");
    }
    // Keep the DLL loaded since the UMA code caches mapping export addresses.
    return RunUmaMemoOracle(allocate);
}

// Pure CPU UMA buffer span accumulation and in-place coalescing.
int RunUmaSpanCoalescing()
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

UINT64 ReferenceScalarHashAndProbePage(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept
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

// Pure CPU write-combine streaming read and hash parity.
int RunWcStreamingReadAndHash()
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

// Windowed SRV backing oracle.
int RunWindowedSrvBacking()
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

// Physical XMem SRV backing alias oracle.
int RunPhysicalXMemSrvBacking()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::page_mapping;
    const HMODULE xmem = AcquirePinnedXMemModuleForTest();
    if (!xmem) {
        return ReturnTestSkip("physical SRV backing (xmem unavailable)");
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

// Historical ID: Phase 7A (>4 MiB partial-range block epochs and closed command-list replay).
int RunLargeRingPartialRangeAndReplay()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        return ReturnTestSkip("PHASE7A-RING-01 no D3D12 device");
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
    test_fixtures::ScopedHandle evtGuard{fenceEvt};

    // > 4 MiB ring buffer forces per-64KiB-block partial-range epoch tracking!
    constexpr UINT64 kRingBytes = 12ull * 1024ull * 1024ull;
    constexpr UINT64 kSliceBOff = 8ull * 1024ull * 1024ull;
    void* cpuMem = nullptr;
    HMODULE xmem = AcquirePinnedXMemModuleForTest();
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

// Historical ID: Phase 7A (DirectStorage wakeup and surgical GPU-written reclaim).
int RunDirectStorageWakeupAndGpuWrittenReclaim()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        return ReturnTestSkip("PHASE7A-DS-01 no D3D12 device");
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
    test_fixtures::ScopedHandle evtGuard{fenceEvt};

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
    auto runAndRead = [&](UINT64 listId, HRESULT& outPrologueHr, uint32_t& outWord) -> bool {
        return test_fixtures::SubmitUmaPrologueAndReadWord(
            device.Get(), queue.Get(), fence.Get(), fenceEvt, fenceVal, list.Get(), listId,
            rbBuf.Get(), 4u, nullptr, false, outPrologueHr, outWord);
    };

    HRESULT phr = E_FAIL;
    uint32_t got = 0u;
    if (!runAndRead(7003ull, phr, got) || phr != S_OK || got != 0x11112222u) {
        std::printf("FAIL: PHASE7A-DS-01 Part A RW UAV initial data lost (hr=0x%08lX got=0x%08X)\n",
            static_cast<unsigned long>(phr), got);
        return 1;
    }

    // Part B: Clean replay with no CPU write produces S_FALSE (0 uploads) and keeps GPU-written active.
    if (!runAndRead(7003ull, phr, got) || phr != S_FALSE || got != 0x11112222u ||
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
    if (!runAndRead(7003ull, phr, got) || phr != S_OK || got != 0x99887766u) {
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

// Historical ID: Phase 13A (fast WB hash, handle-agnostic SimpleTableCache, and >4 MiB XMem WW ring).
int RunWbHashTableCacheAndLargeWwRing()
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
        return ReturnTestSkip("PHASE13A no D3D12 device");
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
    HMODULE xmem = AcquirePinnedXMemModuleForTest();
    if (!xmem) {
        return ReturnTestSkip("PHASE13A Part 3 requires xmem.dll");
    }
    using XMemVirtAllocFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
    const auto xmemVirtAlloc = std::bit_cast<XMemVirtAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    if (!xmemVirtAlloc) {
        return ReturnTestBlocked("PHASE13A Part 3 XMemVirtualAlloc export missing");
    }
    {
        {
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            ComPtr<ID3D12CommandQueue> queue;
            ComPtr<ID3D12Fence> fence;
            ComPtr<ID3D12CommandAllocator> alloc;
            ComPtr<ID3D12GraphicsCommandList> list;
            HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!fenceEvt) return 1;
            test_fixtures::ScopedHandle evtGuard{fenceEvt};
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

// Historical ID: Phase 14 (AVX2 WC hash, SimpleTableCache same-list skip, non-gap-merge, RO-split WB).
int RunUmaTableCacheRoSubsetAndAvx2()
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
        return ReturnTestSkip("PHASE14 no D3D12 device");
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

            // Subtest 9 (A02): SimpleTableCache cross-epoch local proof.
            // 9a: unrelated registration bumps the epoch; the cached entry's
            // spans still match current registration facts, so the proof
            // reuses it through the same-list omission path.
            void* unrelMem = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!unrelMem) return 1;
            struct VoidMemGuard { void* p; ~VoidMemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } unrelGuard{unrelMem};
            ComPtr<ID3D12Resource> unrelBuf;
            if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(unrelBuf.GetAddressOf())))) {
                return 1;
            }
            auto regUnrel = reg->Register(reinterpret_cast<UINT64>(unrelMem), 4096ull, unrelBuf.Get());
            if (!regUnrel.Valid()) {
                std::puts("FAIL: PHASE14 Part 2 subtest 9a unrelated registration failed");
                return 1;
            }
            {
                const auto b = SnapshotUmaBufferRefreshStats();
                (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 4u);
                const auto a = SnapshotUmaBufferRefreshStats();
                if (a.tablePlanLocalProofHits != b.tablePlanLocalProofHits + 1ull ||
                    a.tablePlanMisses != b.tablePlanMisses || a.calls != b.calls) {
                    std::puts("FAIL: PHASE14 Part 2 subtest 9a cross-epoch proof did not reuse the table entry");
                    return 1;
                }
            }
            // 9c: superseding registration for srvBuf fails the proof closed
            // and rebuilds with the new span.
            void* newMem = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!newMem) return 1;
            VoidMemGuard newGuard{newMem};
            auto regNew = reg->Register(reinterpret_cast<UINT64>(newMem), 4096ull, srvBuf.Get());
            if (!regNew.Valid()) {
                std::puts("FAIL: PHASE14 Part 2 subtest 9c replacement registration failed");
                return 1;
            }
            {
                const auto b = SnapshotUmaBufferRefreshStats();
                (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 4u);
                const auto a = SnapshotUmaBufferRefreshStats();
                if (a.tablePlanLocalProofFailures != b.tablePlanLocalProofFailures + 1ull ||
                    a.tablePlanLocalProofHits != b.tablePlanLocalProofHits ||
                    a.tablePlanMisses != b.tablePlanMisses + 1ull) {
                    std::puts("FAIL: PHASE14 Part 2 subtest 9c superseded token did not fail the proof closed");
                    return 1;
                }
            }
            // 9d: a resolved-but-unregistered SRV is a negative dependency;
            // the rebuilt entry is ineligible until the buffer registers.
            void* negMem = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!negMem) return 1;
            VoidMemGuard negGuard{negMem};
            ComPtr<ID3D12Resource> negBuf;
            if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(negBuf.GetAddressOf())))) {
                return 1;
            }
            struct NegBufCleanup {
                ID3D12Resource* r;
                ~NegBufCleanup() { if (r) ForgetUmaRefreshedBuffer(r); }
            } negClean{negBuf.Get()};
            if (FAILED(bridge.CreateShaderResourceView(negBuf.Get(), &srvDesc,
                    {static_cast<SIZE_T>(cpuBase + inc)}))) {
                return 1;
            }
            bridge.CopyDescriptorsSimple(
                1u, {static_cast<SIZE_T>(visBase + inc)}, {static_cast<SIZE_T>(cpuBase + inc)},
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 4u);
            auto regUnrel2 = reg->Register(reinterpret_cast<UINT64>(unrelMem), 4096ull, unrelBuf.Get());
            if (!regUnrel2.Valid()) {
                std::puts("FAIL: PHASE14 Part 2 subtest 9d second unrelated registration failed");
                return 1;
            }
            {
                const auto b = SnapshotUmaBufferRefreshStats();
                (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 4u);
                const auto a = SnapshotUmaBufferRefreshStats();
                if (a.tablePlanLocalProofDisqualified != b.tablePlanLocalProofDisqualified + 1ull ||
                    a.tablePlanLocalProofHits != b.tablePlanLocalProofHits) {
                    std::puts("FAIL: PHASE14 Part 2 subtest 9d negative dependency did not disqualify the proof");
                    return 1;
                }
            }
            auto regNeg = reg->Register(reinterpret_cast<UINT64>(negMem), 4096ull, negBuf.Get());
            if (!regNeg.Valid()) {
                std::puts("FAIL: PHASE14 Part 2 subtest 9d negative buffer registration failed");
                return 1;
            }
            {
                const auto b = SnapshotUmaBufferRefreshStats();
                (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 4u);
                const auto a = SnapshotUmaBufferRefreshStats();
                if (a.tablePlanMisses != b.tablePlanMisses + 1ull ||
                    a.attrPlanInvalidLocal <= b.attrPlanInvalidLocal) {
                    std::puts("FAIL: PHASE14 Part 2 subtest 9d registered buffer did not enter the rebuilt plan");
                    return 1;
                }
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
        test_fixtures::ScopedHandle evtGuard{fenceEvt};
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

        if (!pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
            return ReturnTestSkip("PHASE14 Part 3B RO-guard disabled");
        }
        {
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

    // Raw-device fixture bypasses ScarlettDevice teardown; release process-global
    // UMA prologue/staging references so later Debug Layer device creation works.
    pc_compat::d3d12_internal::ForgetUmaBufferPrologueDevice(device.Get());
    std::puts("PASS: PHASE14 AVX2 WC hash, SimpleTableCache same-list skip, non-gap-merge, RO-split WB, and mixed hot/cold O(1) armed-subset skip verified");
    return 0;
}

// Historical ID: Phase 30 Parts A (Bug #1A-6), E (R15), and F (R16).
// Out-of-order deferred SRV vs UAV journal preservation, ListDeferredBucket
// generation parity across cpuCopyMutationEpoch, and dom=2 interior-page
// subPageHashes guard with >256 MiB GlobalEpoch storm suppression.
int RunUmaJournalOutOfOrderAndGenParity()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;

    DirectQueueFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("UMA journal fixture device/queue init failed");
    }

    // Part A (Bug #1A-6): List 2 records deferred SRV refresh BEFORE List 1 submits its deferred UAV write.
    // List 1 submits first -> PublishTestSubmissionGpuWrites flips initialWasGpuWritten -> List 2 submits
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
        if (!fx.CreateBuffer(kBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, defBuf) ||
            !fx.CreateBuffer(kBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upBuf) ||
            !fx.CreateBuffer(kBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, rbBuf) ||
            FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc1.GetAddressOf()))) ||
            FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc2.GetAddressOf()))) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc1.Get(), nullptr, IID_PPV_ARGS(list1.GetAddressOf()))) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2.Get(), nullptr, IID_PPV_ARGS(list2.GetAddressOf())))) {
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
        ctx2.device = fx.device.Get();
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
        RecordListDeferredGpuWriteRange(fx.device.Get(), list1.Get(), 30001ull, 1ull, defBuf.Get(), 0ull, UINT64_MAX);
        if (FAILED(list1->Close())) return 2;
        ID3D12CommandList* l1Arr[] = {list1.Get()};
        fx.queue->ExecuteCommandLists(1u, l1Arr);
        const UmaSubmittedListKey key1{list1.Get(), 30001ull};
        PublishTestSubmissionGpuWrites(fx.device.Get(), std::span(&key1, 1u));
        if (!fx.WaitQueue()) return 2;

        // List 2 submits SECOND: prologue MUST NOT upload stale CPU 0x10101010 over List 1's 0xBEEFCAFE!
        const UmaSubmittedListKey key2{list2.Get(), 30002ull};
        UmaBufferPrologueUpload prologue{};
        const HRESULT phr = PrepareTestUmaPrologueForLists(fx.device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&key2, 1u), prologue);
        if (FAILED(phr) || prologue.copyCount != 0u) {
            std::printf("FAIL: PHASE30 Part A stale SRV list wiped earlier GPU UAV batch (hr=0x%08lX copies=%llu)\n",
                static_cast<unsigned long>(phr), static_cast<unsigned long long>(prologue.copyCount));
            return 1;
        }
        ID3D12CommandList* l2Arr[] = {list2.Get()};
        fx.queue->ExecuteCommandLists(1u, l2Arr);
        FinishUmaBufferPrologueUpload(prologue, true);
        if (!fx.WaitQueue()) return 2;

        if (FAILED(rbBuf->Map(0u, &all, &mapped)) || !mapped) return 2;
        const uint32_t gotWord = *static_cast<const uint32_t*>(mapped);
        rbBuf->Unmap(0u, &none);
        if (gotWord != 0xBEEFCAFEu) {
            std::printf("FAIL: PHASE30 Part A GPU readback clobbered (got=0x%08X want=0xBEEFCAFE)\n", gotWord);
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
        if (!fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, bufA) ||
            !fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, bufB) ||
            !fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, uavBuf) ||
            !fx.CreateBuffer(kBufBytes * 2ull, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, rbE) ||
            FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocE.GetAddressOf()))) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocE.Get(), nullptr, IID_PPV_ARGS(listE.GetAddressOf())))) {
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
        ForgetUmaListRefs(keyE);
        ForgetUmaRefreshedBuffer(bufA.Get());
        ForgetUmaRefreshedBuffer(bufB.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(bufA.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(bufB.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(uavBuf.Get());

        constexpr UINT64 kRecGen1 = 1ull;
        constexpr UINT64 kIdentityE = 30010ull;
        UmaBufferRefreshContext ctxE{};
        ctxE.device = fx.device.Get();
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
            fx.device.Get(), keyE, kIdentityE, kRecGen1, uavBuf.Get(), 0ull, 256ull);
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
        PublishTestSubmissionGpuWrites(fx.device.Get(), std::span(&staleGenKey, 1u));
        if (GpuWrittenResourceTracker::Instance().IsRangeWritten(uavBuf.Get(), 0ull, 256ull)) {
            std::puts("FAIL: PHASE30 Part E stale Gen-1 GPU write leaked into Gen-2 submit");
            return 1;
        }

        const UmaSubmittedListKey gen1Key{keyE, kIdentityE, kRecGen1};
        UmaBufferPrologueUpload prologueE{};
        if (PrepareTestUmaPrologueForLists(fx.device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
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
        fx.queue->ExecuteCommandLists(2u, execListsE);
        FinishUmaBufferPrologueUpload(prologueE, true);
        PublishTestSubmissionGpuWrites(fx.device.Get(), std::span(&gen1Key, 1u));
        if (!fx.WaitQueue()) return 2;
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
        if (!fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, defBuf) ||
            !fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upBuf) ||
            !fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, rbBuf) ||
            FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocF.GetAddressOf()))) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocF.Get(), nullptr, IID_PPV_ARGS(listF.GetAddressOf())))) {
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
            fx.queue->ExecuteCommandLists(1u, exec);
            if (!fx.WaitQueue()) return false;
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
        ctxF.device = fx.device.Get();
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
            fx.queue->ExecuteCommandLists(1u, exec);
            if (!fx.WaitQueue()) return 2;
        }
        transfers.clear();

        // 2. Simulate GPU compute shader writing 0xBEEFCAFE across the entire buffer and marking GpuWritten.
        if (FAILED(allocF->Reset()) || FAILED(listF->Reset(allocF.Get(), nullptr))) return 2;
        listF->CopyBufferRegion(defBuf.Get(), 0ull, upBuf.Get(), 0ull, kBufBytes);
        if (FAILED(listF->Close())) return 2;
        {
            ID3D12CommandList* exec[]{listF.Get()};
            fx.queue->ExecuteCommandLists(1u, exec);
            if (!fx.WaitQueue()) return 2;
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
            fx.queue->ExecuteCommandLists(1u, exec);
            static_cast<void>(fx.WaitQueue());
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
            fx.queue->ExecuteCommandLists(1u, exec);
            if (!fx.WaitQueue()) return 2;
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

    std::puts("PASS: UMA journal out-of-order SRV/UAV preservation, ListDeferredBucket generation parity, and dom=2 interior subPageHashes verified");
    return kTestRcPass;
}

} // namespace

void RegisterUmaJournalAndRangesCases(std::vector<pc_compat::test_runner::CaseSpec>& cases)
{
    using pc_compat::test_runner::kDepCpu;
    using pc_compat::test_runner::kDepGpu;

    cases.push_back(pc_compat::test_runner::CaseSpec{
        "h09-title-parent-heap-class", "memory", "budget,placed", kDepGpu, false, false, false,
        "Native 64 KiB buffer-only and texture parent charges until the final placed child releases",
        [](const pc_compat::test_runner::CaseContext&) {
            using namespace pc_compat::d3d12_internal;
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            if (!CreateOracleD3D12Device(device))
                return pc_compat::test_runner::CaseResult::Blocked("H09: D3D12 device required");
            ScarlettDevice title{};
            title.vtable = GetScarlettDeviceVTable();
            title.desktop = device;
            title.vramBudget = std::make_shared<PhysicalMemoryAccount>();
            title.lifecycleState = std::make_shared<ResourceLifecycleState>();
            title.lifecycleState->vramBudget = title.vramBudget;
            return pc_compat::tests::memory::CheckH09TitleHeapClasses(title);
        }});
    cases.push_back(MakeCaseSpec(
        "uma-span-coalescing", "memory", "uma,ranges", kDepCpu, true, true, false,
        "UMA buffer span accumulation and in-place coalescing CPU unit test",
        []() { return RunUmaSpanCoalescing(); }));
    cases.push_back(MakeCaseSpec(
        "wc-streaming-hash-parity", "memory", "uma,hash", kDepCpu, true, true, false,
        "Write-combine streaming read and hash CPU parity",
        []() { return RunWcStreamingReadAndHash(); }));
    cases.push_back(MakeCaseSpec(
        "uma-memo-win32", "memory", "uma,write-watch", kDepGpu, true, true, false,
        "Win32 WriteWatch UMA memoization and GPU readback",
        []() { return RunUmaMemoOracle(nullptr); }));
    cases.push_back(MakeCaseSpec(
        "uma-memo-xmem", "memory", "uma,write-watch", kGpuXmemDeps, true, true, false,
        "XMem WriteWatch UMA memoization and GPU readback",
        []() { return RunXMemUmaMemoOracle(); }));
    cases.push_back(MakeCaseSpec(
        "uma-windowed-srv-backing", "memory", "uma,srv-backing", kDepGpu, true, true, false,
        "Windowed SRV backing oracle",
        []() { return RunWindowedSrvBacking(); }));
    cases.push_back(MakeCaseSpec(
        "uma-physical-xmem-srv-backing", "memory", "uma,srv-backing", kGpuXmemDeps, true, true, false,
        "Physical XMem SRV backing alias oracle",
        []() { return RunPhysicalXMemSrvBacking(); }));
    cases.push_back(MakeCaseSpec(
        "uma-large-ring-partial-range-replay", "memory", "uma,ranges", kDepGpu, true, true, false,
        "Large >4 MiB ring partial-range block epochs and closed command-list replay",
        []() { return RunLargeRingPartialRangeAndReplay(); }));
    cases.push_back(MakeCaseSpec(
        "uma-directstorage-wakeup-reclaim", "memory", "uma,ranges", kDepGpu, true, true, false,
        "DirectStorage dirty-range wakeup and surgical GPU-written reclaim",
        []() { return RunDirectStorageWakeupAndGpuWrittenReclaim(); }));
    cases.push_back(MakeCaseSpec(
        "uma-wb-hash-table-cache-large-ww-ring", "memory", "uma,ranges,write-watch", kGpuXmemDeps, true, true, false,
        "Fast WB hash parity, SimpleTableCache handle-agnostic memo, and >4 MiB XMem WW ring",
        []() { return RunWbHashTableCacheAndLargeWwRing(); }));
    cases.push_back(MakeCaseSpec(
        "uma-table-cache-ro-subset-avx2", "memory", "uma,ranges,ro-guard", kDepGpu, true, true, false,
        "AVX2 WC hash, SimpleTableCache same-list skip, non-gap-merge, and RO-split WB",
        []() { return RunUmaTableCacheRoSubsetAndAvx2(); }));
    cases.push_back(MakeCaseSpec(
        "uma-journal-out-of-order-and-gen-parity", "memory", "uma,journal", kDepGpu, true, true, false,
        "Out-of-order deferred SRV/UAV journal, ListDeferredBucket generation parity, and dom=2 subPageHashes",
        []() { return RunUmaJournalOutOfOrderAndGenParity(); }));

    using pc_compat::test_runner::CaseContext;
    using pc_compat::test_runner::CaseResult;
    using pc_compat::test_runner::CaseSpec;

    auto runWithDevice = [](auto fn) {
        return [fn](const CaseContext&) -> CaseResult {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            if (!CreateOracleD3D12Device(device)) {
                return CaseResult::Blocked("D3D12CreateDevice unavailable");
            }
            return fn(device.Get());
        };
    };

    cases.push_back(CaseSpec{
        "p02-uma-summary-refresh", "memory", "p02,uma",
        kDepGpu, true, true, false,
        "P02 TableResourceAccessSummary refresh coalescing, dedup, fail-closed guards, and deferred-write TLS",
        runWithDevice([](ID3D12Device* dev) {
            return pc_compat::tests::memory::RunP02UmaSummaryRefreshOracle(dev);
        })});
    cases.push_back(CaseSpec{
        "r09-alias-prefilter-and-bounded-cap", "memory", "r09,alias,readback",
        kDepGpu, true, true, false,
        "R09 tiled self-alias pre-filter, conflict soundness, cross-alias copy, and >1 MiB exactRbCount cache",
        runWithDevice([](ID3D12Device* dev) {
            return pc_compat::tests::memory::RunR09AliasPreFilterAndBoundedCapOracle(dev);
        })});
    cases.push_back(CaseSpec{
        "p04-compute-root-buffer-epoch", "memory", "p04,compute",
        kDepGpu, true, true, false,
        "P04 ResolveComputeRootGpuVa BufferMutationEpoch texture immunity and buffer invalidation",
        runWithDevice([](ID3D12Device* dev) {
            return pc_compat::tests::memory::RunP04ComputeRootBufferEpochOracle(dev);
        })});
    cases.push_back(CaseSpec{
        "p07-domain-split-epoch-and-multi-binding", "memory", "p07,registry",
        kDepCpu, true, true, false,
        "P07 domain-split buffer/texture epochs, multi-binding lookup, and projected buffer removal",
        [](const CaseContext&) {
            return pc_compat::tests::memory::RunP07DomainSplitEpochAndMultiBindingOracle();
        }});
    cases.push_back(CaseSpec{
        "p07-concurrent-aba-remap-stress", "memory", "p07,registry",
        kDepCpu, true, true, false,
        "P07 concurrent registry ABA remap stress and lock-free snapshot consistency",
        [](const CaseContext&) {
            return pc_compat::tests::memory::RunP07ConcurrentAbaRemapStressOracle();
        }});
    cases.push_back(CaseSpec{
        "m05-r08-p08-budget-attribution-and-residency", "memory", "m05,r08,p08,budget",
        kDepGpu, true, true, false,
        "M05/R08/P08 per-consumer attribution, zero-double-count guard, WDDM residency priority, and over-target telemetry",
        runWithDevice([](ID3D12Device* dev) {
            return pc_compat::tests::memory::RunM05R08P08BudgetAttributionAndResidencyOracle(dev);
        })});
}

} // namespace pc_compat::uma_coherency_test
