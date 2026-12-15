#include "../integration/uma_coherency_common.h"
#include "../fixtures/device_fixture.h"
#include "../../memory/resource_alias_manager.h"
#include "../../srv_backing/srv_backing_formats.h"

#include <cstddef>

// Behavioral coverage: shared graphics descriptor-table scan reuse, half-view
// and cross-thread CBV active sharing, root pool concurrent retirement,
// scatter-mapped root SRV/UAV views and refresh, overlapping/multi-writer root
// buffer aliases, backward MEM_MAPPED + RO-split root pool walk, UAV-SRV
// disjoint suffix GPU readback, runtime gpuWritten eviction,
// and the 500k/294912 split-heap descriptor allocator wide-zone isolation
// contract (formerly Phase 11A, 26, and Phase 30 Parts H/I/K/N7b/N7c/N7e/N8).

namespace pc_compat::scarlett_compute {
// Only the test-variant pool object defines this one-shot fault.
extern thread_local unsigned failUmaRootUploadOrdinal;
}

namespace pc_compat::uma_coherency_test {
namespace {

// A cache hit and cache eviction must not alter the owner's lifetime accounting.
int RunAliasNativeCharge()
{
    using Microsoft::WRL::ComPtr;
    constexpr UINT64 bytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return ReturnTestBlocked("H08 needs a D3D12 device");
    auto budget = std::make_shared<PhysicalMemoryAccount>();
    const auto life = std::make_shared<int>(0);
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> source;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&source))))
        return ReturnTestBlocked("H08 source buffer unavailable");
    auto& aliases = memory::ResourceAliasManager::Instance();
    const auto counts = [&]() {
        return std::array<UINT64, 2>{budget->Snapshot().PoolBytes(
            PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Card),
            budget->SnapshotLiveSubBreakdown().intL1AliasMgrBytes};
    };
    const std::array<UINT64, 2> empty{}, charged{bytes, bytes};
    if (counts() != empty) return kTestRcFail;
    auto held = aliases.GetOrCreateShadowUavTwin(device.Get(), life, budget, source.Get(), desc);
    if (!held || held.Get() == source.Get()) return kTestRcFail;
    auto cached = aliases.GetOrCreateShadowUavTwin(device.Get(), life, budget, source.Get(), desc);
    // Exercise the tracker metadata independently of command submission.
    auto& tracker = GpuWrittenResourceTracker::Instance();
    tracker.MarkWritten(held.Get(), 16u, 32u);
    const auto writerEpoch = tracker.QueryWriteEpoch(held.Get());
    const bool one = cached.Get() == held.Get() && counts() == charged &&
        ScarlettBackingBudgetTag::AttachGpuWriteTracking(held.Get()) == S_FALSE;
    cached.Reset();
    aliases.EraseShadowTwinsForSource(source.Get());
    const auto removed = counts();
    const bool writerRetained = writerEpoch != 0ull && tracker.QueryWriteEpoch(held.Get()) == writerEpoch;
    held.Reset();
    const auto last = counts();
    const bool ok = one && writerRetained && removed == charged && last == empty;
    std::printf("%s: H08 native alias hit=%u writerRetained=%u afterErase=%llu/%llu afterRelease=%llu/%llu\n",
        ok ? "PASS" : "FAIL", one ? 1u : 0u, writerRetained ? 1u : 0u, removed[0], removed[1], last[0], last[1]);
    return ok ? kTestRcPass : kTestRcFail;
}

int RunAliasBufferFootprint()
{
    using Microsoft::WRL::ComPtr;
    constexpr UINT64 logical = 4096ull, unit = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return ReturnTestBlocked("H11 needs a D3D12 device");
    auto registry = ScarlettResourceAddressRegistry::Create();
    if (!registry) return ReturnTestBlocked("H11 needs an address registry");
    auto budget = std::make_shared<PhysicalMemoryAccount>();
    const auto life = std::make_shared<int>(0);
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, logical, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    struct Block {
        void* p;
        ~Block() { if (p) VirtualFree(p, 0, MEM_RELEASE); }
    } block{VirtualAlloc(nullptr, logical, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)};
    if (!block.p) return ReturnTestBlocked("H11 title storage unavailable");
    memory::ResourceAliasManager aliases; // Isolate the test's cache and teardown.
    const UINT64 va = reinterpret_cast<UINT64>(block.p);
    if (!aliases.MaterializeUmaUavBacking(device.Get(), life, budget, registry.get(), va,
            desc.Dimension, desc, logical, nullptr, [](ID3D12Resource&) noexcept {}))
        return kTestRcFail;
    ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    if (!registry->ResolveAny(va, resolved) || !resolved.native || !resolved.exactBase)
        return kTestRcFail;
    const auto counts = [&]() {
        return std::array<UINT64, 2>{budget->Snapshot().PoolBytes(
            PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Card), budget->SnapshotLiveSubBreakdown().intL1AliasMgrBytes};
    };
    const auto nativeDesc = resolved.native->GetDesc();
    const UINT64 actual = device->GetResourceAllocationInfo(0u, 1u, &nativeDesc).SizeInBytes;
    const auto one = counts();
    const UINT64 window = resolved.backingBytes;
    auto twin = aliases.GetOrCreateShadowUavTwin(device.Get(), life, budget, resolved.native.Get(), desc);
    if (!twin) return kTestRcFail;
    const auto both = counts();
    aliases.EraseShadowTwinsForSource(resolved.native.Get());
    twin.Reset();
    aliases.ReleaseForDevice(device.Get());
    const auto held = counts();
    resolved = {};
    const auto last = counts();
    const std::array<UINT64, 2> once{unit, unit}, twice{2 * unit, 2 * unit}, empty{};
    const bool ok = window == logical && nativeDesc.Width == logical && actual == unit &&
        one == once && both == twice && held == once && last == empty;
    std::printf("%s: H11 logical=%llu native=%llu physical=%llu counts=%llu/%llu/%llu/%llu\n",
        ok ? "PASS" : "FAIL", window, nativeDesc.Width, actual, one[0], both[0], held[0], last[0]);
    return ok ? kTestRcPass : kTestRcFail;
}

int RunTwinAllocationOwner()
{
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return ReturnTestBlocked("H12 needs a D3D12 device");
    const D3D12_FEATURE_DATA_FORMAT_SUPPORT requested{DXGI_FORMAT_R9G9B9E5_SHAREDEXP};
    auto support = requested;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D))
        return ReturnTestBlocked("H12 needs a native RGB9E5 texture");
    auto a = std::make_shared<PhysicalMemoryAccount>(), b = std::make_shared<PhysicalMemoryAccount>();
    struct RestorePrimary {
        std::shared_ptr<PhysicalMemoryAccount> prior;
        ~RestorePrimary() { PhysicalMemoryAccount::SetPrimaryAccount(prior); }
    } restore{PhysicalMemoryAccount::GetPrimaryAccount()};
    auto& twins = srv_backing::CrossFormatAliasTwinRegistry::Instance();
    struct Entry {
        srv_backing::CrossFormatAliasTwinRegistry& twins;
        ComPtr<ID3D12Resource> source, twin;
        ~Entry() { if (source) twins.OnSourceDestroyed(source.Get()); }
    } first{twins}, second{twins};
    const D3D12_RESOURCE_DESC srcDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 1ull, 1u, 1u, 1u,
        DXGI_FORMAT_R32_UINT, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const auto create = [&](const std::shared_ptr<PhysicalMemoryAccount>& owner, Entry& e) {
        PhysicalMemoryAccount::SetPrimaryAccount(owner);
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &srcDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&e.source)))) return false;
        D3D12_RESOURCE_DESC view{};
        return twins.GetOrCreateTwin(device.Get(), e.source.Get(), e.source->GetDesc(),
            DXGI_FORMAT_R9G9B9E5_SHAREDEXP, e.twin, view) && e.twin;
    };
    if (!create(a, first) || !create(b, second)) return kTestRcFail;
    const auto counts = [&]() {
        return std::array<UINT64, 2>{a->Snapshot().PoolBytes(
            PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Card), b->Snapshot().PoolBytes(
            PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Card)};
    };
    const auto expected = first.twin->GetDesc();
    const UINT64 nativeBytes = device->GetResourceAllocationInfo(0u, 1u, &expected).SizeInBytes;
    const auto owners = counts();
    twins.OnSourceDestroyed(first.source.Get());
    const auto stillHeld = counts();
    first.twin.Reset(); // B is still primary and owns an independent live allocation.
    const auto firstGone = counts();
    twins.OnSourceDestroyed(second.source.Get());
    second.twin.Reset();
    const auto last = counts();
    const std::array<UINT64, 2> both{nativeBytes, nativeBytes}, onlyB{0ull, nativeBytes}, empty{};
    const bool ok = nativeBytes && nativeBytes != UINT64_MAX && owners == both && stillHeld == both &&
        firstGone == onlyB && last == empty;
    std::printf("%s: H12 expected=%llu A/B=%llu/%llu held=%llu/%llu releaseA=%llu/%llu final=%llu/%llu\n",
        ok ? "PASS" : "FAIL", nativeBytes, owners[0], owners[1], stillHeld[0], stillHeld[1],
        firstGone[0], firstGone[1], last[0], last[1]);
    return ok ? kTestRcPass : kTestRcFail;
}

// Graphics shared descriptor table scan reuse oracle.
int RunGfxSharedTableScan()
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

    constexpr UINT kLogicalSlots = 128u;
    constexpr UINT kOverflowTable = 80u;
    std::array<Bridge::CpuMirrorToken, kLogicalSlots> tokens{};
    const auto base = reinterpret_cast<UINT64>(tokens.data());
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(63u, 0u);
    Bridge::HeapOptions opts{};
    opts.xboxCpu = {base, inc};
    opts.xboxGpu = {base, inc};
    opts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kLogicalSlots,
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

    // The old native table still binds the selected mip/slice after the
    // title replaces its SRV. A direct table continues to use the title view.
    const D3D12_HEAP_PROPERTIES depthHeap{D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC depthDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 16ull, 16u, 2u, 3u,
        DXGI_FORMAT_R32_TYPELESS, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    ComPtr<ID3D12Resource> depth;
    if (FAILED(device->CreateCommittedResource(&depthHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&depth)))) {
        std::puts("FAIL: DESC-02 depth array creation");
        return 1;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC depthSrv{};
    depthSrv.Format = DXGI_FORMAT_R32_FLOAT;
    depthSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    depthSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    depthSrv.Texture2DArray = {1u, 2u, 1u, 1u, 0u, 0.0f};
    const UINT64 leaseTitle = base + UINT64{kOverflowTable} * inc;
    const D3D12_CPU_DESCRIPTOR_HANDLE depthSlot{static_cast<SIZE_T>(leaseTitle + inc)};
    D3D12_GPU_DESCRIPTOR_HANDLE leaseGpu{};
    ComPtr<Bridge::DynamicTableLease> lease;
    if (FAILED(bridge.CreateUnorderedAccessView(uavBufA.Get(), nullptr, &uav, {leaseTitle})) ||
        FAILED(bridge.CreateShaderResourceView(depth.Get(), &depthSrv, depthSlot)) ||
        FAILED(bridge.ResolveGpuTableForTranslated(leaseTitle, 2u, leaseGpu, nullptr, nullptr, nullptr,
            &lease, /*requireFullSpan=*/true)) ||
        !lease || !lease->ResourceAccessSummary() || !lease->ResourceAccessSummary()->hasCompleteTextureAccess) {
        std::puts("FAIL: DESC-02 retained native texture and UAV table publication");
        return 1;
    }
    const auto oldMirror = ScanTableAliasAccess(&bridge, leaseTitle, 2u, nullptr, true, true);
    if (oldMirror.textures.size() != 1u || !oldMirror.complete) {
        std::puts("FAIL: DESC-02 initial depth mirror coverage");
        return 1;
    }
    depthSrv.Texture2DArray = {0u, 1u, 0u, 1u, 0u, 0.0f};
    if (FAILED(bridge.CreateShaderResourceView(nullptr, &depthSrv, depthSlot)) ||
        FAILED(bridge.CreateShaderResourceView(depth.Get(), &depthSrv, {leaseTitle + UINT64{2} * inc}))) {
        std::puts("FAIL: DESC-02 depth mirror replacement");
        return 1;
    }
    AliasTableAccess leaseAccess;
    ScanTableAliasAccessInto(&bridge, leaseTitle, 2u, nullptr, true, true, {}, leaseAccess, nullptr, lease.Get());
    if (!leaseAccess.complete || leaseAccess.writers != oldMirror.writers || leaseAccess.textures.size() != 1u ||
        leaseAccess.textures.front().resource.Get() != depth.Get() ||
        leaseAccess.textures.front().firstMip != 1u || leaseAccess.textures.front().mipCount != 2u ||
        leaseAccess.textures.front().firstSlice != 1u || leaseAccess.textures.front().sliceCount != 1u ||
        leaseAccess.textures.front().write) {
        std::puts("FAIL: DESC-02 retained depth window was replaced by mutable title descriptors");
        failed = true;
    }
    ScanTableAliasAccessInto(&bridge, leaseTitle, 1u, nullptr, true, true, {}, leaseAccess, nullptr, lease.Get());
    const auto currentMirror = ScanTableAliasAccess(&bridge, leaseTitle, 2u, nullptr, false, true);
    if (!leaseAccess.complete || !leaseAccess.textures.empty() || !currentMirror.textures.empty()) {
        std::puts("FAIL: DESC-02 certified prefix or direct title mirror changed coverage");
        failed = true;
    }
    ScanTableAliasAccessInto(&bridge, leaseTitle, 3u, nullptr, false, true, {}, leaseAccess, nullptr, lease.Get());
    if (leaseAccess.textures.size() != 1u || leaseAccess.textures.front().firstMip != 0u ||
        leaseAccess.textures.front().firstSlice != 0u) {
        std::puts("FAIL: DESC-02 short summary hid the live tail SRV");
        failed = true;
    }

    if (!failed) {
        std::puts("PASS: DESC-02 table scan reuse, retained depth windows, and structured UAV counter coverage");
    }
    return failed ? 1 : 0;
}

// Half-view and cross-thread CBV active sharing oracle.
int RunHalfViewAndCrossThreadCbvActiveSharing()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) || !device) {
        return ReturnTestSkip("DESC-SHARE-01 D3D12CreateDevice unavailable");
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
        return ReturnTestSkip("DESC-SHARE-01 incompatible descriptor increment");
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
    // Explicit half slots can extend the table, but not past the guest heap.
    const UINT64 extendedHandle = tblHandle + inc;
    const std::array<uint32_t, 1u> extendedHalfSlot{1u};
    const std::array<uint32_t, 1u> outOfBoundsHalfSlot{kLogicalSlots - (tblIdx + 1u)};
    D3D12_GPU_DESCRIPTOR_HANDLE gpuExtended{};
    ComPtr<Bridge::DynamicTableLease> extendedLease;
    UINT resolved = 0u;
    if (FAILED(bridge.CreateShaderResourceView(structBuf.Get(), &typedHalfSrv,
                    {static_cast<SIZE_T>(extendedHandle + inc)})) ||
        FAILED(bridge.ResolveGpuTableForTranslated(extendedHandle, 1u, gpuExtended, nullptr, nullptr, nullptr,
                    &extendedLease, true, true, extendedHalfSlot, &resolved)) ||
        !extendedLease || resolved != 2u || extendedLease->Count() != 2u ||
        bridge.ResolveGpuTableForTranslated(extendedHandle, 1u, gpuExtended, nullptr, nullptr, nullptr,
                    &extendedLease, true, true, outOfBoundsHalfSlot, &resolved) != E_INVALIDARG ||
        extendedLease || gpuExtended.ptr || resolved) {
        std::puts("FAIL: DESC-SHARE-01 explicit half slots must extend the table within the heap");
        return 1;
    }
    std::puts("PASS: DESC-SHARE-01 cross-thread CBV L2 immediate publish and half-view active lease sharing");
    return 0;
}

// UmaRootBufferPool concurrent retirement under GPU fence.
int RunRootPoolConcurrentRetirement()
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
        return ReturnTestSkip("ROOT-RETIRE native D3D12 device unavailable");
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
    const bool ok = successes.load() >= 48u && invalid.load() == 0;
    std::printf("%s: ROOT-RETIRE concurrent lookup successes=%u invalid=%u\n",
                ok ? "PASS" : "FAIL", successes.load(), invalid.load());
    if (!ok) return 1;

    // The held prefix spans all three regular candidate batches needed to
    // age a fresh entry. A bounded walk reaches the cold suffix on a later batch.
    constexpr size_t heldCount = 3u * 64u;
    constexpr SIZE_T stride = static_cast<SIZE_T>(tile * 2u);
    auto* const reservation = static_cast<std::byte*>(VirtualAlloc(
        nullptr, (heldCount + 1u) * stride, MEM_RESERVE, PAGE_NOACCESS));
    if (!reservation) return 1;
    struct ReservationGuard {
        void* base;
        ~ReservationGuard() { VirtualFree(base, 0, MEM_RELEASE); }
    } reservationGuard{reservation};
    UmaRootBufferPool runtimePool(tile);
    std::array<ComPtr<ID3D12Resource>, heldCount> held{};
    for (size_t i = 0u; i <= heldCount; ++i) {
        void* const part = reservation + i * stride;
        if (VirtualAlloc(part, static_cast<SIZE_T>(tile), MEM_COMMIT, PAGE_READONLY) != part) return 1;
        ResolvedRootGpuVa out{};
        if (!runtimePool.ResolveWithBounds(nullptr, 0ull, device.Get(), reinterpret_cast<UINT64>(part),
                D3D12_ROOT_PARAMETER_TYPE_SRV, tile, out) || !out.resource) {
            std::puts("FAIL: ROOT-RETIRE runtime pool entry initialization");
            return 1;
        }
        if (i < heldCount) held[i] = std::move(out.resource);
    }
    if (runtimePool.GetStats().activeBuffers != heldCount + 1u ||
        runtimePool.TrimColdEntries(2000ull) != 0ull ||
        runtimePool.TrimColdEntries(4000ull) != 0ull ||
        runtimePool.TrimColdEntries(6000ull) != 0ull) {
        std::puts("FAIL: ROOT-RETIRE regular trim reached past the bounded prefix");
        return 1;
    }
    for (size_t i = 0u; i <= heldCount && runtimePool.GetStats().activeBuffers == heldCount + 1u; ++i) {
        runtimePool.TrimColdEntries(8000ull + i * 2000ull);
    }
    if (runtimePool.GetStats().activeBuffers != heldCount) {
        std::puts("FAIL: ROOT-RETIRE resumed trim did not find the cold suffix");
        return 1;
    }
    held.back().Reset();
    if (runtimePool.TrimColdEntries(0ull, /*allocationFailed=*/true) == 0ull ||
        runtimePool.GetStats().activeBuffers != heldCount - 1u) {
        std::puts("FAIL: ROOT-RETIRE emergency trim did not search the held prefix to its end");
        return 1;
    }
    return 0;
}

// Historical ID: Phase 11A (scatter-mapped 64 KiB views >6 MiB, +5 MiB refresh, RO split, SRV/UAV split, SEC_RESERVE clamp).
int RunRootBufferScatterViewsAndRefresh()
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
        return ReturnTestSkip("PHASE11A-ROOT-SRV native D3D12 device unavailable");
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
        return ReturnTestSkip("PHASE11A-ROOT-SRV VirtualAlloc2/MapViewOfFile3 unavailable");
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    test_fixtures::ScopedHandle eventGuard{fenceEvent};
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
            FAILED(pc_compat::WaitForFenceProgress(fence.Get(), fenceVal, 10000u, device.Get()))) {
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
    test_fixtures::ScopedHandle sectionGuard{section};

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

// Historical ID: Phase 26 (exact root lookup, IA/Root projections, 12-alias lookup, wide-span lookup, GPU alias propagation).
int RunRootRefreshAndOverlappingAliases(bool rootLookupOnly = false)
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
        return ReturnTestSkip("PHASE26 native D3D12 device unavailable");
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
        if (FAILED(pc_compat::WaitForFenceProgress(fence.Get(), fenceValue, 5000u, device.Get()))) return false;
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

// Historical ID: Phase 26 (multi-writer GPU buffer aliases with projected offsets and newer Map binding).
int RunMultiWriterBufferAliases()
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

// Historical ID: Phase 30 Part K (Round 21/23 DESC_POOL OOM, D01 500k/294912 boundary).
// Pure CPU contract verifying 500k split-heap ResolveDynamicSlotCount == 294,912,
// wide-zone [0, 3*capacity/8) isolation, TriggerPressureDrain canSatisfy probing,
// post-drain small-hole spillover preserving all 90 x 258-slot wide runs, and full coalescing.
int RunDescriptorAllocator500kWideZone()
{
    // Part K (Round 21/23 DESC_POOL OOM): Verify 500k split-heap ResolveDynamicSlotCount
    // reserves 294,912 dynamic slots (DirectVisibleCount = 205,087), high-end
    // small leases refuse to invade the low-end wide zone [0, 3*capacity/8) before
    // PressureDrain, TriggerPressureDrain's canSatisfy waits for high-zone headroom,
    // and post-drain spillover prefers <=128 holes over splitting 258-slot wide holes.
    {
        using Pool = pc_compat::ScarlettDescriptorBridge::DynamicTablePool;
        const UINT resolved500k =
            pc_compat::ScarlettDescriptorBridge::ResolveDynamicSlotCount(500000u, 1245184u);
        if (resolved500k != 294912u) {
            std::printf("FAIL: PHASE30 Part K1 ResolveDynamicSlotCount(500000)=%u (expected 294912)\n",
                resolved500k);
            return 1;
        }

        Pool pool;
        constexpr UINT kBase = 205087u;
        constexpr UINT kCap = 294912u;
        constexpr UINT kWideEnd = ((kCap * 3u) >> 3u) & ~255u; // 110,592
        pool.Init(kBase, kCap);

        // 1) Populate low-end wide zone with 180 x 258-slot wide leases and free every
        // other wide lease (90 x 258-slot holes = 23,220 free slots in [0, kWideEnd)).
        std::vector<std::pair<UINT, UINT>> wideLeases;
        wideLeases.reserve(180u);
        for (UINT i = 0u; i < 180u; ++i) {
            UINT b = 0u;
            if (!pool.AllocateDynamicSlice(258u, b) ||
                b >= kBase + kWideEnd) {
                std::printf("FAIL: PHASE30 Part K2 wide alloc %u failed (b=%u)\n", i, b);
                return 1;
            }
            wideLeases.emplace_back(b, 258u);
        }
        // Also place a 64-slot small hole inside the wide zone (guarded by live wide runs).
        UINT smallGuardHole = 0u;
        UINT wideGuardAfter = 0u;
        if (!pool.AllocateDynamicSlice(64u, smallGuardHole) ||
            !pool.AllocateDynamicSlice(258u, wideGuardAfter) ||
            wideGuardAfter >= kBase + kWideEnd) {
            std::puts("FAIL: PHASE30 Part K2 wide-zone small hole setup failed");
            return 1;
        }
        wideLeases.emplace_back(wideGuardAfter, 258u);
        for (size_t i = 0u; i < 180u; i += 2u) {
            pool.ReleaseDynamicSlice(wideLeases[i].first, wideLeases[i].second);
            wideLeases[i].second = 0u;
        }
        pool.ReleaseDynamicSlice(smallGuardHole, 64u);

        // 2) Fill the entire high zone [kWideEnd, kCap) = 172,032 slots with 32-slot leases.
        const UINT highZoneSlots = kCap - kWideEnd;
        const UINT highCount = highZoneSlots / 32u;
        std::vector<UINT> highLeases;
        highLeases.reserve(highCount);
        for (UINT i = 0u; i < highCount; ++i) {
            UINT b = 0u;
            if (!pool.AllocateDynamicSlice(32u, b,
                    /*fromHighEnd=*/true, nullptr, /*allowWideZoneSpill=*/false) ||
                b < kBase + kWideEnd) {
                std::printf("FAIL: PHASE30 Part K2 high fill %u failed (b=%u)\n", i, b);
                return 1;
            }
            highLeases.push_back(b);
        }

        // 3) High zone is now 100% full while wide zone has >23k free slots.
        // A 26-slot fromHighEnd request with allowWideZoneSpill=false MUST fail instead of
        // jumping into [0, kWideEnd) and chewing a 258-slot wide hole down to 232!
        UINT probeBase = 0u;
        if (pool.AllocateDynamicSlice(26u, probeBase,
                /*fromHighEnd=*/true, nullptr, /*allowWideZoneSpill=*/false)) {
            std::printf("FAIL: PHASE30 Part K2 pass-1 high-end alloc invaded wide zone at %u\n", probeBase);
            return 1;
        }

        // 4) Outer bridge pattern (as in ResolveGpuTableForTranslated): the first
        // attempt above already failed with spill disabled. PressureDrain MUST be
        // invoked outside the pool mutex, canSatisfy MUST initially report false
        // (wide zone alone does not satisfy high-zone protection) and flip true
        // after freeing one 32-slot high-zone lease, and the retry MUST place the
        // 26-slot lease cleanly in the high zone without touching any wide hole.
        struct DrainProbeCtx {
            Pool* pool = nullptr;
            UINT releaseBase = 0u;
            bool called = false;
            bool unlocked = false;
            bool canSatisfyBefore = true;
            bool canSatisfyAfter = false;
        } drainCtx{&pool, highLeases.back(), false, false, true, false};
        Pool::s_pressureDrainCtx.store(&drainCtx, std::memory_order_release);
        Pool::s_pressureDrainFn.store(
            +[](void* ctx, UINT, Pool::CanSatisfyFn canSat, void* canSatCtx) noexcept {
                auto& d = *static_cast<DrainProbeCtx*>(ctx);
                d.called = true;
                d.unlocked = d.pool->mutex.try_lock();
                if (d.unlocked) d.pool->mutex.unlock();
                d.canSatisfyBefore = canSat ? canSat(canSatCtx) : false;
                d.pool->ReleaseDynamicSlice(d.releaseBase, 32u);
                d.canSatisfyAfter = canSat ? canSat(canSatCtx) : false;
            },
            std::memory_order_release);
        UINT drainedBase = 0u;
        bool drainedOk = false;
        {
            const bool drained = Pool::TriggerPressureDrain(26u, &pool, /*fromHighEnd=*/true);
            drainedOk = pool.AllocateDynamicSlice(
                26u, drainedBase, /*fromHighEnd=*/true);
            if (drained) pool.RecordPressureDrainResult(drainedOk);
        }
        Pool::s_pressureDrainFn.store(nullptr, std::memory_order_release);
        Pool::s_pressureDrainCtx.store(nullptr, std::memory_order_release);
        if (!drainedOk || !drainCtx.called || !drainCtx.unlocked || drainCtx.canSatisfyBefore ||
            !drainCtx.canSatisfyAfter || drainedBase < kBase + kWideEnd) {
            std::printf("FAIL: PHASE30 Part K2 pressure drain guard failed "
                "(ok=%u called=%u unlocked=%u before=%u after=%u base=%u)\n",
                drainedOk ? 1u : 0u, drainCtx.called ? 1u : 0u, drainCtx.unlocked ? 1u : 0u,
                drainCtx.canSatisfyBefore ? 1u : 0u, drainCtx.canSatisfyAfter ? 1u : 0u, drainedBase);
            return 1;
        }
        highLeases.back() = drainedBase; // 26 slots live, 6-slot remainder in high zone

        // 5) Post-drain spillover (allowWideZoneSpill=true) MUST pick the 64-slot small hole
        // (<=128) in the wide zone instead of splitting a 258-slot wide hole!
        UINT spillBase = 0u;
        if (!pool.AllocateDynamicSlice(26u, spillBase,
                /*fromHighEnd=*/true, nullptr, /*allowWideZoneSpill=*/true) ||
            spillBase < smallGuardHole || spillBase + 26u > smallGuardHole + 64u) {
            std::printf("FAIL: PHASE30 Part K2 spillover split wide run instead of 64-slot hole "
                "(spillBase=%u expected within [%u,%u))\n",
                spillBase, smallGuardHole, smallGuardHole + 64u);
            return 1;
        }
        // Verify all 90 x 258-slot wide holes are STILL 100% intact!
        std::vector<UINT> reallocatedWide;
        reallocatedWide.reserve(90u);
        for (UINT i = 0u; i < 90u; ++i) {
            UINT wb = 0u;
            if (!pool.AllocateDynamicSlice(258u, wb) || wb >= kBase + kWideEnd) {
                std::printf("FAIL: PHASE30 Part K2 wide hole %u damaged (wb=%u)\n", i, wb);
                return 1;
            }
            reallocatedWide.push_back(wb);
        }

        // Release everything and verify full coalescing.
        pool.ReleaseDynamicSlice(spillBase, 26u);
        for (UINT wb : reallocatedWide) pool.ReleaseDynamicSlice(wb, 258u);
        for (const auto& [b, cnt] : wideLeases) {
            if (cnt != 0u) pool.ReleaseDynamicSlice(b, cnt);
        }
        for (size_t i = 0u; i + 1u < highLeases.size(); ++i) {
            pool.ReleaseDynamicSlice(highLeases[i], 32u);
        }
        pool.ReleaseDynamicSlice(highLeases.back(), 26u);
        const auto finalSnap = pool.SnapshotTelemetry();
        if (finalSnap.freeSlots != kCap || finalSnap.largestFreeRun != kCap || finalSnap.liveLeaseCount != 0u) {
            std::printf("FAIL: PHASE30 Part K2 coalescing mismatch (free=%u maxRun=%u live=%u)\n",
                finalSnap.freeSlots, finalSnap.largestFreeRun, finalSnap.liveLeaseCount);
            return 1;
        }
    }

    std::puts("PASS: 500k/294912 split-heap descriptor allocator wide-zone isolation, PressureDrain, spillover, and coalescing verified");
    return kTestRcPass;
}

int CheckRootRefreshBatchAndRetry(DirectQueueFixture& fx, SIZE_T prefix, unsigned batches)
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::scarlett_compute;
    // A bounded UAV in the middle of a tile leaves a CPU-owned prefix.
    // Unlike a pure SRV, this entry is reused by earlier UAV lookups.
    constexpr SIZE_T page = UmaRootBufferPool::kCoherencyPageBytes;
    const SIZE_T tile = std::bit_ceil(prefix + UmaRootBufferPool::kMinTileBytes);
    const SIZE_T bytes = prefix + page;
    ScopedVirtualMem memory;
    if (!memory.Allocate(2u * tile)) return ReturnTestBlocked("Root refresh allocation failed");
    const UINT64 base = (reinterpret_cast<UINT64>(memory.ptr) + tile - 1u) & ~(tile - 1u);
    auto* const cpu = reinterpret_cast<std::byte*>(base);
    struct Disarm {
        UINT64 address, size;
        ~Disarm() { ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(address, size); }
    } disarm{base, tile};
    std::memset(cpu, 0x17, tile);
    UmaRootBufferPool pool(tile, 4u * tile);
    ResolvedRootGpuVa tail{}, resolved{};
    if (!pool.ResolveWithBounds(nullptr, 0, fx.device.Get(), base + prefix,
            D3D12_ROOT_PARAMETER_TYPE_UAV, UmaRootBufferPool::kMinTileBytes, tail) ||
        !tail.resource || tail.gpuVirtualAddress - tail.resource->GetGPUVirtualAddress() != prefix) {
        std::puts("FAIL: could not establish the GPU-owned tail of the root tile");
        return kTestRcFail;
    }
    const auto refreshes = pool.GetStats().cpuRefreshes;
    std::memset(cpu, 0x91, bytes); // The last page is GPU-owned: do not upload it.
    d3d12_internal::MarkDirectStorageDirtyRange(base, bytes);
    const auto resolve = [&](D3D12_ROOT_PARAMETER_TYPE type) {
        return pool.Resolve(fx.device.Get(), base, type, resolved);
    };
    // Failure must reach the caller, not retry implicitly, publish hashes, or
    // move the GPU boundary. Either mistake makes the next attempt skip work.
    for (auto type : {D3D12_ROOT_PARAMETER_TYPE_UAV, D3D12_ROOT_PARAMETER_TYPE_SRV}) {
        failUmaRootUploadOrdinal = type == D3D12_ROOT_PARAMETER_TYPE_UAV ? batches : 1u;
        const bool accepted = resolve(type);
        const bool missedFault = std::exchange(failUmaRootUploadOrdinal, 0u) != 0u;
        if (accepted || missedFault || resolved.resource || resolved.gpuVirtualAddress ||
            pool.GetStats().cpuRefreshes != refreshes + batches - 1u) {
            std::printf("FAIL: root refresh failure not propagated: type=%u accepted=%u missed=%u\n",
                static_cast<unsigned>(type), unsigned(accepted), unsigned(missedFault));
            return kTestRcFail;
        }
    }
    // Restore one page of the failed batch to the original CPU bytes. The
    // previous copy really ran, so even this page must be refreshed on retry.
    std::memset(cpu + prefix - page, 0x17, page);
    d3d12_internal::MarkDirectStorageDirtyRange(base + prefix - page, page);
    if (!resolve(D3D12_ROOT_PARAMETER_TYPE_SRV) || resolved.resource.Get() != tail.resource.Get() ||
        resolved.gpuVirtualAddress != tail.resource->GetGPUVirtualAddress() ||
        pool.GetStats().cpuRefreshes != refreshes + batches ||
        !resolve(D3D12_ROOT_PARAMETER_TYPE_SRV) || pool.GetStats().cpuRefreshes != refreshes + batches) {
        std::puts("FAIL: dirty root retry did not upload exactly one batch");
        return kTestRcFail;
    }
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (!fx.CreateBuffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback) ||
        FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(fx.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                           IID_PPV_ARGS(&list)))) return kTestRcFail;
    test_fixtures::RecordCopyCommonBufferToReadback(list.Get(), readback.Get(), 0, tail.resource.Get(), 0, bytes);
    if (FAILED(list->Close())) return kTestRcFail;
    ID3D12CommandList* exec[]{list.Get()};
    fx.queue->ExecuteCommandLists(1u, exec);
    if (!fx.WaitQueue()) return kTestRcFail;
    std::vector<std::byte> expected(bytes, std::byte{0x17});
    std::fill_n(expected.begin(), prefix - page, std::byte{0x91});
    size_t mismatch = 0;
    if (test_fixtures::CompareReadbackBufferBytes(readback.Get(), expected, &mismatch) != S_OK) {
        std::printf("FAIL: root refresh GPU byte mismatch at %zu\n", mismatch);
        return kTestRcFail;
    }
    return kTestRcPass;
}

int RunRootRefreshBatchAndRetry()
{
    DirectQueueFixture fx;
    if (!fx.Init()) return ReturnTestBlocked("Root refresh device/queue init failed");
    constexpr SIZE_T mib = 1024u * 1024u;
    for (SIZE_T bytes : {mib, 4u * mib, 4u * mib + 4096u}) {
        const int rc = CheckRootRefreshBatchAndRetry(fx, bytes, bytes <= 4u * mib ? 1u : 2u);
        if (rc != kTestRcPass) {
            std::printf("Root refresh prefix: %zu bytes\n", bytes);
            return rc;
        }
    }
    return kTestRcPass;
}

// Historical ID: Phase 30 Parts H (R17), I (R18/R19), N7b (R25), N7c (R25c), N7e (R25d), and N8 (R26).
// UmaRootBufferPool backward MEM_MAPPED + RO-split walk, UAV-SRV disjoint suffix
// real-GPU readback, dead unmapped gpuWritten eviction, 1 MiB centered runtime SRV
// window, and MEM_RESERVE/decommit gpuWritten survival across >10k useSeq.
int RunRootPoolMemMappedSplitAndEviction()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;

    DirectQueueFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("Root pool fixture device/queue init failed");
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
        if (!fnVirtualAlloc2 || !fnMapViewOfFile3) {
            return ReturnTestSkip("VirtualAlloc2/MapViewOfFile3 unavailable");
        }
        {
            constexpr SIZE_T kViewBytes = 65536u;
            constexpr SIZE_T kTotalViews = 6u; // [0]=hole, [1..4]=mapped 256 KiB island, [5]=hole
            constexpr SIZE_T kTotalBytes = kTotalViews * kViewBytes;
            HANDLE sec = CreateFileMappingW(
                INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u,
                static_cast<DWORD>(4u * kViewBytes), nullptr);
            test_fixtures::ScopedHandle secGuard{sec};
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
            const bool ok1 = pool.Resolve(fx.device.Get(), baseVa + 0x3D450ull, D3D12_ROOT_PARAMETER_TYPE_SRV, r1);
            const bool ok2 = pool.Resolve(fx.device.Get(), baseVa + 0x260E0ull, D3D12_ROOT_PARAMETER_TYPE_SRV, r2);
            const bool ok3 = pool.Resolve(fx.device.Get(), baseVa + 0x10000ull, D3D12_ROOT_PARAMETER_TYPE_SRV, r3);
            const bool ok4 = pool.Resolve(fx.device.Get(), baseVa + 0x4E000ull, D3D12_ROOT_PARAMETER_TYPE_SRV, r4);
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
        const bool okSrv1 = pool.Resolve(fx.device.Get(), baseVa + 0x10000ull, D3D12_ROOT_PARAMETER_TYPE_SRV, srv1);
        const auto statsAfterSrv = pool.GetStats();
        const bool okUav1 = pool.Resolve(fx.device.Get(), baseVa + 0x08000ull, D3D12_ROOT_PARAMETER_TYPE_UAV, uav1);
        // Mutate suffix CPU memory AFTER split and resolve suffixEntry -> RefreshCpuUpdatedSrvRange
        // MUST upload kSuffixUpdated to resource offset +0x10000 (NOT offset 0!).
        std::memcpy(baseBytes + 0x10000u, &kSuffixUpdated, sizeof(kSuffixUpdated));
        MarkDirectStorageDirtyRange(baseVa + 0x10000ull, 4096ull);
        const bool okSrv2 = pool.Resolve(fx.device.Get(), baseVa + 0x10000ull, D3D12_ROOT_PARAMETER_TYPE_SRV, srv2);
        const bool okPre = pool.Resolve(fx.device.Get(), baseVa + 0x02000ull, D3D12_ROOT_PARAMETER_TYPE_SRV, srvPre);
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
        if (!fx.CreateBuffer(64ull, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, rbI) ||
            FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocI.GetAddressOf()))) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocI.Get(), nullptr, IID_PPV_ARGS(listI.GetAddressOf())))) {
            return 2;
        }
        const UINT64 sufDstOff = srv2.gpuVirtualAddress - srv1.resource->GetGPUVirtualAddress();
        listI->CopyBufferRegion(rbI.Get(), 0ull, srv1.resource.Get(), 0ull, sizeof(uint32_t));
        listI->CopyBufferRegion(rbI.Get(), 16ull, srv1.resource.Get(), sufDstOff, sizeof(uint32_t));
        if (FAILED(listI->Close())) return 2;
        {
            ID3D12CommandList* exec[]{listI.Get()};
            fx.queue->ExecuteCommandLists(1u, exec);
            if (!fx.WaitQueue()) return 2;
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

        {
            using pc_compat::scarlett_compute::ResolvedRootGpuVa;
            using pc_compat::scarlett_compute::UmaRootBufferPool;
            constexpr UINT64 kTile = UmaRootBufferPool::kMinTileBytes;
            void* blkDead = VirtualAlloc(nullptr, static_cast<SIZE_T>(kTile), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            void* blkLive = VirtualAlloc(nullptr, static_cast<SIZE_T>(kTile), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            void* blkNew = VirtualAlloc(nullptr, static_cast<SIZE_T>(kTile), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            struct DeadUavGuard {
                void* a; void* b; void* c;
                ~DeadUavGuard() {
                    if (a) VirtualFree(a, 0, MEM_RELEASE);
                    if (b) VirtualFree(b, 0, MEM_RELEASE);
                    if (c) VirtualFree(c, 0, MEM_RELEASE);
                }
            } deadGuard{blkDead, blkLive, blkNew};
            if (!blkDead || !blkLive || !blkNew) return 2;

            // Each 64 KiB tile allocates 64 KiB + 64 KiB guard tail = 128 KiB (2 * kTile),
            // so 4 * kTile holds exactly 2 entries before evicting on the 3rd resolve.
            constexpr UINT64 kPoolCap = 4ull * kTile;
            UmaRootBufferPool pool(kTile, kPoolCap);
            ID3D12Resource* livePtr = nullptr;
            {
                ResolvedRootGpuVa outDead{};
                ResolvedRootGpuVa outLive{};
                if (!pool.Resolve(fx.device.Get(), reinterpret_cast<UINT64>(blkDead),
                        D3D12_ROOT_PARAMETER_TYPE_UAV, outDead) || !outDead.resource ||
                    !pool.Resolve(fx.device.Get(), reinterpret_cast<UINT64>(blkLive),
                        D3D12_ROOT_PARAMETER_TYPE_UAV, outLive) || !outLive.resource) {
                    std::puts("FAIL: PHASE30 Part N7b initial UAV resolves failed");
                    return 1;
                }
                livePtr = outLive.resource.Get();
            }
            // Unmap blkDead so it is a dead unmapped gpuWritten entry, then force capacity pressure.
            VirtualFree(blkDead, 0, MEM_RELEASE);
            deadGuard.a = nullptr;
            {
                ResolvedRootGpuVa outNew{};
                if (!pool.Resolve(fx.device.Get(), reinterpret_cast<UINT64>(blkNew),
                        D3D12_ROOT_PARAMETER_TYPE_UAV, outNew) || !outNew.resource) {
                    std::puts("FAIL: PHASE30 Part N7b third UAV resolve failed");
                    return 1;
                }
            }
            const auto st = pool.GetStats();
            ResolvedRootGpuVa checkLive{};
            const bool liveOk = pool.Resolve(fx.device.Get(), reinterpret_cast<UINT64>(blkLive),
                D3D12_ROOT_PARAMETER_TYPE_SRV, checkLive) && checkLive.resource.Get() == livePtr;
            if (!liveOk || st.activeBuffers != 2ull || st.activeBytes > kPoolCap) {
                std::printf("FAIL: PHASE30 Part N7b dead unmapped gpuWritten eviction failed "
                    "(liveOk=%u active=%llu bytes=%llu cap=%llu)\n",
                    liveOk ? 1u : 0u,
                    static_cast<unsigned long long>(st.activeBuffers),
                    static_cast<unsigned long long>(st.activeBytes),
                    static_cast<unsigned long long>(kPoolCap));
                return 1;
            }
        }

        {
            // Part N7c (R25c UmaRootBufferPool 1 MiB runtime SRV initial tile cap + centered
            // >= 768 KiB forward lookahead + >= 192 KiB backward walk).
            using pc_compat::scarlett_compute::ResolvedRootGpuVa;
            using pc_compat::scarlett_compute::UmaRootBufferPool;
            constexpr SIZE_T kAllocBytes = 3u * 1024u * 1024u;
            void* blk3m = VirtualAlloc(nullptr, kAllocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            struct Blk3mGuard {
                void* p;
                ~Blk3mGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); }
            } blk3mGuard{blk3m};
            if (!blk3m) return 2;
            std::memset(blk3m, 0x3C, kAllocBytes);

            const UINT64 baseVa = reinterpret_cast<UINT64>(blk3m);
            const UINT64 first1m = (baseVa + (1ull << 20) - 1ull) & ~((1ull << 20) - 1ull);
            const UINT64 probeVa = first1m + 0x90000ull; // 576 KiB into a 1 MiB tile -> forces centered window
            UmaRootBufferPool pool(1ull * 1024ull * 1024ull, 64ull * 1024ull * 1024ull);
            ResolvedRootGpuVa r1{}, r2{};
            const bool ok1 = pool.Resolve(fx.device.Get(), probeVa, D3D12_ROOT_PARAMETER_TYPE_SRV, r1);
            const bool ok2 = pool.Resolve(fx.device.Get(), probeVa - 0x2E000ull, D3D12_ROOT_PARAMETER_TYPE_SRV, r2);
            const auto st = pool.GetStats();
            const bool widthOk = ok1 && r1.desc.Width <= (1ull * 1024ull * 1024ull + 65536ull);
            const bool aheadOk = ok1 && r1.remainingBytes >= (768ull * 1024ull);
            const bool backOk = ok2 && r2.resource && r1.resource && r2.resource.Get() == r1.resource.Get();
            if (!widthOk || !aheadOk || !backOk || st.misses != 1ull) {
                std::printf("FAIL: PHASE30 Part N7c 1MiB runtime SRV centered window failed "
                    "(ok1=%u ok2=%u width=0x%llX rem=0x%llX same=%u misses=%llu)\n",
                    ok1 ? 1u : 0u, ok2 ? 1u : 0u,
                    static_cast<unsigned long long>(r1.desc.Width),
                    static_cast<unsigned long long>(r1.remainingBytes),
                    backOk ? 1u : 0u,
                    static_cast<unsigned long long>(st.misses));
                return 1;
            }
        }

        {
            // Part N7e (R25d):
            // Runtime age sweeps must retain live, demand-reserve, or decommitted UAV
            // contents and held SRVs. Only dead GPU-written and cold GPU-idle SRV
            // backings can be discarded.
            using pc_compat::scarlett_compute::ResolvedRootGpuVa;
            using pc_compat::scarlett_compute::UmaRootBufferPool;
            constexpr SIZE_T kN7eAlloc2m = 2u * 1024u * 1024u;
            constexpr UINT64 kN7eTile1m = 1ull * 1024ull * 1024ull;
            const auto alignUp1m = [](void* p) noexcept -> UINT64 {
                const UINT64 v = reinterpret_cast<UINT64>(p);
                return (v + (kN7eTile1m - 1ull)) & ~(kN7eTile1m - 1ull);
            };
            void* n7eLive = VirtualAlloc(nullptr, kN7eAlloc2m, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            void* n7eDemand = VirtualAlloc(nullptr, kN7eAlloc2m, MEM_RESERVE, PAGE_READWRITE);
            void* n7eDecommit = VirtualAlloc(nullptr, kN7eAlloc2m, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            void* n7eFreed = VirtualAlloc(nullptr, kN7eAlloc2m, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            void* n7eSrv = VirtualAlloc(nullptr, kN7eAlloc2m, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            struct N7ePoolGuard {
                void* a; void* b; void* c; void* d; void* e;
                ~N7ePoolGuard() {
                    if (a) VirtualFree(a, 0, MEM_RELEASE);
                    if (b) VirtualFree(b, 0, MEM_RELEASE);
                    if (c) VirtualFree(c, 0, MEM_RELEASE);
                    if (d) VirtualFree(d, 0, MEM_RELEASE);
                    if (e) VirtualFree(e, 0, MEM_RELEASE);
                }
            } n7ePoolGuard{n7eLive, n7eDemand, n7eDecommit, n7eFreed, n7eSrv};
            if (!n7eLive || !n7eDemand || !n7eDecommit || !n7eFreed || !n7eSrv) return 2;

            const UINT64 n7eVaLive = alignUp1m(n7eLive);
            const UINT64 n7eVaDemand = alignUp1m(n7eDemand);
            const UINT64 n7eVaDecommit = alignUp1m(n7eDecommit);
            const UINT64 n7eVaFreed = alignUp1m(n7eFreed);
            const UINT64 n7eVaSrv = alignUp1m(n7eSrv);

            UmaRootBufferPool rtPool;
            ID3D12Resource* liveResPtr = nullptr;
            ID3D12Resource* demandResPtr = nullptr;
            ID3D12Resource* decommitResPtr = nullptr;
            ResolvedRootGpuVa heldSrv{};
            {
                ResolvedRootGpuVa rLive{}, rDemand{}, rDecommit{}, rFreed{}, rSrv{};
                const bool okInit =
                    rtPool.Resolve(fx.device.Get(), n7eVaLive,
                        D3D12_ROOT_PARAMETER_TYPE_UAV, rLive) && rLive.resource &&
                    rtPool.ResolveWithBounds(nullptr, 0ull, fx.device.Get(), n7eVaDemand,
                        D3D12_ROOT_PARAMETER_TYPE_UAV, 4096ull, rDemand) && rDemand.resource &&
                    rtPool.Resolve(fx.device.Get(), n7eVaDecommit,
                        D3D12_ROOT_PARAMETER_TYPE_UAV, rDecommit) && rDecommit.resource &&
                    rtPool.Resolve(fx.device.Get(), n7eVaFreed,
                        D3D12_ROOT_PARAMETER_TYPE_UAV, rFreed) && rFreed.resource &&
                    rtPool.Resolve(fx.device.Get(), n7eVaSrv,
                        D3D12_ROOT_PARAMETER_TYPE_SRV, rSrv) && rSrv.resource;
                if (!okInit || rtPool.GetStats().activeBuffers != 5ull) {
                    std::printf("FAIL: PHASE30 Part N7e runtime root pool initial resolves failed (ok=%u active=%llu)\n",
                        okInit ? 1u : 0u, static_cast<unsigned long long>(rtPool.GetStats().activeBuffers));
                    return 1;
                }
                liveResPtr = rLive.resource.Get();
                demandResPtr = rDemand.resource.Get();
                decommitResPtr = rDecommit.resource.Get();
                heldSrv = std::move(rSrv);
            }
            // Transition n7eVaDecommit -> MEM_RESERVE (must survive!) and n7eFreed -> MEM_FREE (must evict!).
            VirtualFree(reinterpret_cast<void*>(static_cast<uintptr_t>(n7eVaDecommit)),
                static_cast<SIZE_T>(kN7eTile1m), MEM_DECOMMIT);
            VirtualFree(n7eFreed, 0, MEM_RELEASE);
            n7ePoolGuard.d = nullptr;

            UINT64 trimTimeMs = 6000ull;
            const auto ageSweepUntil = [&](UINT64 expectedCount) {
                // The time budget can defer an entry even in a small pool under load.
                for (UINT i = 0u; i < 5u && rtPool.GetStats().activeBuffers > expectedCount; ++i) {
                    rtPool.TrimColdEntries(trimTimeMs);
                    trimTimeMs += 2000ull;
                }
                return rtPool.GetStats().activeBuffers == expectedCount;
            };
            if (rtPool.TrimColdEntries(2000ull) != 0ull || rtPool.TrimColdEntries(4000ull) != 0ull ||
                !ageSweepUntil(4ull)) {
                std::puts("FAIL: PHASE30 Part N7e age sweep did not release only the deallocated root binding");
                return 1;
            }
            heldSrv = {};
            if (!ageSweepUntil(3ull)) {
                std::puts("FAIL: PHASE30 Part N7e age sweep did not release the cold GPU-idle SRV");
                return 1;
            }

            ResolvedRootGpuVa chkLive{}, chkDemand{}, chkDecommit{};
            const bool liveKept = rtPool.Resolve(fx.device.Get(), n7eVaLive,
                D3D12_ROOT_PARAMETER_TYPE_SRV, chkLive) && chkLive.resource.Get() == liveResPtr;
            const bool demandKept = rtPool.ResolveWithBounds(nullptr, 0ull, fx.device.Get(), n7eVaDemand,
                D3D12_ROOT_PARAMETER_TYPE_UAV, 4096ull, chkDemand) && chkDemand.resource.Get() == demandResPtr;
            const bool decommitKept = rtPool.ResolveWithBounds(nullptr, 0ull, fx.device.Get(), n7eVaDecommit,
                D3D12_ROOT_PARAMETER_TYPE_UAV, 4096ull, chkDecommit) && chkDecommit.resource.Get() == decommitResPtr;
            if (!liveKept || !demandKept || !decommitKept) {
                std::printf("FAIL: PHASE30 Part N7e runtime gpuWritten survival failed "
                    "(live=%u demand=%u decommit=%u)\n",
                    liveKept ? 1u : 0u, demandKept ? 1u : 0u, decommitKept ? 1u : 0u);
                return 1;
            }
        }


    std::puts("PASS: UmaRootBufferPool MEM_MAPPED walk, UAV-SRV suffix GPU readback, dead-unmapped eviction, 1MiB centered window, and MEM_RESERVE survival verified");
    return kTestRcPass;
}

} // namespace

void RegisterRootBindingAndDescriptorsCases(std::vector<pc_compat::test_runner::CaseSpec>& cases)
{
    using pc_compat::test_runner::kDepCpu;
    using pc_compat::test_runner::kDepGpu;

    cases.push_back(MakeCaseSpec(
        "h08-native-alias-charge", "memory", "alias,retirement", kDepGpu, false, false, false,
        "Native alias retains exactly one allocation charge from creation to final COM release",
        &RunAliasNativeCharge));
    cases.push_back(MakeCaseSpec(
        "h11-alias-buffer-footprint", "memory", "alias,allocation", kDepGpu, false, false, false,
        "Small committed UAV backing and shadow charge native allocation without widening the guest span",
        &RunAliasBufferFootprint));
    cases.push_back(MakeCaseSpec(
        "h12-twin-allocation-owner", "memory", "alias,retirement", kDepGpu, false, false, false,
        "A retained native twin debits its original budget after another allocation changes the primary",
        &RunTwinAllocationOwner));
    cases.push_back(MakeCaseSpec(
        "descriptor-allocator-500k-wide-zone", "descriptors", "allocator", kDepCpu, true, true, false,
        "500k/294912 dynamic descriptor allocator wide-zone isolation, PressureDrain, spillover, and coalescing",
        []() { return RunDescriptorAllocator500kWideZone(); }));
    cases.push_back(MakeCaseSpec(
        "gfx-shared-table-scan", "descriptors", "tables", kDepGpu, true, true, false,
        "Graphics shared descriptor table scan reuse",
        []() { return RunGfxSharedTableScan(); }));
    cases.push_back(MakeCaseSpec(
        "half-view-and-cross-thread-cbv-share", "descriptors", "cbv", kDepGpu, true, true, false,
        "Half-view and cross-thread CBV active sharing",
        []() { return RunHalfViewAndCrossThreadCbvActiveSharing(); }));
    cases.push_back(MakeCaseSpec(
        "root-pool-concurrent-retirement", "descriptors", "root,retirement", kDepGpu, true, true, false,
        "Root pool concurrent retirement",
        []() { return RunRootPoolConcurrentRetirement(); }));
    cases.push_back(MakeCaseSpec(
        "root-buffer-scatter-views-and-refresh", "descriptors", "root,uma", kDepGpu, true, true, false,
        "Scatter-mapped 64 KiB root buffer views (>6 MiB), +5 MiB refresh, RO/SRV-UAV split, and SEC_RESERVE clamp",
        []() { return RunRootBufferScatterViewsAndRefresh(); }));
    cases.push_back(MakeCaseSpec(
        "root-refresh-and-overlapping-aliases", "descriptors", "root,uma", kDepGpu, true, true, false,
        "Root refresh after Map, 12-alias lookup, wide-span lookup, and bidirectional GPU alias propagation",
        []() { return RunRootRefreshAndOverlappingAliases(false); }));
    cases.push_back(MakeCaseSpec(
        "root-exact-lookup-subset", "descriptors", "root", kDepGpu, false, false, true,
        "Compute root exact address selection, root/IA projections, and UMA CBV staging subset",
        []() { return RunRootRefreshAndOverlappingAliases(true); }));
    cases.push_back(MakeCaseSpec(
        "root-multi-writer-buffer-aliases", "descriptors", "root,gpu-ownership", kDepGpu, true, true, false,
        "Multi-writer GPU buffer aliases with projected offsets and newer Map binding",
        []() { return RunMultiWriterBufferAliases(); }));
    cases.push_back(MakeCaseSpec(
        "root-refresh-batch-and-retry", "descriptors", "root,uma", kDepGpu, true, true, false,
        "SRV/UAV late failure, retry and GPU ownership at 1 MiB, 4 MiB and one page beyond the batch cap",
        &RunRootRefreshBatchAndRetry));
    cases.push_back(MakeCaseSpec(
        "root-pool-mem-mapped-split-and-eviction", "descriptors", "root,uma", kDepGpu, true, true, false,
        "UmaRootBufferPool MEM_MAPPED walk, UAV-SRV suffix GPU readback, eviction, centered window, and MEM_RESERVE survival",
        []() { return RunRootPoolMemMappedSplitAndEviction(); }));
}

} // namespace pc_compat::uma_coherency_test
