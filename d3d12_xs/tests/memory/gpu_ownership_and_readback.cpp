#include "../integration/uma_coherency_common.h"
#include "../fixtures/uma_prologue_readback_fixture.h"
#include "../../memory/scarlett_page_directory_internal.h"
#include "../fixtures/guard_clock_fixture.h"

// Behavioral coverage: GPU-RO MarkWritten clipping, differential selective UAV
// readback, >4 MiB GPU-written block preservation & readback self-epoch
// isolation, deferred GPU write publication & full-4K reclaim, root pool GPU
// eviction protection & WW readback self-drain, unbounded raw UAV width
// clamping, MEM_PRIVATE decommit capFail guard, post-dispatch UAV barriers,
// and concurrent CBV wrap/first-touch GPU readback (formerly Phase 6B, 9A, 27,
// 29, and Phase 30 Parts D/N9a).

namespace pc_compat::d3d12_internal::copy_detail {
bool TryStageUmaPlacedTexture(
    ScarlettCommandList* self,
    const D3D12_TEXTURE_COPY_LOCATION& rawSrcLoc,
    D3D12_TEXTURE_COPY_LOCATION& outStagedLoc,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outStagingKeepAlive,
    UINT64 checkedProjectedSpan) noexcept;
}

namespace pc_compat::uma_coherency_test {
namespace {

// Exercise the production directory adoption policy with two normal small
// allocations, not a game's full page directory, device, queue or submission.
int RunPageDirectoryNativeOwner()
{
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return ReturnTestBlocked("H13 needs a D3D12 device");
    struct RestoreBudget {
        std::shared_ptr<PhysicalMemoryAccount> prior = PhysicalMemoryAccount::GetPrimaryAccount();
        ~RestoreBudget() { PhysicalMemoryAccount::SetPrimaryAccount(prior); }
    } restore;
    auto a = std::make_shared<PhysicalMemoryAccount>(), b = std::make_shared<PhysicalMemoryAccount>();
    constexpr UINT64 bytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    const D3D12_HEAP_PROPERTIES hp = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC desc = test_fixtures::BufferDesc(bytes);
    const auto create = [&](const std::shared_ptr<PhysicalMemoryAccount>& owner, ComPtr<ID3D12Resource>& slot) {
        ComPtr<ID3D12Resource> resource;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource)))) return false;
        const auto actual = resource->GetDesc();
        const UINT64 physical = device->GetResourceAllocationInfo(0u, 1u, &actual).SizeInBytes;
        if (physical != bytes) return false;
        PhysicalMemoryAccount::SetPrimaryAccount(owner);
        page_dir_detail::AdoptDirectoryGpuBacking(slot, std::move(resource), physical);
        return !!slot;
    };
    const auto counts = [](const std::shared_ptr<PhysicalMemoryAccount>& budget) {
        return std::array<UINT64, 2>{budget->Snapshot().PoolBytes(
            PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Card), budget->SnapshotLiveSubBreakdown().intL1PageDirBytes};
    };
    ComPtr<ID3D12Resource> dirA, dirB;
    if (!create(a, dirA) || !create(b, dirB)) return kTestRcFail;
    const std::array<UINT64, 2> charged{bytes, bytes}, empty{};
    const auto stillBoth = [&] { return counts(a) == charged && counts(b) == charged; };
    const bool made = stillBoth();
    auto retained = dirA; // a submission snapshot could hold this same COM lease.
    dirA.Reset();
    const bool preserved = stillBoth();
    retained.Reset();
    const auto releasedA = counts(a), retainedB = counts(b);
    dirB.Reset();
    const bool ok = made && preserved && releasedA == empty && retainedB == charged && counts(b) == empty;
    std::printf("%s: H13 native=%llu both=%u retained=%u afterA=%llu/%llu B=%llu/%llu finalB=%llu\n",
        ok ? "PASS" : "FAIL", bytes, unsigned(made), unsigned(preserved), releasedA[0], releasedA[1],
        retainedB[0], retainedB[1], counts(b)[0]);
    return ok ? kTestRcPass : kTestRcFail;
}

// No device is supplied or shut down: this tests only the process-local weak
// diagnostics selector used by a retiring DeviceFastState.
int RunPageDirectoryPrimarySelection()
{
    using Directory = ScarlettTranslatedPageDirectory;
    struct RestoreSelector {
        std::shared_ptr<Directory> previous = Directory::GetPrimaryInstance();
        ~RestoreSelector() { Directory::SetPrimaryInstance(previous); }
    } restore;
    const auto older = std::make_shared<Directory>(), newer = std::make_shared<Directory>();
    Directory::SetPrimaryInstance(older);
    Directory::SetPrimaryInstance(newer);
    Directory::ClearPrimaryInstanceIf(older);
    const bool kept = Directory::GetPrimaryInstance() == newer;
    Directory::ClearPrimaryInstanceIf(newer);
    const bool cleared = !Directory::GetPrimaryInstance();
    std::printf("%s: H14 staleReleaseKeptNew=%u ownerReleaseCleared=%u\n",
        kept && cleared ? "PASS" : "FAIL", unsigned(kept), unsigned(cleared));
    return kept && cleared ? kTestRcPass : kTestRcFail;
}

int RunPageDirectoryRecyclerCharge()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::pool_core;
    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return ReturnTestBlocked("PageDir staging device unavailable");
    struct RestorePrimaryBudget {
        std::shared_ptr<PhysicalMemoryAccount> previous = PhysicalMemoryAccount::GetPrimaryAccount();
        ~RestorePrimaryBudget() { PhysicalMemoryAccount::SetPrimaryAccount(previous); }
    } restoreBudget;
    const auto budget = std::make_shared<PhysicalMemoryAccount>();
    if (!budget) return kTestRcFail;
    PhysicalMemoryAccount::SetPrimaryAccount(budget);
    const auto charged = [&](UINT64 bytes) {
        const auto snap = budget->Snapshot();
        return snap.PoolBytes(PhysicalMemoryPool::Upload, PhysicalMemoryPlace::Pc) == bytes &&
               snap.TotalBytes(PhysicalMemoryPlace::Pc) == bytes &&
               snap.TotalBytes(PhysicalMemoryPlace::Card) == 0ull;
    };

    // Exercise the production recycler's cache-admission limit with one small
    // logical slot. No full-size arena, resource pressure or queue work is needed.
    constexpr UINT64 kCapacity = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    const auto verify = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, bool map) {
        PooledBufferRecycler::Config config{};
        config.heapType = type;
        config.initialState = state;
        config.persistentMap = map;
        config.policy = {1u, kCapacity, kCapacity, kCapacity, PoolBudgetKind::Staging};
        PooledBufferRecycler recycler(config);
        const auto matchesNative = [&](const PooledBufferRecycler::AcquiredBuffer& buffer) {
            if (!buffer.resource || !buffer.lease || buffer.capacityBytes != kCapacity ||
                (buffer.mapped != nullptr) != map) {
                return false;
            }
            const auto desc = buffer.resource->GetDesc();
            D3D12_HEAP_PROPERTIES heap{};
            return SUCCEEDED(buffer.resource->GetHeapProperties(&heap, nullptr)) &&
                   heap.Type == type && desc.Width == kCapacity &&
                   device->GetResourceAllocationInfo(0u, 1u, &desc).SizeInBytes == kCapacity;
        };

        PooledBufferRecycler::AcquiredBuffer cached{}, standalone{};
        if (FAILED(recycler.Acquire(device.Get(), 4096ull, cached)) ||
            !matchesNative(cached) || !cached.pooled || cached.reused || !charged(kCapacity)) {
            return false;
        }
        const auto* const sameNative = cached.resource.Get();
        cached = {};
        if (FAILED(recycler.Acquire(device.Get(), 4096ull, cached)) || !cached.reused ||
            cached.resource.Get() != sameNative || !charged(kCapacity)) {
            return false;
        }
        if (FAILED(recycler.Acquire(device.Get(), 4096ull, standalone)) ||
            !matchesNative(standalone) || standalone.pooled || standalone.reused ||
            standalone.resource.Get() == sameNative || !charged(2ull * kCapacity) ||
            recycler.Metrics().liveBytes != kCapacity || recycler.Metrics().liveEntries != 1ull) {
            return false;
        }
        if (map) {
            const D3D12_RANGE noWrites{0u, 0u};
            standalone.resource->Unmap(0u, &noWrites);
        }
        auto retainedStandalone = standalone.resource;
        standalone = {};
        recycler.Clear();
        if (recycler.Metrics().liveEntries != 0ull || !charged(2ull * kCapacity)) return false;
        retainedStandalone.Reset();
        if (!charged(kCapacity)) return false;
        cached = {};
        return charged(0ull);
    };

    if (!verify(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, true) ||
        !verify(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false)) {
        std::puts("[H04b-PageDir] cache reuse, standalone admission or native budget retirement differs");
        return kTestRcFail;
    }
    std::puts("[H04b-PageDir] UPLOAD and READBACK: 64 KiB each; reuse charged once, held standalone and cached refs retire to zero");
    return kTestRcPass;
}

int RunOneShotUmaStagingCharge()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    constexpr UINT kWidth = 2048u;
    constexpr UINT kHeight = 1025u;
    constexpr UINT kPitch = kWidth * 4u;
    constexpr UINT64 kCopyBytes = UINT64{kPitch} * kHeight; // 8 MiB + 8 KiB
    constexpr UINT64 kAllocationBytes = 8454144ull;
    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return ReturnTestBlocked("H04b D3D12 device unavailable");

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> native;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                        nullptr, IID_PPV_ARGS(&native)))) {
        return ReturnTestBlocked("H04b recording setup unavailable");
    }
    ScarlettCommandList list(std::move(native), allocator.Get(), false, nullptr);
    struct RestorePrimaryBudget {
        std::shared_ptr<PhysicalMemoryAccount> previous = PhysicalMemoryAccount::GetPrimaryAccount();
        ~RestorePrimaryBudget() { PhysicalMemoryAccount::SetPrimaryAccount(previous); }
    } restoreBudget;
    const auto budget = std::make_shared<PhysicalMemoryAccount>();
    PhysicalMemoryAccount::SetPrimaryAccount(budget);

    // Exercise the real CPU mirror-to-placed-footprint staging path without
    // submitting GPU work. The title source must stay lazy throughout.
    std::vector<std::byte> cpu(static_cast<size_t>(kCopyBytes));
    cpu.front() = std::byte{0x74};
    cpu.back() = std::byte{0x31};
    ScarlettDevice title{};
    title.vtable = GetScarlettDeviceVTable();
    title.desktop = device;
    const D3D12_RESOURCE_DESC srcDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kCopyBytes,
        1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> source;
    if (FAILED(ScarlettDevice::CreateUmaResource(&title, cpu.data(), &srcDesc,
                                                IID_PPV_ARGS(&source), "H04b")) ||
        !source || ScarlettResource::UnwrapIfMaterialized(source.Get())) {
        std::puts("[H04b] expected lazy title source");
        return kTestRcFail;
    }
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = source.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kWidth, kHeight, 1u, kPitch};
    D3D12_TEXTURE_COPY_LOCATION staged{};
    ComPtr<ID3D12Resource> staging;
    if (!copy_detail::TryStageUmaPlacedTexture(&list, src, staged, staging, 0ull) ||
        !staging || staged.pResource != staging.Get() || staged.PlacedFootprint.Offset != 0ull ||
        ScarlettResource::UnwrapIfMaterialized(source.Get())) {
        std::puts("[H04b] normal one-shot staging declined or materialized title source");
        return kTestRcFail;
    }
    const auto actualDesc = staging->GetDesc();
    D3D12_HEAP_PROPERTIES actualHeap{};
    if (FAILED(staging->GetHeapProperties(&actualHeap, nullptr)) ||
        actualHeap.Type != D3D12_HEAP_TYPE_UPLOAD || actualDesc.Width != kCopyBytes ||
        device->GetResourceAllocationInfo(0u, 1u, &actualDesc).SizeInBytes != kAllocationBytes) {
        std::puts("[H04b] native UPLOAD allocation footprint differs");
        return kTestRcFail;
    }
    const auto accountMatches = [&](UINT64 bytes) {
        const auto snap = budget->Snapshot();
        return snap.PoolBytes(PhysicalMemoryPool::Upload, PhysicalMemoryPlace::Pc) == bytes &&
               snap.ConsumerBytes(PhysicalBackingConsumer::Staging, PhysicalMemoryPlace::Pc) == bytes &&
               snap.TotalBytes(PhysicalMemoryPlace::Pc) == bytes &&
               snap.TotalBytes(PhysicalMemoryPlace::Card) == 0ull &&
               budget->LivePooledGpuUploadBytes() == 0ull;
    };
    if (!accountMatches(kAllocationBytes)) {
        std::puts("[H04b] live one-shot staging upload lease missing or miscategorized");
        return kTestRcFail;
    }
    const D3D12_RANGE read{0u, static_cast<SIZE_T>(kCopyBytes)};
    void* mapped = nullptr;
    if (FAILED(staging->Map(0u, &read, &mapped)) || !mapped) {
        std::puts("[H04b] CPU staged-byte check could not map");
        return kTestRcFail;
    }
    const auto* bytes = static_cast<const std::byte*>(mapped);
    const bool matches = bytes[0] == cpu.front() && bytes[kCopyBytes - 1u] == cpu.back();
    const D3D12_RANGE notWritten{0u, 0u};
    staging->Unmap(0u, &notWritten);
    if (!matches) {
        std::puts("[H04b] staged source bytes differ");
        return kTestRcFail;
    }

    auto keepAlive = staging;
    staging.Reset();
    if (!accountMatches(kAllocationBytes)) {
        std::puts("[H04b] charge disappeared while an independent native reference remained");
        return kTestRcFail;
    }
    keepAlive.Reset();
    if (!accountMatches(0ull)) {
        std::puts("[H04b] final native release did not retire the charge");
        return kTestRcFail;
    }
    std::puts("[H04b] UPLOAD 8396800 B copied, native/account 8454144 B, final native release zero");
    return kTestRcPass;
}

int RunNativeReadbackStagingCharge()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::cmdlist_core_detail;
    constexpr UINT64 kSmallBytes = 4096ull;
    constexpr UINT64 kLargeBytes = 4ull * 1024ull * 1024ull + sizeof(UINT64);
    constexpr UINT64 kLargeWidth = 4198400ull;
    constexpr UINT64 kLargeNativeBytes = 4259840ull;
    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return ReturnTestBlocked("readback staging device unavailable");
    const auto prior = PhysicalMemoryAccount::GetPrimaryAccount();
    const auto budget = std::make_shared<PhysicalMemoryAccount>();
    if (!budget) return kTestRcFail;
    PhysicalMemoryAccount::SetPrimaryAccount(budget);
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        cmdlist3d::uma_internal::ReleaseCmdListStagingPoolsForDevice(device.Get());
        PhysicalMemoryAccount::SetPrimaryAccount(prior);
    });
    const auto charged = [&](UINT64 bytes) {
        const auto snap = budget->Snapshot();
        return snap.PoolBytes(PhysicalMemoryPool::Upload, PhysicalMemoryPlace::Pc) == bytes &&
               snap.TotalBytes(PhysicalMemoryPlace::Pc) == bytes &&
               snap.TotalBytes(PhysicalMemoryPlace::Card) == 0ull &&
               budget->LivePooledGpuUploadBytes() == 0ull;
    };

    const D3D12_HEAP_PROPERTIES heap{
        D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kLargeBytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    test_fixtures::ScopedVirtualAlloc cpu;
    ComPtr<ID3D12Resource> nativeTarget, titleTarget;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> nativeList;
    if (!cpu.Allocate(static_cast<size_t>(kLargeBytes)) ||
        FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(nativeTarget.GetAddressOf()))) ||
        FAILED(ScarlettResource::Wrap(nativeTarget.Get(), reinterpret_cast<UINT64>(cpu.Get()),
            kLargeBytes, false, IID_PPV_ARGS(titleTarget.GetAddressOf()), nullptr, &desc)) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(allocator.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            IID_PPV_ARGS(nativeList.GetAddressOf())))) {
        return ReturnTestBlocked("readback staging fixture allocation failed");
    }

    // Exercise the production stage-only entry used by ResolveQueryData for
    // UPLOAD destinations. No query is resolved and no command is submitted.
    ScarlettCommandList list(std::move(nativeList), allocator.Get(), false, nullptr);
    CommandListCoreSideState side{};
    ComPtr<ID3D12Resource> pooledReadback, dedicatedReadback;
    UINT64 offset = UINT64_MAX;
    if (!TryStageQueryResolveReadback(&list, &side, titleTarget.Get(), nativeTarget.Get(),
            0ull, kSmallBytes, QueryResolveReadbackKind::UploadDestination, pooledReadback, offset) ||
        !pooledReadback || offset != 0ull ||
        !TryStageQueryResolveReadback(&list, &side, titleTarget.Get(), nativeTarget.Get(),
            0ull, kLargeBytes, QueryResolveReadbackKind::UploadDestination, dedicatedReadback, offset) ||
        !dedicatedReadback || offset != 0ull ||
        dedicatedReadback.Get() == pooledReadback.Get() || side.placedBufferReadbacks.size() != 2u) {
        std::puts("[H04b-Readback] staging declined the ordinary request");
        return kTestRcFail;
    }
    const auto smallDesc = pooledReadback->GetDesc();
    const auto largeDesc = dedicatedReadback->GetDesc();
    const UINT64 smallBytes = device->GetResourceAllocationInfo(0u, 1u, &smallDesc).SizeInBytes;
    const UINT64 largeBytes = device->GetResourceAllocationInfo(0u, 1u, &largeDesc).SizeInBytes;
    D3D12_HEAP_PROPERTIES smallHeap{}, largeHeap{};
    if (FAILED(pooledReadback->GetHeapProperties(&smallHeap, nullptr)) ||
        FAILED(dedicatedReadback->GetHeapProperties(&largeHeap, nullptr)) ||
        smallHeap.Type != D3D12_HEAP_TYPE_READBACK || largeHeap.Type != D3D12_HEAP_TYPE_READBACK ||
        smallDesc.Width < 1024ull * 1024ull || smallDesc.Width > 4ull * 1024ull * 1024ull ||
        smallBytes != smallDesc.Width || largeDesc.Width != kLargeWidth ||
        largeBytes != kLargeNativeBytes || !charged(smallBytes + largeBytes)) {
        std::puts("[H04b-Readback] missing or incorrect native READBACK footprint charge");
        return kTestRcFail;
    }

    // Stage records and the pool may go away before these independent native refs.
    side.placedBufferReadbacks.clear();
    cmdlist3d::uma_internal::ReleaseCmdListStagingPoolsForDevice(device.Get());
    if (!charged(smallBytes + largeBytes)) {
        std::puts("[H04b-Readback] dropping the pool retired live native charges");
        return kTestRcFail;
    }
    dedicatedReadback.Reset();
    if (!charged(smallBytes)) return kTestRcFail;
    pooledReadback.Reset();
    if (!charged(0ull)) return kTestRcFail;
    std::printf("[H04b-Readback] native READBACK pooled=%llu, standalone=%llu; final native refs retire to zero\n",
                smallBytes, largeBytes);
    return kTestRcPass;
}

// Post-dispatch UAV barriers GPU readback oracle.
int RunPostDispatchUavBarriers()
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
        D3D12_HEAP_PROPERTIES properties = test_fixtures::HeapProps(heap);
        D3D12_RESOURCE_DESC desc = test_fixtures::BufferDesc(256ull, flags);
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

int RunSharedComputeTableAccess()
{
    using namespace d3d12_internal;
    using Microsoft::WRL::ComPtr;
    using Bridge = ScarlettDescriptorBridge;
    namespace cache = translated_shader_cache;

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return ReturnTestBlocked("shared table needs a D3D12 device");
    if (!cache::PreciseDirectHeapEnabledByEnv()) return ReturnTestSkip("exact shader access flags disabled");

    // A native no-op PSO isolates recording-time resource preparation from shader translation.
    std::vector<uint8_t> bytecode;
    D3D12_ROOT_PARAMETER nativeParam{};
    nativeParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    nativeParam.Constants.Num32BitValues = 2u;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 1u;
    rootDesc.pParameters = &nativeParam;
    auto root = std::make_shared<scarlett_compute::RootSignatureCatalog::Entry>();
    auto pso = std::make_shared<scarlett_compute::ComputePipelineRegistry::Entry>();
    if (!CompileOracleCs50("[numthreads(1,1,1)] void main() {}", bytecode) ||
        !SerializeOracleRootSignature(device.Get(), rootDesc, root->root)) {
        return ReturnTestBlocked("shared table native shader or root signature setup failed");
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root->root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso->pipeline)))) {
        return ReturnTestBlocked("shared table native compute PSO creation failed");
    }

    constexpr UINT kHeapSlots = 4u;
    constexpr UINT kSpan = 2u;
    constexpr UINT kBufferBytes = 256u;
    constexpr UINT kUavOffset = 64u;
    constexpr UINT kUavBytes = 128u;
    alignas(32) std::array<Bridge::CpuMirrorToken, kHeapSlots> tokens{};
    const UINT64 titleBase = reinterpret_cast<UINT64>(tokens.data());
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto bridge = std::make_shared<Bridge>(device.Get());
    bridge->SetCpuCopyMirrorEnabled(true);
    bridge->SetTranslatedHeapLayout(kHeapSlots, 0u);
    Bridge::HeapOptions options{};
    options.xboxCpu = {titleBase, inc};
    options.xboxGpu = {titleBase, inc};
    options.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kHeapSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> views;
    if (inc != sizeof(Bridge::CpuMirrorToken) || FAILED(bridge->CreateHeap(heapDesc, options, views)) ||
        !views || views->DirectVisibleCount() < kHeapSlots) {
        return ReturnTestBlocked("shared table needs a direct-visible descriptor mirror");
    }

    const D3D12_HEAP_PROPERTIES hp = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    D3D12_RESOURCE_DESC textureDesc{};
    textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    textureDesc.Width = textureDesc.Height = 4u;
    textureDesc.DepthOrArraySize = textureDesc.MipLevels = 1u;
    textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    textureDesc.SampleDesc.Count = 1u;
    const auto bufferDesc = test_fixtures::BufferDesc(kBufferBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> texture, buffer;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &textureDesc,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&texture))) ||
        FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bufferDesc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&buffer)))) {
        return ReturnTestBlocked("shared table resource creation failed");
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.FirstElement = kUavOffset / sizeof(uint32_t);
    uav.Buffer.NumElements = kUavBytes / sizeof(uint32_t);
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    const UINT64 titleHandle = titleBase + inc;
    if (FAILED(bridge->CreateShaderResourceView(texture.Get(), nullptr, {titleHandle})) ||
        FAILED(bridge->CreateUnorderedAccessView(buffer.Get(), nullptr, &uav, {titleHandle + inc}))) {
        return ReturnTestBlocked("shared table descriptor writes failed");
    }

    auto plan = std::make_shared<cache::TranslatedComputePlan>();
    plan->viewHeapLimit = kHeapSlots;
    plan->cs.userDataDwords = 2u;
    plan->cs.userData = {{0u, 0u, cache::kRootKindTable, 0u, 0u}, {1u, 1u, cache::kRootKindTable, 0u, 0u}};
    plan->cs.tableSpans = {
        {0u, false, kSpan, kShaderTableAccessClassified | kShaderTableAccessTextureSrv},
        {1u, false, kSpan, kShaderTableAccessClassified | kShaderTableAccessBufferUav},
    };
    plan->cs.psv0.parsed = plan->cs.psv0.dxilOpsParsed = true;
    plan->cs.psv0.uavCount = 1u;
    plan->cs.psv0.hasBufferUavWriteOp = true;
    root->params.resize(2u);
    for (auto& param : root->params) param.tableDescriptorCount = kSpan;
    pso->root = pso->translatedRoot = root->root;
    pso->translatedPlan = plan;

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> desktop;
    constexpr auto kListType = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandAllocator(kListType, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, kListType, allocator.Get(), nullptr, IID_PPV_ARGS(&desktop)))) {
        return ReturnTestBlocked("shared table recording setup failed");
    }
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(desktop), allocator.Get(), false, nullptr), &ScarlettCommandList::Release);
    const auto* vtable = GetScarlettCommandListVTable(false, true, false);
    if (!list->stream.Initialize(vtable, 64u)) return ReturnTestBlocked("shared table stream initialization failed");
    list->descriptors = bridge;
    list->activeDesktopDescriptorHeaps[0] = views->NativeVisibleHeap();
    list->activeDesktopDescriptorHeapCount = 1u;
    list->computeRecording.BindComputeRootSignature(root->root.Get(), root);
    list->computeRecording.BindComputePipeline(pso, pso->pipeline.Get());
    list->computeRecording.StageDescriptorTable(0u, titleHandle);
    list->computeRecording.StageDescriptorTable(1u, titleHandle);

    // Slot 0 has no writer. Only slot 1 can register the table UAV; no root descriptor
    // or global-heap scan can independently discover it and make the old code pass.
    using DispatchFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, UINT, UINT, UINT);
    std::bit_cast<DispatchFn>(vtable[0x70u / sizeof(FARPROC)])(list.get(), 1u, 1u, 1u);
    const auto* side = cmdlist_core_detail::FindSideState(list.get());
    const bool targeted = side && side->pendingBarrierCount == 1u &&
        side->pendingBarriers[0].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV &&
        side->pendingBarriers[0].UAV.pResource == buffer.Get();
    bool whole = false;
    std::vector<GpuWrittenResourceTracker::ByteRange> writes;
    const bool recorded = uma_refresh_detail::AppendListDeferredGpuWriteRanges(list.get(), list->bindingIdentity,
        list->recordingGeneration, buffer.Get(), 0u, kBufferBytes, writes, whole);
    // The alias hazard may cover the backing buffer. Its other bytes still belong to the CPU.
    const bool exact = recorded && !whole && writes.size() == 1u &&
        writes.front().begin == kUavOffset && writes.front().end == kUavOffset + kUavBytes;
    const bool direct = list->hasUnleasedDirectViewTable && list->dynamicTableLeases.empty();
    const HRESULT close = ScarlettCommandList::Close(list.get());
    GpuWrittenResourceTracker::Instance().ForgetResource(buffer.Get());
    if (!direct || !targeted || !exact || FAILED(close)) {
        std::printf("FAIL: shared compute table direct=%u targeted=%u recorded=%u whole=%u exact=%u close=0x%08lX\n",
            static_cast<UINT>(direct), static_cast<UINT>(targeted), static_cast<UINT>(recorded),
            static_cast<UINT>(whole), static_cast<UINT>(exact), static_cast<unsigned long>(close));
        return kTestRcFail;
    }
    std::puts("PASS: shared compute table preserves the second root's targeted UAV barrier and exact deferred ownership");
    return kTestRcPass;
}

int RunWideTableSlotOwnership()
{
    using namespace d3d12_internal;
    using Microsoft::WRL::ComPtr;
    using Bridge = ScarlettDescriptorBridge;
    constexpr UINT kTailUav = 65536u;
    constexpr UINT kTailSrv = kTailUav + 1u;
    constexpr UINT kSlots = kTailSrv + 1u;
    constexpr UINT kBufferBytes = 256u;
    constexpr UINT kViewBytes = 16u;
    constexpr UINT kTailOffset = 128u;

    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> buffer;
    const auto hp = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto desc = test_fixtures::BufferDesc(kBufferBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (!CreateOracleD3D12Device(device) ||
        FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer)))) {
        return ReturnTestBlocked("wide table ownership needs a D3D12 buffer");
    }

    std::vector<Bridge::CpuMirrorToken> tokens(kSlots);
    const SIZE_T titleBase = reinterpret_cast<SIZE_T>(tokens.data());
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto bridgeOwner = std::make_unique<Bridge>(device.Get());
    auto& bridge = *bridgeOwner;
    bridge.SetCpuCopyMirrorEnabled(true);
    // Keep one full title table and enough space for its immutable lease.
    bridge.SetTranslatedHeapLayout(kSlots * 2u, 0u);
    Bridge::HeapOptions options{};
    options.xboxCpu = {titleBase, inc};
    options.xboxGpu = {titleBase, inc};
    options.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> views;
    if (inc != sizeof(Bridge::CpuMirrorToken) || FAILED(bridge.CreateHeap(heapDesc, options, views)) || !views) {
        return ReturnTestBlocked("wide table descriptor heap setup failed");
    }
    const auto slot = [&](UINT index) { return D3D12_CPU_DESCRIPTOR_HANDLE{titleBase + SIZE_T{index} * inc}; };
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = kViewBytes / sizeof(UINT);
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    if (FAILED(bridge.CreateUnorderedAccessView(buffer.Get(), nullptr, &uav, slot(0u)))) return kTestRcFail;
    // Slot 65,536 refers to the same resource as slot zero, but a different range.
    uav.Buffer.FirstElement = kTailOffset / sizeof(UINT);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer = {uav.Buffer.FirstElement, uav.Buffer.NumElements, 0u, D3D12_BUFFER_SRV_FLAG_RAW};
    if (FAILED(bridge.CreateUnorderedAccessView(buffer.Get(), nullptr, &uav, slot(kTailUav))) ||
        FAILED(bridge.CreateShaderResourceView(buffer.Get(), &srv, slot(kTailSrv)))) return kTestRcFail;

    D3D12_GPU_DESCRIPTOR_HANDLE table{};
    ComPtr<Bridge::DynamicTableLease> lease;
    const HRESULT hr = bridge.ResolveGpuTableForTranslated(titleBase, kSlots, table,
        nullptr, nullptr, nullptr, &lease, true);
    if (FAILED(hr) || !lease || lease->Count() != kSlots) {
        std::printf("FAIL: wide table lease hr=0x%08lX count=%u\n",
            static_cast<unsigned long>(hr), lease ? lease->Count() : 0u);
        return kTestRcFail;
    }
    const auto& summary = lease->ResourceAccessSummary();
    const bool fullSlots = summary && summary->coveredSlotCount == kSlots && summary->uavEntries.size() == 2u &&
        summary->uavEntries[0].relativeSlot == 0u && summary->uavEntries[1].relativeSlot == kTailUav &&
        std::any_of(summary->bufferEntries.begin(), summary->bufferEntries.end(), [](const auto& entry) {
            return entry.relativeSlot == kTailSrv &&
                HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ReadSrv);
        });

    const int listStorage = 0;
    const void* const listKey = &listStorage;
    constexpr UINT64 kIdentity = 31000ull;
    RecordListDeferredLeaseUavWrites(device.Get(), listKey, kIdentity, 1u, lease.Get());
    const UmaSubmittedListKey submitted{listKey, kIdentity};
    PublishTestSubmissionGpuWrites(device.Get(), std::span(&submitted, 1u));
    auto& tracker = GpuWrittenResourceTracker::Instance();
    bool whole = false;
    std::vector<GpuWrittenResourceTracker::ByteRange> writes;
    const bool exact = tracker.GetRangeSnapshot(buffer.Get(), writes, whole) == S_OK && !whole &&
        writes.size() == 2u && writes[0].begin == 0u && writes[0].end == kViewBytes &&
        writes[1].begin == kTailOffset && writes[1].end == kTailOffset + kViewBytes;
    ForgetUmaListRefs(listKey);
    tracker.ForgetResource(buffer.Get());
    if (!fullSlots || !exact) {
        std::printf("FAIL: wide table fullSlots=%u exactDeferred=%u\n",
            static_cast<UINT>(fullSlots), static_cast<UINT>(exact));
        return kTestRcFail;
    }
    std::puts("PASS: wide table retains SRV and UAV slot identities above 65535 and publishes both write ranges");
    return kTestRcPass;
}

// Parameterized concurrent CBV GPU readback (root wrap, table wrap, first-touch).
int RunConcurrentCbvGpuReadback(bool wrap, bool tables = false)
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
        D3D12_HEAP_PROPERTIES hp = test_fixtures::HeapProps(heap);
        D3D12_RESOURCE_DESC desc = test_fixtures::BufferDesc(outputBytes, flags);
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

// Historical ID: Phase 6B (XMem GPU-RO MarkWritten clipping and differential selective compute-UAV readback).
int RunGpuRoClipAndSelectiveUavReadback()
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;

    const HMODULE d3dDll = LoadLibraryW(L"d3d12.dll");
    const auto createDeviceFn = d3dDll
        ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3dDll, "D3D12CreateDevice"))
        : nullptr;
    ComPtr<ID3D12Device> dev;
    if (!createDeviceFn || FAILED(createDeviceFn(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(dev.GetAddressOf())))) {
        return ReturnTestSkip("Phase 6B GPU-RO/UAV readback test (no D3D12 device)");
    }

    // 1. Verify GpuWrittenResourceTracker::MarkWritten clips PAGE_GRAPHICS_EXECUTE_READ
    //    sub-ranges inside a mixed-protection split placeholder buffer while keeping
    //    the PAGE_GRAPHICS_READWRITE suffix marked GPU-written.
    HMODULE xmemMod = AcquirePinnedXMemModuleForTest();
    if (!xmemMod) {
        return ReturnTestSkip("Phase 6B GPU-RO clipping requires xmem.dll");
    }
    using PfnXMemVirtualAlloc = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
    const auto xmemVirtAlloc = reinterpret_cast<PfnXMemVirtualAlloc>(
        GetProcAddress(xmemMod, "XMemVirtualAlloc"));
    if (!xmemVirtAlloc) {
        return ReturnTestBlocked("Phase 6B XMemVirtualAlloc export missing");
    }
    {
        {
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
                            return 1;
                        }
                    }
                }
                VirtualFree(phBase, kSegBytes, MEM_RELEASE | kPreservePlaceholder);
                VirtualFree(phBase + kSegBytes, kSegBytes, MEM_RELEASE | kPreservePlaceholder);
                VirtualFree(phBase, 0u, MEM_RELEASE);
            }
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

// Historical ID: Phase 9A (>4 MiB GPU-written block preservation, readback self-epoch isolation, and zero-write reclaim).
int RunGpuWrittenPreservationAndReadbackSelfEpoch()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        return ReturnTestSkip("PHASE9A-GPU-01 no D3D12 device");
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
    auto submitAndReadWord = [&](UINT64 listId, HRESULT& outPrologueHr, uint32_t& outWord) -> bool {
        return test_fixtures::SubmitUmaPrologueAndReadWord(
            device.Get(), queue.Get(), fence.Get(), fenceEvt, fenceVal, list.Get(), listId,
            rbBuf.Get(), 4u, alloc.Get(), true, outPrologueHr, outWord);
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
    if (!submitAndReadWord(9001ull, phr, got) || phr != S_OK || got != 0xAAAAAAAAu) {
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
    if (!submitAndReadWord(9002ull, phr, got) || got != 0xBEEFCAFEu) {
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
    if (!submitAndReadWord(9003ull, phr, got) || phr != S_FALSE || got != 0xBEEFCAFEu) {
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
    if (!submitAndReadWord(9004ull, phr, got) || phr != S_FALSE || got != 0xBEEFCAFEu ||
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
    if (!submitAndReadWord(9005ull, phr, got) || phr != S_OK || got != 0u ||
        gpuTracker.IsRangeWritten(defBuf.Get(), kGpuBlockOff, 4096ull) ||
        !gpuTracker.IsRangeWritten(defBuf.Get(), kGpuBlockOff + 4096ull, 4096ull)) {
        std::printf("FAIL: PHASE9A-GPU-01 Step 5 CPU zero-write reclaim failed (hr=0x%08lX got=0x%08X)\n",
            static_cast<unsigned long>(phr), got);
        return 1;
    }

    std::puts("PASS: PHASE9A-GPU-01 >4MiB GPU-written block preservation, readback self-epoch isolation, and zero-write reclaim verified");
    return 0;
}

// Historical ID: Phase 27 (deferred GPU write publication, sibling 4 KiB protection, and >4 MiB full-4K reclaim).
int RunDeferredGpuWriteAndLargeRingReclaim()
{
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    if (!createDevice) {
        return ReturnTestSkip("PHASE27 D3D12CreateDevice unavailable");
    }

    ComPtr<ID3D12Device> device;
    if (FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        return ReturnTestSkip("PHASE27 native D3D12 device unavailable");
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    test_fixtures::ScopedHandle evtGuard{fenceEvt};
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
            PublishTestSubmissionGpuWrites(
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

// Historical ID: Phase 29 (UmaRootBufferPool GPU-written eviction protection and WriteWatch readback self-drain).
int RunRootPoolGpuEvictionAndWriteWatchReadback()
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
        return ReturnTestSkip("PHASE29 no D3D12 device");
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

// Historical ID: Phase 30 Parts D (R15) and N9a (R28 P0-1).
// Unbounded raw UAV width clamping (<64 MiB dedicated vs >=64 MiB shared pool)
// and multi-4K-page MEM_PRIVATE decommitted-tail selective UAV readback guard.
int RunUavWidthClampAndDecommitGuard()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;

    DirectQueueFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("UAV clamp/decommit fixture device/queue init failed");
    }

    // Part D (R15 UAV width clamping): Unbounded raw UAV descriptors (NumElements = 0x3FFFFFFF)
    // MUST clamp to nativeResourceWidth so < 64 MiB dedicated UAV buffers publish GPU-written
    // ranges cleanly, while >= 64 MiB shared pools are NOT blindly marked whole-buffer GPU-written.
    {
        constexpr UINT64 kSmallUavBytes = 5ull * 1024ull * 1024ull;
        constexpr UINT64 kLargePoolBytes = 64ull * 1024ull * 1024ull;
        ComPtr<ID3D12Resource> smallUav, largePool;
        if (!fx.CreateBuffer(kSmallUavBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, smallUav) ||
            !fx.CreateBuffer(kLargePoolBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, largePool)) {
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
        ForgetUmaListRefs(dummyListKey);
        ForgetUmaRefreshedBuffer(smallUav.Get());
        ForgetUmaRefreshedBuffer(largePool.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(smallUav.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(largePool.Get());

        D3D12_UNORDERED_ACCESS_VIEW_DESC unboundedRaw{};
        unboundedRaw.Format = DXGI_FORMAT_R32_TYPELESS;
        unboundedRaw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        unboundedRaw.Buffer.FirstElement = 0ull;
        unboundedRaw.Buffer.NumElements = 0x3FFFFFFFu;
        unboundedRaw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;

        RecordListDeferredGpuUavWrite(fx.device.Get(), dummyListKey, 30009ull, 1ull, smallUav.Get(), &unboundedRaw);
        RecordListDeferredGpuUavWrite(fx.device.Get(), dummyListKey, 30009ull, 1ull, largePool.Get(), &unboundedRaw);
        const UmaSubmittedListKey keyD{dummyListKey, 30009ull};
        PublishTestSubmissionGpuWrites(fx.device.Get(), std::span(&keyD, 1u));

        const bool smallMarked = GpuWrittenResourceTracker::Instance().IsRangeWritten(smallUav.Get(), 0ull, kSmallUavBytes);
        const bool largeMarked = GpuWrittenResourceTracker::Instance().IsRangeWritten(largePool.Get(), 0ull, kLargePoolBytes);
        if (!smallMarked || largeMarked) {
            std::printf("FAIL: PHASE30 Part D UAV width clamp mismatch (smallMarked=%u largeMarked=%u)\n",
                smallMarked ? 1u : 0u, largeMarked ? 1u : 0u);
            return 1;
        }
    }

    {
            // Part N9 (R28 P0-1):
            // 1) Multi-4K-page MEM_PRIVATE decommitted-tail guard: PrepareSelectiveComputeUavReadbacks
            //    must NOT falsely confirm writability or stale-cache MEM_PRIVATE across VirtualFree(MEM_DECOMMIT)
            //    into capFail; decommitted tail rejects cleanly with deltaCapFail == 0 and resumes after re-commit.
            // 2) FlushDeferredTexturesForBake drains Tier 1 (<= 2 MiB) & Tier 2 (<= 6 MiB) ped/UI 2D textures
            //    even when LiveSrvTextureBytes() is at 1,795 MiB, while still keeping > 6 MiB pending.
            constexpr SIZE_T kN9Bytes = 128u * 1024u;
            void* n9Mem = VirtualAlloc(nullptr, kN9Bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            struct N9MemGuard {
                void* p;
                ~N9MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); }
            } n9MemGuard{n9Mem};
            if (!n9Mem) return 2;

            const D3D12_HEAP_PROPERTIES n9Hp{
                D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            const D3D12_RESOURCE_DESC n9Bd{
                D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kN9Bytes, 1u, 1u, 1u,
                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
            ComPtr<ID3D12Resource> n9Native;
            ComPtr<ID3D12Resource> n9Title;
            ComPtr<ID3D12CommandAllocator> n9Alloc1, n9Alloc2, n9Alloc3;
            ComPtr<ID3D12GraphicsCommandList> n9Cl1, n9Cl2, n9Cl3;
            auto n9Reg = pc_compat::ScarlettResourceAddressRegistry::Create();
            if (!n9Reg) return 2;
            const UINT64 n9Va = reinterpret_cast<UINT64>(n9Mem);
            if (FAILED(fx.device->CreateCommittedResource(&n9Hp, D3D12_HEAP_FLAG_NONE, &n9Bd,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&n9Native))) ||
                FAILED(ScarlettResource::Wrap(n9Native.Get(), n9Va, kN9Bytes, true,
                    IID_PPV_ARGS(&n9Title), n9Reg, &n9Bd, {}, 0ull)) ||
                FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&n9Alloc1))) ||
                FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, n9Alloc1.Get(), nullptr, IID_PPV_ARGS(&n9Cl1))) ||
                FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&n9Alloc2))) ||
                FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, n9Alloc2.Get(), nullptr, IID_PPV_ARGS(&n9Cl2))) ||
                FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&n9Alloc3))) ||
                FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, n9Alloc3.Get(), nullptr, IID_PPV_ARGS(&n9Cl3)))) {
                return 2;
            }
            ScopedUmaResourceHygiene n9Hygiene({n9Native.Get()});
            const auto readCapFailCount = []() noexcept -> UINT64 {
                char buf[pc_compat::d3d12_internal::kSelectiveUavReadbackProfileTextCapacity]{};
                const int n = pc_compat::d3d12_internal::FormatSelectiveUavReadbackProfile(buf, sizeof(buf), 1.0);
                if (n <= 0 || static_cast<size_t>(n) >= sizeof(buf)) {
                    return UINT64_MAX;
                }
                const char* p = std::strstr(buf, "capFail=");
                if (!p) return UINT64_MAX;
                p += 8u;
                UINT64 val = 0ull;
                while (*p >= '0' && *p <= '9') {
                    val = val * 10ull + static_cast<UINT64>(*p - '0');
                    ++p;
                }
                return val;
            };
            const auto makeN9List = [&](ComPtr<ID3D12GraphicsCommandList> cl, ID3D12CommandAllocator* alloc) {
                std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> l(
                    new ScarlettCommandList(std::move(cl), alloc, false, nullptr),
                    &ScarlettCommandList::Release);
                l->resourceRegistry = n9Reg;
                l->cachedDesktopDevice = fx.device;
                return l;
            };
            const UINT64 capFailBefore = readCapFailCount();
            const pc_compat::d3d12_internal::ComputeBufferAliasWriter n9Writer{n9Native.Get(), 0ull, kN9Bytes};
            ID3D12Resource* const n9ResArr[1]{n9Native.Get()};
            auto n9L1 = makeN9List(n9Cl1, n9Alloc1.Get());
            pc_compat::d3d12_internal::PrepareSelectiveComputeUavReadbacks(
                n9L1.get(), {&n9Writer, 1u}, n9ResArr, 0x1122334455667788ull);
            const auto* n9S1 = cmdlist_core_detail::FindSideState(n9L1.get());
            const size_t q1 = n9S1 ? n9S1->placedBufferReadbacks.size() : 0u;
            static_cast<void>(ScarlettCommandList::Close(n9L1.get()));
            // Decommit upper 64 KiB page while lower 64 KiB page stays MEM_COMMIT.
            if (!VirtualFree(static_cast<uint8_t*>(n9Mem) + 65536u, 65536u, MEM_DECOMMIT)) {
                return 2;
            }
            auto n9L2 = makeN9List(n9Cl2, n9Alloc2.Get());
            pc_compat::d3d12_internal::PrepareSelectiveComputeUavReadbacks(
                n9L2.get(), {&n9Writer, 1u}, n9ResArr, 0x1122334455667788ull);
            const auto* n9S2 = cmdlist_core_detail::FindSideState(n9L2.get());
            const size_t q2 = n9S2 ? n9S2->placedBufferReadbacks.size() : 0u;
            static_cast<void>(ScarlettCommandList::Close(n9L2.get()));
            const UINT64 capFailAfterDecommit = readCapFailCount();
            // Re-commit upper 64 KiB page and verify readback resumes cleanly with 0 capFail.
            if (!VirtualAlloc(static_cast<uint8_t*>(n9Mem) + 65536u, 65536u, MEM_COMMIT, PAGE_READWRITE)) {
                return 2;
            }
            auto n9L3 = makeN9List(n9Cl3, n9Alloc3.Get());
            pc_compat::d3d12_internal::PrepareSelectiveComputeUavReadbacks(
                n9L3.get(), {&n9Writer, 1u}, n9ResArr, 0x1122334455667788ull);
            const auto* n9S3 = cmdlist_core_detail::FindSideState(n9L3.get());
            const size_t q3 = n9S3 ? n9S3->placedBufferReadbacks.size() : 0u;
            static_cast<void>(ScarlettCommandList::Close(n9L3.get()));
            const UINT64 capFailAfterRecommit = readCapFailCount();
            if (capFailBefore == UINT64_MAX || capFailAfterDecommit != capFailBefore ||
                capFailAfterRecommit != capFailBefore || q1 != 1u || q2 != 0u || q3 != 1u) {
                std::printf("FAIL: PHASE30 Part N9a MEM_PRIVATE decommit capFail guard failed "
                    "(q=%zu,%zu,%zu capFail=%llu->%llu->%llu)\n",
                    q1, q2, q3,
                    static_cast<unsigned long long>(capFailBefore),
                    static_cast<unsigned long long>(capFailAfterDecommit),
                    static_cast<unsigned long long>(capFailAfterRecommit));
                return 1;
            }
    }

    std::puts("PASS: unbounded raw UAV width clamping and MEM_PRIVATE decommit capFail guard verified");
    return kTestRcPass;
}

} // namespace

void RegisterGpuOwnershipAndReadbackCases(std::vector<pc_compat::test_runner::CaseSpec>& cases)
{
    using pc_compat::test_runner::kDepGpu;

    cases.push_back(MakeCaseSpec(
        "h13-native-page-directory-owner", "memory", "pagedir,retirement", kDepGpu, false, false, false,
        "Small native directory adopts its original budget through final COM release",
        &RunPageDirectoryNativeOwner));
    cases.push_back(MakeCaseSpec(
        "h14-page-directory-primary-selection", "memory", "pagedir,diagnostics", pc_compat::test_runner::kDepCpu,
        false, false, false, "Retiring an older directory leaves a newer diagnostic primary intact",
        &RunPageDirectoryPrimarySelection));
    cases.push_back(MakeCaseSpec(
        "h04b-page-directory-recycler-charge", "memory", "h04b,staging", kDepGpu, true, true, false,
        "PageDir recycler charges pooled and uncached native buffers exactly once",
        &RunPageDirectoryRecyclerCharge));
    cases.push_back(MakeCaseSpec(
        "h04b-one-shot-uma-staging-charge", "memory", "h04b,staging", kDepGpu, true, true, false,
        "Large placed-footprint CPU staging charges native bytes until the final COM release",
        &RunOneShotUmaStagingCharge));
    cases.push_back(MakeCaseSpec(
        "h04b-native-readback-charge", "memory", "h04b,staging", kDepGpu, true, true, false,
        "Pooled and standalone native READBACK hold separate charges through final COM release",
        &RunNativeReadbackStagingCharge));
    cases.push_back(MakeCaseSpec(
        "post-dispatch-uav-barriers", "memory", "gpu-ownership,uav", kDepGpu, true, true, false,
        "Post-dispatch UAV barriers GPU oracle",
        []() { return RunPostDispatchUavBarriers(); }));
    cases.push_back(MakeCaseSpec(
        "shared-compute-table-access", "memory", "gpu-ownership,uav", kDepGpu, true, true, false,
        "Shared compute table preserves separately classified access preparation",
        &RunSharedComputeTableAccess));
    cases.push_back(MakeCaseSpec(
        "wide-table-slot-ownership", "memory", "gpu-ownership,uav", kDepGpu, true, true, false,
        "Wide descriptor leases preserve slot identity through GPU ownership publication",
        &RunWideTableSlotOwnership));
    cases.push_back(MakeCaseSpec(
        "cbv-wrap-root-readback", "memory", "readback,cbv", kDepGpu, true, true, false,
        "Concurrent CBV wrap root GPU readback",
        []() { return RunConcurrentCbvGpuReadback(true, false); }));
    cases.push_back(MakeCaseSpec(
        "cbv-wrap-tables-readback", "memory", "readback,cbv", kDepGpu, true, true, false,
        "Concurrent CBV wrap tables GPU readback",
        []() { return RunConcurrentCbvGpuReadback(true, true); }));
    cases.push_back(MakeCaseSpec(
        "cbv-first-touch-readback", "memory", "readback,cbv", kDepGpu, false, false, true,
        "Concurrent CBV first-touch GPU oracle subset",
        []() { return RunConcurrentCbvGpuReadback(false, false); }));
    cases.push_back(MakeCaseSpec(
        "gpu-ro-clip-and-selective-uav-readback", "memory", "gpu-ownership,readback", kGpuXmemDeps, true, true, false,
        "XMem GPU-RO MarkWritten clipping and differential selective compute-UAV readback",
        []() { return RunGpuRoClipAndSelectiveUavReadback(); }));
    cases.push_back(MakeCaseSpec(
        "gpu-written-preservation-and-readback-self-epoch", "memory", "gpu-ownership,readback", kDepGpu, true, true, false,
        "Large >4 MiB GPU-written block preservation and readback self-epoch isolation",
        []() { return RunGpuWrittenPreservationAndReadbackSelfEpoch(); }));
    cases.push_back(MakeCaseSpec(
        "gpu-deferred-write-and-large-ring-reclaim", "memory", "gpu-ownership,uma", kDepGpu, true, true, false,
        "Deferred GPU write publication, sibling 4 KiB protection, and >4 MiB full-4K reclaim",
        []() { return RunDeferredGpuWriteAndLargeRingReclaim(); }));
    cases.push_back(MakeCaseSpec(
        "gpu-root-pool-eviction-and-ww-readback", "memory", "gpu-ownership,readback,root", kDepGpu, true, true, false,
        "UmaRootBufferPool GPU-written eviction protection and WriteWatch readback self-drain",
        []() { return RunRootPoolGpuEvictionAndWriteWatchReadback(); }));
    cases.push_back(MakeCaseSpec(
        "uav-width-clamp-and-decommit-guard", "memory", "gpu-ownership,readback,uav", kDepGpu, true, true, false,
        "Unbounded raw UAV width clamping and MEM_PRIVATE decommitted-tail zero-capFail guard",
        []() { return RunUavWidthClampAndDecommitGuard(); }));
}

} // namespace pc_compat::uma_coherency_test
