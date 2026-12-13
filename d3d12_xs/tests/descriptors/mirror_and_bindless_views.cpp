#include "../integration/uma_coherency_common.h"
#include "crit1_mirror_eviction_oracle.h"
#include "placed_texture_view_aba_oracle.h"
#include "placed_alias_srv_oracle.h"

#include "../fixtures/buffer_readback_fixture.h"

// Behavioral coverage: sparse mirror record slots, lazy direct-visible view
// materialization, mirrored CBV index & RO-guard sync, mirrored heap WriteWatch
// recovery, deferred raw replacement, pending raw active-lease eviction,
// concurrent wide-table publication, deferred pending RO arm & CBV hash,
// eager stride/capacity publication, shadow UAV slot & implicit clear retention,
// raw UAV tail aliasing, direct-bindless mid-CL materialization, evicted
// direct-bindless revival, O(1) live native-view counts, zombie unmap purge,
// and scoped/high-VRAM deferred texture bake draining (formerly Phase 16, 17,
// 28, and Phase 30 Parts G/L/M/N1-N7a/N9b).

namespace pc_compat::uma_coherency_test {
namespace {

// Sparse mirror record slots oracle.
int RunSparseMirrorRecordSlots()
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
    const size_t capacity = DescriptorBridgeTestAccess::CpuMirrorRecordSlotCapacity(bridge);
    if (capacity < count || capacity > count * 3u) {
        std::printf("FAIL: sparse mirror capacity=%zu for %u records\n", capacity, count);
        return 1;
    }
    bridge.ForgetMirroredResource(buffer.Get(), true, false);
    if (!check(old, false) || !populate() || !check(tokens, true) || !check(old, false) ||
        DescriptorBridgeTestAccess::CpuMirrorRecordSlotCapacity(bridge) != capacity) {
        std::puts("FAIL: sparse mirror slot retirement/reuse or stale generation");
        return 1;
    }
    std::printf("PASS: sparse mirror records=%u capacity=%zu; recycled IDs reject stale tokens\n", count, capacity);
    return 0;
}

// Lazy direct-visible view materialization and lease oracle.
int RunLazyDirectVisibleMaterialization()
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
    test_fixtures::ScopedHandle evtGuard{fenceEvt};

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
    (void)bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true});
    if (proxyA->IsMaterialized() || proxyB->IsMaterialized()) {
        std::puts("FAIL: DEMO-UMA-01 SyncTouchedMirroredHeapsForSubmission prematurely materialized lazy views");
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

// Historical ID: Phase 16 (O(CBVs) RefreshDirectTitleCbvsLocked tracking and end-to-end mirror RO-guard).
int RunMirrorCbvIndexAndRoGuard()
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;
    using Bridge = ScarlettDescriptorBridge;

    constexpr size_t kMirrorPages = 8u;
    MirroredHeapFixture fx;
    const int initRc = fx.Init(kMirrorPages, 0x1e60000000ull, /*withSrvBackingCbvRestage=*/true, "PHASE16");
    if (initRc != kTestRcPass) {
        return initRc;
    }
    auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    std::array<Bridge::CpuMirrorToken, 8u> cpuTokens{};
    const UINT64 cpuBase = reinterpret_cast<UINT64>(cpuTokens.data());

    Bridge::HeapOptions cpuOpts{};
    cpuOpts.xboxCpu = {cpuBase, fx.descriptorInc};
    cpuOpts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC cpuHd{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, static_cast<UINT>(cpuTokens.size()),
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    std::unique_ptr<Bridge::Heap> cpuHeap;
    if (FAILED(fx.bridge->CreateHeap(cpuHd, cpuOpts, cpuHeap)) || !cpuHeap) {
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
        if (FAILED(fx.device->CreateCommittedResource(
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
        if (FAILED(fx.bridge->CreateShaderResourceView(
                dummyBuf.Get(), &srvDesc, {static_cast<SIZE_T>(fx.visBase + UINT64{s} * fx.descriptorInc)}))) {
            std::puts("FAIL: PHASE16 SRV population failed");
            return 1;
        }
    }
    if (FAILED(fx.bridge->CreateShaderResourceView(
            dummyBuf.Get(), &srvDesc, {static_cast<SIZE_T>(fx.visBase + UINT64{4096u} * fx.descriptorInc)}))) {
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
        if (FAILED(fx.srvBacking->StageConstantBufferView(titleAddr, 256u, staged, snap)) || !snap ||
            FAILED(fx.bridge->CreateConstantBufferView(
                &staged, {static_cast<SIZE_T>(fx.visBase + UINT64{cbvSlots[i]} * fx.descriptorInc)},
                titleAddr, 256u, snap))) {
            std::puts("FAIL: PHASE16 title CBV creation failed");
            return 1;
        }
    }
    if (fx.visHeap->DirectTitleCbvCount() != 3u ||
        fx.visHeap->StripeTitleCbvCount(0u) != 2u ||
        fx.visHeap->StripeTitleCbvCount(1025u) != 1u) {
        std::printf("FAIL: PHASE16 titleCbvSlots count mismatch total=%u s0=%zu s1=%zu\n",
            fx.visHeap->DirectTitleCbvCount(),
            fx.visHeap->StripeTitleCbvCount(0u),
            fx.visHeap->StripeTitleCbvCount(1025u));
        return 1;
    }

    // Initial clean sync establishes rolling hashes; then mutate cbvData[0] and cbvData[2].
    (void)fx.bridge->SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true});
    if (fx.bridge->SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true}) != 0u) {
        std::puts("FAIL: PHASE16 expected 0 synced on clean CBV submit");
        return 1;
    }
    cbvData[0][0] = 0x16000101u;
    cbvData[2][0] = 0x16000303u;
    const UINT refreshedTwo = fx.bridge->SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true});
    if (refreshedTwo != 2u) {
        std::printf("FAIL: PHASE16 expected 2 refreshed title CBVs, got %u\n", refreshedTwo);
        return 1;
    }
    if (fx.bridge->SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true}) != 0u) {
        std::puts("FAIL: PHASE16 expected 0 refreshed on unchanged CBVs");
        return 1;
    }

    // Replace slot 512 (stripe 0) with SRV, and erase slot 1025 (stripe 1) via NULL CBV.
    if (FAILED(fx.bridge->CreateShaderResourceView(
            dummyBuf.Get(), &srvDesc, {static_cast<SIZE_T>(fx.visBase + UINT64{512u} * fx.descriptorInc)})) ||
        FAILED(fx.bridge->CreateConstantBufferView(
            nullptr, {static_cast<SIZE_T>(fx.visBase + UINT64{1025u} * fx.descriptorInc)}))) {
        std::puts("FAIL: PHASE16 CBV replace/erase failed");
        return 1;
    }
    if (fx.visHeap->DirectTitleCbvCount() != 1u ||
        fx.visHeap->StripeTitleCbvCount(0u) != 1u ||
        fx.visHeap->StripeFirstTitleCbvSlot(0u) != 0u ||
        fx.visHeap->StripeTitleCbvCount(1025u) != 0u) {
        std::printf("FAIL: PHASE16 titleCbvSlots after replace/erase total=%u s0=%zu s1=%zu\n",
            fx.visHeap->DirectTitleCbvCount(),
            fx.visHeap->StripeTitleCbvCount(0u),
            fx.visHeap->StripeTitleCbvCount(1025u));
        return 1;
    }
    // Sync the replace/erase descriptor changes first, then mutate all 3 CBV buffers:
    // ONLY surviving slot 0 must refresh!
    (void)fx.bridge->SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true});
    cbvData[0][0] = 0x16000201u;
    cbvData[1][0] = 0x16000202u;
    cbvData[2][0] = 0x16000203u;
    const UINT refreshedOne = fx.bridge->SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true});
    if (refreshedOne != 1u) {
        std::printf("FAIL: PHASE16 expected 1 refreshed surviving title CBV, got %u\n", refreshedOne);
        return 1;
    }

    // Replacing a token while the old buffer changes must refresh the replacement's
    // backing on later submits. The content refresh precedes the raw mirror scan.
    D3D12_CONSTANT_BUFFER_VIEW_DESC replacement{};
    Bridge::CbvSnapshotPtr replacementSnapshot;
    const UINT64 replacementAddr = reinterpret_cast<UINT64>(cbvData[1].data());
    if (FAILED(fx.srvBacking->StageConstantBufferView(replacementAddr, 256u, replacement, replacementSnapshot)) ||
        !replacementSnapshot || FAILED(fx.bridge->CreateConstantBufferView(
            &replacement, {static_cast<SIZE_T>(cpuBase)}, replacementAddr, 256u, replacementSnapshot))) {
        std::puts("FAIL: PHASE16 replacement CBV creation failed");
        return 1;
    }
    cbvData[0][0] = 0x16000301u;
    std::memcpy(fx.mirrorMem.ptr, &cpuTokens[0], sizeof(Bridge::CpuMirrorToken));
    (void)fx.bridge->SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true});
    cbvData[1][0] = 0x16000302u;
    if (fx.bridge->SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true}) != 1u) {
        std::puts("FAIL: PHASE16 CBV content refresh hid a raw token replacement");
        return 1;
    }

    // 2. End-to-end SyncTouchedMirroredHeapsForSubmission hybrid RO-guard arm, raw memcpy VEH write,
    //    StoreLastSyncedTokenSig(slot, 0) cold invalidation, and Heap::~Heap() disarm.
    if (!ScarlettReadOnlyPageGuard::IsEnabled()) {
        return ReturnTestSkip("PHASE16 Part 2 RO-guard disabled");
    }
    if (!fx.visHeap->MirrorRangeValidated()) {
        return ReturnTestBlocked("PHASE16 Part 2 mirror range not validated");
    }
    {
        for (int s = 0; s < 3; ++s) {
            (void)fx.bridge->SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true});
        }
        // Block 0 was faulted during Part 1's CBV replace/erase (entering 300ms fault cooldown),
        // while cold direct-visible blocks 1..3 (slots 2048..8191) must all be armed PAGE_READONLY.
        if (fx.visHeap->MirrorRoArmedCount() < 3u) {
            std::printf("FAIL: PHASE16 expected >= 3 armed mirror RO blocks (blocks 1..3), got %llu\n",
                static_cast<unsigned long long>(fx.visHeap->MirrorRoArmedCount()));
            return 1;
        }
        for (size_t i = 1u; i < 4u; ++i) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(fx.mirrorMem.ptr + i * 65536u, &mbi, sizeof(mbi)) == 0u ||
                (mbi.Protect & 0xFFu) != PAGE_READONLY) {
                std::printf("FAIL: PHASE16 mirror page %zu not PAGE_READONLY\n", i);
                return 1;
            }
        }
        // Raw memcpy of a CPU-staged SRV token into armed block 3 (slot 6144) triggers VEH cleanly.
        if (FAILED(fx.bridge->CreateShaderResourceView(
                dummyBuf.Get(), &srvDesc, {static_cast<SIZE_T>(cpuBase)}))) {
            std::puts("FAIL: PHASE16 CPU staging SRV creation failed");
            return 1;
        }
        std::memcpy(fx.mirrorMem.ptr + SIZE_T{6144u} * sizeof(Bridge::CpuMirrorToken),
                    &cpuTokens[0], sizeof(Bridge::CpuMirrorToken));
        const UINT syncedRaw = fx.bridge->SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true});
        if (syncedRaw < 1u) {
            std::printf("FAIL: PHASE16 raw memcpy into armed block 3 missed by SyncTouchedMirroredHeapsForSubmission (%u)\n", syncedRaw);
            return 1;
        }
        // Force-dirty invalidation on cold armed block 2 (slot 4096) without VEH fault.
        fx.visHeap->ClearLastSyncedTokenSig(4096u);
        const UINT syncedForceDirty = fx.bridge->SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true});
        if (syncedForceDirty < 1u) {
            std::printf("FAIL: PHASE16 StoreLastSyncedTokenSig(4096,0) on armed block 2 missed (%u)\n", syncedForceDirty);
            return 1;
        }
        // Heap::~Heap() must disarm all 4 guarded pages back to PAGE_READWRITE before VirtualFree.
        fx.visHeap.reset();
        for (size_t i = 0u; i < kMirrorPages; ++i) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(fx.mirrorMem.ptr + i * 65536u, &mbi, sizeof(mbi)) == 0u ||
                (mbi.Protect & 0xFFu) != PAGE_READWRITE ||
                roGuard.QueryPageState(fx.visBase + i * 65536ull).armed) {
                std::printf("FAIL: PHASE16 Heap::~Heap() left mirror page %zu armed/RO\n", i);
                return 1;
            }
        }
    }

    std::puts("PASS: PHASE16 O(CBVs) RefreshDirectTitleCbvsLocked tracking and end-to-end SyncTouchedMirroredHeapsForSubmission RO-guard verified");
    return 0;
}

// Mirrored heap WriteWatch recovery and serialized dirty publication.
int RunMirroredHeapWriteWatchRecovery()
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
        return ReturnTestSkip("mirrored heap WriteWatch requires a D3D12 device");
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
        const auto sync = [&] { return bridge.SyncTouchedMirroredHeapsForSubmission({&WatchFixture::Query, &WatchFixture::Has}); };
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

// Deferred mirror raw descriptor replacement GPU oracle.
int RunDeferredMirrorRawReplacement()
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
        return bridge.SyncTouchedMirroredHeapsForSubmission(
            {.queryWriteWatch = watch ? &DeferredMirrorTestDecoder::QueryWatch : nullptr,
             .hasWriteWatch = watch ? &DeferredMirrorTestDecoder::HasWatch : nullptr,
             .allowDeferredUmaTex = false});
    };
    const Bridge::CpuMirrorToken repeatedTexture = tokens[0];
    (void)sync(true);
    // Recopy the existing token through a real watched store before testing
    // replacement, so the same-token path cannot pass by seeing a clean page.
    std::memcpy(&tokens[0], &repeatedTexture, sizeof(repeatedTexture));
    PVOID dirtyPage = nullptr;
    ULONG_PTR dirtyCount = 1u;
    DWORD granularity = 0u;
    if (!bridge.HasAnyShaderVisibleDeferredTexPending() ||
        GetWriteWatch(0u, tokens, mirrorBytes, &dirtyPage, &dirtyCount, &granularity) != 0u ||
        dirtyCount != 1u || dirtyPage != tokens ||
        sync(true) != 0u) {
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
    if (sync(true) != 1u) {
        std::puts("FAIL: WriteWatch missed a raw token replacing a queued placeholder");
        return 1;
    }
    std::memcpy(&tokens[1], &replacement, sizeof(replacement));
    if (sync(false) != 1u ||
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

int RunRawViewRangeCopy()
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;
    constexpr UINT32 firstWord = 0x136522E3u, secondWord = 0x7CD12479u;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> first, second;
    if (!CreateOracleD3D12Device(device) ||
        !CreateMirrorRawSource(device.Get(), firstWord, first) ||
        !CreateMirrorRawSource(device.Get(), secondWord, second)) return 2;

    using Token = Bridge::CpuMirrorToken;
    constexpr UINT slots = 16u;
    constexpr UINT step = sizeof(Token);
    constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    if (device->GetDescriptorHandleIncrementSize(type) != step) return 2;
    alignas(64) std::array<Token, slots> source{}, dest{};
    const auto titleHandle = [](Token& token) -> D3D12_CPU_DESCRIPTOR_HANDLE {
        return {reinterpret_cast<SIZE_T>(&token)};
    };
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    Bridge::HeapOptions sourceOpts{}, destOpts{};
    sourceOpts.xboxCpu = {titleHandle(source.front()).ptr, step};
    sourceOpts.mirrorXboxCpu = true;
    destOpts.xboxCpu = destOpts.xboxGpu = {titleHandle(dest.front()).ptr, step};
    destOpts.mirrorXboxCpu = true;
    std::unique_ptr<Bridge::Heap> cpu, visibleHeap;
    if (FAILED(bridge.CreateHeap({type, slots, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u}, sourceOpts, cpu)) ||
        FAILED(bridge.CreateHeap({type, slots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u}, destOpts, visibleHeap)) ||
        !visibleHeap || visibleHeap->DirectVisibleCount() <= 4u) return 2;

    D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    raw.Buffer = {0u, kMirrorRawSourceBytes / sizeof(UINT32), 0u, D3D12_BUFFER_SRV_FLAG_RAW};
    const auto writeView = [&](ID3D12Resource* resource, Token& token) {
        return SUCCEEDED(bridge.CreateShaderResourceView(resource, &raw, titleHandle(token)));
    };
    if (!writeView(first.Get(), source[0]) || !writeView(second.Get(), source[1]) ||
        !writeView(first.Get(), source[3]) || !writeView(first.Get(), dest[0]) ||
        !writeView(first.Get(), dest[1]) || !writeView(second.Get(), dest[4])) return 2;

    DeferredMirrorTestDecoder decoder{first.Get()};
    decoder.Attach(bridge);
    const auto sourceDesc = first->GetDesc();
    Token pending{};
    if (FAILED(bridge.StagePendingRawWrite(titleHandle(pending).ptr, false, &sourceDesc,
        static_cast<uint8_t>(sizeof(sourceDesc)), &raw, static_cast<uint8_t>(sizeof(raw)))) ||
        !Bridge::IsPendingRawToken(pending)) return 2;

    source[2] = source[1];  // Raw-only.
    source[3] = source[1];  // Supersedes the staging descriptor for first.
    source[7] = pending;    // A pending token copied from outside the registered heap.
    const D3D12_CPU_DESCRIPTOR_HANDLE targets[]{
        titleHandle(dest[0]), titleHandle(dest[1]), titleHandle(dest[4]), titleHandle(dest[5])};
    const D3D12_CPU_DESCRIPTOR_HANDLE sources[]{titleHandle(source[2]), titleHandle(source[0]), titleHandle(source[7])};
    const UINT sizes[]{2u, 1u, 1u};
    if (FAILED(bridge.CopyDescriptors(ARRAYSIZE(targets), targets, nullptr, ARRAYSIZE(sources), sources, sizes, type))) {
        std::puts("FAIL: CopyDescriptors rejected a mixed raw SRV range");
        return 1;
    }

    const auto tokensMatch = [&]() {
        return std::memcmp(&dest[0], &source[1], step) == 0 &&
            std::memcmp(&dest[1], &source[1], step) == 0 &&
            std::memcmp(&dest[4], &source[0], step) == 0 &&
            std::memcmp(&dest[5], &pending, step) == 0;
    };
    source[5] = source[1];
    source[5].view.recordId = 0u;  // Live-looking tag with an invalid store record.
    const D3D12_CPU_DESCRIPTOR_HANDLE invalid[]{titleHandle(source[0]), titleHandle(source[5])};
    if (!tokensMatch() || bridge.CopyDescriptors(2u, targets, nullptr, ARRAYSIZE(invalid), invalid, nullptr,
        type) != E_INVALIDARG || !tokensMatch()) {
        std::puts("FAIL: mixed SRV mirror bytes differ or an invalid tail published the prefix");
        return 1;
    }

    // Bind the native heap directly without a mirror scan. A title-only byte
    // copy can pass the token check above while still leaving old GPU views.
    ID3D12DescriptorHeap* const visible = visibleHeap->NativeVisibleHeap();
    const auto start = visible->GetGPUDescriptorHandleForHeapStart();
    const std::array handles{start, D3D12_GPU_DESCRIPTOR_HANDLE{start.ptr + step},
        D3D12_GPU_DESCRIPTOR_HANDLE{start.ptr + 4u * step}, D3D12_GPU_DESCRIPTOR_HANDLE{start.ptr + 5u * step}};
    std::array<UINT32, handles.size()> values{};
    if (!ReadMirroredRawSrvWords(device.Get(), visible, handles, values)) return 2;
    if (values != std::array{secondWord, secondWord, firstWord, firstWord}) {
        std::printf("FAIL: copied raw SRVs read %08X %08X %08X %08X on GPU\n",
                    values[0], values[1], values[2], values[3]);
        return 1;
    }

    // Without a title mirror the raw payload cannot be decoded later. The
    // rejected copy must leave the existing native descriptor usable.
    std::unique_ptr<Bridge::Heap> noMirror;
    if (FAILED(bridge.CreateHeap({type, slots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u}, {}, noMirror)) ||
        !noMirror || noMirror->DirectVisibleCount() < 2u) return 2;
    const D3D12_CPU_DESCRIPTOR_HANDLE noMirrorStart{noMirror->CpuStart()};
    Token external = source[1];
    if (FAILED(bridge.CreateShaderResourceView(first.Get(), &raw, noMirrorStart))) return 2;
    if (bridge.CopyFromExternalRaw(1u, noMirrorStart.ptr, titleHandle(external).ptr, type) != E_NOTIMPL) {
        std::puts("FAIL: external raw copy was accepted by a heap without a title mirror");
        return 1;
    }
    // A mirrored destination retains the payload, so a later registered copy
    // can materialize it and publish it into a heap without a mirror.
    const D3D12_CPU_DESCRIPTOR_HANDLE noMirrorNext{noMirrorStart.ptr + step};
    if (FAILED(bridge.CopyFromExternalRaw(1u, titleHandle(dest[6]).ptr, titleHandle(external).ptr, type)) ||
        FAILED(bridge.CopyDescriptorsSimpleWithRawFallback(1u, noMirrorNext, titleHandle(dest[6]), type, true))) {
        std::puts("FAIL: external raw view could not be materialized through a title mirror");
        return 1;
    }
    ID3D12DescriptorHeap* const nativeNoMirror = noMirror->NativeVisibleHeap();
    const auto noMirrorGpu = nativeNoMirror->GetGPUDescriptorHandleForHeapStart();
    const std::array noMirrorHandles{noMirrorGpu, D3D12_GPU_DESCRIPTOR_HANDLE{noMirrorGpu.ptr + step}};
    std::array<UINT32, noMirrorHandles.size()> noMirrorValues{};
    if (!ReadMirroredRawSrvWords(device.Get(), nativeNoMirror, noMirrorHandles, noMirrorValues)) return 2;
    if (noMirrorValues != std::array{firstWord, secondWord}) {
        std::puts("FAIL: raw copy changed the preserved view or lost the materialized view");
        return 1;
    }
    std::puts("PASS: mixed raw SRV range copy published exact title bytes and native GPU views");
    return 0;
}

// Pending raw active lease eviction GPU oracle.
int RunPendingRawActiveLeaseEviction()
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

    // Keep all leases until readback so a stale lookup cannot pass by recycling a released GPU handle.
    decoder.buffer = replacement.Get();
    bridge.ForgetMirroredResource(original.Get());
    const auto afterSourceForget = bridge.SnapshotMirrorEpochs();
    if (afterSourceForget.recordEvict == afterForget.recordEvict ||
        afterSourceForget.vaInvalidation != afterForget.vaInvalidation || !resolve(2u) ||
        leases[2].Get() == leases[0].Get() || handles[2].ptr == handles[0].ptr) {
        std::puts("FAIL: pending raw table shared a lease after its own record was evicted");
        return 1;
    }
    decoder.buffer = original.Get();
    bridge.NotifyRegistryVaMutated(titleVa, kMirrorRawSourceBytes);
    if (bridge.SnapshotMirrorEpochs().vaInvalidation == afterSourceForget.vaInvalidation || !resolve(3u) ||
        leases[3].Get() == leases[0].Get() || leases[3].Get() == leases[2].Get() ||
        handles[3].ptr == handles[0].ptr || handles[3].ptr == handles[2].ptr) {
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
    // P0-1C: a shorter prefix request against an active PendingRaw lease MUST
    // still share that lease across an unrelated recordEvict epoch bump.
    {
        const SIZE_T prefixTable = base + SIZE_T{tableSlot + 10u} * increment;
        if (FAILED(bridge.StagePendingRawWrite(prefixTable, false, &resourceDesc,
                static_cast<uint8_t>(sizeof(resourceDesc)), viewBytes.data(), static_cast<uint8_t>(viewBytes.size()))) ||
            FAILED(bridge.StagePendingRawWrite(prefixTable + increment, false, &resourceDesc,
                static_cast<uint8_t>(sizeof(resourceDesc)), viewBytes.data(), static_cast<uint8_t>(viewBytes.size()))) ||
            FAILED(bridge.CreateShaderResourceView(unrelated.Get(), &raw, {base + increment}, true))) {
            return 2;
        }
        D3D12_GPU_DESCRIPTOR_HANDLE hFull{}, hPrefix{};
        ComPtr<Bridge::DynamicTableLease> leaseFull, leasePrefix;
        if (FAILED(bridge.ResolveGpuTableForTranslated(prefixTable, 2u, hFull, nullptr, nullptr, nullptr,
                &leaseFull, true)) || !leaseFull || hFull.ptr == 0ull || leaseFull->Count() != 2u) {
            std::puts("FAIL: P0-1C pending raw prefix fixture did not publish 2-slot lease");
            return 1;
        }
        const auto epBefore = bridge.SnapshotMirrorEpochs();
        bridge.ForgetMirroredResource(unrelated.Get());
        const auto epAfter = bridge.SnapshotMirrorEpochs();
        if (epAfter.recordEvict == epBefore.recordEvict || epAfter.vaInvalidation != epBefore.vaInvalidation) {
            std::puts("FAIL: P0-1C pending raw prefix fixture did not isolate recordEvict bump");
            return 1;
        }
        if (FAILED(bridge.ResolveGpuTableForTranslated(prefixTable, 1u, hPrefix, nullptr, nullptr, nullptr,
                &leasePrefix, true)) || !leasePrefix || leasePrefix.Get() != leaseFull.Get() ||
            hPrefix.ptr != hFull.ptr) {
            std::puts("FAIL: P0-1C shorter PendingRaw prefix did not share active lease across recordEvict bump");
            return 1;
        }
    }
    // Exact-size reuse (NEW-LARP2-10R): a wider cached lease must not serve a
    // shorter request; the shorter request materializes a fresh exact lease.
    {
        const SIZE_T prefixTable = base + SIZE_T{tableSlot + 30u} * increment;
        D3D12_GPU_DESCRIPTOR_HANDLE hWide{}, hNarrow{};
        ComPtr<Bridge::DynamicTableLease> leaseWide, leaseNarrow;
        if (FAILED(bridge.ResolveGpuTableForTranslated(prefixTable, 2u, hWide, nullptr, nullptr, nullptr,
                &leaseWide, true)) || !leaseWide || leaseWide->Count() != 2u) {
            std::puts("FAIL: exact-size fixture did not publish 2-slot lease");
            return 1;
        }
        if (FAILED(bridge.ResolveGpuTableForTranslated(prefixTable, 1u, hNarrow, nullptr, nullptr, nullptr,
                &leaseNarrow, true)) || !leaseNarrow || leaseNarrow->Count() != 1u ||
            leaseNarrow.Get() == leaseWide.Get()) {
            std::puts("FAIL: shorter request reused wider lease instead of exact-size rebuild");
            return 1;
        }
    }
    {
        constexpr UINT altSlot = tableSlot + 34u;
        const SIZE_T altTable = base + SIZE_T{altSlot} * increment;
        if (FAILED(bridge.CreateShaderResourceView(original.Get(), &raw, {altTable}, true))) return 2;
        D3D12_GPU_DESCRIPTOR_HANDLE hNarrow{}, hWide{};
        ComPtr<Bridge::DynamicTableLease> leaseNarrow, leaseWide;
        if (FAILED(bridge.ResolveGpuTableForTranslated(altTable, 1u, hNarrow, nullptr, nullptr, nullptr,
                &leaseNarrow, true)) || !leaseNarrow || leaseNarrow->Count() != 1u ||
            FAILED(bridge.ResolveGpuTableForTranslated(altTable, 2u, hWide, nullptr, nullptr, nullptr,
                &leaseWide, true)) || !leaseWide || leaseWide->Count() != 2u) {
            std::puts("FAIL: alternating-size fixture did not publish both exact leases");
            return 1;
        }
        // The content table can hide a lost source way, so require the source fast path as well.
        const auto checkSize = [&](UINT count, const Bridge::DynamicTableLease* expected) {
            const auto before = bridge.GetCpuMirrorStats().tableMutGenReuseHits;
            D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
            ComPtr<Bridge::DynamicTableLease> reused;
            return SUCCEEDED(bridge.ResolveGpuTableForTranslated(altTable, count, gpu, nullptr, nullptr,
                nullptr, &reused, true)) && reused.Get() == expected &&
                bridge.GetCpuMirrorStats().tableMutGenReuseHits == before + 1ull;
        };
        if (!checkSize(1u, leaseNarrow.Get()) || !checkSize(2u, leaseWide.Get()) ||
            !checkSize(1u, leaseNarrow.Get())) {
            std::puts("FAIL: alternating table sizes evicted an active exact-size source way");
            return 1;
        }
    }
    std::puts("PASS: pending raw active lease survives unrelated eviction (exact & prefix) and preserves each GPU publication across source changes");
    return 0;
}

// Wide-table CBV-conflict full-span oracle (NEW-LARP2-10R): with a restageable
// CBV token that cannot be prepared in the 64-slot peek window, a >384-slot
// request straddling the direct-visible limit must materialize the full span
// instead of truncating to the populated prefix. The same holds when the direct
// prefix sync succeeds but the request extends past the direct limit.
int RunWideTableCbvConflictFullSpan()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return 2;

    constexpr UINT logicalSlots = 1536u, tableSlot = 500u;
    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (increment != sizeof(Bridge::CpuMirrorToken)) return 2;
    std::vector<Bridge::CpuMirrorToken> tokens(logicalSlots);
    const SIZE_T base = reinterpret_cast<SIZE_T>(tokens.data());
    Bridge bridge(device.Get());
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(1023u, 1024u);
    Bridge::HeapOptions opts{};
    opts.xboxCpu = opts.xboxGpu = {base, increment};
    opts.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, logicalSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (FAILED(bridge.CreateHeap(heapDesc, opts, heap)) || !heap) return 2;

    const SIZE_T table = base + SIZE_T{tableSlot} * increment;
    const auto resolveWide = [&](UINT& outResolved, ComPtr<Bridge::DynamicTableLease>& outLease) {
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        return bridge.ResolveGpuTableForTranslated(table, 400u, gpu, nullptr, nullptr, nullptr,
            &outLease, false, true, {}, &outResolved);
    };

    // CBV conflict in the peek window: a restageable CBV token whose peek
    // window extends past the direct-visible limit blocks direct sync.
    std::vector<uint8_t> cbvBytes(256u, 0xABu);
    const UINT64 cbvAddr = reinterpret_cast<UINT64>(cbvBytes.data());
    tokens[tableSlot] = Bridge::BuildCbvMirrorToken(
        D3D12_CONSTANT_BUFFER_VIEW_DESC{cbvAddr, 256u}, cbvAddr, 256u);
    UINT resolvedConflict = 0u;
    ComPtr<Bridge::DynamicTableLease> leaseConflict;
    const HRESULT hrConflict = resolveWide(resolvedConflict, leaseConflict);
    if (FAILED(hrConflict) || !leaseConflict ||
        resolvedConflict != 400u || leaseConflict->Count() != 400u) {
        std::printf("FAIL: wide CBV-conflict resolve truncated (hr=0x%08lX resolved=%u count=%u)\n",
            static_cast<unsigned long>(hrConflict),
            resolvedConflict, leaseConflict ? leaseConflict->Count() : 0u);
        return 1;
    }

    // No conflict: direct prefix sync covers only up to the direct limit; the
    // remainder must still materialize at full span, not truncate.
    leaseConflict.Reset();
    tokens[tableSlot] = {};
    UINT resolvedClean = 0u;
    ComPtr<Bridge::DynamicTableLease> leaseClean;
    if (FAILED(resolveWide(resolvedClean, leaseClean)) || !leaseClean ||
        resolvedClean != 400u || leaseClean->Count() != 400u) {
        std::printf("FAIL: wide direct-prefix resolve truncated (resolved=%u count=%u)\n",
            resolvedClean, leaseClean ? leaseClean->Count() : 0u);
        return 1;
    }
    std::puts("PASS: wide table CBV conflict and direct-prefix straddle materialize full span");
    return 0;
}

// Concurrent wide descriptor table publication GPU oracle.
int RunConcurrentWideTablePublication()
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
        leases[0]->Count() == width && shared[0].pool.usedSlots == blockerCount + width;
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

int RunImmutableTableCrossFrameRetention()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr UINT32 originalWord = 0x8A104351u, replacementWord = 0x94AD2A38u;
    constexpr UINT logicalSlots = 1536u, rawBase = 1024u, tableSlot = 1100u;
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
        tableSlot < heap->DirectVisibleCount()) return 2;

    D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    raw.Buffer = {0u, kMirrorRawSourceBytes / sizeof(UINT32), 0u, D3D12_BUFFER_SRV_FLAG_RAW};
    const auto resolve = [&](ComPtr<Bridge::DynamicTableLease>& lease, D3D12_GPU_DESCRIPTOR_HANDLE& gpu) {
        return SUCCEEDED(bridge.ResolveGpuTableForTranslated(table, 1u, gpu, nullptr, nullptr, nullptr,
            &lease, /*requireFullSpan=*/true)) && lease && !lease->HasUnresolvedSlot();
    };

    bridge.AdvanceRetainedTableFrame();
    D3D12_GPU_DESCRIPTOR_HANDLE first{}, reused{}, changed{};
    ComPtr<Bridge::DynamicTableLease> previousLease, currentLease;
    if (FAILED(bridge.CreateShaderResourceView(original.Get(), &raw, {table}, true)) ||
        !resolve(previousLease, first)) return 2;
    previousLease.Reset(); // The last recording/fence owner retired before the next frame.
    const auto retired = bridge.SnapshotDescriptorPools();
    if (retired.size() != 1u || retired.front().pool.usedSlots != 1u) {
        std::puts("FAIL: Frame retention did not bridge the final external release");
        return 1;
    }
    bridge.AdvanceRetainedTableFrame();
    if (!resolve(previousLease, reused) || reused.ptr != first.ptr ||
        bridge.SnapshotDescriptorPools().front().pool.totalAllocCount != retired.front().pool.totalAllocCount) {
        std::puts("FAIL: Unchanged descriptor contents allocated a new table in the next frame");
        return 1;
    }
    if (FAILED(bridge.CreateShaderResourceView(replacement.Get(), &raw, {table}, true)) ||
        !resolve(currentLease, changed) || changed.ptr == reused.ptr) {
        std::puts("FAIL: Source mutation reused the first frame's snapshot");
        return 1;
    }
    const std::array gpuHandles{reused, changed};
    std::array<UINT32, gpuHandles.size()> values{};
    if (!ReadMirroredRawSrvWords(device.Get(), heap->NativeVisibleHeap(), gpuHandles, values) ||
        values != std::array{originalWord, replacementWord}) {
        std::puts("FAIL: In-flight prior contents or the replacement did not survive GPU readback");
        return 1;
    }

    previousLease.Reset();
    currentLease.Reset();
    D3D12_CPU_DESCRIPTOR_HANDLE reservedCpu{};
    UINT reservedIncrement = 0u, reservedBase = 0u;
    ComPtr<IUnknown> reservation;
    if (FAILED(bridge.AllocateReservedHeapRun(heap->NativeVisibleHeap(), retired.front().pool.capacity,
            reservedCpu, reservedIncrement, reservedBase, reservation)) || !reservation ||
        bridge.SnapshotDescriptorPools().front().pool.pressureDrainSucceeded == 0ull) {
        std::puts("FAIL: Allocation pressure did not release optional frame references");
        return 1;
    }
    reservation.Reset();
    if (!resolve(currentLease, changed)) return 2;
    currentLease.Reset();
    if (bridge.SnapshotDescriptorPools().front().pool.usedSlots != 0u) {
        std::puts("FAIL: A recording repinned the pool in the pressured frame");
        return 1;
    }
    bridge.AdvanceRetainedTableFrame();
    if (!resolve(currentLease, changed)) return 2;
    currentLease.Reset();
    bridge.AdvanceRetainedTableFrame();
    if (bridge.SnapshotDescriptorPools().front().pool.usedSlots != 1u) return 1;
    bridge.AdvanceRetainedTableFrame();
    if (bridge.SnapshotDescriptorPools().front().pool.usedSlots != 0u) {
        std::puts("FAIL: An untouched descriptor slice remained pinned after the following frame");
        return 1;
    }
    std::puts("PASS: Immutable table crossed retirement, respected source rewrite, and released on pressure or age");
    return 0;
}

// Historical ID: Phase 17 (zero-SEH SSE2 HashCbvTitleBytes and deferred-pending RO-guard arming).
int RunDeferredPendingRoArmAndCbvHash()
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
            const uint64_t h0 = Bridge::HashCbvTitleBytes(baseVa, sz, &usedAlias);
            const uint64_t hRepeat = Bridge::HashCbvTitleBytes(baseVa, sz, &usedAlias);
            if (h0 == 0ull || h0 != hRepeat) {
                std::printf("FAIL: PHASE17 HashCbvTitleBytes unstable for sz=%u\n", sz);
                return 1;
            }
            const UINT offsets[]{0u, sz / 2u, sz - 1u};
            for (UINT off : offsets) {
                cbvMem.ptr[off] ^= 0x5Au;
                const uint64_t hMut = Bridge::HashCbvTitleBytes(baseVa, sz);
                cbvMem.ptr[off] ^= 0x5Au;
                const uint64_t hRestored = Bridge::HashCbvTitleBytes(baseVa, sz);
                if (hMut == 0ull || hMut == h0 || hRestored != h0) {
                    std::printf("FAIL: PHASE17 HashCbvTitleBytes mutation check failed sz=%u off=%u\n", sz, off);
                    return 1;
                }
            }
        }
        if (Bridge::HashCbvTitleBytes(0ull, 256u) != 0ull ||
            Bridge::HashCbvTitleBytes(0x100ull, 256u) != 0ull ||
            Bridge::HashCbvTitleBytes(baseVa, 0u) != 0ull) {
            std::puts("FAIL: PHASE17 HashCbvTitleBytes did not reject invalid inputs");
            return 1;
        }
        DWORD oldProt = 0u;
        if (VirtualProtect(cbvMem.ptr, 4096u, PAGE_NOACCESS, &oldProt)) {
            const uint64_t noAccessHash = Bridge::HashCbvTitleBytes(baseVa, 256u);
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
        return ReturnTestSkip("PHASE17 native D3D12 device unavailable for Part B");
    }
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (inc != sizeof(Bridge::CpuMirrorToken)) {
        return ReturnTestSkip("PHASE17 incompatible descriptor increment for Part B");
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
        bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false}) != 1u ||
        !bridge.HasAnyShaderVisibleDeferredTexPending()) {
        std::puts("FAIL: PHASE17 did not publish a real deferred placeholder");
        return 1;
    }
    if (!ScarlettReadOnlyPageGuard::IsEnabled()) {
        return ReturnTestSkip("PHASE17 Part B RO-guard disabled");
    }
    if (!visHeap->MirrorRangeValidated()) {
        return ReturnTestBlocked("PHASE17 Part B mirror range not validated");
    }
    {
        for (int s = 0; s < 4; ++s) {
            const UINT synced = bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
            if (synced != 0u) {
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
        const UINT syncedQuiet = bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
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

// Mirrored eager stride publication oracle.
int RunMirroredEagerStridePublication()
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
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
            "EAGER-STRIDE mirrored overflow heap setup (inc=%u expect=%zu direct=%u)",
            increment, sizeof(Bridge::CpuMirrorToken), heap ? heap->DirectVisibleCount() : 0u);
        return ReturnTestBlocked(msg);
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
    desc.Width = sizeof(expected) + sizeof(uint32_t);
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
    // Lease strides are nonzero but must never extend the direct guest prefix.
    list->CopyBufferRegion(readback.Get(), sizeof(expected), strides,
        pc_compat::stride_layout::directCountOffset, sizeof(uint32_t));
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
    const D3D12_RANGE read{0u, sizeof(expected) + sizeof(uint32_t)}, noWrite{};
    if (FAILED(readback->Map(0u, &read, &mapped)) || !mapped) return 2;
    const auto prefix = static_cast<const uint32_t*>(mapped)[expected.size()];
    decltype(expected) actual{};
    std::memcpy(actual.data(), mapped, sizeof(actual));
    readback->Unmap(0u, &noWrite);
    if (prefix != heap->DirectVisibleCount() || leases.front()->BaseIndex() < prefix) return 1;
    for (size_t i = 0u; i < expected.size(); ++i) {
        if (actual[i] != expected[i]) {
            std::printf("FAIL: EAGER-STRIDE GPU lease slot %zu: got %u expected %u\n", i, actual[i], expected[i]);
            return 1;
        }
    }
    std::puts("PASS: eager SRV/UAV leases publish independent RAW and structured strides");
    return 0;
}

int CheckCapacityRetainedSrvGpuReadback(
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

// Two guest textures wrapping one desktop texture must keep distinct address facts.
int RunTextureSummaryViewAddress()
{
    using Bridge = ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;
    constexpr auto kHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    constexpr UINT kLogicalSlots = 128u;
    constexpr UINT kOverflowSlot = 80u;
    constexpr std::array<UINT64, 2> titleAddresses{0x10200000ull, 0x20200000ull};
    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return ReturnTestBlocked("Texture summary D3D12 device");

    const D3D12_HEAP_PROPERTIES properties{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 32u, 32u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM,
        {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> native;
    if (FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&native)))) {
        return ReturnTestBlocked("Texture summary backing resource");
    }
    auto registry = ScarlettResourceAddressRegistry::Create();
    if (!registry) return ReturnTestBlocked("Texture summary resource registry");
    std::array<ComPtr<ID3D12Resource>, titleAddresses.size()> guest;
    for (size_t i = 0u; i < guest.size(); ++i) {
        if (FAILED(ScarlettResource::Wrap(
                native.Get(), titleAddresses[i], 65536ull, true, IID_PPV_ARGS(&guest[i]), registry))) {
            return ReturnTestBlocked("Texture summary guest proxies");
        }
    }

    if (!registry->HasMultipleNativeBindings(native.Get())) {
        std::puts("FAIL: texture summary test did not register both guest addresses");
        return 1;
    }

    std::array<Bridge::CpuMirrorToken, kLogicalSlots> tokens{};
    const auto titleBase = reinterpret_cast<UINT64>(tokens.data());
    const UINT increment = device->GetDescriptorHandleIncrementSize(kHeapType);
    Bridge bridge(device.Get(), registry);
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(63u, 0u);
    Bridge::HeapOptions options{};
    options.xboxCpu = {titleBase, increment};
    options.xboxGpu = {titleBase, increment};
    options.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        kHeapType, kLogicalSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (increment != sizeof(tokens[0]) || FAILED(bridge.CreateHeap(heapDesc, options, heap)) ||
        !heap || kOverflowSlot < heap->DirectVisibleCount()) {
        return ReturnTestBlocked("Texture summary mirror heap");
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = desc.Format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1u;
    for (size_t i = 0u; i < guest.size(); ++i) {
        if (FAILED(bridge.CreateShaderResourceView(guest[i].Get(), &srv,
                {static_cast<SIZE_T>(titleBase + i * increment)})) ||
            tokens[i].magic != Bridge::kCpuMirrorTokenMagic) {
            std::puts("FAIL: texture summary mirror publication");
            return 1;
        }
        tokens[kOverflowSlot + i] = tokens[i];
    }
    if (tokens[0].view.recordId == tokens[1].view.recordId) {
        std::puts("FAIL: texture mirrors conflated two guest addresses");
        return 1;
    }

    const auto checkSummary = [&](UINT firstSlot, ID3D12Resource* sidecar) {
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        ComPtr<Bridge::DynamicTableLease> lease;
        UINT gpuSlot = 0u;
        if (FAILED(bridge.ResolveGpuTableForTranslated(titleBase + UINT64{firstSlot} * increment,
                static_cast<UINT>(guest.size()), gpu, nullptr, &gpuSlot, nullptr, &lease, true)) || !lease) {
            return false;
        }
        const auto summary = lease->ResourceAccessSummary();
        if (!summary || !summary->hasCompleteTextureAccess || summary->textureEntries.size() != guest.size()) {
            return false;
        }
        for (size_t i = 0u; i < guest.size(); ++i) {
            const auto& entry = summary->textureEntries[i];
            if (entry.slot != i || entry.titleAddr != titleAddresses[i] ||
                entry.resource != native.Get() || !entry.viewKnown) {
                return false;
            }
        }

        if (!sidecar) return true;
        // This GPU sidecar still carries only the title addresses required by
        // shader-visible buffer and acceleration-structure views.
        const D3D12_RANGE readRange{
            gpuSlot * sizeof(UINT64), (gpuSlot + guest.size()) * sizeof(UINT64)};
        const D3D12_RANGE noWrite{};
        void* mapped = nullptr;
        if (FAILED(sidecar->Map(0u, &readRange, &mapped)) || !mapped) return false;
        const auto* addresses = static_cast<const UINT64*>(mapped) + gpuSlot;
        const bool textureGpuAddressIsEmpty = addresses[0] == 0ull && addresses[1] == 0ull;
        sidecar->Unmap(0u, &noWrite);
        return textureGpuAddressIsEmpty;
    };

    if (!checkSummary(0u, nullptr)) {
        std::puts("FAIL: texture summary lost its address without the view-address sidecar");
        return 1;
    }
    auto* sidecar = bridge.AcquireLiveViewAddressBufferForNativeHeap(heap->NativeVisibleHeap());
    if (!sidecar || !checkSummary(kOverflowSlot, sidecar)) {
        std::puts("FAIL: copied texture summary or shader view-address sidecar");
        return 1;
    }
    std::puts("PASS: mirrored textures preserve each guest address with and without the shader sidecar");
    return 0;
}

// Mirrored eager SRV capacity retention GPU readback oracle.
int RunMirroredEagerSrvCapacity()
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;
    using pc_compat::translated_detail::CreateDefaultBuffer;

    using Access = pc_compat::DescriptorBridgeTestAccess;
    // Select candidates for the protected SRV's shard without populating
    // unrelated shards. Use the actual production capacity and hash.
    constexpr UINT kShardCount = Access::CpuMirrorShardCount();
    constexpr UINT kPressureViewLimit = kShardCount * (Access::CpuMirrorShardSoftCapacity() + 2048u);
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
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
            "MIRROR-SRV-CAPACITY mirrored overflow heap setup (inc=%u expect=%zu direct=%u)",
            increment, sizeof(Bridge::CpuMirrorToken), heap ? heap->DirectVisibleCount() : 0u);
        return ReturnTestBlocked(msg);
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
    Bridge::CpuMirrorToken scratch{}, firstUavInShard{};
    bool recycled = false;
    UINT inserted = 0u;
    for (UINT i = 0; i < kPressureViewLimit; ++i) {
        // A unique, in-bounds PendingRawCache UAV per write exercises evictable
        // record-store capacity without affecting protected title-visible records.
        uav.Buffer.FirstElement = i;
        const uint64_t hash = Access::PredictPendingRawCacheUavHash(pressure.Get(), uav);
        if ((hash & (kShardCount - 1u)) != shard) continue;
        if (!Access::InternPendingRawCacheUavToken(
                bridge, pressure.Get(), &uav, 0u, scratch) ||
            scratch.magic != Bridge::kCpuMirrorTokenMagic || !scratch.view.recordId ||
            scratch.view.contentHash != hash) {
            std::printf("FAIL: MIRROR-SRV-CAPACITY pressure UAV publication/hash mismatch at view %u\n", i);
            return 1;
        }
        ++inserted;
        if (!firstUavInShard.view.recordId) firstUavInShard = scratch;
        if (scratch.view.recordId == firstUavInShard.view.recordId &&
            scratch.kindAndGen != firstUavInShard.kindAndGen) {
            recycled = true;
            std::printf("MIRROR-SRV-CAPACITY shard %u recycled UAV record %u after %u inserts (%u candidates)\n",
                shard, scratch.view.recordId, inserted, i + 1u);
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

// Parameterized shadow UAV slot publication and implicit clear heap retention.
int RunShadowUavSlotPublication(bool bindWithClear)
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
    const HRESULT resolveAfterSubmitHr = bridge.ResolveGpu(titleBase, 1u, recordedHeap, nullptr, true);
    if (SUCCEEDED(resolveAfterSubmitHr) && recordedHeap.ptr == gpu[0].ptr) {
        retainedHeap = heapOwner;
    }
    const HRESULT released = gate->Signal(1ull);
    if (FAILED(released) || !retainedHeap) {
        HRESULT obsRemoved = S_OK;
        const bool obsFlag = pc_compat::d3d12_internal::queue_state_detail::IsDeviceRemovedObserved(&obsRemoved);
        std::printf(
            "FAIL: submitting the list did not retain its logical descriptor heap "
            "(resolveHr=0x%08lX recGpu=0x%llX expGpu=0x%llX released=0x%08lX depFail=0x%08lX devRem=0x%08lX obsRem=%u/0x%08lX)\n",
            static_cast<unsigned long>(resolveAfterSubmitHr),
            static_cast<unsigned long long>(recordedHeap.ptr),
            static_cast<unsigned long long>(gpu[0].ptr),
            static_cast<unsigned long>(released),
            static_cast<unsigned long>(titleQueue->dependencyFailure.load(std::memory_order_acquire)),
            static_cast<unsigned long>(device->GetDeviceRemovedReason()),
            obsFlag ? 1u : 0u,
            static_cast<unsigned long>(obsRemoved));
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

// Mirrored raw UAV tail aliasing GPU oracle.
int RunUavClearRangeAndFailure()
{
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::test_fixtures;
    using Bridge = ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;
    using ListPtr = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>;
    constexpr UINT kClearWord = 0x3f800000u;
    constexpr UINT kAdjacentCpuWord = 0xdfa31972u;
    constexpr std::array<UINT, 16u> seed{
        0xa0u, 0xa1u, 0xa2u, 0xa3u, 0xa4u, 0xa5u, 0xa6u, 0xa7u,
        0xa8u, 0xa9u, 0xaau, 0xabu, 0xacu, 0xadu, 0xaeu, 0xafu};
    constexpr UINT64 kViewOffset = 4u * sizeof(UINT);
    constexpr UINT64 kAdjacentOffset = 12u * sizeof(UINT);
    constexpr D3D12_RECT rects[]{{1, 0, 3, 1}, {2, 0, 4, 1}};
    constexpr D3D12_RECT badRect{0, 0, 1, 2};
    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return 2;

    // The direct GPU descriptor and the shadow descriptor have different native
    // offsets. Both write the same title range and must publish the same bytes.
    for (bool shadowed : {false, true}) {
        CommandQueueFixture gpu;
        ComPtr<ID3D12Resource> buffer, upload, adjacent, readback, shadow;
        if (FAILED(gpu.Initialize(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, false)) ||
            FAILED(CreateCommittedBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
                sizeof(seed), buffer, shadowed ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) ||
            FAILED(CreateSeededUploadBuffer(device.Get(), seed.data(), sizeof(seed), upload)) ||
            FAILED(CreateSeededUploadBuffer(device.Get(), &kAdjacentCpuWord, sizeof(UINT), adjacent)) ||
            FAILED(CreateCommittedBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                sizeof(seed), readback))) return 2;
        gpu.List()->CopyBufferRegion(buffer.Get(), 0ull, upload.Get(), 0ull, sizeof(seed));
        if (FAILED(gpu.SubmitAndWait()) || FAILED(TrackWritableBufferUses(*buffer.Get()))) return 2;
        struct ForgetTrackedBuffer {
            ID3D12Resource* resource;
            ~ForgetTrackedBuffer() { GpuWrittenResourceTracker::Instance().ForgetResource(resource); }
        } cleanup{buffer.Get()};

        const auto bridge = std::make_shared<Bridge>(device.Get());
        bridge->SetCpuCopyMirrorEnabled(shadowed);
        bridge->SetTranslatedHeapLayout(7u, 0u);
        constexpr UINT kSlots = 8u;
        const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        std::array<Bridge::CpuMirrorToken, kSlots> titleSlots{};
        const UINT64 titleBase = reinterpret_cast<UINT64>(titleSlots.data());
        Bridge::HeapOptions opts{};
        opts.xboxCpu = {titleBase, increment};
        opts.xboxGpu = {titleBase, increment};
        opts.mirrorXboxCpu = shadowed;
        std::unique_ptr<Bridge::Heap> heap;
        const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        if (FAILED(bridge->CreateHeap(heapDesc, opts, heap)) || !heap) return 2;
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle{titleBase};
        const D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle{static_cast<SIZE_T>(titleBase)};
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        view.Buffer.NumElements = 4u;
        if (shadowed) {
            if (FAILED(CreateCommittedBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
                    16u, shadow, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) return 2;
            auto entry = Bridge::BuildBufferRangeShadowEntry(shadow, buffer.Get(), kViewOffset, 16u, false);
            view.Format = DXGI_FORMAT_R32_TYPELESS;
            view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            if (FAILED(bridge->WriteShadowedUnorderedAccessView(cpuHandle, std::move(entry), nullptr, &view, 0u))) return 2;
        } else {
            view.Format = DXGI_FORMAT_R32_UINT;
            view.Buffer.FirstElement = kViewOffset / sizeof(UINT);
            if (FAILED(bridge->CreateUnorderedAccessView(buffer.Get(), nullptr, &view, cpuHandle))) return 2;
        }

        const auto makeList = [&]() -> ListPtr {
            ListPtr result(nullptr, &ScarlettCommandList::Release);
            if (FAILED(gpu.BeginRecording())) return result;
            result.reset(new ScarlettCommandList(ComPtr<ID3D12GraphicsCommandList>(gpu.List()), gpu.Allocator(), false, bridge));
            if (!result->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) result.reset();
            return result;
        };
        constexpr UINT uintClear[]{kClearWord, 0u, 0u, 0u};
        constexpr FLOAT floatClear[]{1.0f, 0.0f, 0.0f, 0.0f};
        // Rejected recordings are closed on new native lists and never executed.
        for (UINT rejection = 0u; rejection < (shadowed ? 3u : 4u); ++rejection) {
            ComPtr<ID3D12GraphicsCommandList> native;
            if (FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.Allocator(),
                nullptr, IID_PPV_ARGS(&native)))) return 2;
            const ListPtr title(new ScarlettCommandList(std::move(native), gpu.Allocator(), false, bridge),
                &ScarlettCommandList::Release);
            if (!title->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return 2;
            if (rejection == 3u) {
                cmdlist_core_detail::VTableClearUnorderedAccessViewFloatX(title.get(), gpuHandle, cpuHandle,
                    buffer.Get(), floatClear, 0u, nullptr);
            } else {
                cmdlist_core_detail::VTableClearUnorderedAccessViewUintX(title.get(),
                    rejection == 2u ? D3D12_GPU_DESCRIPTOR_HANDLE{} : gpuHandle, cpuHandle, buffer.Get(),
                    rejection == 0u ? nullptr : uintClear, rejection == 1u ? 1u : 0u, &badRect);
            }
            const HRESULT hr = ScarlettCommandList::Close(title.get());
            if (FAILED(title->recordingStatus) && FAILED(hr) && title->writableBufferOwnership.empty()) continue;
            std::printf("FAIL: rejected UAV clear %u recorded work or closed with 0x%08lx\n", rejection,
                static_cast<unsigned long>(hr));
            return 1;
        }

        auto title = makeList();
        if (!title) return 2;
        auto* native = gpu.List();
        if (shadowed) {
            cmdlist_core_detail::VTableClearUnorderedAccessViewFloatX(title.get(), gpuHandle, cpuHandle,
                buffer.Get(), floatClear, static_cast<UINT>(std::size(rects)), rects);
        } else {
            const auto toUav = TransitionBarrier(buffer.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            native->ResourceBarrier(1u, &toUav);
            cmdlist_core_detail::VTableClearUnorderedAccessViewUintX(title.get(), gpuHandle, cpuHandle,
                buffer.Get(), uintClear, static_cast<UINT>(std::size(rects)), rects);
        }
        cmdlist_core_detail::FlushPendingBarriersIfAny(title.get());
        const auto toCopy = TransitionBarrier(buffer.Get(), shadowed ? D3D12_RESOURCE_STATE_COMMON :
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        native->ResourceBarrier(1u, &toCopy);
        native->CopyBufferRegion(buffer.Get(), kAdjacentOffset, adjacent.Get(), 0ull, sizeof(UINT));
        const auto toSource = TransitionBarrier(buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        native->ResourceBarrier(1u, &toSource);
        native->CopyBufferRegion(readback.Get(), 0ull, buffer.Get(), 0ull, sizeof(seed));
        if (FAILED(ScarlettCommandList::Close(title.get()))) return 1;

        const auto verifyOwnership = [&](bool submitted) {
            WritableBufferMigrationReservation reservation;
            ID3D12Resource* const buffers[]{buffer.Get()};
            std::vector<WritableBufferRange> writes;
            return SUCCEEDED(reservation.Acquire(buffers)) && SUCCEEDED(reservation.GetAdmittedWrites(*buffer.Get(), writes)) &&
                (submitted ? writes.size() == 1u && writes[0].begin == 5u * sizeof(UINT) &&
                    writes[0].end == 8u * sizeof(UINT) : writes.empty());
        };
        if (!verifyOwnership(false)) {
            std::puts("FAIL: an unsubmitted partial UAV clear acquired migration ownership");
            return 1;
        }
        const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
            new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, D3D12_COMMAND_LIST_TYPE_DIRECT,
                ComPtr<ID3D12CommandQueue>(gpu.Queue()), {}}, &ScarlettCommandQueue::Release);
        void* const lists[]{title.get()};
        ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
        DrainOrderedAsyncSubmitLaneForGlobalSync();
        const UINT64 fenceValue = gpu.NextFenceValue();
        if (FAILED(gpu.Queue()->Signal(gpu.Fence(), fenceValue)) ||
            FAILED(WaitForNativeFence(gpu.Fence(), fenceValue, 5000u, gpu.FenceEvent(), device.Get()))) return 1;
        auto expected = seed;
        expected[5] = expected[6] = expected[7] = kClearWord;
        expected[12] = kAdjacentCpuWord;
        if (!verifyOwnership(true) || CompareReadbackBufferBytes(readback.Get(), std::as_bytes(std::span(expected))) != S_OK) {
            std::printf("FAIL: %s UAV clear range, adjacent data or admitted ownership\n", shadowed ? "shadow" : "direct");
            return 1;
        }
    }
    std::puts("PASS: partial typed and RAW-shadow UAV clears preserve adjacent bytes and publish only the submitted range");
    return 0;
}

int RunMirroredRawUavTailAliasing()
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
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
            "ARCH-07 incompatible CPU-mirror descriptor increment (inc=%u expect=%zu)",
            increment, sizeof(Bridge::CpuMirrorToken));
        return ReturnTestBlocked(msg);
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

// Historical ID: Phase 28 (direct-bindless mid-CL lazy SRV upgrade, vaRebindDirty drain, dirtySlots flush, direct-UAV GpuWritten).
int RunDirectBindlessMidClMaterialization()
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
    constexpr UINT kSlotRebindC = 158u;
    constexpr UINT kSlotUnrelated = 159u;
    constexpr UINT64 kCompactBytes = 256ull * 1024ull;
    constexpr UINT64 kTitleVaA = 0x814A205660ull;
    constexpr UINT64 kTitleVaB = 0x814A405660ull;
    constexpr UINT64 kTitleVaC = kTitleVaB + 0x20000ull;
    constexpr UINT64 kTitleVaUnrelated = kTitleVaB + 0x10000ull;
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
        const D3D12_HEAP_PROPERTIES rbProps = test_fixtures::HeapProps(D3D12_HEAP_TYPE_READBACK);
        const D3D12_RESOURCE_DESC rbDesc = test_fixtures::BufferDesc(256ull);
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
            const bool unrelated = srv.Buffer.NumElements == kCompactBytes / 4ull - 2ull;
            const bool second = srv.Buffer.NumElements == kCompactBytes / 4ull - 1ull;
            auto* live = unrelated ? nullptr : d.liveBuf;
            out.resource = live ? live : d.fallbackBuf;
            out.resourceIsNativeUnwrapped = true;
            out.srvDesc = srv;
            out.umaFallbackBufTitleVa = live ? 0ull :
                unrelated ? kTitleVaUnrelated : second ? kTitleVaC : d.titleVa;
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
        visHeap->DirectVisibleCount() <= kSlotUnrelated) {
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
    DescriptorBridgeTestAccess::DirectSlotInspection infoA{};
    if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotLazyA, infoA) ||
        proxyA->IsMaterialized() ||
        infoA.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateLazyPlaceholder ||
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
    // Different token identities, two changed VAs across shards, and a live
    // unrelated VA between them. A batch must not invalidate its bounding box.
    const auto stageExtra = [&](UINT slot, UINT reduction) {
        auto view = rawSrv;
        view.Buffer.NumElements -= reduction;
        Bridge::CpuMirrorToken token{};
        if (FAILED(bridge.StagePendingRawWrite(reinterpret_cast<SIZE_T>(&token), false,
                &lazyDesc, static_cast<uint8_t>(sizeof(lazyDesc)),
                &view, static_cast<uint8_t>(sizeof(view)))) ||
            !Bridge::IsPendingRawToken(token)) return false;
        tokens[slot] = token;
        return true;
    };
    if (!stageExtra(kSlotRebindC, 1u) || !stageExtra(kSlotUnrelated, 2u)) return 1;
    (void)bridge.SyncTouchedMirroredHeapsForSubmission({
        .queryWriteWatch = &DeferredMirrorTestDecoder::QueryWatch,
        .hasWriteWatch = &DeferredMirrorTestDecoder::HasWatch,
        .allowDeferredUmaTex = false});
    DescriptorBridgeTestAccess::DirectSlotInspection infoB{};
    if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotRebindB, infoB) ||
        infoB.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
        infoB.resource.Get() != zeroFallbackBuf.Get()) {
        std::printf("FAIL: PHASE28 slot 152 did not bind zero UMA fallback initially (state=%u res=%p)\n",
            static_cast<unsigned>(infoB.slotState), static_cast<void*>(infoB.resource.Get()));
        return 1;
    }

    const auto slotResourceIs = [&](UINT slot, ID3D12Resource* expected) {
        DescriptorBridgeTestAccess::DirectSlotInspection info{};
        return DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, slot, info) &&
            info.resource.Get() == expected;
    };
    if (!slotResourceIs(kSlotRebindC, zeroFallbackBuf.Get()) ||
        !slotResourceIs(kSlotUnrelated, zeroFallbackBuf.Get())) return 1;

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
    constexpr UINT64 rebindVas[]{kTitleVaB, kTitleVaC};
    const UINT vaInvalidated = bridge.NotifyTitleVaResourcesCreated(rebindVas);
    if (vaInvalidated < 2u || !bridge.HasAnyShaderVisibleDirectWork() ||
        !slotResourceIs(kSlotUnrelated, zeroFallbackBuf.Get())) {
        std::printf("FAIL: PHASE28 batched VA rebind missed a slot or invalidated an unrelated VA (inv=%u work=%u)\n",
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
    if (upgradedNow < 3u || !slotResourceIs(kSlotRebindC, nativeBufB.Get()) ||
        !slotResourceIs(kSlotUnrelated, zeroFallbackBuf.Get())) {
        std::printf("FAIL: PHASE28 mid-CL MaterializeDirtyForVisibleHeap upgraded=%u (expected >= 3 and exact rebinds)\n", upgradedNow);
        return 1;
    }
    if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotLazyA, infoA) ||
        infoA.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
        infoA.hasLazySrv || infoA.resource.Get() != nativeBufA) {
        std::printf("FAIL: PHASE28 slot 150 not upgraded to nativeBufA (state=%u lazy=%u res=%p exp=%p)\n",
            static_cast<unsigned>(infoA.slotState), infoA.hasLazySrv ? 1u : 0u,
            static_cast<void*>(infoA.resource.Get()), static_cast<void*>(nativeBufA));
        return 1;
    }
    if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotRebindB, infoB) ||
        infoB.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
        infoB.resource.Get() != nativeBufB.Get()) {
        std::printf("FAIL: PHASE28 slot 152 not rebound to nativeBufB (state=%u res=%p exp=%p)\n",
            static_cast<unsigned>(infoB.slotState), static_cast<void*>(infoB.resource.Get()),
            static_cast<void*>(nativeBufB.Get()));
        return 1;
    }

    // Path C: dirtySlots_ on direct-visible slot must wake HasAnyShaderVisibleDirectWork and flush mid-CL.
    pc_compat::DescriptorBridgeTestAccess::MarkSlotDirty(*visHeap, kSlotLazyA);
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
    list->SetComputeRootDescriptorTable(0u, {gpuStart.ptr + UINT64{kSlotRebindC} * nativeInc});
    list->SetComputeRootUnorderedAccessView(1u, outBuf->GetGPUVirtualAddress() + 32ull);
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
    if (bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true}) == 0u ||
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
        outWords[4] != kMagic0 || outWords[5] != kMagic1 ||
        outWords[8] != kMagic0 || outWords[9] != kMagic1) {
        std::printf("FAIL: PHASE28 GPU readback mismatch (slot150=0x%08X,0x%08X slot152=0x%08X,0x%08X)\n",
            outWords[0], outWords[1], outWords[4], outWords[5]);
        return 1;
    }
    std::puts("PASS: PHASE28 direct-bindless mid-CL lazy SRV upgrade, vaRebindDirty drain, dirtySlots flush, direct-UAV GpuWritten marking, and GPU readback verified");
    return 0;
}

int RunDirectBindlessTypedSrvRefresh()
{
    using Bridge = ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return ReturnTestBlocked("Typed bindless SRV D3D12 device");
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(pc_compat::test_fixtures::CreateCommittedBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_COMMON, 256u, buffer))) {
        return ReturnTestBlocked("Typed bindless SRV resource");
    }
    constexpr UINT narrowSlot = 1u;
    constexpr UINT duplicateSlot = 2u;
    constexpr UINT wideSlot = 513u;
    constexpr UINT otherStripeSlot = 65u;
    constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{type, 514u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    Bridge bridge(device.Get());
    // Reserve translated tail space for the dynamic pool and clamp slot.
    // This keeps all 514 authored slots directly visible.
    bridge.SetTranslatedHeapLayout(1023u, 0u);
    std::unique_ptr<Bridge::Heap> heap;
    const HRESULT heapHr = bridge.CreateHeap(heapDesc, {}, heap);
    if (FAILED(heapHr) || !heap || heap->DirectVisibleCount() <= wideSlot) {
        std::printf("FAIL: typed bindless SRV heap hr=0x%08lX direct=%u\n",
            static_cast<unsigned long>(heapHr), heap ? heap->DirectVisibleCount() : 0u);
        return 1;
    }
    auto* const visibleHeap = heap->NativeVisibleHeap();
    const SIZE_T base = visibleHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    const UINT step = device->GetDescriptorHandleIncrementSize(type);
    const auto handle = [&](UINT slot) { return D3D12_CPU_DESCRIPTOR_HANDLE{base + SIZE_T{slot} * step}; };
    const auto write = [&](UINT slot, DXGI_FORMAT format, UINT64 first) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.FirstElement = first;
        srv.Buffer.NumElements = 4u;
        return SUCCEEDED(bridge.CreateShaderResourceView(buffer.Get(), &srv, handle(slot), true));
    };
    std::vector<Bridge::DirectBufferSrvEntry> views;
    const auto collect = [&](size_t expected) {
        return bridge.CollectDirectBufferSrvViews(visibleHeap, views) == S_OK && views.size() == expected;
    };
    if (!collect(0u) ||
        !write(narrowSlot, DXGI_FORMAT_R16_UINT, 0ull) ||
        !write(wideSlot, DXGI_FORMAT_R32_UINT, 0ull) ||
        !write(duplicateSlot, DXGI_FORMAT_R16_UINT, 0ull) ||
        !collect(2u) ||
        !std::any_of(views.begin(), views.end(), [](const auto& v) { return v.srv.Format == DXGI_FORMAT_R16_UINT; }) ||
        !std::any_of(views.begin(), views.end(), [](const auto& v) { return v.srv.Format == DXGI_FORMAT_R32_UINT; })) {
        std::puts("FAIL: typed bindless collection did not deduplicate only exact views");
        return 1;
    }
    bridge.Invalidate(type, handle(duplicateSlot).ptr, 1u);

    // Slot 1 and slot 513 share a stripe. Retiring one must leave the stripe
    // active. Slot 65 is in a different mask word and must survive its removal.
    bridge.Invalidate(type, handle(narrowSlot).ptr, 1u);
    if (!write(otherStripeSlot, DXGI_FORMAT_R32_UINT, 8ull) || !collect(2u)) {
        std::puts("FAIL: a live bindless buffer stripe disappeared during collection");
        return 1;
    }
    bridge.Invalidate(type, handle(wideSlot).ptr, 1u);
    if (!collect(1u) || views.front().slot != otherStripeSlot) {
        std::puts("FAIL: retiring the final buffer in one stripe affected a different stripe");
        return 1;
    }

    auto& gpuWrites = GpuWrittenResourceTracker::Instance();
    gpuWrites.MarkWritten(buffer.Get());
    // Ownership does not invalidate the structural access set. Submission
    // checks the current written ranges, including ownership reclaimed later.
    const bool keptGpuOwned = write(narrowSlot, DXGI_FORMAT_R16_UINT, 0ull) && collect(2u);
    gpuWrites.ForgetResource(buffer.Get());
    if (!keptGpuOwned || !collect(2u)) {
        std::puts("FAIL: GPU ownership changed the bindless structural collection");
        return 1;
    }
    return kTestRcPass;
}

// Historical ID: Phase 30 Parts G (R16), M (R22), N3 (R23), and N4 (R23).
// Direct-bindless evicted buffer SRV revival, >4 MiB upload-buffer non-ping-pong
// guard, vaTopologyEpoch decoupling for MaterializeDirtyForVisibleHeap, and
// InPlaceSlotArray / PreRestagedCbvView across 0, 4, and 10 title-backed CBVs.
int RunBindlessEvictionRevivalAndCbvRestage()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;

    DirectQueueFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("Bindless revival/CBV fixture device init failed");
    }

    // Part G (R16 direct-bindless evicted buffer SRV revival):
    // When a direct-bindless buffer SRV is evicted via ForgetMirroredResource(slab, true, false)
    // (simulating UmaBufferSlabPool dynamic slab detach), SyncTouchedMirroredHeapsForSubmission(..., false)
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
        if (!fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, slab1) ||
            !fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, slab2)) {
            return 2;
        }
        struct EvictDecoderG {
            ID3D12Resource* activeBuf = nullptr;
        } decoderG{slab1.Get()};

        auto bridgePtr = std::make_unique<Bridge>(fx.device.Get());
        Bridge& bridge = *bridgePtr;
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
        (void)bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
        DescriptorBridgeTestAccess::DirectSlotInspection info{};
        if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotDirect, info) ||
            info.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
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
        if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotDirect, info) ||
            info.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateUninitialized ||
            info.resource != nullptr) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part G eviction did not clear direct slot (state=%u res=%p)\n",
                static_cast<unsigned>(info.slotState), static_cast<void*>(info.resource.Get()));
            return 1;
        }

        // SyncTouchedMirroredHeapsForSubmission with allowDeferredUmaTex=false MUST revive the evicted
        // direct-bindless buffer slot to slab2 with zero root-table copy, and steady-state
        // subsequent sync MUST return 0 (hint bit cleared, zero livelock).
        const UINT revived = bridge.SyncTouchedMirroredHeapsForSubmission({
            .queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
        const bool inspectedAfter = DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotDirect, info);
        const UINT steady = bridge.SyncTouchedMirroredHeapsForSubmission({
            .queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
        bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
        if (revived == 0u || !inspectedAfter ||
            info.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
            info.resource.Get() != slab2.Get() || steady != 0u) {
            std::printf("FAIL: PHASE30 Part G direct-bindless revival failed "
                "(revived=%u steady=%u state=%u res=%p exp=%p)\n",
                revived, steady, static_cast<unsigned>(info.slotState),
                static_cast<void*>(info.resource.Get()), static_cast<void*>(slab2.Get()));
            return 1;
        }
    }

    // Part M (R22 >4 MiB umaBuffers_ LRU eviction must NOT enter background EvictedDirectBufSlotHint):
    // When a direct-visible buffer SRV larger than 4 MiB is evicted
    // via ForgetMirroredResource(..., enqueueRebind=false), PurgeNativeViewResource MUST mark only
    // the demand-revival origin hint (NOT EvictedDirectBufSlotHint) so SyncTouchedMirroredHeapsForSubmission does
    // not ping-pong >4 MiB upload buffers through GetOrCreateUploadBuffer (bufUp).
    {
        using Bridge = pc_compat::ScarlettDescriptorBridge;
        constexpr UINT kNumSlots = 512u;
        constexpr UINT kSlotBig = 185u;
        constexpr UINT64 bigBufBytes = 5ull * 1024ull * 1024ull;
        constexpr UINT kMirrorStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
        void* rawMirror = VirtualAlloc(
            nullptr, SIZE_T{kNumSlots} * kMirrorStride, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        struct MirrorGuardM { void* p; ~MirrorGuardM() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } mgM{rawMirror};
        if (!rawMirror) return 2;
        auto* const tokens = static_cast<Bridge::CpuMirrorToken*>(rawMirror);
        const SIZE_T visBase = reinterpret_cast<SIZE_T>(tokens);

        ComPtr<ID3D12Resource> bigBuf1, bigBuf2;
        if (!fx.CreateBuffer(bigBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, bigBuf1) ||
            !fx.CreateBuffer(bigBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, bigBuf2)) {
            return 2;
        }
        struct BigDecoderM {
            ID3D12Resource* activeBuf = nullptr;
        } decoderM{bigBuf1.Get()};

        auto bridgePtr = std::make_unique<Bridge>(fx.device.Get());
        Bridge& bridge = *bridgePtr;
        bridge.SetCpuCopyMirrorEnabled(true);
        bridge.SetPendingRawMaterializeCallback(
            [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
               Bridge::PendingRawMaterializeResult& out) noexcept {
                auto& d = *static_cast<BigDecoderM*>(context);
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                if (req.isUav || !d.activeBuf || req.viewLen < sizeof(srv)) return false;
                std::memcpy(&srv, req.viewBytes, sizeof(srv));
                out.ok = true;
                out.isUav = false;
                out.resource = d.activeBuf;
                out.resourceIsNativeUnwrapped = true;
                out.srvDesc = srv;
                return true;
            }, &decoderM);

        Bridge::HeapOptions visOpts{};
        visOpts.xboxCpu = {visBase, kMirrorStride};
        visOpts.xboxGpu = {visBase, kMirrorStride};
        visOpts.mirrorXboxCpu = true;
        D3D12_DESCRIPTOR_HEAP_DESC visHd{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kNumSlots,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        std::unique_ptr<Bridge::Heap> visHeap;
        if (FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap ||
            kSlotBig >= visHeap->DirectVisibleCount()) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part M CreateHeap failed");
            return 1;
        }
        ID3D12DescriptorHeap* const visibleNative = visHeap->NativeVisibleHeap();

        D3D12_RESOURCE_DESC bigResDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bigBufBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        D3D12_SHADER_RESOURCE_VIEW_DESC bigRawSrv{};
        bigRawSrv.Format = DXGI_FORMAT_R32_TYPELESS;
        bigRawSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        bigRawSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        bigRawSrv.Buffer.FirstElement = 0ull;
        bigRawSrv.Buffer.NumElements = static_cast<UINT>(bigBufBytes / 4ull);
        bigRawSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

        Bridge::CpuMirrorToken bigTok{};
        if (FAILED(bridge.StagePendingRawWrite(
                reinterpret_cast<SIZE_T>(&bigTok), false,
                &bigResDesc, static_cast<uint8_t>(sizeof(bigResDesc)),
                &bigRawSrv, static_cast<uint8_t>(sizeof(bigRawSrv)))) ||
            !Bridge::IsPendingRawToken(bigTok)) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part M StagePendingRawWrite failed");
            return 1;
        }
        std::memcpy(&tokens[kSlotBig], &bigTok, sizeof(bigTok));
        (void)bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
        decoderM.activeBuf = bigBuf2.Get();
        bridge.ForgetMirroredResource(bigBuf1.Get(), /*allowComDeref=*/true, /*enqueueRebind=*/false);
        // SyncTouchedMirroredHeapsForSubmission MUST NOT background-revive the >slabBytes evicted upload buffer!
        (void)bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
        DescriptorBridgeTestAccess::DirectSlotInspection info{};
        const bool inspected = DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotBig, info);
        bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
        if (!inspected ||
            info.slotState == DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative) {
            std::printf("FAIL: PHASE30 Part M >slabBytes buffer unexpectedly background-revived "
                "(state=%u)\n",
                inspected ? static_cast<unsigned>(info.slotState) : 99u);
            return 1;
        }
    }

    // Parts N3 + N4: MaterializeDirtyForVisibleHeap vaTopologyEpoch decoupling and
    // InPlaceSlotArray / PreRestagedCbvView across 0, 4, and 10 title-backed CBVs.
    {
        using Bridge = pc_compat::ScarlettDescriptorBridge;
        constexpr UINT kNumSlots = 512u;
        constexpr UINT kSlotCbvBase = 32u;
        constexpr UINT kCbvTestCount = 10u;
        constexpr UINT kSlotSrvBase = 160u;
        constexpr UINT kMirrorStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
        const SIZE_T mirrorBytes = SIZE_T{kNumSlots} * kMirrorStride;
        ScopedVirtualMem rawVisMem;
        ScopedVirtualMem pageCbvMem;
        if (!rawVisMem.Allocate(mirrorBytes) || !pageCbvMem.Allocate(4096u)) {
            return kTestRcBlocked;
        }
        void* const rawVis = rawVisMem.ptr;
        void* const pageCbv = pageCbvMem.ptr;
        std::memset(pageCbv, 0x5A, 4096u);
        const SIZE_T visBase = reinterpret_cast<SIZE_T>(rawVis);

        ComPtr<ID3D12Resource> slabBuf;
        if (!fx.CreateBuffer(65536ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, slabBuf)) {
            return kTestRcBlocked;
        }

        auto bridgePtr = std::make_unique<Bridge>(fx.device.Get());
        Bridge& bridge = *bridgePtr;
        ScopedMirrorCallbacksReset cbReset(bridge);
        bridge.SetCpuCopyMirrorEnabled(true);

        Bridge::HeapOptions visOpts{};
        visOpts.xboxCpu = {visBase, kMirrorStride};
        visOpts.xboxGpu = {visBase, kMirrorStride};
        visOpts.mirrorXboxCpu = true;
        D3D12_DESCRIPTOR_HEAP_DESC visHd{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kNumSlots,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        std::unique_ptr<Bridge::Heap> visHeap;
        if (FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap) {
            std::puts("FAIL: PHASE30 Part N3/N4 CreateHeap failed");
            return kTestRcFail;
        }
        ID3D12DescriptorHeap* const visibleNative = visHeap->NativeVisibleHeap();

        D3D12_SHADER_RESOURCE_VIEW_DESC srvLive{};
        srvLive.Format = DXGI_FORMAT_R32_TYPELESS;
        srvLive.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srvLive.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvLive.Buffer = {0ull, 1024u, 0u, D3D12_BUFFER_SRV_FLAG_RAW};

        // N3: MaterializeDirtyForVisibleHeap stays clean across unrelated vaTopologyEpoch_ bumps.
        (void)bridge.MaterializeDirtyForVisibleHeap(visibleNative);
        const auto epBefore = bridge.SnapshotMirrorEpochs();
        bridge.NotifyRegistryVaMutated(0x9900000000ull, 4096ull, /*isClear=*/false);
        const auto epAfter = bridge.SnapshotMirrorEpochs();
        const UINT workAfterUnrelTopo = bridge.MaterializeDirtyForVisibleHeap(visibleNative);
        if (epAfter.vaTopology == epBefore.vaTopology || workAfterUnrelTopo != 0u) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part N3 unrelated topo bump check failed (top %llu->%llu work=%u)\n",
                static_cast<unsigned long long>(epBefore.vaTopology),
                static_cast<unsigned long long>(epAfter.vaTopology),
                workAfterUnrelTopo);
            return 1;
        }

        // N4: Exercise InPlaceSlotArray / PreRestagedCbvView across 0, 4, and 10 title-backed CBVs
        //     (small dynamic leases + share-hit + wide direct inline/overflow pins + conflict lease).
        if (kSlotSrvBase + 4u > visHeap->DirectVisibleCount() ||
            kSlotCbvBase + 80u > visHeap->DirectVisibleCount()) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part N4 unexpected DirectVisibleCount");
            return 1;
        }
        for (UINT i = 0u; i < 4u; ++i) {
            if (FAILED(bridge.CreateShaderResourceView(
                    slabBuf.Get(), &srvLive,
                    D3D12_CPU_DESCRIPTOR_HANDLE{visBase + SIZE_T{kSlotSrvBase + i} * kMirrorStride}))) {
                bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
                bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
                std::puts("FAIL: PHASE30 Part N4 CreateShaderResourceView failed");
                return 1;
            }
        }
        const UINT64 cbvBaseVa = reinterpret_cast<UINT64>(pageCbv);
        for (UINT i = 0u; i < kCbvTestCount; ++i) {
            D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{};
            cbvDesc.BufferLocation = slabBuf->GetGPUVirtualAddress() + UINT64{i} * 256ull;
            cbvDesc.SizeInBytes = 256u;
            if (FAILED(bridge.CreateConstantBufferView(
                    &cbvDesc,
                    D3D12_CPU_DESCRIPTOR_HANDLE{visBase + SIZE_T{kSlotCbvBase + i} * kMirrorStride},
                    cbvBaseVa + UINT64{i} * 256ull, 256u))) {
                bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
                bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
                std::printf("FAIL: PHASE30 Part N4 CreateConstantBufferView[%u] failed\n", i);
                return 1;
            }
        }
        auto checkResolveTable = [&](UINT baseSlot, UINT spanCount,
                                     ComPtr<Bridge::DynamicTableLease>& outLease) -> bool {
            D3D12_GPU_DESCRIPTOR_HANDLE outGpu{};
            ID3D12DescriptorHeap* outHeap = nullptr;
            UINT resolvedCount = 0u;
            const HRESULT hr = bridge.ResolveGpuTableForTranslated(
                visBase + SIZE_T{baseSlot} * kMirrorStride, spanCount, outGpu, &outHeap,
                nullptr, nullptr, &outLease, /*requireFullSpan=*/true, /*requireCbvSnapshot=*/true,
                {}, &resolvedCount);
            return SUCCEEDED(hr) && outGpu.ptr != 0ull && outHeap == visibleNative &&
                resolvedCount == spanCount && outLease != nullptr;
        };
        ComPtr<Bridge::DynamicTableLease> lease0, lease4, lease10a, lease10b, leaseWideDirect, leaseWideConflict;
        bool n4Ok =
            checkResolveTable(kSlotSrvBase, 4u, lease0) &&
            checkResolveTable(kSlotCbvBase, 4u, lease4) &&
            checkResolveTable(kSlotCbvBase, kCbvTestCount, lease10a) &&
            checkResolveTable(kSlotCbvBase, kCbvTestCount, lease10b) &&
            checkResolveTable(kSlotCbvBase, 80u, leaseWideDirect);
        if (n4Ok) {
            // Mutate CBV payload while leaseWideDirect pins slots 32..41 so the second wide
            // resolve deterministically hits the widePreCbvs -> PreRestagedCbvView conflict lease.
            std::memset(pageCbv, 0xA5, 4096u);
            n4Ok = checkResolveTable(kSlotCbvBase, 80u, leaseWideConflict);
        }
        if (!n4Ok) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part N4 InPlaceSlotArray/PreRestagedCbvView resolve failed");
            return 1;
        }
        leaseWideConflict.Reset();
        leaseWideDirect.Reset();
        lease10b.Reset();
        lease10a.Reset();
        lease4.Reset();
        lease0.Reset();
    }

    std::puts("PASS: direct-bindless evicted SRV revival, >4MiB non-ping-pong guard, vaTopologyEpoch decoupling, and InPlaceSlotArray/PreRestagedCbvView verified");
    return kTestRcPass;
}

int RunSparseBackingMiddlePageUnmap()
{
    using Bridge = ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;
    constexpr UINT64 pageBytes = 65536ull;
    constexpr UINT pageCount = 4u;
    constexpr UINT slotCount = 128u;
    constexpr UINT viewHeapLimit = 63u;
    constexpr UINT tokenStride = sizeof(Bridge::CpuMirrorToken);
    const auto fail = [](const char* step) {
        std::printf("FAIL: Q7 sparse backing: %s\n", step);
        return kTestRcFail;
    };
    HMODULE xmem = AcquirePinnedXMemModuleForTest();
    if (!xmem) return ReturnTestBlocked("Q7 requires the XMem build");
    using AllocFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using FreeFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    const auto allocate = std::bit_cast<AllocFn>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"));
    const auto release = std::bit_cast<FreeFn>(GetProcAddress(xmem, "XMemFreePhysicalPages"));
    const auto map = std::bit_cast<MapFn>(GetProcAddress(xmem, "XMemMapPhysicalPages"));
    const auto reserve = std::bit_cast<XMemVirtualAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    if (!allocate || !release || !map || !reserve) return kTestRcBlocked;
    struct TitlePages {
        FreeFn release;
        MapFn map;
        std::byte* base = nullptr;
        std::array<ULONG_PTR, pageCount> pfns{};
        ULONG_PTR allocated = 0u;
        ~TitlePages()
        {
            if (base) {
                for (UINT i = 0u; i < pageCount; ++i) map(base + i * pageBytes, 1u, nullptr);
                VirtualFree(base, 0u, MEM_RELEASE);
            }
            if (allocated != 0u) release(allocated, pfns.data());
        }
    } backing{release, map};
    ULONG_PTR requested = pageCount;
    if (!allocate(0x180ull, &requested, backing.pfns.data())) return fail("allocate title pages");
    backing.allocated = requested;
    if (requested != pageCount) return fail("physical page count");
    constexpr DWORD mem64k = 0x20400000u;
    backing.base = static_cast<std::byte*>(reserve(
        nullptr, pageCount * pageBytes, MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
    if (!backing.base) return fail("reserve title pages");
    for (UINT i = 0u; i < pageCount; ++i) {
        if (map(backing.base + i * pageBytes, 1u, &backing.pfns[i]) != backing.base + i * pageBytes) {
            return fail("map title page");
        }
    }
    const UINT64 va = reinterpret_cast<UINT64>(backing.base);
    const std::pair<UINT64, UINT64> middle{va + pageBytes, va + 2ull * pageBytes};
    DirectQueueFixture fx;
    if (!fx.Init()) return ReturnTestBlocked("native D3D12 direct queue unavailable");
    ComPtr<ID3D12Resource> slab, reboundSlab;
    if (!fx.CreateBuffer(pageCount * pageBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, slab) ||
        !fx.CreateBuffer(pageCount * pageBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, reboundSlab)) {
        return kTestRcBlocked;
    }

    // Two views share one modeled piece, including a view of only its first page.
    // A neighboring piece can still reside in the same native resource.
    const auto retired = std::make_shared<std::atomic<bool>>(false);
    const auto reboundRetired = std::make_shared<std::atomic<bool>>(false);
    struct Decoder {
        ID3D12Resource* slab;
        ID3D12Resource* rebound;
        UINT64 va;
        std::shared_ptr<const std::atomic<bool>> retired;
        std::shared_ptr<const std::atomic<bool>> reboundRetired;
        bool remapped = false;
    } decoder{slab.Get(), reboundSlab.Get(), va, retired, reboundRetired};
    auto bridgeOwner = std::make_unique<Bridge>(fx.device.Get());
    auto& bridge = *bridgeOwner;
    bridge.SetCpuCopyMirrorEnabled(true);
    // Keep the first three slots directly visible and force a dynamic table pool.
    bridge.SetTranslatedHeapLayout(viewHeapLimit, 0u);
    bridge.SetPendingRawMaterializeCallback(
        [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
           Bridge::PendingRawMaterializeResult& out) noexcept {
            if (req.isUav || req.viewLen != sizeof(out.srvDesc)) return false;
            const auto& d = *static_cast<const Decoder*>(context);
            std::memcpy(&out.srvDesc, req.viewBytes, sizeof(out.srvDesc));
            const UINT64 first = out.srvDesc.Buffer.FirstElement;
            UINT64 begin = d.va;
            UINT64 bytes = 3ull * pageBytes;
            if (first == 16ull) {
                begin += bytes;
                bytes = pageBytes;
            }
            out.ok = true;
            const bool replacement = first == 0ull && d.remapped;
            out.resource = replacement ? d.rebound : d.slab;
            out.resourceIsNativeUnwrapped = true;
            out.umaFallbackBufTitleVa = begin;
            out.umaBacking = Bridge::UmaBackingSpan::FromBytes(begin, bytes);
            if (first != 16ull) out.umaBacking.retired = replacement ? d.reboundRetired : d.retired;
            return true;
        }, &decoder);

    std::array<Bridge::CpuMirrorToken, slotCount> tokens{};
    const SIZE_T mirrorBase = reinterpret_cast<SIZE_T>(tokens.data());
    Bridge::HeapOptions opts{};
    opts.xboxCpu = {mirrorBase, tokenStride};
    opts.xboxGpu = {mirrorBase, tokenStride};
    opts.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slotCount,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    const HRESULT heapHr = bridge.CreateHeap(hd, opts, heap);
    if (FAILED(heapHr) || !heap || heap->DirectVisibleCount() < 3u) {
        std::printf("Q7 heap hr=0x%08lX direct=%u\n", static_cast<DWORD>(heapHr),
            heap ? heap->DirectVisibleCount() : 0u);
        return fail("create mirrored shader-visible heap");
    }
    const D3D12_RESOURCE_DESC resDesc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, pageCount * pageBytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    const auto stage = [&](UINT slot, UINT64 first) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer = {first, first == 0ull ? static_cast<UINT>(3ull * pageBytes / 4u) : 16u,
            0u, D3D12_BUFFER_SRV_FLAG_RAW};
        return SUCCEEDED(bridge.StagePendingRawWrite(mirrorBase + SIZE_T{slot} * tokenStride,
            false, &resDesc, static_cast<uint8_t>(sizeof(resDesc)),
            &srv, static_cast<uint8_t>(sizeof(srv))));
    };
    const auto sync = [&] {
        (void)bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
    };
    const auto inspect = [&](UINT slot) {
        DescriptorBridgeTestAccess::DirectSlotInspection result{};
        (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, heap->NativeVisibleHeap(), slot, result);
        return result;
    };
    if (!stage(0u, 0u) || !stage(1u, 16u) || !stage(2u, 48u)) return fail("stage initial views");
    sync();
    const auto previousOwner = inspect(0u).resource;
    if (previousOwner.Get() != slab.Get() || inspect(1u).resource.Get() != slab.Get() ||
        inspect(2u).resource.Get() != slab.Get()) return fail("initial native publication");
    D3D12_GPU_DESCRIPTOR_HANDLE gpuTable{};
    ComPtr<Bridge::DynamicTableLease> recordedTable;
    if (FAILED(bridge.ResolveGpuTableForTranslated(mirrorBase, 3u, gpuTable, nullptr, nullptr, nullptr,
            &recordedTable, /*requireFullSpan=*/true)) || !recordedTable || recordedTable->HasRetiredUmaBacking()) {
        return fail("record initial dynamic table");
    }
    if (map(backing.base + pageBytes, 1u, nullptr) != backing.base + pageBytes ||
        !uma_upload::FastIsUmaRangeReadableZeroExcept(va, static_cast<size_t>(pageBytes)) ||
        uma_upload::FastIsUmaRangeReadableZeroExcept(middle.first, 1u)) return fail("withdraw middle page");
    if (bridge.PurgeUnmappedNativeViews(&middle, 1u) != 2u ||
        inspect(0u).resource || inspect(2u).resource ||
        inspect(1u).resource.Get() != slab.Get() || previousOwner->GetDesc().Width != resDesc.Width) {
        return fail("middle-page purge must preserve adjacent slot and retained ownership");
    }
    if (map(backing.base + pageBytes, 1u, &backing.pfns[1]) != backing.base + pageBytes) {
        return fail("remap middle page");
    }
    decoder.remapped = true;
    if (bridge.NotifyTitleVaResourceCreated(middle.first, middle.second - middle.first,
            /*skipRegistryMutationNotify=*/true) == 0u) return fail("notify restored page");
    sync();
    if (inspect(0u).resource.Get() != reboundSlab.Get() || inspect(2u).resource.Get() != slab.Get()) {
        return fail("republished and replacement views");
    }
    retired->store(true, std::memory_order_release);
    if (!recordedTable->HasRetiredUmaBacking() || bridge.PurgeUnmappedNativeViews(&middle, 1u) != 1u ||
        bridge.PurgeUnmappedNativeViews(&middle, 1u) != 0u ||
        inspect(2u).resource || inspect(0u).resource.Get() != reboundSlab.Get() ||
        inspect(1u).resource.Get() != slab.Get()) return fail("retired piece and stale unmap");
    sync();
    if (inspect(2u).resource) return fail("withdrawn mirror token was republished");
    std::puts("PASS: Q7 middle-page XMem unmap, adjacent slot preservation and replacement");
    return kTestRcPass;
}

// Historical ID: Phase 30 Parts L (R21), N1/N2/N5 (R23), N6 (R24), N7a (R25), and N9b (R28 P0-1).
// O(1) QueryLiveNativeViewCounts & dead-slab reclaim, PurgeUnmappedNativeViews,
// ERROR_NOACCESS deferred texture revival & overwrite clear, >1024 bake drain,
// scoped Tier-1/2 ped-tex bake filtering, and high-srvTex (1,795 MiB) composite bake drain.
int RunNativeViewCountsAndDeferredTexBake()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;

    DirectQueueFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("Native view counts / deferred tex bake fixture device init failed");
    }

    // Part L (R21 O(1) QueryLiveNativeViewCounts + dead-slab reclaim proof):
    // Verify NativeViewSlotSet::directCount and TotalCount() stay exact across small->large
    // set promotion (>4 slots), direct-visible vs non-visible CPU staging heaps, and slot
    // overwrites; verify that once all NativeView slots on slabA are overwritten,
    // QueryLiveNativeViewCounts(slabA) reports (0, 0) EVEN WHILE stale CpuMirrorRecordStore
    // entries still hold external COM refs on slabA, and ForgetMirroredResource(slabA) drops
    // those stale refs back to exclusive COM ownership without touching slabB's live slots.
    {
        using Bridge = pc_compat::ScarlettDescriptorBridge;
        constexpr UINT kVisSlots = 512u;
        constexpr UINT kCpuSlots = 32u;
        constexpr UINT64 kBufBytes = 4096ull;
        constexpr UINT kMirrorStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
        const SIZE_T visMirrorBytes = SIZE_T{kVisSlots} * kMirrorStride;
        const SIZE_T cpuMirrorBytes = SIZE_T{kCpuSlots} * kMirrorStride;
        void* rawVis = VirtualAlloc(nullptr, visMirrorBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        void* rawCpu = VirtualAlloc(nullptr, cpuMirrorBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        struct MemGuardL {
            void* a; void* b;
            ~MemGuardL() {
                if (a) VirtualFree(a, 0, MEM_RELEASE);
                if (b) VirtualFree(b, 0, MEM_RELEASE);
            }
        } mgL{rawVis, rawCpu};
        if (!rawVis || !rawCpu) return 2;
        auto* const visTokens = static_cast<Bridge::CpuMirrorToken*>(rawVis);
        const SIZE_T visBase = reinterpret_cast<SIZE_T>(visTokens);
        const SIZE_T cpuBase = reinterpret_cast<SIZE_T>(rawCpu);

        ComPtr<ID3D12Resource> slabA, slabB;
        if (!fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, slabA) ||
            !fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, slabB)) {
            return 2;
        }
        auto queryComRefCount = [](ID3D12Resource* res) noexcept -> ULONG {
            res->AddRef();
            return res->Release();
        };

        struct LiveDecoderL {
            ID3D12Resource* resA = nullptr;
            ID3D12Resource* resB = nullptr;
        } decoderL{slabA.Get(), slabB.Get()};

        auto bridgePtr = std::make_unique<Bridge>(fx.device.Get());
        Bridge& bridge = *bridgePtr;
        bridge.SetCpuCopyMirrorEnabled(true);
        bridge.SetPendingRawMaterializeCallback(
            [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
               Bridge::PendingRawMaterializeResult& out) noexcept {
                auto& d = *static_cast<LiveDecoderL*>(context);
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                if (req.isUav || req.viewLen < sizeof(srv) || req.resLen < sizeof(uint32_t)) return false;
                uint32_t tag = 0u;
                std::memcpy(&tag, req.resBytes, sizeof(tag));
                std::memcpy(&srv, req.viewBytes, sizeof(srv));
                out.ok = true;
                out.isUav = false;
                out.resource = (tag == 1u) ? d.resA : d.resB;
                out.resourceIsNativeUnwrapped = true;
                out.srvDesc = srv;
                return out.resource != nullptr;
            }, &decoderL);

        Bridge::HeapOptions visOpts{};
        visOpts.xboxCpu = {visBase, kMirrorStride};
        visOpts.xboxGpu = {visBase, kMirrorStride};
        visOpts.mirrorXboxCpu = true;
        D3D12_DESCRIPTOR_HEAP_DESC visHd{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kVisSlots,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        std::unique_ptr<Bridge::Heap> visHeap;
        if (FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap ||
            visHeap->DirectVisibleCount() <= 110u) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part L CreateHeap(vis) failed");
            return 1;
        }
        ID3D12DescriptorHeap* const visibleNative = visHeap->NativeVisibleHeap();

        Bridge::HeapOptions cpuOpts{};
        cpuOpts.xboxCpu = {cpuBase, kMirrorStride};
        cpuOpts.mirrorXboxCpu = true;
        D3D12_DESCRIPTOR_HEAP_DESC cpuHd{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kCpuSlots,
            D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        std::unique_ptr<Bridge::Heap> cpuHeap;
        if (FAILED(bridge.CreateHeap(cpuHd, cpuOpts, cpuHeap)) || !cpuHeap ||
            cpuHeap->DirectVisibleCount() != 0u) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part L CreateHeap(cpu) failed");
            return 1;
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv{};
        rawSrv.Format = DXGI_FORMAT_R32_TYPELESS;
        rawSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        rawSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        rawSrv.Buffer.FirstElement = 0ull;
        rawSrv.Buffer.NumElements = static_cast<UINT>(kBufBytes / 4ull);
        rawSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

        auto makeLooseTok = [&](uint32_t tag, UINT firstElem, Bridge::CpuMirrorToken& outTok) -> bool {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv = rawSrv;
            srv.Buffer.FirstElement = firstElem;
            srv.Buffer.NumElements = static_cast<UINT>(kBufBytes / 4ull) - firstElem;
            return SUCCEEDED(bridge.StagePendingRawWrite(
                       reinterpret_cast<SIZE_T>(&outTok), false,
                       &tag, static_cast<uint8_t>(sizeof(tag)),
                       &srv, static_cast<uint8_t>(sizeof(srv)))) &&
                   Bridge::IsPendingRawToken(outTok);
        };

        // 1) Materialize 6 direct slots (100..105 -> crosses kSmallCap=4 into large set) + 2 CPU-only slots on slabA.
        for (UINT i = 0u; i < 6u; ++i) {
            Bridge::CpuMirrorToken tok{};
            if (!makeLooseTok(1u, i * 4u, tok)) {
                bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
                std::puts("FAIL: PHASE30 Part L StagePendingRawWrite(A) failed");
                return 1;
            }
            std::memcpy(&visTokens[100u + i], &tok, sizeof(tok));
        }
        (void)bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
        for (UINT i = 0u; i < 2u; ++i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv = rawSrv;
            srv.Buffer.FirstElement = i * 4u;
            srv.Buffer.NumElements = static_cast<UINT>(kBufBytes / 4ull) - i * 4u;
            if (FAILED(bridge.CreateShaderResourceView(
                    slabA.Get(), &srv, {cpuBase + SIZE_T{i} * kMirrorStride}))) {
                bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
                std::puts("FAIL: PHASE30 Part L CreateSRV(cpu, A) failed");
                return 1;
            }
        }
        uint32_t dirA = 99u, totA = 99u, dirB = 99u, totB = 99u;
        bridge.QueryLiveNativeViewCounts(slabA.Get(), dirA, totA);
        bridge.QueryLiveNativeViewCounts(slabB.Get(), dirB, totB);
        if (dirA != 6u || totA != 8u || dirB != 0u || totB != 0u) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part L initial counts mismatch (A=%u/%u B=%u/%u)\n",
                dirA, totA, dirB, totB);
            return 1;
        }

        // 2) Overwrite all 6 direct slots with slabB -> slabA drops to direct=0, total=2 (Priority 1).
        for (UINT i = 0u; i < 6u; ++i) {
            Bridge::CpuMirrorToken tok{};
            if (!makeLooseTok(2u, i * 4u, tok)) {
                bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
                std::puts("FAIL: PHASE30 Part L StagePendingRawWrite(B) failed");
                return 1;
            }
            std::memcpy(&visTokens[100u + i], &tok, sizeof(tok));
        }
        (void)bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
        bridge.QueryLiveNativeViewCounts(slabA.Get(), dirA, totA);
        bridge.QueryLiveNativeViewCounts(slabB.Get(), dirB, totB);
        if (dirA != 0u || totA != 2u || dirB != 6u || totB != 6u) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part L post-direct-overwrite counts mismatch (A=%u/%u B=%u/%u)\n",
                dirA, totA, dirB, totB);
            return 1;
        }

        // 3) Overwrite the 2 CPU-only slots with slabB -> slabA drops to (0, 0) (Priority 0),
        //    yet slabA STILL has external COM refs held by stale CpuMirrorRecordStore entries!
        for (UINT i = 0u; i < 2u; ++i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv = rawSrv;
            srv.Buffer.FirstElement = i * 4u;
            srv.Buffer.NumElements = static_cast<UINT>(kBufBytes / 4ull) - i * 4u;
            if (FAILED(bridge.CreateShaderResourceView(
                    slabB.Get(), &srv, {cpuBase + SIZE_T{i} * kMirrorStride}))) {
                bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
                std::puts("FAIL: PHASE30 Part L CreateSRV(cpu, B) failed");
                return 1;
            }
        }
        bridge.QueryLiveNativeViewCounts(slabA.Get(), dirA, totA);
        bridge.QueryLiveNativeViewCounts(slabB.Get(), dirB, totB);
        const ULONG refsBeforeForget = queryComRefCount(slabA.Get());
        if (dirA != 0u || totA != 0u || dirB != 6u || totB != 8u || refsBeforeForget <= 1u) {
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part L pre-reclaim state mismatch (A=%u/%u B=%u/%u refsA=%lu)\n",
                dirA, totA, dirB, totB, static_cast<unsigned long>(refsBeforeForget));
            return 1;
        }

        // 4) ForgetMirroredResource(slabA) releases stale CpuMirrorRecordStore refs back to refcount==1
        //    while leaving ALL 6 direct slots on slabB completely intact!
        bridge.ForgetMirroredResource(slabA.Get(), /*allowComDeref=*/true, /*enqueueRebind=*/false);
        const ULONG refsAfterForget = queryComRefCount(slabA.Get());
        bridge.QueryLiveNativeViewCounts(slabB.Get(), dirB, totB);
        bool allBIntact = (dirB == 6u && totB == 8u);
        for (UINT i = 0u; i < 6u && allBIntact; ++i) {
            DescriptorBridgeTestAccess::DirectSlotInspection info{};
            allBIntact = DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, 100u + i, info) &&
                info.slotState == DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative &&
                info.resource.Get() == slabB.Get();
        }
        bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
        if (refsAfterForget != 1u || !allBIntact) {
            std::printf("FAIL: PHASE30 Part L post-reclaim failed (refsA=%lu allBIntact=%u B=%u/%u)\n",
                static_cast<unsigned long>(refsAfterForget), allBIntact ? 1u : 0u, dirB, totB);
            return 1;
        }
    }

    // Part N (Round 23 Track 2 & Static Audit regressions):
    // N1: PurgeUnmappedNativeViews drops zombie NativeViews on XMem-decommitted title VAs
    //     so QueryLiveNativeViewCounts reaches (0, 0) while keeping live sibling slots intact.
    // N2: Transient ERROR_NOACCESS deferred textures enqueue in deferredTexNoAccessBits_ and
    //     revive cleanly via FlushDeferredTexturesForBake once backing memory becomes readable.
    // N3: MaterializeDirtyForVisibleHeap stays clean across unrelated vaTopologyEpoch_ bumps.
    // N4: InPlaceSlotArray / PreRestagedCbvView resolve 0, 4, and 10 title-backed CBVs across
    //     both small dynamic leases (localPreCbvs + share-hit) and wide direct/conflict tables
    //     (inlineDirectCbvs + overflowDirectCbvs + widePreCbvs).
    // N5: Direct descriptor overwrite via CreateShaderResourceView clears stale
    //     deferredTexNoAccessBits_ even when deferredTexPendingCount_ == 0.
    {
        using Bridge = pc_compat::ScarlettDescriptorBridge;
        constexpr UINT kNumSlots = 512u;
        constexpr UINT kSlotLive = 10u;
        constexpr UINT kSlotDead = 11u;
        constexpr UINT kSlotTex = 20u;
        constexpr UINT kSlotTex2 = 21u;
        constexpr UINT kMirrorStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
        const SIZE_T mirrorBytes = SIZE_T{kNumSlots} * kMirrorStride;
        void* rawVis = VirtualAlloc(nullptr, mirrorBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        void* pageLive = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        void* pageDead = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        void* pageTex = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
        if (!rawVis || !pageLive || !pageDead || !pageTex) {
            if (rawVis) VirtualFree(rawVis, 0u, MEM_RELEASE);
            if (pageLive) VirtualFree(pageLive, 0u, MEM_RELEASE);
            if (pageDead) VirtualFree(pageDead, 0u, MEM_RELEASE);
            if (pageTex) VirtualFree(pageTex, 0u, MEM_RELEASE);
            return 2;
        }
        struct PartNMemGuard {
            void* a; void* b; void* c; void* d;
            ~PartNMemGuard() noexcept {
                if (a) VirtualFree(a, 0u, MEM_RELEASE);
                if (b) VirtualFree(b, 0u, MEM_RELEASE);
                if (c) VirtualFree(c, 0u, MEM_RELEASE);
                if (d) VirtualFree(d, 0u, MEM_RELEASE);
            }
        } memGuardN{rawVis, pageLive, pageDead, pageTex};
        auto* const tokens = static_cast<Bridge::CpuMirrorToken*>(rawVis);
        const SIZE_T visBase = reinterpret_cast<SIZE_T>(tokens);

        ComPtr<ID3D12Resource> slabBuf;
        ComPtr<ID3D12Resource> texRes;
        if (!fx.CreateBuffer(65536ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, slabBuf)) {
            return 2;
        }
        {
            const D3D12_HEAP_PROPERTIES texHp{
                D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            const D3D12_RESOURCE_DESC texDesc{
                D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 64u, 64u, 1u, 1u,
                DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
            if (FAILED(fx.device->CreateCommittedResource(
                    &texHp, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON,
                    nullptr, IID_PPV_ARGS(&texRes)))) {
                return 2;
            }
        }

        const UINT64 vaLive = reinterpret_cast<UINT64>(pageLive);
        const UINT64 vaDead = reinterpret_cast<UINT64>(pageDead);
        const UINT64 vaTex = reinterpret_cast<UINT64>(pageTex);
        struct DecoderN {
            ID3D12Resource* slab = nullptr;
            ID3D12Resource* tex = nullptr;
            UINT64 vaLive = 0ull;
            UINT64 vaDead = 0ull;
            UINT64 vaTex = 0ull;
            bool texReady = false;
        } decoderN{slabBuf.Get(), texRes.Get(), vaLive, vaDead, vaTex, false};

        auto bridgePtr = std::make_unique<Bridge>(fx.device.Get());
        Bridge& bridge = *bridgePtr;
        bridge.SetCpuCopyMirrorEnabled(true);
        bridge.SetPendingRawMaterializeCallback(
            [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
               Bridge::PendingRawMaterializeResult& out) noexcept {
                auto& d = *static_cast<DecoderN*>(context);
                D3D12_RESOURCE_DESC rdesc{};
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                if (req.isUav || req.resLen < sizeof(rdesc) || req.viewLen < sizeof(srv)) return false;
                std::memcpy(&rdesc, req.resBytes, sizeof(rdesc));
                std::memcpy(&srv, req.viewBytes, sizeof(srv));
                if (srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                    out.ok = true;
                    out.resource = d.slab;
                    out.resourceIsNativeUnwrapped = true;
                    out.srvDesc = srv;
                    out.umaFallbackBufTitleVa = (srv.Buffer.FirstElement == 0ull) ? d.vaLive : d.vaDead;
                    return true;
                }
                if (srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
                    out.ok = true;
                    out.isDeferredUmaTex = true;
                    auto& t = out.deferredUmaTex;
                    t.titleAddr = d.vaTex;
                    t.backingBytes = 4096ull;
                    t.scarlettDesc = rdesc;
                    t.createFmt = t.viewFmt = srv.Format;
                    t.expectedDim = rdesc.Dimension;
                    t.viewDim = srv.ViewDimension;
                    t.width = static_cast<UINT>(rdesc.Width);
                    t.height = rdesc.Height;
                    return true;
                }
                return false;
            }, &decoderN);
        bridge.SetDeferredUmaTexMaterializeCallback(
            [](void* context, const Bridge::DeferredUmaTexMirrorDesc& desc, bool allowCreate,
               ComPtr<ID3D12Resource>& outRes, D3D12_SHADER_RESOURCE_VIEW_DESC& outSrv) noexcept -> HRESULT {
                auto& d = *static_cast<DecoderN*>(context);
                if (!allowCreate) return S_FALSE;
                if (!d.texReady) return HRESULT_FROM_WIN32(ERROR_NOACCESS);
                outRes = d.tex;
                outSrv = {};
                outSrv.Format = desc.viewFmt;
                outSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                outSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                outSrv.Texture2D.MipLevels = 1u;
                return S_OK;
            }, &decoderN);

        Bridge::HeapOptions visOpts{};
        visOpts.xboxCpu = {visBase, kMirrorStride};
        visOpts.xboxGpu = {visBase, kMirrorStride};
        visOpts.mirrorXboxCpu = true;
        D3D12_DESCRIPTOR_HEAP_DESC visHd{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kNumSlots,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        std::unique_ptr<Bridge::Heap> visHeap;
        if (FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap ||
            kSlotTex >= visHeap->DirectVisibleCount()) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part N CreateHeap failed");
            return 1;
        }
        ID3D12DescriptorHeap* const visibleNative = visHeap->NativeVisibleHeap();

        // N1: Stage two raw buffer SRVs backed by slabBuf (slot 10 -> vaLive, slot 11 -> vaDead).
        const D3D12_RESOURCE_DESC bufDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        D3D12_SHADER_RESOURCE_VIEW_DESC srvLive{};
        srvLive.Format = DXGI_FORMAT_R32_TYPELESS;
        srvLive.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srvLive.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvLive.Buffer = {0ull, 1024u, 0u, D3D12_BUFFER_SRV_FLAG_RAW};
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDead = srvLive;
        srvDead.Buffer.FirstElement = 16ull;

        if (FAILED(bridge.StagePendingRawWrite(visBase + SIZE_T{kSlotLive} * kMirrorStride, false,
                &bufDesc, static_cast<uint8_t>(sizeof(bufDesc)), &srvLive, static_cast<uint8_t>(sizeof(srvLive)))) ||
            FAILED(bridge.StagePendingRawWrite(visBase + SIZE_T{kSlotDead} * kMirrorStride, false,
                &bufDesc, static_cast<uint8_t>(sizeof(bufDesc)), &srvDead, static_cast<uint8_t>(sizeof(srvDead))))) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part N1 StagePendingRawWrite failed");
            return 1;
        }
        (void)bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
        uint32_t directBeforeUnmap = 0u, totalBeforeUnmap = 0u;
        bridge.QueryLiveNativeViewCounts(slabBuf.Get(), directBeforeUnmap, totalBeforeUnmap);
        if (totalBeforeUnmap != 2u || directBeforeUnmap != 2u) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part N1 initial counts=(%u,%u) expected (2,2)\n",
                totalBeforeUnmap, directBeforeUnmap);
            return 1;
        }
        VirtualFree(pageDead, 4096u, MEM_DECOMMIT);
        const std::pair<UINT64, UINT64> unmapDead{vaDead, vaDead + 4096ull};
        const UINT purgedDead = bridge.PurgeUnmappedNativeViews(&unmapDead, 1u);
        uint32_t directAfterDead = 0u, totalAfterDead = 0u;
        bridge.QueryLiveNativeViewCounts(slabBuf.Get(), directAfterDead, totalAfterDead);
        DescriptorBridgeTestAccess::DirectSlotInspection liveInfo{}, deadInfo{};
        (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotLive, liveInfo);
        (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotDead, deadInfo);
        if (purgedDead == 0u || totalAfterDead != 1u || directAfterDead != 1u ||
            liveInfo.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
            deadInfo.slotState == DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part N1 unmap purge failed (purged=%u counts=(%u,%u) liveSt=%u deadSt=%u)\n",
                purgedDead, totalAfterDead, directAfterDead,
                static_cast<unsigned>(liveInfo.slotState), static_cast<unsigned>(deadInfo.slotState));
            return 1;
        }
        VirtualFree(pageLive, 4096u, MEM_DECOMMIT);
        const std::pair<UINT64, UINT64> unmapLive{vaLive, vaLive + 4096ull};
        (void)bridge.PurgeUnmappedNativeViews(&unmapLive, 1u);
        uint32_t directAfterAll = 0u, totalAfterAll = 0u;
        bridge.QueryLiveNativeViewCounts(slabBuf.Get(), directAfterAll, totalAfterAll);
        if (totalAfterAll != 0u || directAfterAll != 0u) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part N1 full unmap counts=(%u,%u) expected (0,0)\n",
                totalAfterAll, directAfterAll);
            return 1;
        }

        // N2: Deferred UMA texture hitting ERROR_NOACCESS queues in deferredTexNoAccessBits_
        //     and revives cleanly via FlushDeferredTexturesForBake once backing memory is readable.
        const D3D12_RESOURCE_DESC texResDesc{
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 64u, 64u, 1u, 1u,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
        D3D12_SHADER_RESOURCE_VIEW_DESC texSrv{};
        texSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        texSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        texSrv.Texture2D.MipLevels = 1u;
        if (FAILED(bridge.StagePendingRawWrite(visBase + SIZE_T{kSlotTex} * kMirrorStride, false,
                &texResDesc, static_cast<uint8_t>(sizeof(texResDesc)),
                &texSrv, static_cast<uint8_t>(sizeof(texSrv))))) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part N2 StagePendingRawWrite failed");
            return 1;
        }
        (void)bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true});
        DescriptorBridgeTestAccess::DirectSlotInspection texInfoBefore{};
        (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotTex, texInfoBefore);
        if (!bridge.HasAnyShaderVisibleDeferredTexNoAccess() ||
            texInfoBefore.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateDeferredPlaceholder) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part N2 ERROR_NOACCESS not tracked (hasNoAcc=%u st=%u)\n",
                bridge.HasAnyShaderVisibleDeferredTexNoAccess() ? 1u : 0u,
                static_cast<unsigned>(texInfoBefore.slotState));
            return 1;
        }
        DWORD oldProt = 0u;
        VirtualProtect(pageTex, 4096u, PAGE_READWRITE, &oldProt);
        decoderN.texReady = true;
        const UINT bakeSynced = bridge.FlushDeferredTexturesForBake(visibleNative, 192u);
        DescriptorBridgeTestAccess::DirectSlotInspection texInfoAfter{};
        (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visibleNative, kSlotTex, texInfoAfter);
        if (bakeSynced == 0u || bridge.HasAnyShaderVisibleDeferredTexNoAccess() ||
            texInfoAfter.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
            texInfoAfter.resource.Get() != texRes.Get()) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::printf("FAIL: PHASE30 Part N2 FlushDeferredTexturesForBake failed to revive ERROR_NOACCESS "
                "(synced=%u hasNoAcc=%u st=%u resMatch=%u)\n",
                bakeSynced, bridge.HasAnyShaderVisibleDeferredTexNoAccess() ? 1u : 0u,
                static_cast<unsigned>(texInfoAfter.slotState),
                (texInfoAfter.resource.Get() == texRes.Get()) ? 1u : 0u);
            return 1;
        }

        // N5: Direct descriptor overwrite clears stale deferredTexNoAccessBits_ even when
        //     deferredTexPendingCount_ == 0.
        VirtualProtect(pageTex, 4096u, PAGE_NOACCESS, &oldProt);
        decoderN.texReady = false;
        if (FAILED(bridge.StagePendingRawWrite(visBase + SIZE_T{kSlotTex2} * kMirrorStride, false,
                &texResDesc, static_cast<uint8_t>(sizeof(texResDesc)),
                &texSrv, static_cast<uint8_t>(sizeof(texSrv))))) {
            bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            std::puts("FAIL: PHASE30 Part N5 StagePendingRawWrite failed");
            return 1;
        }
        (void)bridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = true});
        const bool noAccSet = bridge.HasAnyShaderVisibleDeferredTexNoAccess();
        const bool pendEmpty = !bridge.HasAnyShaderVisibleDeferredTexPending();
        const HRESULT overwriteHr = bridge.CreateShaderResourceView(
            slabBuf.Get(), &srvLive,
            D3D12_CPU_DESCRIPTOR_HANDLE{visBase + SIZE_T{kSlotTex2} * kMirrorStride});
        const bool noAccAfterOverwrite = bridge.HasAnyShaderVisibleDeferredTexNoAccess();
        bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
        bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
        if (!noAccSet || !pendEmpty || FAILED(overwriteHr) || noAccAfterOverwrite) {
            std::printf("FAIL: PHASE30 Part N5 overwrite did not clear deferredTexNoAccessBits_ "
                "(before=%u pendEmpty=%u hr=0x%08X after=%u)\n",
                noAccSet ? 1u : 0u, pendEmpty ? 1u : 0u,
                static_cast<unsigned>(overwriteHr), noAccAfterOverwrite ? 1u : 0u);
            return 1;
        }

        // N6 (R24): FlushDeferredTexturesForBake(visHeap, 0u) drains >1,024 pending deferred
        //     textures in one call (no premature 1,024 hard-cap cutoff on rare composite bakes).
        {
            constexpr UINT kBakeHeapSlots = 4096u;
            constexpr UINT kBakeTexCount = 1100u;
            void* rawBakeVis = VirtualAlloc(
                nullptr, SIZE_T{kBakeHeapSlots} * kMirrorStride, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            struct BakeMemGuard { void* p; ~BakeMemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } bmg{rawBakeVis};
            if (!rawBakeVis) return 2;
            const SIZE_T bakeVisBase = reinterpret_cast<SIZE_T>(rawBakeVis);
            VirtualProtect(pageTex, 4096u, PAGE_READWRITE, &oldProt);
            decoderN.texReady = true;
            auto bakeBridgePtr = std::make_unique<Bridge>(fx.device.Get());
            Bridge& bakeBridge = *bakeBridgePtr;
            bakeBridge.SetCpuCopyMirrorEnabled(true);
            bakeBridge.SetPendingRawMaterializeCallback(
                [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
                   Bridge::PendingRawMaterializeResult& out) noexcept {
                    auto& d = *static_cast<DecoderN*>(context);
                    D3D12_RESOURCE_DESC rdesc{};
                    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                    if (req.isUav || req.resLen < sizeof(rdesc) || req.viewLen < sizeof(srv)) return false;
                    std::memcpy(&rdesc, req.resBytes, sizeof(rdesc));
                    std::memcpy(&srv, req.viewBytes, sizeof(srv));
                    if (srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D) return false;
                    out.ok = true;
                    out.isDeferredUmaTex = true;
                    auto& t = out.deferredUmaTex;
                    t.titleAddr = d.vaTex;
                    t.backingBytes = 4096ull;
                    t.scarlettDesc = rdesc;
                    t.createFmt = t.viewFmt = srv.Format;
                    t.expectedDim = rdesc.Dimension;
                    t.viewDim = srv.ViewDimension;
                    t.width = static_cast<UINT>(rdesc.Width);
                    t.height = rdesc.Height;
                    return true;
                }, &decoderN);
            bakeBridge.SetDeferredUmaTexMaterializeCallback(
                [](void* context, const Bridge::DeferredUmaTexMirrorDesc& desc, bool allowCreate,
                   ComPtr<ID3D12Resource>& outRes, D3D12_SHADER_RESOURCE_VIEW_DESC& outSrv) noexcept -> HRESULT {
                    auto& d = *static_cast<DecoderN*>(context);
                    if (!allowCreate) return S_FALSE;
                    outRes = d.tex;
                    outSrv = {};
                    outSrv.Format = desc.viewFmt;
                    outSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    outSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    outSrv.Texture2D.MipLevels = 1u;
                    return S_OK;
                }, &decoderN);
            Bridge::HeapOptions bakeOpts{};
            bakeOpts.xboxCpu = {bakeVisBase, kMirrorStride};
            bakeOpts.xboxGpu = {bakeVisBase, kMirrorStride};
            bakeOpts.mirrorXboxCpu = true;
            D3D12_DESCRIPTOR_HEAP_DESC bakeHd{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kBakeHeapSlots,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
            std::unique_ptr<Bridge::Heap> bakeHeap;
            const HRESULT bakeHeapHr = bakeBridge.CreateHeap(bakeHd, bakeOpts, bakeHeap);
            if (FAILED(bakeHeapHr) || !bakeHeap ||
                kBakeTexCount > bakeHeap->DirectVisibleCount()) {
                bakeBridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
                bakeBridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
                std::printf("FAIL: PHASE30 Part N6 CreateHeap failed (hr=0x%08lX dir=%u need=%u)\n",
                    static_cast<unsigned long>(bakeHeapHr),
                    bakeHeap ? bakeHeap->DirectVisibleCount() : 0u, kBakeTexCount);
                return 1;
            }
            for (UINT si = 0u; si < kBakeTexCount; ++si) {
                if (FAILED(bakeBridge.StagePendingRawWrite(
                        bakeVisBase + SIZE_T{si} * kMirrorStride, false,
                        &texResDesc, static_cast<uint8_t>(sizeof(texResDesc)),
                        &texSrv, static_cast<uint8_t>(sizeof(texSrv))))) {
                    bakeBridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
                    bakeBridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
                    std::printf("FAIL: PHASE30 Part N6 StagePendingRawWrite[%u] failed\n", si);
                    return 1;
                }
            }
            // Materialize pending-raw slots WITHOUT creating textures so all 1,100 enter deferredTexPendingBits_.
            (void)bakeBridge.SyncTouchedMirroredHeapsForSubmission({.queryWriteWatch = nullptr, .hasWriteWatch = nullptr, .allowDeferredUmaTex = false});
            const bool pendBeforeBake = bakeBridge.HasAnyShaderVisibleDeferredTexPending();
            const UINT drainedBake = bakeBridge.FlushDeferredTexturesForBake(bakeHeap->NativeVisibleHeap(), 0u);
            const bool pendAfterBake = bakeBridge.HasAnyShaderVisibleDeferredTexPending();
            DescriptorBridgeTestAccess::DirectSlotInspection lastBakeSlot{};
            (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bakeBridge, bakeHeap->NativeVisibleHeap(), kBakeTexCount - 1u, lastBakeSlot);
            bakeBridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bakeBridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            if (!pendBeforeBake || drainedBake < kBakeTexCount || pendAfterBake ||
                lastBakeSlot.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
                lastBakeSlot.resource.Get() != texRes.Get()) {
                std::printf("FAIL: PHASE30 Part N6 unlimited bake drain failed "
                    "(pendBefore=%u drained=%u/%u pendAfter=%u lastSt=%u resMatch=%u)\n",
                    pendBeforeBake ? 1u : 0u, drainedBake, kBakeTexCount,
                    pendAfterBake ? 1u : 0u, static_cast<unsigned>(lastBakeSlot.slotState),
                    (lastBakeSlot.resource.Get() == texRes.Get()) ? 1u : 0u);
                return 1;
            }
        }

        // N7 (R25): (a) FlushDeferredTexturesForBake scopes to ped-sized TEXTURE2D (<= 2 MiB Tier-1
        //     and <= 6 MiB Tier-2) while leaving > 6 MiB world TEXTURE2D and TEXTURE3D volumes
        //     cleanly pending; (b) UmaRootBufferPool evicts unmapped dead gpuWritten entries under
        //     capacity pressure while preserving live mapped gpuWritten entries.
        {
            constexpr UINT kFilterHeapSlots = 1024u;
            void* rawFiltVis = VirtualAlloc(
                nullptr, SIZE_T{kFilterHeapSlots} * kMirrorStride, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            struct FiltMemGuard { void* p; ~FiltMemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } fmg{rawFiltVis};
            if (!rawFiltVis) return 2;
            const SIZE_T filtVisBase = reinterpret_cast<SIZE_T>(rawFiltVis);
            auto filtBridgePtr = std::make_unique<Bridge>(fx.device.Get());
            Bridge& filtBridge = *filtBridgePtr;
            filtBridge.SetCpuCopyMirrorEnabled(true);
            filtBridge.SetPendingRawMaterializeCallback(
                [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
                   Bridge::PendingRawMaterializeResult& out) noexcept {
                    auto& d = *static_cast<DecoderN*>(context);
                    D3D12_RESOURCE_DESC rdesc{};
                    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                    if (req.isUav || req.resLen < sizeof(rdesc) || req.viewLen < sizeof(srv)) return false;
                    std::memcpy(&rdesc, req.resBytes, sizeof(rdesc));
                    std::memcpy(&srv, req.viewBytes, sizeof(srv));
                    out.ok = true;
                    out.isDeferredUmaTex = true;
                    auto& t = out.deferredUmaTex;
                    t.titleAddr = d.vaTex;
                    t.backingBytes = rdesc.Width * UINT64{rdesc.Height} * 4ull;
                    t.scarlettDesc = rdesc;
                    t.createFmt = t.viewFmt = srv.Format;
                    t.expectedDim = rdesc.Dimension;
                    t.viewDim = srv.ViewDimension;
                    t.width = static_cast<UINT>(rdesc.Width);
                    t.height = rdesc.Height;
                    return true;
                }, &decoderN);
            struct FilterCtx {
                DecoderN* dec = nullptr;
            } filterCtx{&decoderN};
            filtBridge.SetDeferredUmaTexMaterializeCallback(
                [](void* context, const Bridge::DeferredUmaTexMirrorDesc& desc, bool allowCreate,
                   ComPtr<ID3D12Resource>& outRes, D3D12_SHADER_RESOURCE_VIEW_DESC& outSrv) noexcept -> HRESULT {
                    auto& fc = *static_cast<FilterCtx*>(context);
                    if (!allowCreate) return S_FALSE;
                    outRes = fc.dec->tex;
                    outSrv = {};
                    outSrv.Format = desc.viewFmt;
                    outSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    outSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    outSrv.Texture2D.MipLevels = 1u;
                    return S_OK;
                }, &filterCtx);
            Bridge::HeapOptions filtOpts{};
            filtOpts.xboxCpu = {filtVisBase, kMirrorStride};
            filtOpts.xboxGpu = {filtVisBase, kMirrorStride};
            filtOpts.mirrorXboxCpu = true;
            D3D12_DESCRIPTOR_HEAP_DESC filtHd{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kFilterHeapSlots,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
            std::unique_ptr<Bridge::Heap> filtHeap;
            if (FAILED(filtBridge.CreateHeap(filtHd, filtOpts, filtHeap)) || !filtHeap ||
                filtHeap->DirectVisibleCount() < 8u) {
                filtBridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
                filtBridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
                std::puts("FAIL: PHASE30 Part N7 CreateHeap failed");
                return 1;
            }
            D3D12_RESOURCE_DESC dSmall2d = texResDesc; // 64x64 -> 16 KiB (Tier 1 <= 2 MiB)
            dSmall2d.Width = 64u;
            dSmall2d.Height = 64u;
            D3D12_RESOURCE_DESC dPed2k = texResDesc; // 1024x1024 -> 4 MiB (Tier 2 <= 6 MiB)
            dPed2k.Width = 1024u;
            dPed2k.Height = 1024u;
            D3D12_RESOURCE_DESC dGiantWorld = texResDesc; // 2048x2048 -> 16 MiB (> 6 MiB, skipped!)
            dGiantWorld.Width = 2048u;
            dGiantWorld.Height = 2048u;
            D3D12_RESOURCE_DESC dVol3d = texResDesc; // TEXTURE3D -> skipped!
            dVol3d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
            dVol3d.Width = 64u;
            dVol3d.Height = 64u;
            dVol3d.DepthOrArraySize = 16u;
            D3D12_SHADER_RESOURCE_VIEW_DESC srv3d = texSrv;
            srv3d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            srv3d.Texture3D = {0u, 1u, 0.0f};
            const bool stagedN7 =
                SUCCEEDED(filtBridge.StagePendingRawWrite(filtVisBase + 0u * kMirrorStride, false,
                    &dSmall2d, static_cast<uint8_t>(sizeof(dSmall2d)), &texSrv, static_cast<uint8_t>(sizeof(texSrv)))) &&
                SUCCEEDED(filtBridge.StagePendingRawWrite(filtVisBase + 1u * kMirrorStride, false,
                    &dPed2k, static_cast<uint8_t>(sizeof(dPed2k)), &texSrv, static_cast<uint8_t>(sizeof(texSrv)))) &&
                SUCCEEDED(filtBridge.StagePendingRawWrite(filtVisBase + 2u * kMirrorStride, false,
                    &dGiantWorld, static_cast<uint8_t>(sizeof(dGiantWorld)), &texSrv, static_cast<uint8_t>(sizeof(texSrv)))) &&
                SUCCEEDED(filtBridge.StagePendingRawWrite(filtVisBase + 3u * kMirrorStride, false,
                    &dVol3d, static_cast<uint8_t>(sizeof(dVol3d)), &srv3d, static_cast<uint8_t>(sizeof(srv3d))));
            // Do NOT pre-sync; FlushDeferredTexturesForBake itself must decode pending-raw
            // with allowDeferredTexCreate=false so giant/3D textures cannot bypass the bake filter.
            const UINT filtDrained = stagedN7
                ? filtBridge.FlushDeferredTexturesForBake(filtHeap->NativeVisibleHeap(), 0u)
                : 0u;
            const bool filtStillPending = filtBridge.HasAnyShaderVisibleDeferredTexPending();
            DescriptorBridgeTestAccess::DirectSlotInspection s0{}, s1{}, s2{}, s3{};
            (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(filtBridge, filtHeap->NativeVisibleHeap(), 0u, s0);
            (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(filtBridge, filtHeap->NativeVisibleHeap(), 1u, s1);
            (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(filtBridge, filtHeap->NativeVisibleHeap(), 2u, s2);
            (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(filtBridge, filtHeap->NativeVisibleHeap(), 3u, s3);
            filtBridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            filtBridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            if (!stagedN7 || filtDrained < 2u || !filtStillPending ||
                s0.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
                s1.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
                s2.slotState == DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
                s3.slotState == DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative) {
                std::printf("FAIL: PHASE30 Part N7a scoped bake filter mismatch "
                    "(staged=%u drained=%u stillPend=%u states=%u,%u,%u,%u)\n",
                    stagedN7 ? 1u : 0u, filtDrained,
                    filtStillPending ? 1u : 0u,
                    static_cast<unsigned>(s0.slotState), static_cast<unsigned>(s1.slotState),
                    static_cast<unsigned>(s2.slotState), static_cast<unsigned>(s3.slotState));
                return 1;
            }
        }

        {
            // Part N9b: FlushDeferredTexturesForBake drains Tier 1 (<=2 MiB) & Tier 2 (<=6 MiB)
            // even when LiveSrvTextureBytes() == 1,795 MiB (no premature 1,760/1,790 MiB abort).
            auto n9Budget = std::make_shared<PhysicalMemoryAccount>();
            n9Budget->RecordSrvTextureAlloc(1795ull * 1024ull * 1024ull);
            struct N9BudgetScope {
                std::shared_ptr<PhysicalMemoryAccount> prev = PhysicalMemoryAccount::GetPrimaryAccount();
                ~N9BudgetScope() { PhysicalMemoryAccount::SetPrimaryAccount(prev); }
            } n9BudgetScope{};
            PhysicalMemoryAccount::SetPrimaryAccount(n9Budget);

            constexpr UINT kN9BakeSlots = 64u;
            void* n9BakeVis = VirtualAlloc(
                nullptr, SIZE_T{kN9BakeSlots} * kMirrorStride, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            struct N9BakeMemGuard { void* p; ~N9BakeMemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } n9Bmg{n9BakeVis};
            if (!n9BakeVis) return 2;
            const SIZE_T n9VisBase = reinterpret_cast<SIZE_T>(n9BakeVis);
            auto n9BridgePtr = std::make_unique<Bridge>(fx.device.Get());
            Bridge& n9Bridge = *n9BridgePtr;
            n9Bridge.SetCpuCopyMirrorEnabled(true);
            n9Bridge.SetPendingRawMaterializeCallback(
                [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
                   Bridge::PendingRawMaterializeResult& out) noexcept {
                    auto& d = *static_cast<DecoderN*>(context);
                    D3D12_RESOURCE_DESC rdesc{};
                    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                    if (req.isUav || req.resLen < sizeof(rdesc) || req.viewLen < sizeof(srv)) return false;
                    std::memcpy(&rdesc, req.resBytes, sizeof(rdesc));
                    std::memcpy(&srv, req.viewBytes, sizeof(srv));
                    out.ok = true;
                    out.isDeferredUmaTex = true;
                    auto& t = out.deferredUmaTex;
                    t.titleAddr = d.vaTex;
                    t.backingBytes = rdesc.Width * UINT64{rdesc.Height} * 4ull;
                    t.scarlettDesc = rdesc;
                    t.createFmt = t.viewFmt = srv.Format;
                    t.expectedDim = rdesc.Dimension;
                    t.viewDim = srv.ViewDimension;
                    t.width = static_cast<UINT>(rdesc.Width);
                    t.height = rdesc.Height;
                    return true;
                }, &decoderN);
            struct N9BakeCtx { DecoderN* dec = nullptr; } n9BakeCtx{&decoderN};
            n9Bridge.SetDeferredUmaTexMaterializeCallback(
                [](void* context, const Bridge::DeferredUmaTexMirrorDesc& desc, bool allowCreate,
                   ComPtr<ID3D12Resource>& outRes, D3D12_SHADER_RESOURCE_VIEW_DESC& outSrv) noexcept -> HRESULT {
                    auto& c = *static_cast<N9BakeCtx*>(context);
                    if (!allowCreate) return S_FALSE;
                    outRes = c.dec->tex;
                    outSrv = {};
                    outSrv.Format = desc.viewFmt;
                    outSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    outSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    outSrv.Texture2D.MipLevels = 1u;
                    return S_OK;
                }, &n9BakeCtx);
            Bridge::HeapOptions n9Opts{};
            n9Opts.xboxCpu = {n9VisBase, kMirrorStride};
            n9Opts.xboxGpu = {n9VisBase, kMirrorStride};
            n9Opts.mirrorXboxCpu = true;
            D3D12_DESCRIPTOR_HEAP_DESC n9Hd{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kN9BakeSlots,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
            std::unique_ptr<Bridge::Heap> n9Heap;
            if (FAILED(n9Bridge.CreateHeap(n9Hd, n9Opts, n9Heap)) || !n9Heap ||
                n9Heap->DirectVisibleCount() < 8u) {
                n9Bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
                n9Bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
                return 1;
            }
            D3D12_RESOURCE_DESC n9Eye = texResDesc; n9Eye.Width = 64u; n9Eye.Height = 64u;
            D3D12_RESOURCE_DESC n9Hoodie = texResDesc; n9Hoodie.Width = 1024u; n9Hoodie.Height = 1024u;
            D3D12_RESOURCE_DESC n9World = texResDesc; n9World.Width = 2048u; n9World.Height = 2048u;
            const bool n9Staged =
                SUCCEEDED(n9Bridge.StagePendingRawWrite(n9VisBase + 0u * kMirrorStride, false,
                    &n9Eye, static_cast<uint8_t>(sizeof(n9Eye)), &texSrv, static_cast<uint8_t>(sizeof(texSrv)))) &&
                SUCCEEDED(n9Bridge.StagePendingRawWrite(n9VisBase + 1u * kMirrorStride, false,
                    &n9Hoodie, static_cast<uint8_t>(sizeof(n9Hoodie)), &texSrv, static_cast<uint8_t>(sizeof(texSrv)))) &&
                SUCCEEDED(n9Bridge.StagePendingRawWrite(n9VisBase + 2u * kMirrorStride, false,
                    &n9World, static_cast<uint8_t>(sizeof(n9World)), &texSrv, static_cast<uint8_t>(sizeof(texSrv))));
            const UINT n9Drained = n9Staged
                ? n9Bridge.FlushDeferredTexturesForBake(n9Heap->NativeVisibleHeap(), 0u)
                : 0u;
            DescriptorBridgeTestAccess::DirectSlotInspection n9I0{}, n9I1{}, n9I2{};
            (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(n9Bridge, n9Heap->NativeVisibleHeap(), 0u, n9I0);
            (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(n9Bridge, n9Heap->NativeVisibleHeap(), 1u, n9I1);
            (void)DescriptorBridgeTestAccess::InspectDirectVisibleSlot(n9Bridge, n9Heap->NativeVisibleHeap(), 2u, n9I2);
            n9Bridge.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            n9Bridge.SetPendingRawMaterializeCallback(nullptr, nullptr);
            if (!n9Staged || n9Drained < 2u ||
                n9I0.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
                n9I1.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
                n9I2.slotState == DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative) {
                std::printf("FAIL: PHASE30 Part N9b high-srvTex bake drain failed "
                    "(staged=%u drained=%u states=%u,%u,%u)\n",
                    n9Staged ? 1u : 0u, n9Drained,
                    static_cast<unsigned>(n9I0.slotState),
                    static_cast<unsigned>(n9I1.slotState),
                    static_cast<unsigned>(n9I2.slotState));
                return 1;
            }
        }
    }

    std::puts("PASS: O(1) live native-view counts, zombie unmap purge, ERROR_NOACCESS revival/overwrite, >1024 bake drain, scoped ped-tex filter, and high-srvTex bake drain verified");
    return kTestRcPass;
}

struct DeferredTextureScheduleFixture {
    using Bridge = ScarlettDescriptorBridge;
    using Access = DescriptorBridgeTestAccess;

    static constexpr UINT kSlots = 256u;
    static constexpr UINT kLow = 1u;
    static constexpr UINT kHigh = 65u;
    static constexpr UINT kExtent = 512u;
    static constexpr UINT kBackingBytes = kExtent * kExtent * 4u;

    DirectQueueFixture gpu;
    std::array<Bridge::CpuMirrorToken, kSlots> mirror{};
    std::vector<std::byte> titleBytes;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> textures;
    std::unique_ptr<Bridge> bridge;
    std::unique_ptr<Bridge::Heap> heap;
    bool allowResidentLookup = false;
    bool remapDuringMaterialization = false;
    bool remapped = false;

    D3D12_RESOURCE_DESC TextureDesc() const noexcept
    {
        return {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, kExtent, kExtent, 1u, 1u,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC ViewDesc() const noexcept
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1u;
        return srv;
    }

    UINT64 TitleVa(UINT index) const noexcept
    {
        return reinterpret_cast<UINT64>(titleBytes.data() + index * kBackingBytes);
    }

    Bridge::DeferredUmaTexMirrorDesc DeferredDesc(UINT index) const noexcept
    {
        Bridge::DeferredUmaTexMirrorDesc desc{};
        desc.titleAddr = TitleVa(index);
        desc.backingBytes = kBackingBytes;
        desc.scarlettDesc = TextureDesc();
        desc.createFmt = desc.viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
        desc.width = desc.height = kExtent;
        return desc;
    }

    bool Init()
    {
        if (!gpu.Init()) return false;
        titleBytes.resize(2u * kBackingBytes, std::byte{1});
        const auto desc = TextureDesc();
        const D3D12_HEAP_PROPERTIES properties{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        for (auto& texture : textures) {
            if (FAILED(gpu.device->CreateCommittedResource(
                    &properties, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                    IID_PPV_ARGS(texture.GetAddressOf())))) {
                return false;
            }
        }
        bridge = std::make_unique<Bridge>(gpu.device.Get());
        bridge->SetCpuCopyMirrorEnabled(true);
        bridge->SetDeferredUmaTexMaterializeCallback(
            [](void* context, const Bridge::DeferredUmaTexMirrorDesc& deferred, bool allowCreate,
                Microsoft::WRL::ComPtr<ID3D12Resource>& resource,
                D3D12_SHADER_RESOURCE_VIEW_DESC& srv) noexcept -> HRESULT {
                auto& self = *static_cast<DeferredTextureScheduleFixture*>(context);
                if (!allowCreate && !self.allowResidentLookup) return S_FALSE;
                resource = self.textures[deferred.titleAddr == self.TitleVa(1u) ? 1u : 0u];
                srv = self.ViewDesc();
                if (self.remapDuringMaterialization) {
                    // Change the backing after decode while the destination
                    // still contains the same copied raw token.
                    self.remapDuringMaterialization = false;
                    self.remapped = true;
                    self.bridge->NotifyRegistryVaMutated(0ull, 0ull, /*isClear=*/true);
                }
                return S_OK;
            }, this);
        Bridge::HeapOptions opts{};
        const auto base = reinterpret_cast<UINT64>(mirror.data());
        const UINT stride = static_cast<UINT>(sizeof(mirror[0]));
        opts.xboxCpu = {base, stride};
        opts.xboxGpu = {base, stride};
        opts.mirrorXboxCpu = true;
        const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        return SUCCEEDED(bridge->CreateHeap(heapDesc, opts, heap)) && heap &&
            heap->DirectVisibleCount() > kHigh + 1u;
    }

    bool HasTexture(UINT slot, ID3D12Resource* expected) const noexcept
    {
        Access::DirectSlotInspection result{};
        return Access::InspectDirectVisibleSlot(*bridge, heap->NativeVisibleHeap(), slot, result) &&
            result.resource.Get() == expected &&
            (!expected || result.slotState == Access::DirectSlotInspection::kSlotStateNative);
    }

};

int RunDeferredTextureScheduleResume()
{
    using Fixture = DeferredTextureScheduleFixture;
    Fixture fx;
    if (!fx.Init()) return ReturnTestBlocked("Deferred texture cursor fixture initialization failed");

    // Both slots belong to the first L0 group, but to different dirty words.
    // Non-priority RGBA8 textures use the single regular creation allowance.
    constexpr UINT low = Fixture::kLow;
    constexpr UINT high = Fixture::kHigh;
    if (!Fixture::Access::InternTitleDeferredUmaTexToken(*fx.bridge, fx.DeferredDesc(0u), fx.mirror[low]) ||
        !Fixture::Access::InternTitleDeferredUmaTexToken(*fx.bridge, fx.DeferredDesc(1u), fx.mirror[high])) {
        return 1;
    }
    Fixture::Access::QueueDeferredTexture(*fx.heap, low);
    Fixture::Access::QueueDeferredTexture(*fx.heap, high);
    if (Fixture::Access::DrainDeferredTextures(*fx.bridge, *fx.heap, 1u) != 1u ||
        !fx.HasTexture(low, fx.textures[0].Get()) || !fx.HasTexture(high, nullptr)) {
        std::puts("FAIL: deferred texture drain did not leave the second dirty word queued");
        return 1;
    }
    fx.mirror[low] = fx.mirror[high];
    Fixture::Access::QueueDeferredTexture(*fx.heap, low);
    if (Fixture::Access::DrainDeferredTextures(*fx.bridge, *fx.heap, 1u) != 1u ||
        !fx.HasTexture(high, fx.textures[1].Get()) || !fx.HasTexture(low, fx.textures[0].Get()) ||
        Fixture::Access::DrainDeferredTextures(*fx.bridge, *fx.heap, 1u) != 1u ||
        !fx.HasTexture(low, fx.textures[1].Get())) {
        std::puts("FAIL: deferred texture cursor skipped its saved word or failed to wrap");
        return 1;
    }

    // Exercise the same cursor order on the readable-retry lane, in fresh slots.
    fx.mirror[low + 1u] = fx.mirror[low];
    fx.mirror[high + 1u] = fx.mirror[high];
    Fixture::Access::QueueUnavailableDeferredTexture(*fx.heap, low + 1u);
    Fixture::Access::QueueUnavailableDeferredTexture(*fx.heap, high + 1u);
    if (Fixture::Access::PromoteReadableDeferredTextures(*fx.bridge, *fx.heap, 1u) != 1u ||
        !Fixture::Access::TakeDeferredTexture(*fx.heap, low + 1u) ||
        Fixture::Access::TakeDeferredTexture(*fx.heap, high + 1u)) {
        std::puts("FAIL: deferred readable promotion did not stop after the first word");
        return 1;
    }
    Fixture::Access::QueueUnavailableDeferredTexture(*fx.heap, low + 1u);
    if (Fixture::Access::PromoteReadableDeferredTextures(*fx.bridge, *fx.heap, 1u) != 1u ||
        !Fixture::Access::TakeDeferredTexture(*fx.heap, high + 1u) ||
        Fixture::Access::TakeDeferredTexture(*fx.heap, low + 1u)) {
        std::puts("FAIL: repeated low-word retries starved the saved readable word");
        return 1;
    }
    return kTestRcPass;
}

int RunDeferredTextureMirrorRevalidation()
{
    using Fixture = DeferredTextureScheduleFixture;
    using Microsoft::WRL::ComPtr;
    Fixture fx;
    if (!fx.Init()) return ReturnTestBlocked("Deferred texture revalidation fixture initialization failed");

    Fixture::Bridge::CpuMirrorToken token{};
    if (!Fixture::Access::InternTitleDeferredUmaTexToken(*fx.bridge, fx.DeferredDesc(0u), token)) {
        std::puts("FAIL: deferred texture token setup");
        return 1;
    }
    D3D12_SRV_DIMENSION dimension{};
    ComPtr<ID3D12Resource> resource;
    const auto revalidate = [&](UINT texture) {
        return fx.bridge->TryRevalidateCpuMirrorSrvResource(
            token, fx.textures[texture].Get(), dimension, resource);
    };

    // The fast path only looks up an existing texture. A lookup raced by
    // a VA remap must fail even if the callback returns the expected pointer.
    if (revalidate(0u) || resource) {
        std::puts("FAIL: deferred texture revalidation materialized a missing backing");
        return 1;
    }
    fx.allowResidentLookup = true;
    if (!revalidate(0u) || resource.Get() != fx.textures[0].Get() || dimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
        revalidate(1u) || resource) {
        std::puts("FAIL: deferred texture revalidation accepted the wrong backing or lost a live backing");
        return 1;
    }
    fx.remapDuringMaterialization = true;
    if (revalidate(0u) || !fx.remapped || resource) {
        std::puts("FAIL: deferred texture revalidation crossed a VA remap");
        return 1;
    }
    return kTestRcPass;
}

int RunMirroredDeferredTextureRemapGuard()
{
    using Fixture = DeferredTextureScheduleFixture;
    Fixture fx;
    if (!fx.Init()) return ReturnTestBlocked("Deferred texture remap fixture initialization failed");
    fx.bridge->SetPendingRawMaterializeCallback(
        [](void* context, const Fixture::Bridge::PendingRawWriteRequest&, bool,
           Fixture::Bridge::PendingRawMaterializeResult& result) noexcept {
            const auto& self = *static_cast<Fixture*>(context);
            result.ok = true;
            result.isDeferredUmaTex = true;
            result.deferredUmaTex = self.DeferredDesc(self.remapped ? 1u : 0u);
            return true;
        }, &fx);

    // Seed a native destination view. Copy only the source's CPU mirror token
    // to exercise the path whose destination has no local PendingRaw record.
    constexpr UINT destination = Fixture::kHigh;
    const auto resourceDesc = fx.TextureDesc();
    const auto view = fx.ViewDesc();
    if (FAILED(fx.bridge->CreateShaderResourceView(
            fx.textures[1].Get(), &view, {reinterpret_cast<SIZE_T>(&fx.mirror[destination])})) ||
        FAILED(fx.bridge->StagePendingRawWrite(
            reinterpret_cast<SIZE_T>(&fx.mirror[0]), false, &resourceDesc,
            static_cast<uint8_t>(sizeof(resourceDesc)), &view, static_cast<uint8_t>(sizeof(view)))) ||
        !Fixture::Bridge::IsPendingRawToken(fx.mirror[0])) {
        return 1;
    }
    fx.mirror[destination] = fx.mirror[0];
    Fixture::Access::QueueDeferredTexture(*fx.heap, destination);
    fx.remapDuringMaterialization = true;
    if (Fixture::Access::DrainDeferredTextures(*fx.bridge, *fx.heap, 1u) != 0u ||
        !fx.remapped || !fx.HasTexture(destination, fx.textures[1].Get()) ||
        !fx.bridge->HasAnyShaderVisibleDeferredTexPending()) {
        std::puts("FAIL: a copied deferred texture replaced the destination after its decode was invalidated");
        return 1;
    }
    if (Fixture::Access::DrainDeferredTextures(*fx.bridge, *fx.heap, 1u) != 1u ||
        !fx.HasTexture(destination, fx.textures[1].Get()) ||
        !Fixture::Bridge::IsPendingRawToken(fx.mirror[destination])) {
        std::puts("FAIL: copied deferred texture did not re-decode and publish its live backing");
        return 1;
    }
    return kTestRcPass;
}

} // namespace

void RegisterMirrorAndBindlessViewsCases(std::vector<pc_compat::test_runner::CaseSpec>& cases)
{
    using pc_compat::test_runner::kDepCpu;
    using pc_compat::test_runner::kDepGpu;

    cases.push_back(MakeCaseSpec(
        "sparse-mirror-record-slots", "descriptors", "mirror", kDepGpu, true, true, false,
        "Sparse mirror record slots",
        []() { return RunSparseMirrorRecordSlots(); }));
    cases.push_back(MakeCaseSpec(
        "lazy-direct-visible-materialization", "descriptors", "mirror,bindless", kDepGpu, true, true, false,
        "Lazy direct-visible view materialization",
        []() { return RunLazyDirectVisibleMaterialization(); }));
    cases.push_back(MakeCaseSpec(
        "mirror-cbv-index-and-ro-guard", "descriptors", "mirror,cbv,ro-guard", kDepGpu, true, true, false,
        "O(CBVs) direct title CBV tracking and end-to-end mirror RO-guard sync",
        []() { return RunMirrorCbvIndexAndRoGuard(); }));
    cases.push_back(MakeCaseSpec(
        "mirror-heap-write-watch-recovery", "descriptors", "mirror,write-watch", kDepGpu, true, true, false,
        "Mirrored heap WriteWatch recovery",
        []() { return RunMirroredHeapWriteWatchRecovery(); }));
    cases.push_back(MakeCaseSpec(
        "mirror-deferred-raw-replacement", "descriptors", "mirror", kDepGpu, true, true, false,
        "Deferred mirror raw replacement",
        []() { return RunDeferredMirrorRawReplacement(); }));
    cases.push_back(MakeCaseSpec(
        "mirror-raw-view-range-copy", "descriptors", "mirror,copy", kDepGpu, true, true, false,
        "Gather and scatter mixed raw SRVs across heaps with native GPU readback",
        []() { return RunRawViewRangeCopy(); }));
    cases.push_back(MakeCaseSpec(
        "mirror-pending-raw-lease-eviction", "descriptors", "mirror", kDepGpu, true, true, false,
        "Pending raw active lease eviction",
        []() { return RunPendingRawActiveLeaseEviction(); }));
    cases.push_back(MakeCaseSpec(
        "wide-table-cbv-conflict-full-span", "descriptors", "mirror,tables", kDepGpu, true, true, false,
        "Wide table CBV conflict and direct-prefix straddle keep full span",
        []() { return RunWideTableCbvConflictFullSpan(); }));
    cases.push_back(MakeCaseSpec(
        "placed-texture-view-aba", "descriptors", "mirror,tables", kDepGpu, true, true, false,
        "Same-VA placed texture SRV/UAV replacement with an in-flight GPU list",
        &RunPlacedTextureViewAba));
    cases.push_back(MakeCaseSpec(
        "placed-alias-late-rt-srv", "descriptors", "mirror,tables", kDepGpu, true, true, false,
        "Read back the authored mip through same-format and cross-format late render targets",
        &RunPlacedAliasSrv));
    cases.push_back(MakeCaseSpec(
        "mirror-concurrent-wide-table-publication", "descriptors", "mirror,tables", kDepGpu, true, true, false,
        "Concurrent wide descriptor table publication",
        []() { return RunConcurrentWideTablePublication(); }));
    cases.push_back(MakeCaseSpec(
        "immutable-table-cross-frame-retention", "descriptors", "mirror,tables", kDepGpu, true, true, false,
        "Immutable table reuse through frame retirement and allocation pressure",
        &RunImmutableTableCrossFrameRetention));
    cases.push_back(MakeCaseSpec(
        "mirror-deferred-ro-arm-and-cbv-hash", "descriptors", "mirror,cbv,ro-guard", kDepGpu, true, true, false,
        "Zero-SEH SSE2 HashCbvTitleBytes and deferred-pending RO-guard arming",
        []() { return RunDeferredPendingRoArmAndCbvHash(); }));
    cases.push_back(MakeCaseSpec(
        "mirror-eager-stride-publication", "descriptors", "mirror", kDepGpu, true, true, false,
        "Mirrored eager stride publication",
        []() { return RunMirroredEagerStridePublication(); }));
    cases.push_back(MakeCaseSpec(
        "mirror-texture-summary-view-address", "descriptors", "mirror,textures,tables", kDepGpu, true, true, false,
        "Distinct guest texture address summaries for one desktop resource",
        &RunTextureSummaryViewAddress));
    cases.push_back(MakeCaseSpec(
        "mirror-eager-srv-capacity", "descriptors", "mirror", kDepGpu, true, true, false,
        "Mirrored eager SRV capacity",
        []() { return RunMirroredEagerSrvCapacity(); }));
    cases.push_back(MakeCaseSpec(
        "crit1-mirror-capacity-eviction", "descriptors", "mirror", kDepCpu, true, true, false,
        "CRIT-1 title-visible mirror capacity eviction protection and PendingRawCache epoch isolation",
        []() { return pc_compat::tests::descriptors::RunCrit1MirrorCapacityEvictionOracle(); }));
    cases.push_back(MakeCaseSpec(
        "shadow-uav-slot-publication", "descriptors", "mirror,uav", kDepGpu, true, true, false,
        "Shadow UAV slot publication",
        []() { return RunShadowUavSlotPublication(false); }));
    cases.push_back(MakeCaseSpec(
        "shadow-uav-implicit-clear-retention", "descriptors", "mirror,uav", kDepGpu, true, true, false,
        "Shadow UAV implicit clear heap retention",
        []() { return RunShadowUavSlotPublication(true); }));
    cases.push_back(MakeCaseSpec(
        "uav-clear-range-and-failure", "descriptors", "uav,ownership", kDepGpu, true, true, false,
        "Partial direct/shadow UAV clear readback, admitted migration ranges, and failed recording",
        &RunUavClearRangeAndFailure));
    cases.push_back(MakeCaseSpec(
        "mirror-raw-uav-tail-aliasing", "descriptors", "mirror,uav", kDepGpu, true, true, false,
        "Mirrored raw UAV tail aliasing",
        []() { return RunMirroredRawUavTailAliasing(); }));
    cases.push_back(MakeCaseSpec(
        "direct-bindless-mid-cl-materialization", "descriptors", "mirror,bindless", kDepGpu, true, true, false,
        "Direct-bindless mid-CL lazy SRV upgrade, vaRebindDirty drain, and direct-UAV GpuWritten",
        []() { return RunDirectBindlessMidClMaterialization(); }));
    cases.push_back(MakeCaseSpec(
        "direct-bindless-typed-srv-refresh", "descriptors", "bindless,typed-srv", kDepGpu, true, true, false,
        "Same-frame typed buffer view ranges and active stripe membership",
        []() { return RunDirectBindlessTypedSrvRefresh(); }));
    cases.push_back(MakeCaseSpec(
        "bindless-eviction-revival-and-cbv-restage", "descriptors", "mirror,bindless,cbv", kDepGpu, true, true, false,
        "Evicted direct-bindless SRV revival, >4 MiB non-ping-pong guard, vaTopologyEpoch decoupling, and CBV restage",
        []() { return RunBindlessEvictionRevivalAndCbvRestage(); }));
    cases.push_back(MakeCaseSpec(
        "q7-sparse-backing-middle-page-unmap", "descriptors", "mirror,xmem", kGpuXmemDeps, true, true, false,
        "Middle-page XMem unmap revokes overlapping sparse views and preserves a new backing",
        []() { return RunSparseBackingMiddlePageUnmap(); }));
    cases.push_back(MakeCaseSpec(
        "native-view-counts-and-deferred-tex-bake", "descriptors", "mirror,textures", kDepGpu, true, true, false,
        "O(1) live native-view counts, unmap purge, ERROR_NOACCESS revival, >1024 bake drain, and scoped/high-VRAM bake filter",
        []() { return RunNativeViewCountsAndDeferredTexBake(); }));
    cases.push_back(MakeCaseSpec(
        "deferred-texture-schedule-resume", "descriptors", "mirror,textures", kDepGpu, true, true, false,
        "Budgeted deferred texture drain resumes before wrapping to newly queued lower words",
        &RunDeferredTextureScheduleResume));
    cases.push_back(MakeCaseSpec(
        "mirror-deferred-texture-revalidation", "descriptors", "mirror,textures", kDepGpu, true, true, false,
        "Resident deferred texture revalidation rejects stale mappings and never allocates",
        &RunDeferredTextureMirrorRevalidation));
    cases.push_back(MakeCaseSpec(
        "mirrored-deferred-texture-remap-guard", "descriptors", "mirror,textures", kDepGpu, true, true, false,
        "Copied pending texture keeps its published view while materialization crosses a VA invalidation",
        &RunMirroredDeferredTextureRemapGuard));
}

} // namespace pc_compat::uma_coherency_test
