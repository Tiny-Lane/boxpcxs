#include "uma_coherency_common.h"
#include "../fixtures/buffer_readback_fixture.h"
#include "../fixtures/guard_clock_fixture.h"

// Behavioral coverage: projected UMA buffer refresh, projected buffer copies,
// projected compute readbacks (standard XMem, leased, retired page, protected
// neighbor), projected buffer/pointer view publication, and 0x2040_2000 alias
// pool WritableBufferFamily GPU-owned UMA/readback skip + tile-aware deferred
// overlap coherency (formerly Step 2D).

namespace pc_compat::uma_coherency_test {
namespace {

int RunProjectedUmaMixedOwnershipNominal()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::test_fixtures;
    constexpr UINT64 pageBytes = 4096ull;
    constexpr UINT64 nativeBase = pageBytes;
    constexpr UINT64 wordBytes = sizeof(UINT32);
    constexpr UINT64 sibling = nativeBase + 2ull * wordBytes;
    using Words = std::array<UINT32, 3>;
    constexpr Words original{0x10203040u, 0x11223344u, 0x01020304u};
    constexpr Words gpuSeed{0xA1B2C3D4u, original[1], 0xB1C2D3E4u};
    constexpr Words refreshed{0x56677889u, 0x20304050u, gpuSeed[2]};
    const auto fail = [](const char* step) {
        std::printf("FAIL: R66 projected UMA %s\n", step);
        return kTestRcFail;
    };

    DirectQueueFixture gpu;
    if (!gpu.Init()) return ReturnTestBlocked("native D3D12 direct queue unavailable");
    ScopedVirtualMem title;
    if (!title.Allocate(pageBytes)) return fail("WB allocation");
    const auto titleVa = reinterpret_cast<UINT64>(title.ptr);
    auto* cpuWords = static_cast<UINT32*>(title.ptr);
    // The default refresh may arm RO protection. Never write through a guard.
    const auto titleIsWritable = [&]() noexcept {
        MEMORY_BASIC_INFORMATION region{};
        return VirtualQuery(title.ptr, &region, sizeof(region)) == sizeof(region) &&
               region.AllocationBase == title.ptr && region.BaseAddress == title.ptr &&
               region.RegionSize >= pageBytes && region.State == MEM_COMMIT &&
               region.Type == MEM_PRIVATE && region.Protect == PAGE_READWRITE;
    };
    if (!titleIsWritable()) return ReturnTestBlocked("owned WB page is not writable for baseline");
    std::memcpy(cpuWords, original.data(), sizeof(original));

    ComPtr<ID3D12Resource> native, upload, readback;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (!gpu.CreateBuffer(pageBytes + nativeBase, D3D12_HEAP_TYPE_DEFAULT,
                          D3D12_RESOURCE_STATE_COMMON, native) ||
        FAILED(CreateSeededUploadBuffer(gpu.device.Get(), gpuSeed.data(), sizeof(gpuSeed), upload)) ||
        !gpu.CreateBuffer(sizeof(refreshed), D3D12_HEAP_TYPE_READBACK,
                          D3D12_RESOURCE_STATE_COPY_DEST, readback) ||
        FAILED(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&allocator))) ||
        FAILED(gpu.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
        return fail("buffer and command-list creation");
    }
    ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
    auto registry = ScarlettResourceAddressRegistry::Create();
    if (!registry) return fail("address registry creation");
    auto view = registry->RegisterProjectedBuffer(titleVa, pageBytes, native.Get(), nativeBase);
    ScarlettResourceAddressRegistry::SpanMetadata meta{};
    if (!view.Valid() || !registry->TryPeekBufferMetadataAtAddress(native.Get(), titleVa, meta, view.Token()) ||
        !meta.isProjectedBuffer || meta.backingBytes != pageBytes || meta.nativeBaseOffset != nativeBase) {
        return fail("live projected binding");
    }

    std::vector<ComPtr<ID3D12Resource>> transfers;
    UmaBufferRefreshContext refresh{};
    refresh.device = gpu.device.Get();
    refresh.cmdList = list.Get();
    refresh.transferResources = &transfers;
    refresh.resourceRegistry = registry.get();
    ScarlettCommandSubmission submission(gpu.queue.Get());
    const auto transition = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        const auto barrier = TransitionBarrier(native.Get(), before, after);
        list->ResourceBarrier(1u, &barrier);
    };
    const auto readAfterSubmit = [&](const Words& expected) {
        RecordCopyCommonBufferToReadback(list.Get(), readback.Get(), 0u, native.Get(), nativeBase, sizeof(Words));
        std::vector<IUnknown*> keep{allocator.Get(), list.Get(), native.Get(), upload.Get(), readback.Get()};
        for (const auto& resource : transfers) keep.push_back(resource.Get());
        ID3D12CommandList* batch[]{list.Get()};
        UINT64 value = 0ull;
        if (FAILED(list->Close()) || submission.Execute(1u, batch, &value, keep) != S_OK ||
            value == 0ull ||
            WaitForFenceProgress(submission.ReferenceCompletionFence().Get(), value, 5000u, gpu.device.Get()) != S_OK) {
            return false;
        }
        transfers.clear();
        Words actual{};
        if (FAILED(ReadbackBufferBytes(readback.Get(), 0ull, actual.data(), sizeof(actual)))) return false;
        if (actual != expected) {
            std::printf("R66 readback=%08X,%08X,%08X expected=%08X,%08X,%08X\n",
                        actual[0], actual[1], actual[2], expected[0], expected[1], expected[2]);
        }
        return actual == expected;
    };
    const auto refreshPage = [&]() {
        const auto result = RefreshRegisteredUmaBufferAtVa(refresh, native.Get(), titleVa, pageBytes, view.Token());
        return result.status == UmaBufferRefreshStatus::SyncedDefaultHeap && result.recordedGpuCopy;
    };

    // Land the baseline first, then write two separated words on the same GPU queue.
    if (!refreshPage()) return fail("initial projected upload");
    transition(D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(native.Get(), nativeBase, upload.Get(), 0u, wordBytes);
    list->CopyBufferRegion(native.Get(), sibling, upload.Get(), 2ull * wordBytes, wordBytes);
    transition(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    if (!readAfterSubmit(gpuSeed) || FAILED(allocator->Reset()) ||
        FAILED(list->Reset(allocator.Get(), nullptr))) return fail("GPU seed or list reset");

    auto& tracker = GpuWrittenResourceTracker::Instance();
    tracker.MarkWritten(native.Get(), nativeBase, nativeBase + wordBytes);
    tracker.MarkWritten(native.Get(), sibling, sibling + wordBytes);
    if (!tracker.IsRangeWritten(native.Get(), nativeBase, wordBytes) ||
        tracker.IsRangeWritten(native.Get(), nativeBase + wordBytes, wordBytes) ||
        !tracker.IsRangeWritten(native.Get(), sibling, wordBytes)) return fail("initial partial range ownership");

    if (!titleIsWritable()) return ReturnTestBlocked("owned WB page is not writable after baseline");
    cpuWords[0] = refreshed[0];
    cpuWords[1] = refreshed[1]; // Ordinary CPU-owned gap between the two GPU-written words.
    if (!refreshPage() || !readAfterSubmit(refreshed)) return fail("mixed-ownership projected refresh");
    if (tracker.IsRangeWritten(native.Get(), nativeBase, wordBytes) ||
        !tracker.IsRangeWritten(native.Get(), sibling, wordBytes)) return fail("selective ownership reclaim");
    const LUID adapter = gpu.device->GetAdapterLuid();
    std::printf("PASS: R66 projected WB refresh reclaimed one GPU word and preserved its sibling; adapter_luid=%08lX:%08lX\n",
                static_cast<unsigned long>(adapter.HighPart), static_cast<unsigned long>(adapter.LowPart));
    return kTestRcPass;
}

// Projected UMA buffer refresh oracle.
int RunProjectedUmaRefresh()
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
    (void)RefreshTranslatedTableUmaBuffers(refresh, &bridge, tableTitle, 3u);
    (void)RefreshTranslatedTableUmaBuffers(refresh, &bridge, tableTitle, 3u);

    // A shorter table has a different table digest while reusing A and B's
    // individual inspection entries. Its deferred references replace the first scan.
    refresh.listGeneration = 3u;
    (void)RefreshTranslatedTableUmaBuffers(refresh, &bridge, tableTitle, 2u);
    list->CopyBufferRegion(readback.Get(), 0u, parent.Get(), 0u, totalBytes);
    if (FAILED(list->Close())) return 2;
    const UmaSubmittedListKey tableKey{list.Get(), refresh.listIdentity};
    UmaBufferPrologueUpload tableUpload{};
    if (!check(SUCCEEDED(PrepareTestUmaPrologueForLists(
                   device.Get(), qd.Type, std::span(&tableKey, 1u), tableUpload)) &&
               tableUpload.copyCount >= 2u, "record both SRV table uploads") ||
        !submit(&tableUpload) || !check(readWords(a[0], b[0]), "SRV table GPU readback")) return 1;
    std::puts("PASS: PHASE26 projected SRV table refresh preserves both native upload windows");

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
    const UINT64 staleBindlessToken = replacement.Token();
    if (!check(heap->DirectVisibleCount() > 4u &&
               publishDecoded(1u, titleA, nativeA, viewA.Token()) &&
               publishDecoded(2u, titleB, nativeB, viewB.Token()) &&
               publishDecoded(kStart + 3u, titleA, nativeA, aliasA.Token()) &&
               publishDecoded(4u, titleRetired, 0ull, staleBindlessToken),
               "publish direct and staged projected SRVs")) return 1;
    bridge.CopyDescriptorsSimple(1u, directHandle(3u), directHandle(kStart + 3u),
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    // Leave one authored descriptor using a retired token. A stable negative
    // lookup must not make valid ranges repeat their structural collection.
    static_cast<void>(replacement.Reset());
    {
        std::vector<Bridge::DirectBufferSrvEntry> views;
        if (!check(bridge.CollectDirectBufferSrvViews(heap->NativeVisibleHeap(), views) == S_OK &&
                   std::any_of(views.begin(), views.end(), [&](const auto& entry) {
                       return entry.projection.token == staleBindlessToken;
                   }), "retain stale descriptor for negative projection proof")) return 1;
    }

    constexpr UINT64 frame = 26023u;
    const auto verifyBindless = [&](UINT64 frameKey, UINT32 wantA, UINT32 wantB, const char* message) {
        (void)RefreshBindlessHeapUmaBuffers(refresh, &bridge, heap->NativeVisibleHeap(), frameKey);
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
    {
        ComPtr<ID3D12CommandAllocator> abandonedAllocator;
        ComPtr<ID3D12GraphicsCommandList> abandonedList;
        if (FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&abandonedAllocator))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, abandonedAllocator.Get(), nullptr,
                IID_PPV_ARGS(&abandonedList)))) return 2;
        const auto forget = test_fixtures::MakeScopeExit([&] { ForgetUmaListRefs(abandonedList.Get()); });
        UmaBufferRefreshContext abandoned = refresh;
        abandoned.cmdList = abandonedList.Get();
        abandoned.listKey = abandonedList.Get();
        abandoned.listIdentity = 26027u;
        const UINT64 scansBefore = SnapshotUmaBufferRefreshStats().bindlessHeapScans;
        std::jthread firstRecorder([&] {
            (void)RefreshBindlessHeapUmaBuffers(abandoned, &bridge, heap->NativeVisibleHeap(), frame);
        });
        firstRecorder.join();
        if (FAILED(abandonedList->Close())) return 2;
        // Heap discovery changes without replacing the recording's heap.
        // Its immutable range plan stays valid across threads and this change.
        std::unique_ptr<Bridge::Heap> unrelated;
        if (FAILED(bridge.CreateHeap(heapDesc, Bridge::HeapOptions{}, unrelated))) return 2;
        unrelated.reset();
        // Only B submits. Sharing A's structural proof must still observe B's
        // independent dependencies and the current CPU bytes.
        b[0] = 0xB26B0013u;
        if (!verifyBindless(frame, a[0], b[0], "bindless consumer submits ahead of first recorder") ||
            !check(SnapshotUmaBufferRefreshStats().bindlessHeapScans == scansBefore + 1u,
                   "cross-thread recordings reuse one collection despite unrelated heap churn") ||
            !reset()) return 1;
    }

    // Replace nothing but the registration token, keeping the same view
    // address, native resource, and native descriptor within the same frame.
    const auto epoch = bridge.BindlessDirectBufferEpoch(heap->NativeVisibleHeap());
    if (!check(publishDecoded(1u, titleA, nativeA, aliasA.Token()) &&
               bridge.BindlessDirectBufferEpoch(heap->NativeVisibleHeap()) != epoch,
               "same-native projected token change marks the direct slot dirty")) return 1;
    a[0] = 0xA26A0005u;
    b[0] = 0xB26B0004u;
    const UINT32 lastB = b[0];
    refresh.listIdentity = 26025u;
    refresh.listGeneration = 5u;
    if (!verifyBindless(frame, a[0], lastB, "same-frame bindless upload uses current ranges and token") || !reset()) return 1;

    // A descriptor can remain unchanged while the title edits its source bytes.
    // The new-frame sweep must still check such buffers for UMA refresh work.
    a[0] = 0xA26A0006u;
    b[0] = lastB;
    refresh.listIdentity = 26026u;
    refresh.listGeneration = 6u;
    if (!verifyBindless(frame + 1ull, a[0], lastB, "new frame refreshes bytes behind unchanged descriptors")) return 1;
    std::puts("PASS: PHASE26 direct-bindless projected SRVs refresh on frame and token changes");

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

// Parameterized projected compute readback (standard XMem, leased, retired page, protected neighbor).
int RunProjectedComputeReadback(bool leased = false, bool retireOldPage = false,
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
    HMODULE xmem = AcquirePinnedXMemModuleForTest();
    if (!xmem) {
        return ReturnTestBlocked("projected compute readback requires the XMem build");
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

// Projected buffer copies oracle.
int RunProjectedBufferCopies()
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

// Parameterized projected buffer and pointer view publication oracle.
int RunProjectedBufferViewPublication(bool pointerViews = false)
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
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
            "PROJECTED-VIEW mirrored overflow heap setup (inc=%u expect=%zu direct=%u)",
            increment, sizeof(Bridge::CpuMirrorToken), heap ? heap->DirectVisibleCount() : 0u);
        return ReturnTestBlocked(msg);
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
            if (!foreignProxy || !localProxy) return 2;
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

        // The authored ranges fit the native parent but overrun the guest
        // window. Record them before materialization to test the lazy paths.
        constexpr UINT badSrvSlot = 9u, badUavSlot = 10u;
        ComPtr<ID3D12Resource> lazyInvalid;
        auto badSrv = srv;
        badSrv.Format = DXGI_FORMAT_R32_UINT;
        badSrv.Buffer = {0ull, 5u, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
        auto badUav = uav;
        badUav.Format = DXGI_FORMAT_R32_UINT;
        badUav.Buffer = {0ull, 5u, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
        if (!makeLazy(shortTitle + 1024u, deferredAlias, lazyInvalid) ||
            FAILED(bridge.CreateShaderResourceView(lazyInvalid.Get(), &badSrv, cpuSlot(badSrvSlot))) ||
            FAILED(bridge.CreateUnorderedAccessView(lazyInvalid.Get(), nullptr, &badUav, cpuSlot(badUavSlot)))) return 2;
        const auto badSrvToken = tokens[kTableSlot + badSrvSlot];
        const auto badUavToken = tokens[kTableSlot + badUavSlot];
        if ((badSrvToken.kindAndGen & 0xFu) != Bridge::kCpuMirrorKindLazySrv ||
            (badUavToken.kindAndGen & 0xFu) != Bridge::kCpuMirrorKindLazyUav ||
            ScarlettResource::TryFromResource(lazyInvalid.Get())->IsMaterialized() ||
            ScarlettResource::Unwrap(lazyInvalid.Get()) != backing.Get()) return 1;

        ComPtr<ID3D12Resource> inspected = backing;
        D3D12_SHADER_RESOURCE_VIEW_DESC failedSrv = badSrv;
        UINT64 sourceVa = shortTitle;
        bridge.InspectCpuMirrorSrv(badSrvToken, failedSrv, inspected, &sourceVa);
        const bool rejectedSrv = !inspected && sourceVa == 0ull &&
            failedSrv.ViewDimension == D3D12_SRV_DIMENSION_UNKNOWN;
        inspected = backing;
        D3D12_UNORDERED_ACCESS_VIEW_DESC failedUav = badUav;
        const bool rejectedUav = bridge.InspectCpuMirrorUav(badUavToken, failedUav, inspected) ==
            Bridge::UavMirrorInspection::Unresolved && !inspected && failedUav.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN;
        Bridge::VerifiedMirrorViewFacts facts{};
        UINT64 token = 0ull, span = 0ull;
        if (!rejectedSrv || !rejectedUav ||
            bridge.InspectCpuMirrorViewFacts(badSrvToken, facts) ||
            bridge.InspectCpuMirrorViewFacts(badUavToken, facts) ||
            bridge.TryInspectCpuMirrorBufferProjection(badSrvToken, sourceVa, token, span) ||
            bridge.TryInspectCpuMirrorBufferProjection(badUavToken, sourceVa, token, span)) {
            std::puts("FAIL: malformed lazy projection exposed its native parent");
            return 1;
        }

        ComPtr<Bridge::DynamicTableLease> failedLease;
        D3D12_GPU_DESCRIPTOR_HANDLE failedGpu{};
        if (FAILED(bridge.ResolveGpuTableForTranslated(tableTitle + UINT64{badSrvSlot} * increment, 2u,
                failedGpu, nullptr, nullptr, nullptr, &failedLease, true)) ||
            !failedLease || !failedLease->HasUnresolvedSlot() || !failedLease->PublishedUavBindings().empty()) {
            std::puts("FAIL: malformed lazy projection published a usable shader table view");
            return 1;
        }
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
    std::array<UINT64, kViewCount> inspectedToken{};
    const std::array<UINT64, kViewCount> expectedSpan{8ull, kLogicalBytes, pointerViews ? 12u : kLogicalBytes, 8ull, kLogicalBytes};
    for (UINT slot = 0u; slot < kViewCount; ++slot) {
        Bridge::CpuMirrorToken realToken = tokens[kTableSlot + slot];
        UINT64 titleVa = 0ull, projectionToken = 0ull, spanBytes = 0ull;
        if ((!pointerViews && !bridge.ResolvePendingRawTokenForExternal(tokens[kTableSlot + slot], realToken)) ||
            !bridge.TryInspectCpuMirrorBufferProjection(realToken, titleVa, projectionToken, spanBytes) ||
            titleVa != expectedVa[slot] || spanBytes != expectedSpan[slot]) {
            std::puts("FAIL: PROJECTED-VIEW mirrored view lost logical address or size");
            return 1;
        }
        inspectedToken[slot] = projectionToken;
    }
    if (inspectedToken[0] != inspectedToken[1] || inspectedToken[3] != inspectedToken[4] ||
        inspectedToken[2] == inspectedToken[0]) {
        std::puts("FAIL: PROJECTED-VIEW mirrored views lost projection token identity");
        return 1;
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
        shadow.projection.titleVa != dstTitle + 4u || shadow.projection.token != inspectedToken[4]) {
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

// Historical ID: Step 2D (0x2040_2000 WBF GPU-owned UMA/readback skip, projected multi-record tracking, tile-aware deferred overlap).
int RunAliasPoolWbfSkipAndProjectedCoherency()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::uma_refresh_detail;
    using Microsoft::WRL::ComPtr;

    HMODULE xmem = AcquirePinnedXMemModuleForTest();
    if (!xmem) {
        return ReturnTestBlocked("Step 2D test requires the XMem build");
    }
    using AllocPhysFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using FreePhysFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    using MapPhysFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    const auto allocPhys = std::bit_cast<AllocPhysFn>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"));
    const auto freePhys = std::bit_cast<FreePhysFn>(GetProcAddress(xmem, "XMemFreePhysicalPages"));
    const auto mapPhys = std::bit_cast<MapPhysFn>(GetProcAddress(xmem, "XMemMapPhysicalPages"));
    const auto reserveXmem = std::bit_cast<XMemVirtualAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    if (!allocPhys || !freePhys || !mapPhys || !reserveXmem) {
        return ReturnTestBlocked("Step 2D XMem exports unavailable");
    }

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) {
        return ReturnTestBlocked("Step 2D D3D12 device unavailable");
    }

    constexpr UINT64 kPageBytes = 65536ull;
    constexpr ULONG_PTR kAliasPoolPages = 33u; // 2 MiB + 64 KiB
    constexpr UINT64 kAliasPoolBytes = kAliasPoolPages * kPageBytes;
    constexpr UINT64 kAliasBufBytes = 2ull * 1024ull * 1024ull; // 2 MiB (> kMaxCoherentReadbackBytes)
    constexpr ULONG_PTR kControlPages = 2u; // 128 KiB
    constexpr UINT64 kControlBytes = kControlPages * kPageBytes;

    struct XMemFixture {
        FreePhysFn freePhys = nullptr;
        MapPhysFn mapPhys = nullptr;
        std::vector<ULONG_PTR> apPfns;
        std::vector<ULONG_PTR> ctrlPfns;
        void* aliasPoolVa = nullptr;
        void* controlVa = nullptr;
        void* wwMem = nullptr;
        void* tileMem = nullptr;
        ~XMemFixture()
        {
            if (aliasPoolVa) {
                if (mapPhys) mapPhys(aliasPoolVa, kAliasPoolPages, nullptr);
                VirtualFree(aliasPoolVa, 0u, MEM_RELEASE);
            }
            if (controlVa) {
                if (mapPhys) mapPhys(controlVa, kControlPages, nullptr);
                VirtualFree(controlVa, 0u, MEM_RELEASE);
            }
            if (!apPfns.empty() && freePhys) {
                freePhys(static_cast<ULONG_PTR>(apPfns.size()), apPfns.data());
            }
            if (!ctrlPfns.empty() && freePhys) {
                freePhys(static_cast<ULONG_PTR>(ctrlPfns.size()), ctrlPfns.data());
            }
            if (wwMem) VirtualFree(wwMem, 0u, MEM_RELEASE);
            if (tileMem) VirtualFree(tileMem, 0u, MEM_RELEASE);
        }
    } mem{freePhys, mapPhys};

    mem.apPfns.assign(kAliasPoolPages, 0u);
    ULONG_PTR apAllocated = kAliasPoolPages;
    if (!allocPhys(kXMemFlagGpuOptimalBandwidthRequired, &apAllocated, mem.apPfns.data()) ||
        apAllocated != kAliasPoolPages) {
        mem.apPfns.resize(apAllocated);
        return ReturnTestBlocked("Step 2D could not allocate 33 alias-pool physical pages");
    }
    mem.aliasPoolVa = reserveXmem(
        nullptr, static_cast<SIZE_T>(kAliasPoolBytes),
        kXMemAliasPoolAllocType, kXMemAliasPoolFlags, kXMemAliasPoolProtect);
    if (!mem.aliasPoolVa || !mapPhys(mem.aliasPoolVa, kAliasPoolPages, mem.apPfns.data())) {
        return ReturnTestBlocked("Step 2D could not reserve/map 0x2040_2000 alias-pool VA");
    }

    mem.ctrlPfns.assign(kControlPages, 0u);
    ULONG_PTR ctrlAllocated = kControlPages;
    if (!allocPhys(0x180ull, &ctrlAllocated, mem.ctrlPfns.data()) ||
        ctrlAllocated != kControlPages) {
        mem.ctrlPfns.resize(ctrlAllocated);
        return ReturnTestBlocked("Step 2D could not allocate control XMem physical pages");
    }
    mem.controlVa = reserveXmem(
        nullptr, static_cast<SIZE_T>(kControlBytes),
        MEM_RESERVE | 0x20400000u, 0x21ull, PAGE_READWRITE);
    if (!mem.controlVa || !mapPhys(mem.controlVa, kControlPages, mem.ctrlPfns.data())) {
        return ReturnTestBlocked("Step 2D could not reserve/map control XMem VA");
    }
    std::memset(mem.controlVa, 0x22, static_cast<size_t>(kControlBytes));

    mem.wwMem = VirtualAlloc(
        nullptr, static_cast<SIZE_T>(kControlBytes),
        MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    mem.tileMem = VirtualAlloc(
        nullptr, static_cast<SIZE_T>(kPageBytes),
        MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (!mem.wwMem || !mem.tileMem) {
        return ReturnTestBlocked("Step 2D could not allocate WriteWatch test pages");
    }
    std::memset(mem.wwMem, 0x11, static_cast<size_t>(kControlBytes));
    std::memset(mem.tileMem, 0x33, static_cast<size_t>(kPageBytes));

    const UINT64 aliasPoolBase = reinterpret_cast<UINT64>(mem.aliasPoolVa);
    const UINT64 aliasWholeVa = aliasPoolBase + kAliasBufBytes;
    const UINT64 controlBase = reinterpret_cast<UINT64>(mem.controlVa);
    const UINT64 controlWholeVa = controlBase + kPageBytes;
    const UINT64 wwVa = reinterpret_cast<UINT64>(mem.wwMem);
    const UINT64 tileTitleVa = reinterpret_cast<UINT64>(mem.tileMem);

    ScarlettXMemReservationInfo apResInfo{};
    ScarlettXMemReservationInfo ctrlResInfo{};
    if (!QueryScarlettXMemReservationInfo(aliasPoolBase, apResInfo) || !apResInfo.isGpuOwnedAliasPool ||
        !QueryScarlettXMemReservationInfo(controlBase, ctrlResInfo) || ctrlResInfo.isGpuOwnedAliasPool) {
        std::puts("FAIL: Step 2D XMem reservation classification mismatch");
        return 1;
    }

    auto makeBuf = [&](UINT64 bytes, ComPtr<ID3D12Resource>& out) -> bool {
        const D3D12_HEAP_PROPERTIES hp{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC rd{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        return SUCCEEDED(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(out.GetAddressOf()))) && out != nullptr;
    };

    ComPtr<ID3D12Resource> aliasPoolWbfBuf, aliasPoolWholeBuf, spillBuf;
    ComPtr<ID3D12Resource> controlWbfBuf, controlWholeBuf;
    ComPtr<ID3D12Resource> projOnlyBuf, multiProjBuf, tiledBuf;
    if (!makeBuf(kAliasBufBytes, aliasPoolWbfBuf) ||
        !makeBuf(kPageBytes, aliasPoolWholeBuf) ||
        !makeBuf(kControlBytes, spillBuf) ||
        !makeBuf(kPageBytes, controlWbfBuf) ||
        !makeBuf(kPageBytes, controlWholeBuf) ||
        !makeBuf(kControlBytes, projOnlyBuf) ||
        !makeBuf(kControlBytes, multiProjBuf) ||
        !makeBuf(kControlBytes, tiledBuf)) {
        return ReturnTestBlocked("Step 2D could not create D3D12 buffers");
    }

    int listKeyStorage1 = 1, listKeyStorage2 = 2, listKeyStorage3 = 3, listKeyStorageTile = 4;
    const void* const listKey1 = &listKeyStorage1;
    const void* const listKey2 = &listKeyStorage2;
    const void* const listKey3 = &listKeyStorage3;
    const void* const listKeyTile = &listKeyStorageTile;

    ScarlettWriteWatchJournal wwJournal(/*allowNativeFallback=*/true);

    struct CleanupGuard {
        ID3D12Device* dev = nullptr;
        std::array<const void*, 4u> lists{};
        std::array<ID3D12Resource*, 8u> bufs{};
        ~CleanupGuard()
        {
            for (const void* l : lists) ForgetUmaListRefs(l);
            auto& tr = GpuWrittenResourceTracker::Instance();
            for (ID3D12Resource* r : bufs) {
                if (!r) continue;
                ForgetUmaRefreshedBuffer(r);
                tr.ForgetResource(r);
            }
            ForgetUmaBufferPrologueDevice(dev);
        }
    } cleanup{
        device.Get(),
        {listKey1, listKey2, listKey3, listKeyTile},
        {aliasPoolWbfBuf.Get(), aliasPoolWholeBuf.Get(), spillBuf.Get(),
         controlWbfBuf.Get(), controlWholeBuf.Get(),
         projOnlyBuf.Get(), multiProjBuf.Get(), tiledBuf.Get()}};
    // Clear any stale cross-case entries from recycled COM pointer addresses in multi-case runs.
    for (const void* l : cleanup.lists) {
        ForgetUmaListRefs(l);
    }
    for (ID3D12Resource* r : cleanup.bufs) {
        ForgetUmaRefreshedBuffer(r);
        GpuWrittenResourceTracker::Instance().ForgetResource(r);
    }

    const auto registry = ScarlettResourceAddressRegistry::Create();
    if (!registry) return 2;

    // Register buffers WITHOUT AliasPoolGpuOwned topology tagging (SinglePhysicalBacking),
    // wrapped in real ScarlettResource proxies so PrepareBoundedComputeUavReadbacks and
    // PrepareUnboundedComputeUavReadbacks execute their full XMem probe paths.
    const D3D12_RESOURCE_DESC apBufDesc = aliasPoolWbfBuf->GetDesc();
    const D3D12_RESOURCE_DESC wholeDesc = aliasPoolWholeBuf->GetDesc();
    ComPtr<ID3D12Resource> apProjProxy, ctrlProjProxy, apWholeProxy, ctrlWholeProxy;
    if (FAILED(ScarlettResource::Wrap(aliasPoolWbfBuf.Get(), aliasPoolBase, kAliasBufBytes, true,
            IID_PPV_ARGS(&apProjProxy), registry, &apBufDesc, {}, 0ull)) ||
        FAILED(ScarlettResource::Wrap(controlWbfBuf.Get(), controlBase, kPageBytes, true,
            IID_PPV_ARGS(&ctrlProjProxy), registry, &wholeDesc, {}, 0ull)) ||
        FAILED(ScarlettResource::Wrap(aliasPoolWholeBuf.Get(), aliasWholeVa, kPageBytes, true,
            IID_PPV_ARGS(&apWholeProxy), registry, &wholeDesc)) ||
        FAILED(ScarlettResource::Wrap(controlWholeBuf.Get(), controlWholeVa, kPageBytes, true,
            IID_PPV_ARGS(&ctrlWholeProxy), registry, &wholeDesc))) {
        return 2;
    }
    ScarlettResourceAddressRegistry::SpanMetadata apProjMeta{};
    ScarlettResourceAddressRegistry::SpanMetadata ctrlProjMeta{};
    if (!registry->TryPeekBufferMetadataAtAddress(aliasPoolWbfBuf.Get(), aliasPoolBase, apProjMeta) ||
        !apProjMeta.hasProxy || !apProjMeta.isProjectedBuffer || apProjMeta.token == 0ull ||
        !registry->TryPeekBufferMetadataAtAddress(controlWbfBuf.Get(), controlBase, ctrlProjMeta) ||
        !ctrlProjMeta.hasProxy || !ctrlProjMeta.isProjectedBuffer || ctrlProjMeta.token == 0ull) {
        std::puts("FAIL: Step 2D projected proxy metadata lookup failed");
        return 1;
    }
    if (ScarlettResource::IsResourceOrProxyAliasPoolGpuOwned(aliasPoolWbfBuf.Get()) ||
        ScarlettResource::IsResourceOrProxyAliasPoolGpuOwned(aliasPoolWholeBuf.Get())) {
        std::puts("FAIL: Step 2D SinglePhysicalBacking fixture unexpectedly tagged AliasPoolGpuOwned");
        return 1;
    }

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator.Get(), nullptr, IID_PPV_ARGS(&cmdList)))) {
        return 2;
    }
    std::vector<ComPtr<ID3D12Resource>> transfers;

    // -------------------------------------------------------------------------
    // Part 1: UMA refresh skip on 0x2040_2000 SinglePhysicalBacking (deferred & immediate),
    //         non-skip on 0x21 control pool, and strict reservation containment guard.
    // -------------------------------------------------------------------------
    UmaBufferRefreshContext defCtx{};
    defCtx.device = device.Get();
    defCtx.resourceRegistry = registry.get();
    defCtx.listKey = listKey1;
    defCtx.listIdentity = 2401ull;
    defCtx.listGeneration = 1ull;
    defCtx.listRecordingGeneration = 1ull;
    defCtx.deferSyncToSubmit = true;
    defCtx.deferGpuCopyToPrologue = true;

    const auto rApProjDef = RefreshRegisteredUmaBufferAtVa(
        defCtx, aliasPoolWbfBuf.Get(), aliasPoolBase, 4096ull, apProjMeta.token);
    const auto rApWholeDef = RefreshUmaBufferRange(
        defCtx, aliasPoolWholeBuf.Get(), aliasWholeVa, kPageBytes, 0ull, 4096ull);
    SubmissionUmaPlan planAp{};
    const UmaSubmittedListKey listKeyArr1[] = {{listKey1, 2401ull, 1ull}};
    BuildSubmissionUmaPlan(device.Get(), listKeyArr1, false, planAp);
    if (rApProjDef.status != UmaBufferRefreshStatus::UpToDate || rApProjDef.recordedGpuCopy ||
        rApWholeDef.status != UmaBufferRefreshStatus::UpToDate || rApWholeDef.recordedGpuCopy ||
        !planAp.entries.empty()) {
        std::printf("FAIL: Step 2D Part 1 deferred 0x2040_2000 WBF skip failed (proj=%u whole=%u plan=%zu)\n",
            static_cast<unsigned>(rApProjDef.status), static_cast<unsigned>(rApWholeDef.status),
            planAp.entries.size());
        return 1;
    }

    UmaBufferRefreshContext immCtx{};
    immCtx.device = device.Get();
    immCtx.resourceRegistry = registry.get();
    immCtx.cmdList = cmdList.Get();
    immCtx.transferResources = &transfers;
    const auto rApProjImm = RefreshRegisteredUmaBufferAtVa(
        immCtx, aliasPoolWbfBuf.Get(), aliasPoolBase, 4096ull, apProjMeta.token);
    const auto rApWholeImm = RefreshUmaBufferRange(
        immCtx, aliasPoolWholeBuf.Get(), aliasWholeVa, kPageBytes, 0ull, 4096ull);
    if (rApProjImm.status != UmaBufferRefreshStatus::UpToDate || rApProjImm.recordedGpuCopy ||
        rApWholeImm.status != UmaBufferRefreshStatus::UpToDate || rApWholeImm.recordedGpuCopy) {
        std::printf("FAIL: Step 2D Part 1 immediate 0x2040_2000 WBF skip failed (proj=%u/%u whole=%u/%u)\n",
            static_cast<unsigned>(rApProjImm.status), static_cast<unsigned>(rApProjImm.recordedGpuCopy),
            static_cast<unsigned>(rApWholeImm.status), static_cast<unsigned>(rApWholeImm.recordedGpuCopy));
        return 1;
    }

    // Control 0x21 reservation MUST NOT be skipped.
    UmaBufferRefreshContext ctrlCtx = defCtx;
    ctrlCtx.listKey = listKey2;
    ctrlCtx.listIdentity = 2402ull;
    const auto rCtrlDef = RefreshRegisteredUmaBufferAtVa(
        ctrlCtx, controlWbfBuf.Get(), controlBase, 4096ull, ctrlProjMeta.token);
    SubmissionUmaPlan planCtrl{};
    const UmaSubmittedListKey listKeyArr2[] = {{listKey2, 2402ull, 1ull}};
    BuildSubmissionUmaPlan(device.Get(), listKeyArr2, false, planCtrl);
    if (rCtrlDef.status != UmaBufferRefreshStatus::UpToDate || planCtrl.entries.size() != 1u) {
        std::printf("FAIL: Step 2D Part 1 control 0x21 buffer was wrongly skipped (plan=%zu)\n",
            planCtrl.entries.size());
        return 1;
    }

    // Containment guard: a 128 KiB span starting 64 KiB before end of 0x2040_2000 reservation
    // extends past regionBase + regionSize and MUST NOT be classified as AliasPoolGpuOwned.
    UmaBufferRefreshContext spillCtx = defCtx;
    spillCtx.listKey = listKey3;
    spillCtx.listIdentity = 2403ull;
    const auto rSpill = RefreshUmaBufferRange(
        spillCtx, spillBuf.Get(), aliasWholeVa, kControlBytes, 0ull, 4096ull);
    SubmissionUmaPlan planSpill{};
    const UmaSubmittedListKey listKeyArr3[] = {{listKey3, 2403ull, 1ull}};
    BuildSubmissionUmaPlan(device.Get(), listKeyArr3, false, planSpill);
    if (rSpill.status != UmaBufferRefreshStatus::UpToDate || planSpill.entries.size() != 1u) {
        std::printf("FAIL: Step 2D Part 1 partial-containment span wrongly skipped (plan=%zu)\n",
            planSpill.entries.size());
        return 1;
    }

    // -------------------------------------------------------------------------
    // Part 2: PrepareSelectiveComputeUavReadbacks on 0x2040_2000 SinglePhysicalBacking:
    //         skips <=64 KiB bounded, >1 MiB (2 MiB) bounded, and unbounded writes;
    //         still captures control 0x21 bounded and unbounded writes.
    // -------------------------------------------------------------------------
    {
        ComPtr<ID3D12CommandAllocator> computeAlloc;
        ComPtr<ID3D12GraphicsCommandList> computeDesktop;
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&computeAlloc))) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                computeAlloc.Get(), nullptr, IID_PPV_ARGS(&computeDesktop)))) {
            return 2;
        }
        using CompatList = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>;
        CompatList scList(new ScarlettCommandList(std::move(computeDesktop), computeAlloc.Get(), false, nullptr),
            &ScarlettCommandList::Release);
        if (!scList->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return 2;
        scList->resourceRegistry = registry;

        // 2a: 4 KiB bounded write into 0x2040_2000 projected WBF buffer -> 0 readbacks.
        const ComputeBufferAliasWriter apSmallWriter{aliasPoolWbfBuf.Get(), 0ull, 4096ull};
        ID3D12Resource* apProjRes[]{aliasPoolWbfBuf.Get()};
        PrepareSelectiveComputeUavReadbacks(scList.get(), {&apSmallWriter, 1u}, apProjRes);
        // 2b: 2 MiB (> kMaxCoherentReadbackBytes) bounded write into 0x2040_2000 WBF buffer -> 0 readbacks.
        const ComputeBufferAliasWriter apLargeWriter{aliasPoolWbfBuf.Get(), 0ull, kAliasBufBytes};
        PrepareSelectiveComputeUavReadbacks(scList.get(), {&apLargeWriter, 1u}, apProjRes);
        // Repeat 2b to exercise hot SharedBoundedReadbackMetaCache + BoundedReadbackListSeenCache path.
        PrepareSelectiveComputeUavReadbacks(scList.get(), {&apLargeWriter, 1u}, apProjRes);
        // 2c: Unbounded write into 0x2040_2000 whole buffer -> 0 readbacks.
        ID3D12Resource* apWholeRes[]{aliasPoolWholeBuf.Get()};
        PrepareSelectiveComputeUavReadbacks(scList.get(), {}, apWholeRes);
        if (!RecordedPlacedBufferReadbacks(scList.get()).empty()) {
            std::printf("FAIL: Step 2D Part 2 queued %zu readbacks for 0x2040_2000 WBF buffers\n",
                RecordedPlacedBufferReadbacks(scList.get()).size());
            return 1;
        }

        // 2d: Control 0x21 bounded + unbounded writes MUST queue 2 readbacks.
        const ComputeBufferAliasWriter ctrlWriter{controlWbfBuf.Get(), 0ull, 4096ull};
        ID3D12Resource* ctrlProjRes[]{controlWbfBuf.Get()};
        PrepareSelectiveComputeUavReadbacks(scList.get(), {&ctrlWriter, 1u}, ctrlProjRes);
        const size_t afterCtrlBounded = RecordedPlacedBufferReadbacks(scList.get()).size();
        ID3D12Resource* ctrlWholeRes[]{controlWholeBuf.Get()};
        PrepareSelectiveComputeUavReadbacks(scList.get(), {}, ctrlWholeRes);
        const size_t afterCtrlUnbounded = RecordedPlacedBufferReadbacks(scList.get()).size();
        if (afterCtrlBounded != 1u || afterCtrlUnbounded != 2u) {
            std::printf("FAIL: Step 2D Part 2 control 0x21 readbacks wrong (bounded=%zu unbounded=%zu)\n",
                afterCtrlBounded, afterCtrlUnbounded);
            return 1;
        }
    }

    // -------------------------------------------------------------------------
    // Part 3: NoteSubmittedGpuWriteOnUmaBuffer sets initialWasGpuWritten on
    //         projected-only BufferSyncRecords (even when shard.entries has no whole rec).
    // -------------------------------------------------------------------------
    {
        auto projOnlyReg = registry->RegisterProjectedBuffer(
            controlBase, kPageBytes, projOnlyBuf.Get(), 0ull);
        if (!projOnlyReg.Valid()) return 2;
        UmaBufferRefreshContext projDefCtx = defCtx;
        projDefCtx.listKey = listKey2;
        projDefCtx.listIdentity = 2402ull;
        const auto rInit = RefreshRegisteredUmaBufferAtVa(
            projDefCtx, projOnlyBuf.Get(), controlBase, 4096ull, projOnlyReg.Token());
        if (rInit.status != UmaBufferRefreshStatus::UpToDate) {
            std::puts("FAIL: Step 2D Part 3 projected-only deferred init failed");
            return 1;
        }
        UmaBufferBinding projBind{};
        projBind.registry = registry;
        projBind.token = projOnlyReg.Token();
        projBind.nativeBaseOffset = 0ull;
        projBind.isProjectedBuffer = true;
        auto projRec = AcquireBufferRecord(projOnlyBuf.Get(), projBind);
        if (!projRec || FindBufferRecord(projOnlyBuf.Get()) != nullptr ||
            projRec->initialWasGpuWritten.load(std::memory_order_acquire)) {
            std::puts("FAIL: Step 2D Part 3 projected-only record precondition mismatch");
            return 1;
        }
        NoteSubmittedGpuWriteOnUmaBuffer(projOnlyBuf.Get(), 0ull, kPageBytes);
        if (!projRec->initialWasGpuWritten.load(std::memory_order_acquire)) {
            std::puts("FAIL: Step 2D Part 3 NoteSubmittedGpuWriteOnUmaBuffer missed projected-only record");
            return 1;
        }
        ForgetUmaListRefs(listKey2);
    }

    // -------------------------------------------------------------------------
    // Part 4: Multi-projRec PreDrainXmemWriteWatchForReadback +
    //         NoteGpuReadbackLandedIntoTitleRange advance ALL overlapping projRecs.
    // -------------------------------------------------------------------------
    {
        auto projA = registry->RegisterProjectedBuffer(wwVa, kPageBytes, multiProjBuf.Get(), 0ull);
        auto projB = registry->RegisterProjectedBuffer(wwVa, kControlBytes, multiProjBuf.Get(), 0ull);
        if (!projA.Valid() || !projB.Valid()) return 2;

        UmaBufferRefreshContext wwImmCtx = immCtx;
        wwImmCtx.writeWatchJournal = &wwJournal;
        const auto landA = RefreshRegisteredUmaBufferAtVa(
            wwImmCtx, multiProjBuf.Get(), wwVa, kPageBytes, projA.Token());
        const auto landB = RefreshRegisteredUmaBufferAtVa(
            wwImmCtx, multiProjBuf.Get(), wwVa, kControlBytes, projB.Token());
        if (!landA.DidSync() || !landB.DidSync()) {
            std::printf("FAIL: Step 2D Part 4 initial projected landing failed (%u/%u)\n",
                static_cast<unsigned>(landA.status), static_cast<unsigned>(landB.status));
            return 1;
        }
        // Verify both are clean before simulated GPU readback.
        const auto cleanA = RefreshRegisteredUmaBufferAtVa(
            wwImmCtx, multiProjBuf.Get(), wwVa, 4096ull, projA.Token());
        const auto cleanB = RefreshRegisteredUmaBufferAtVa(
            wwImmCtx, multiProjBuf.Get(), wwVa, 4096ull, projB.Token());
        if (cleanA.recordedGpuCopy || cleanB.recordedGpuCopy) {
            std::puts("FAIL: Step 2D Part 4 overlapping projections were not clean before readback");
            return 1;
        }
        // Simulate GPU readback Publish() into [wwVa, wwVa + 4096).
        if (!PreDrainXmemWriteWatchForReadback(multiProjBuf.Get(), wwVa, 4096ull)) {
            std::puts("FAIL: Step 2D Part 4 PreDrainXmemWriteWatchForReadback missed projected records");
            return 1;
        }
        std::memset(mem.wwMem, 0xAB, 4096u);
        NoteGpuReadbackLandedIntoTitleRange(multiProjBuf.Get(), wwVa, 4096ull);

        const auto postA = RefreshRegisteredUmaBufferAtVa(
            wwImmCtx, multiProjBuf.Get(), wwVa, 4096ull, projA.Token());
        const auto postB = RefreshRegisteredUmaBufferAtVa(
            wwImmCtx, multiProjBuf.Get(), wwVa, 4096ull, projB.Token());
        if (postA.recordedGpuCopy || postA.status != UmaBufferRefreshStatus::UpToDate ||
            postB.recordedGpuCopy || postB.status != UmaBufferRefreshStatus::UpToDate) {
            std::printf("FAIL: Step 2D Part 4 overlapping projRec falsely re-uploaded after readback "
                        "(A=%u/%u B=%u/%u)\n",
                static_cast<unsigned>(postA.status), static_cast<unsigned>(postA.recordedGpuCopy),
                static_cast<unsigned>(postB.status), static_cast<unsigned>(postB.recordedGpuCopy));
            return 1;
        }
    }

    // -------------------------------------------------------------------------
    // Part 5: Tile-aware HasListDeferredGpuWriteOverlap and immediate inline
    //         SyncBufferRangeNow respecting P0-R2 deferred UAV writes across alias tiles.
    // -------------------------------------------------------------------------
    {
        auto tileLayout = std::make_shared<WritableBufferTileLayout>();
        tileLayout->nativeOrigins = {0ull, kPageBytes};
        tileLayout->heapTileOffsets = {0u, 0u};
        tileLayout->uniqueTileCount = 1u;
        tileLayout->aliasStarts = {0u, 2u};
        tileLayout->aliasTiles = {0u, 1u};
        if (FAILED(TrackWritableBufferUses(*tiledBuf.Get(), {}, tileLayout))) {
            return ReturnTestBlocked("Step 2D Part 5 TrackWritableBufferUses failed");
        }
        constexpr UINT64 kTileListId = 2405ull;
        constexpr UINT64 kTileListGen = 7ull;
        RecordListDeferredGpuWriteRange(
            device.Get(), listKeyTile, kTileListId, kTileListGen,
            tiledBuf.Get(), 0ull, 4096ull);

        if (!HasListDeferredGpuWriteOverlap(
                listKeyTile, kTileListId, kTileListGen, tiledBuf.Get(), kPageBytes, 4096ull) ||
            HasListDeferredGpuWriteOverlap(
                listKeyTile, kTileListId, kTileListGen, tiledBuf.Get(), kPageBytes + 4096ull, 4096ull)) {
            std::puts("FAIL: Step 2D Part 5 tile-aware HasListDeferredGpuWriteOverlap mismatch");
            return 1;
        }

        auto tileView1a = registry->RegisterProjectedBuffer(
            tileTitleVa, 4096ull, tiledBuf.Get(), kPageBytes);
        auto tileView1b = registry->RegisterProjectedBuffer(
            tileTitleVa + 4096ull, 4096ull, tiledBuf.Get(), kPageBytes + 4096ull);
        if (!tileView1a.Valid() || !tileView1b.Valid()) return 2;

        // Exact HWRT ResolveConsoleBuffer inline-refresh context (listRecordingGeneration = 0).
        UmaBufferRefreshContext inlineCtx{};
        inlineCtx.device = device.Get();
        inlineCtx.resourceRegistry = registry.get();
        inlineCtx.cmdList = cmdList.Get();
        inlineCtx.transferResources = &transfers;
        inlineCtx.listKey = listKeyTile;
        inlineCtx.listIdentity = kTileListId;
        inlineCtx.listRecordingGeneration = 0ull;
        inlineCtx.deferSyncToSubmit = false;
        inlineCtx.deferGpuCopyToPrologue = false;

        // tileView1a maps to native [65536, 69632) -> 100% physically aliased to
        // deferred UAV write at native [0, 4096) -> MUST skip without overwriting GPU data!
        const auto rAliasBlocked = RefreshRegisteredUmaBufferAtVa(
            inlineCtx, tiledBuf.Get(), tileTitleVa, 4096ull, tileView1a.Token());
        if (rAliasBlocked.recordedGpuCopy ||
            rAliasBlocked.status != UmaBufferRefreshStatus::SkippedGpuWritten) {
            std::printf("FAIL: Step 2D Part 5 immediate inline refresh overwrote tile-aliased deferred UAV write "
                        "(status=%u copy=%u)\n",
                static_cast<unsigned>(rAliasBlocked.status),
                static_cast<unsigned>(rAliasBlocked.recordedGpuCopy));
            return 1;
        }

        // tileView1b maps to native [69632, 73728) -> disjoint from deferred write -> MUST upload cleanly!
        const auto rNonOverlap = RefreshRegisteredUmaBufferAtVa(
            inlineCtx, tiledBuf.Get(), tileTitleVa + 4096ull, 4096ull, tileView1b.Token());
        if (!rNonOverlap.recordedGpuCopy || !rNonOverlap.DidSync()) {
            std::printf("FAIL: Step 2D Part 5 non-overlapping tile slice failed to upload (status=%u copy=%u)\n",
                static_cast<unsigned>(rNonOverlap.status),
                static_cast<unsigned>(rNonOverlap.recordedGpuCopy));
            return 1;
        }
    }

    std::puts("PASS: Step 2D 0x2040_2000 WBF skip, projected GPU-write/readback tracking, and tile-aware deferred overlap verified");
    return 0;
}

// Fixed budget constants, not real memory pressure. Each route materializes one
// ordinary title buffer and checks its actual native heap; no command list or queue.
int RunGpuOptimalL1Admission()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    constexpr UINT64 width = 64u * 1024u;
    constexpr UINT64 budgetBytes = 8ull * 1024u * 1024u * 1024u;

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) return ReturnTestBlocked("H05: D3D12 device unavailable");
    D3D12_FEATURE_DATA_ARCHITECTURE arch{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch))) || arch.UMA)
        return ReturnTestSkip("H05: discrete local/nonlocal heaps required");
    const HMODULE xmem = AcquirePinnedXMemModuleForTest();
    const auto allocate = xmem ? std::bit_cast<XMemVirtualAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc")) : nullptr;
    if (!allocate) return ReturnTestBlocked("H05: XMemVirtualAlloc unavailable");

    PhysicalMemoryAccount::AdapterMemoryConfig cfg{};
    cfg.isUma = false;
    cfg.dedicatedVideoMemoryBytes = cfg.sharedSystemMemoryBytes = budgetBytes;
    ScarlettDevice title{};
    title.vtable = GetScarlettDeviceVTable();
    title.desktop = device;
    title.vramBudget = std::make_shared<PhysicalMemoryAccount>();
    title.vramBudget->Initialize(cfg);
    title.lifecycleState = std::make_shared<ResourceLifecycleState>();
    title.lifecycleState->vramBudget = title.vramBudget;
    const UINT64 soft = (budgetBytes / 10ull) * 8ull, budget = budgetBytes;
    if (budgetBytes <= soft + 2u * width)
        return ReturnTestBlocked("H05: configured budget leaves no ordinary/optimal observation window");

    const struct {
        const char* name; UINT64 flags, usage; bool optimal, expectLocal;
        UINT64 logical = 65536u; bool eager = false;
    } rows[]{
        {"ordinary above 80%", kXMemFlagStandardBandwidthPreferred, soft + width, false, true},
        {"GPU preferred above 80%", kXMemFlagGpuOptimalBandwidthPreferred, soft + width, true, true},
        // GpuOptimal admission has no card-budget limit: required buffers
        // place local at and above the adapter budget (driver eviction, not
        // placement rejection, handles excess usage).
        {"GPU required at adapter budget", kXMemFlagGpuOptimalBandwidthRequired, budget, true, true},
        {"GPU required above adapter budget", kXMemFlagGpuOptimalBandwidthRequired, budget + width, true, true},
        {"small lazy budget headroom 4 KiB", kXMemFlagGpuOptimalBandwidthRequired, budget - 4096u, true, true, 4096u},
        {"small lazy full footprint fits", kXMemFlagGpuOptimalBandwidthRequired, budget - width, true, true, 4096u},
        {"small eager soft has only 4 KiB", 0u, soft - 4096u, false, true, 4096u, true},
        {"small eager full footprint fits", 0u, soft - width, false, true, 4096u, true},
    };
    for (const auto& row : rows) {
        const auto freeTitle = [](void* p) noexcept { if (p) VirtualFree(p, 0, MEM_RELEASE); };
        const std::unique_ptr<void, decltype(freeTitle)> memory(row.eager ? nullptr : allocate(nullptr, width,
            MEM_RESERVE | MEM_COMMIT, kXMemFlagGraphics | row.flags, PAGE_READWRITE), freeTitle);
        if (!row.eager) {
            if (!memory) return ReturnTestBlocked("H05: title allocation unavailable");
            const auto meta = QueryScarlettXMemRegionMetadata(reinterpret_cast<UINT64>(memory.get()), row.logical);
            if (meta.IsGpuOwnedAliasPoolReservation() || DecodeScarlettXMemSemantics(meta).isGpuOptimalBandwidth != row.optimal)
                return ReturnTestBlocked("H05: requested non-alias XMem bandwidth classification unavailable");
        }
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, row.logical, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
            {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        ComPtr<ID3D12Resource> proxy;
        const HRESULT hr = ScarlettDevice::CreateUmaResource(&title, memory.get(), &desc,
            IID_PPV_ARGS(proxy.GetAddressOf()), "H05-L1Optimal");
        auto* wrapped = ScarlettResource::TryFromResource(proxy.Get());
        if (FAILED(hr) || !wrapped ||
            (!!ScarlettResource::UnwrapIfMaterialized(proxy.Get()) != row.eager)) return kTestRcFail;
        D3D12_HEAP_PROPERTIES props{};
        ID3D12Resource* const native = wrapped->EnsureNative();
        if (!native || FAILED(native->GetHeapProperties(&props, nullptr))) return kTestRcFail;
        const bool match = row.expectLocal ? props.Type == D3D12_HEAP_TYPE_DEFAULT : IsGpuOnlyNonLocalBufferHeap(props);
        const auto actual = native->GetDesc();
        const UINT64 physical = device->GetResourceAllocationInfo(0u, 1u, &actual).SizeInBytes;
        std::printf("[H05] %s: heap=%u pool=%u, logical=%llu physical=%llu\n", row.name,
            static_cast<UINT>(props.Type), static_cast<UINT>(props.MemoryPoolPreference), actual.Width, physical);
        if (!match || actual.Width != row.logical || physical != width) return kTestRcFail;
    }
    return kTestRcPass;
}

// R66 WB extremes: unaligned byte writes inside GPU-owned DWORDs, a whole
// GPU-owned page whose first refresh has no projected baseline, and empty /
// whole-page / partial-byte ownership combinations. Each subcase uses a fresh
// native buffer, registry, and title page so records and baselines do not leak.
int RunProjectedUmaUnalignedAndExtremes()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::test_fixtures;
    constexpr UINT64 pageBytes = 4096ull;
    constexpr UINT64 nativeBase = pageBytes;
    constexpr UINT64 wordBytes = sizeof(UINT32);
    using Words = std::array<UINT32, 3>;
    constexpr Words original{0x10203040u, 0x11223344u, 0x01020304u};
    constexpr Words gpuSeeds{0xA1B2C3D4u, 0xB1C2D3E4u, 0xC1D2E3F4u};
    const auto fail = [](const char* step) {
        std::printf("FAIL: R66 extremes %s\n", step);
        return kTestRcFail;
    };
    const auto titleIsWritable = [&](const void* base) noexcept {
        MEMORY_BASIC_INFORMATION region{};
        return base && VirtualQuery(base, &region, sizeof(region)) == sizeof(region) &&
               region.AllocationBase == base && region.BaseAddress == base &&
               region.RegionSize >= pageBytes && region.State == MEM_COMMIT &&
               region.Type == MEM_PRIVATE && region.Protect == PAGE_READWRITE;
    };

    DirectQueueFixture gpu;
    if (!gpu.Init()) return ReturnTestBlocked("native D3D12 direct queue unavailable");
    ComPtr<ID3D12Resource> upload, readback;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (!gpu.CreateBuffer(pageBytes, D3D12_HEAP_TYPE_READBACK,
                          D3D12_RESOURCE_STATE_COPY_DEST, readback) ||
        FAILED(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&allocator))) ||
        FAILED(gpu.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
        return fail("readback and command-list creation");
    }
    ScarlettCommandSubmission submission(gpu.queue.Get());
    std::vector<ComPtr<ID3D12Resource>> transfers;
    const auto closeSubmitReset = [&](ID3D12Resource* nativeRes) -> bool {
        std::vector<IUnknown*> keep{allocator.Get(), list.Get(), nativeRes, upload.Get(), readback.Get()};
        for (const auto& resource : transfers) keep.push_back(resource.Get());
        ID3D12CommandList* batch[]{list.Get()};
        UINT64 value = 0ull;
        if (FAILED(list->Close()) || submission.Execute(1u, batch, &value, keep) != S_OK ||
            value == 0ull ||
            WaitForFenceProgress(submission.ReferenceCompletionFence().Get(), value, 5000u,
                                 gpu.device.Get()) != S_OK) {
            return false;
        }
        transfers.clear();
        return SUCCEEDED(allocator->Reset()) &&
               SUCCEEDED(list->Reset(allocator.Get(), nullptr));
    };
    const auto copyOut = [&](ID3D12Resource* nativeRes, UINT64 bytes,
                             std::vector<std::byte>& out) -> bool {
        RecordCopyCommonBufferToReadback(list.Get(), readback.Get(), 0ull, nativeRes, nativeBase, bytes);
        if (!closeSubmitReset(nativeRes)) return false;
        out.resize(static_cast<size_t>(bytes));
        return SUCCEEDED(ReadbackBufferBytes(readback.Get(), 0ull, out.data(), out.size()));
    };
    const auto recordGpuWord = [&](ID3D12Resource* nativeRes, UINT64 nativeOff, UINT64 uploadOff) {
        const auto toDest = TransitionBarrier(nativeRes, D3D12_RESOURCE_STATE_COMMON,
                                              D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1u, &toDest);
        list->CopyBufferRegion(nativeRes, nativeOff, upload.Get(), uploadOff, wordBytes);
        const auto toCommon = TransitionBarrier(nativeRes, D3D12_RESOURCE_STATE_COPY_DEST,
                                                D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1u, &toCommon);
    };
    const auto refreshSynced = [&](ID3D12Resource* nativeRes, const UmaBufferRefreshContext& ctx,
                                   UINT64 titleVa, UINT64 token) {
        const auto result = RefreshRegisteredUmaBufferAtVa(ctx, nativeRes, titleVa, pageBytes, token);
        return result.status == UmaBufferRefreshStatus::SyncedDefaultHeap && result.recordedGpuCopy;
    };
    const auto wordAt = [](const std::vector<std::byte>& buf, UINT64 off) {
        UINT32 value = 0u;
        std::memcpy(&value, buf.data() + static_cast<size_t>(off), sizeof(value));
        return value;
    };
    const auto makeCtx = [&](ID3D12Device* device, ScarlettResourceAddressRegistry* registry) {
        UmaBufferRefreshContext ctx{};
        ctx.device = device;
        ctx.cmdList = list.Get();
        ctx.transferResources = &transfers;
        ctx.resourceRegistry = registry;
        return ctx;
    };
    auto& tracker = GpuWrittenResourceTracker::Instance();
    std::vector<std::byte> actual;

    // Subcase B: unaligned byte writes at offsets 6 and 9 reclaim only the
    // enclosing DWORDs; the untouched GPU-owned sibling word stays intact.
    {
        ScopedVirtualMem title;
        if (!title.Allocate(static_cast<SIZE_T>(pageBytes))) return fail("unaligned WB allocation");
        const auto titleVa = reinterpret_cast<UINT64>(title.ptr);
        auto* cpuWords = static_cast<UINT32*>(title.ptr);
        auto* cpuBytes = static_cast<std::byte*>(title.ptr);
        if (!titleIsWritable(title.ptr)) return ReturnTestBlocked("unaligned page is not writable for baseline");
        std::memcpy(cpuWords, original.data(), sizeof(original));
        ComPtr<ID3D12Resource> native;
        if (!gpu.CreateBuffer(nativeBase + pageBytes, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_STATE_COMMON, native) ||
            FAILED(CreateSeededUploadBuffer(gpu.device.Get(), gpuSeeds.data(), sizeof(gpuSeeds), upload))) {
            return fail("unaligned buffer creation");
        }
        auto registry = ScarlettResourceAddressRegistry::Create();
        if (!registry) return fail("unaligned registry creation");
        auto view = registry->RegisterProjectedBuffer(titleVa, pageBytes, native.Get(), nativeBase);
        if (!view.Valid()) return fail("unaligned live projected binding");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        const auto ctx = makeCtx(gpu.device.Get(), registry.get());
        if (!refreshSynced(native.Get(), ctx, titleVa, view.Token())) return fail("unaligned initial landing");
        recordGpuWord(native.Get(), nativeBase, 0ull);
        recordGpuWord(native.Get(), nativeBase + wordBytes, wordBytes);
        recordGpuWord(native.Get(), nativeBase + 2ull * wordBytes, 2ull * wordBytes);
        if (!copyOut(native.Get(), sizeof(Words), actual) || wordAt(actual, 0ull) != gpuSeeds[0] ||
            wordAt(actual, wordBytes) != gpuSeeds[1] || wordAt(actual, 2ull * wordBytes) != gpuSeeds[2]) {
            return fail("unaligned GPU seed landing");
        }
        tracker.MarkWritten(native.Get(), nativeBase, nativeBase + wordBytes);
        tracker.MarkWritten(native.Get(), nativeBase + wordBytes, nativeBase + 2ull * wordBytes);
        tracker.MarkWritten(native.Get(), nativeBase + 2ull * wordBytes, nativeBase + 3ull * wordBytes);
        if (!titleIsWritable(title.ptr)) return ReturnTestBlocked("unaligned page is not writable after baseline");
        cpuBytes[6] = std::byte{0xEFu};
        cpuBytes[7] = std::byte{0xBEu};
        cpuBytes[9] = std::byte{0x5Au};
        if (!refreshSynced(native.Get(), ctx, titleVa, view.Token()) ||
            !copyOut(native.Get(), sizeof(Words), actual)) {
            return fail("unaligned projected refresh");
        }
        // Changed runs align to DWORD boundaries: word 1 keeps its baseline low
        // half (0x3344). Byte 9 replaces 0x03 in [04, 03, 02, 01].
        if (wordAt(actual, 0ull) != gpuSeeds[0] || wordAt(actual, wordBytes) != 0xBEEF3344u ||
            wordAt(actual, 2ull * wordBytes) != 0x01025A04u) {
            return fail("unaligned readback words");
        }
        if (!tracker.IsRangeWritten(native.Get(), nativeBase, wordBytes) ||
            tracker.IsRangeWritten(native.Get(), nativeBase + wordBytes, wordBytes) ||
            tracker.IsRangeWritten(native.Get(), nativeBase + 2ull * wordBytes, wordBytes)) {
            return fail("unaligned selective ownership reclaim");
        }
        std::puts("PASS: R66 unaligned byte writes reclaim enclosing DWORDs and preserve the GPU sibling");
    }

    // Subcase C: the first refresh of a whole GPU-owned page has no projected
    // baseline, so it records no copy and the stale CPU words never land.
    {
        ScopedVirtualMem title;
        if (!title.Allocate(static_cast<SIZE_T>(pageBytes))) return fail("no-baseline WB allocation");
        const auto titleVa = reinterpret_cast<UINT64>(title.ptr);
        auto* cpuWords = static_cast<UINT32*>(title.ptr);
        if (!titleIsWritable(title.ptr)) return ReturnTestBlocked("no-baseline page is not writable");
        std::memcpy(cpuWords, original.data(), sizeof(original));
        ComPtr<ID3D12Resource> native;
        if (!gpu.CreateBuffer(nativeBase + pageBytes, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_STATE_COMMON, native) ||
            FAILED(CreateSeededUploadBuffer(gpu.device.Get(), gpuSeeds.data(), sizeof(gpuSeeds), upload))) {
            return fail("no-baseline buffer creation");
        }
        auto registry = ScarlettResourceAddressRegistry::Create();
        if (!registry) return fail("no-baseline registry creation");
        auto view = registry->RegisterProjectedBuffer(titleVa, pageBytes, native.Get(), nativeBase);
        if (!view.Valid()) return fail("no-baseline live projected binding");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        const auto ctx = makeCtx(gpu.device.Get(), registry.get());
        recordGpuWord(native.Get(), nativeBase, 0ull);
        recordGpuWord(native.Get(), nativeBase + wordBytes, wordBytes);
        recordGpuWord(native.Get(), nativeBase + 2ull * wordBytes, 2ull * wordBytes);
        if (!copyOut(native.Get(), sizeof(Words), actual) || wordAt(actual, 0ull) != gpuSeeds[0] ||
            wordAt(actual, wordBytes) != gpuSeeds[1] || wordAt(actual, 2ull * wordBytes) != gpuSeeds[2]) {
            return fail("no-baseline GPU seed landing");
        }
        tracker.MarkWritten(native.Get(), nativeBase, nativeBase + pageBytes);
        const auto result = RefreshRegisteredUmaBufferAtVa(ctx, native.Get(), titleVa, pageBytes, view.Token());
        if (result.status != UmaBufferRefreshStatus::SkippedGpuWritten || result.recordedGpuCopy) {
            return fail("no-baseline whole-page skip result");
        }
        if (!copyOut(native.Get(), sizeof(Words), actual) || wordAt(actual, 0ull) != gpuSeeds[0] ||
            wordAt(actual, wordBytes) != gpuSeeds[1] || wordAt(actual, 2ull * wordBytes) != gpuSeeds[2] ||
            !tracker.IsRangeWritten(native.Get(), nativeBase, wordBytes) ||
            !tracker.IsRangeWritten(native.Get(), nativeBase + pageBytes - wordBytes, wordBytes)) {
            return fail("no-baseline whole-page ownership retained");
        }
        std::puts("PASS: R66 whole GPU-owned page without baseline is skipped on first refresh");
    }

    // Subcase D1: whole-page ownership with a baseline reclaims only the one
    // CPU-changed DWORD and keeps the remaining GPU words owned.
    {
        ScopedVirtualMem title;
        if (!title.Allocate(static_cast<SIZE_T>(pageBytes))) return fail("whole WB allocation");
        const auto titleVa = reinterpret_cast<UINT64>(title.ptr);
        auto* cpuWords = static_cast<UINT32*>(title.ptr);
        if (!titleIsWritable(title.ptr)) return ReturnTestBlocked("whole page is not writable for baseline");
        std::memcpy(cpuWords, original.data(), sizeof(original));
        ComPtr<ID3D12Resource> native;
        if (!gpu.CreateBuffer(nativeBase + pageBytes, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_STATE_COMMON, native) ||
            FAILED(CreateSeededUploadBuffer(gpu.device.Get(), gpuSeeds.data(), sizeof(gpuSeeds), upload))) {
            return fail("whole buffer creation");
        }
        auto registry = ScarlettResourceAddressRegistry::Create();
        if (!registry) return fail("whole registry creation");
        auto view = registry->RegisterProjectedBuffer(titleVa, pageBytes, native.Get(), nativeBase);
        if (!view.Valid()) return fail("whole live projected binding");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        const auto ctx = makeCtx(gpu.device.Get(), registry.get());
        if (!refreshSynced(native.Get(), ctx, titleVa, view.Token())) return fail("whole initial landing");
        recordGpuWord(native.Get(), nativeBase, 0ull);
        recordGpuWord(native.Get(), nativeBase + wordBytes, wordBytes);
        recordGpuWord(native.Get(), nativeBase + 2ull * wordBytes, 2ull * wordBytes);
        if (!copyOut(native.Get(), sizeof(Words), actual) || wordAt(actual, 0ull) != gpuSeeds[0] ||
            wordAt(actual, wordBytes) != gpuSeeds[1] || wordAt(actual, 2ull * wordBytes) != gpuSeeds[2]) {
            return fail("whole GPU seed landing");
        }
        tracker.MarkWritten(native.Get(), nativeBase, nativeBase + pageBytes);
        if (!titleIsWritable(title.ptr)) return ReturnTestBlocked("whole page is not writable after baseline");
        // A fully GPU-owned projected page needs a CPU write event even with a
        // baseline: a changed hash alone cannot order CPU data after the GPU write.
        cpuWords[1] = 0x21314151u;
        const auto untracked = RefreshRegisteredUmaBufferAtVa(ctx, native.Get(), titleVa, pageBytes, view.Token());
        if (untracked.status != UmaBufferRefreshStatus::SkippedGpuWritten || untracked.recordedGpuCopy ||
            !copyOut(native.Get(), sizeof(Words), actual) ||
            wordAt(actual, 0ull) != gpuSeeds[0] || wordAt(actual, wordBytes) != gpuSeeds[1] ||
            wordAt(actual, 2ull * wordBytes) != gpuSeeds[2] ||
            !tracker.IsRangeWritten(native.Get(), nativeBase + wordBytes, wordBytes)) {
            return fail("whole baseline untracked write preserves GPU bytes and ownership");
        }
        // Exercise the production dirty notification before and after a CPU write
        // as DirectStorage does when writing a range that can be RO-guarded.
        MarkDirectStorageDirtyRange(titleVa + wordBytes, wordBytes);
        cpuWords[1] = 0x20304050u;
        MarkDirectStorageDirtyRange(titleVa + wordBytes, wordBytes);
        if (!refreshSynced(native.Get(), ctx, titleVa, view.Token()) ||
            !copyOut(native.Get(), sizeof(Words), actual)) {
            return fail("whole baseline projected refresh");
        }
        if (wordAt(actual, 0ull) != gpuSeeds[0] || wordAt(actual, wordBytes) != 0x20304050u ||
            wordAt(actual, 2ull * wordBytes) != gpuSeeds[2]) {
            return fail("whole baseline readback words");
        }
        if (!tracker.IsRangeWritten(native.Get(), nativeBase, wordBytes) ||
            tracker.IsRangeWritten(native.Get(), nativeBase + wordBytes, wordBytes) ||
            !tracker.IsRangeWritten(native.Get(), nativeBase + 2ull * wordBytes, wordBytes)) {
            return fail("whole baseline selective reclaim");
        }
        std::puts("PASS: R66 whole GPU-owned page with baseline reclaims one changed DWORD only");
    }

    // Subcase D2: empty ownership uploads the full CPU page, including words
    // whose native bytes were copied without any tracker ownership.
    {
        ScopedVirtualMem title;
        if (!title.Allocate(static_cast<SIZE_T>(pageBytes))) return fail("empty WB allocation");
        const auto titleVa = reinterpret_cast<UINT64>(title.ptr);
        auto* cpuWords = static_cast<UINT32*>(title.ptr);
        if (!titleIsWritable(title.ptr)) return ReturnTestBlocked("empty page is not writable for baseline");
        std::memcpy(cpuWords, original.data(), sizeof(original));
        ComPtr<ID3D12Resource> native;
        if (!gpu.CreateBuffer(nativeBase + pageBytes, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_STATE_COMMON, native) ||
            FAILED(CreateSeededUploadBuffer(gpu.device.Get(), gpuSeeds.data(), sizeof(gpuSeeds), upload))) {
            return fail("empty buffer creation");
        }
        auto registry = ScarlettResourceAddressRegistry::Create();
        if (!registry) return fail("empty registry creation");
        auto view = registry->RegisterProjectedBuffer(titleVa, pageBytes, native.Get(), nativeBase);
        if (!view.Valid()) return fail("empty live projected binding");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        const auto ctx = makeCtx(gpu.device.Get(), registry.get());
        if (!refreshSynced(native.Get(), ctx, titleVa, view.Token())) return fail("empty initial landing");
        recordGpuWord(native.Get(), nativeBase, 0ull);
        recordGpuWord(native.Get(), nativeBase + wordBytes, wordBytes);
        recordGpuWord(native.Get(), nativeBase + 2ull * wordBytes, 2ull * wordBytes);
        if (!copyOut(native.Get(), sizeof(Words), actual) || wordAt(actual, 0ull) != gpuSeeds[0] ||
            wordAt(actual, wordBytes) != gpuSeeds[1] || wordAt(actual, 2ull * wordBytes) != gpuSeeds[2]) {
            return fail("empty GPU seed landing");
        }
        if (tracker.IsRangeWritten(native.Get(), nativeBase, wordBytes) ||
            tracker.IsRangeWritten(native.Get(), nativeBase + wordBytes, wordBytes) ||
            tracker.IsRangeWritten(native.Get(), nativeBase + 2ull * wordBytes, wordBytes)) {
            return fail("empty ownership precondition");
        }
        if (!titleIsWritable(title.ptr)) return ReturnTestBlocked("empty page is not writable after baseline");
        cpuWords[0] = 0x56677889u;
        cpuWords[2] = 0x778899AAu;
        if (!refreshSynced(native.Get(), ctx, titleVa, view.Token()) ||
            !copyOut(native.Get(), sizeof(Words), actual)) {
            return fail("empty ownership projected refresh");
        }
        if (wordAt(actual, 0ull) != 0x56677889u || wordAt(actual, wordBytes) != original[1] ||
            wordAt(actual, 2ull * wordBytes) != 0x778899AAu) {
            return fail("empty ownership readback words");
        }
        if (tracker.IsRangeWritten(native.Get(), nativeBase, wordBytes) ||
            tracker.IsRangeWritten(native.Get(), nativeBase + wordBytes, wordBytes) ||
            tracker.IsRangeWritten(native.Get(), nativeBase + 2ull * wordBytes, wordBytes)) {
            return fail("empty ownership acquired GPU ranges");
        }
        std::puts("PASS: R66 empty ownership uploads the full CPU page over unowned GPU copies");
    }

    // Subcase D3: partial-byte ownership at offsets 0, 4..5, and the last byte.
    // Changed runs are clipped to each GPU subrange; non-GPU gaps upload CPU
    // bytes, so unowned GPU-copied seed bytes in gaps are replaced by CPU data.
    {
        ScopedVirtualMem title;
        if (!title.Allocate(static_cast<SIZE_T>(pageBytes))) return fail("partial WB allocation");
        const auto titleVa = reinterpret_cast<UINT64>(title.ptr);
        auto* cpuWords = static_cast<UINT32*>(title.ptr);
        auto* cpuBytes = static_cast<std::byte*>(title.ptr);
        if (!titleIsWritable(title.ptr)) return ReturnTestBlocked("partial page is not writable for baseline");
        std::memcpy(cpuWords, original.data(), sizeof(original));
        ComPtr<ID3D12Resource> native;
        if (!gpu.CreateBuffer(nativeBase + pageBytes, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_STATE_COMMON, native) ||
            FAILED(CreateSeededUploadBuffer(gpu.device.Get(), gpuSeeds.data(), sizeof(gpuSeeds), upload))) {
            return fail("partial buffer creation");
        }
        auto registry = ScarlettResourceAddressRegistry::Create();
        if (!registry) return fail("partial registry creation");
        auto view = registry->RegisterProjectedBuffer(titleVa, pageBytes, native.Get(), nativeBase);
        if (!view.Valid()) return fail("partial live projected binding");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        const auto ctx = makeCtx(gpu.device.Get(), registry.get());
        if (!refreshSynced(native.Get(), ctx, titleVa, view.Token())) return fail("partial initial landing");
        recordGpuWord(native.Get(), nativeBase, 0ull);
        recordGpuWord(native.Get(), nativeBase + wordBytes, wordBytes);
        recordGpuWord(native.Get(), nativeBase + 2ull * wordBytes, 2ull * wordBytes);
        if (!copyOut(native.Get(), pageBytes, actual) || wordAt(actual, 0ull) != gpuSeeds[0]) {
            return fail("partial GPU seed landing");
        }
        tracker.MarkWritten(native.Get(), nativeBase, nativeBase + 1ull);
        tracker.MarkWritten(native.Get(), nativeBase + wordBytes, nativeBase + wordBytes + 2ull);
        tracker.MarkWritten(native.Get(), nativeBase + pageBytes - 1ull, nativeBase + pageBytes);
        if (!titleIsWritable(title.ptr)) return ReturnTestBlocked("partial page is not writable after baseline");
        cpuBytes[0] = std::byte{0xDDu};
        cpuBytes[4] = std::byte{0x99u};
        cpuWords[(pageBytes - wordBytes) / wordBytes] = 0x12345678u;
        if (!refreshSynced(native.Get(), ctx, titleVa, view.Token()) ||
            !copyOut(native.Get(), pageBytes, actual)) {
            return fail("partial-byte projected refresh");
        }
        if (wordAt(actual, 0ull) != 0x102030DDu || wordAt(actual, wordBytes) != 0x11223399u ||
            wordAt(actual, pageBytes - wordBytes) != 0x12345678u) {
            return fail("partial-byte readback words");
        }
        if (tracker.IsRangeWritten(native.Get(), nativeBase, 1ull) ||
            tracker.IsRangeWritten(native.Get(), nativeBase + 1ull, 1ull) ||
            tracker.IsRangeWritten(native.Get(), nativeBase + wordBytes, 2ull) ||
            tracker.IsRangeWritten(native.Get(), nativeBase + pageBytes - 1ull, 1ull)) {
            return fail("partial-byte ownership reclaim");
        }
        std::puts("PASS: R66 partial-byte ownership reclaims clipped runs at page edges");
    }
    return kTestRcPass;
}

// R66 cross-XMem mapping: one 128 KiB projected title window is backed by two
// independent 64 KiB XMem physical mappings. GPU-owned words sit on both
// sides of the mapping boundary; CPU changes reclaim only their own words.
int RunProjectedUmaCrossXmemOwnership()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::test_fixtures;
    constexpr UINT64 xmemPageBytes = 65536ull;
    constexpr UINT64 windowBytes = 2ull * xmemPageBytes;
    constexpr UINT64 nativeBase = 4096ull;
    constexpr UINT64 wordBytes = sizeof(UINT32);
    constexpr UINT64 page1Words = xmemPageBytes / wordBytes;
    const auto fail = [](const char* step) {
        std::printf("FAIL: R66 cross-XMem %s\n", step);
        return kTestRcFail;
    };

    // The identity bridge caches exports, so leave this fixture's module loaded.
    HMODULE xmem = AcquirePinnedXMemModuleForTest();
    if (!xmem) return ReturnTestBlocked("cross-XMem projected refresh requires the XMem build");
    using AllocFn = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using FreeFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    using MapFn = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    const auto allocate = std::bit_cast<AllocFn>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"));
    const auto freePages = std::bit_cast<FreeFn>(GetProcAddress(xmem, "XMemFreePhysicalPages"));
    const auto mapPages = std::bit_cast<MapFn>(GetProcAddress(xmem, "XMemMapPhysicalPages"));
    const auto reserve = std::bit_cast<XMemVirtualAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    if (!allocate || !freePages || !mapPages || !reserve) return 2;
    struct XmemBacking {
        FreeFn releasePages = nullptr;
        MapFn mapFn = nullptr;
        UINT32* title = nullptr;
        ULONG_PTR pfns[2]{};
        ~XmemBacking()
        {
            if (title && mapFn) {
                mapFn(title, 1u, nullptr);
                mapFn(title + 65536ull / sizeof(UINT32), 1u, nullptr); // xmemPageBytes above
                VirtualFree(title, 0u, MEM_RELEASE);
            }
            if (releasePages && (pfns[0] || pfns[1])) {
                ULONG_PTR livePfns[2]{};
                ULONG_PTR live = 0u;
                for (const auto pfn : pfns) {
                    if (pfn) livePfns[live++] = pfn;
                }
                if (live) releasePages(live, livePfns);
            }
        }
    } backing{freePages, mapPages};
    ULONG_PTR allocated = 2u;
    if (!allocate(0x180ull, &allocated, backing.pfns) || allocated != 2u) return 2;
    constexpr DWORD mem64k = 0x20400000u;
    backing.title = static_cast<UINT32*>(reserve(nullptr, static_cast<SIZE_T>(windowBytes),
        MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
    // Two separate mapping calls: page 0 and page 1 use different physical PFNs.
    if (!backing.title || !mapPages(backing.title, 1u, &backing.pfns[0]) ||
        !mapPages(backing.title + page1Words, 1u, &backing.pfns[1])) {
        return 2;
    }
    auto* const titleWords = backing.title;
    titleWords[0] = 0xA0000001u;
    titleWords[1] = 0xA0000002u;
    titleWords[2] = 0xA0000003u;
    titleWords[page1Words] = 0xB0000001u;
    titleWords[page1Words + 1u] = 0xB0000002u;
    titleWords[page1Words + 2u] = 0xB0000003u;
    const UINT64 titleVa = reinterpret_cast<UINT64>(backing.title);

    constexpr std::array<UINT32, 8> gpuSeeds{
        0xC1000001u, 0u, 0xC1000003u, 0u, 0xC2000001u, 0u, 0xC2000003u, 0u};
    DirectQueueFixture gpu;
    if (!gpu.Init()) return ReturnTestBlocked("native D3D12 direct queue unavailable");
    ComPtr<ID3D12Resource> native, upload, readback;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (!gpu.CreateBuffer(nativeBase + windowBytes, D3D12_HEAP_TYPE_DEFAULT,
                          D3D12_RESOURCE_STATE_COMMON, native) ||
        FAILED(CreateSeededUploadBuffer(gpu.device.Get(), gpuSeeds.data(), sizeof(gpuSeeds), upload)) ||
        !gpu.CreateBuffer(windowBytes, D3D12_HEAP_TYPE_READBACK,
                          D3D12_RESOURCE_STATE_COPY_DEST, readback) ||
        FAILED(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&allocator))) ||
        FAILED(gpu.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
        return fail("buffer and command-list creation");
    }
    ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
    auto registry = ScarlettResourceAddressRegistry::Create();
    if (!registry) return fail("address registry creation");
    auto view = registry->RegisterProjectedBuffer(titleVa, windowBytes, native.Get(), nativeBase);
    if (!view.Valid()) return fail("live cross-XMem projected binding");

    std::vector<ComPtr<ID3D12Resource>> transfers;
    UmaBufferRefreshContext refresh{};
    refresh.device = gpu.device.Get();
    refresh.cmdList = list.Get();
    refresh.transferResources = &transfers;
    refresh.resourceRegistry = registry.get();
    ScarlettCommandSubmission submission(gpu.queue.Get());
    const auto readWindow = [&](std::vector<std::byte>& out) -> bool {
        RecordCopyCommonBufferToReadback(list.Get(), readback.Get(), 0ull, native.Get(),
                                         nativeBase, windowBytes);
        std::vector<IUnknown*> keep{allocator.Get(), list.Get(), native.Get(), upload.Get(), readback.Get()};
        for (const auto& resource : transfers) keep.push_back(resource.Get());
        ID3D12CommandList* batch[]{list.Get()};
        UINT64 value = 0ull;
        if (FAILED(list->Close()) || submission.Execute(1u, batch, &value, keep) != S_OK ||
            value == 0ull ||
            WaitForFenceProgress(submission.ReferenceCompletionFence().Get(), value, 5000u,
                                 gpu.device.Get()) != S_OK) {
            return false;
        }
        transfers.clear();
        if (!SUCCEEDED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return false;
        out.resize(static_cast<size_t>(windowBytes));
        return SUCCEEDED(ReadbackBufferBytes(readback.Get(), 0ull, out.data(), out.size()));
    };
    const auto wordAt = [](const std::vector<std::byte>& buf, UINT64 off) {
        UINT32 value = 0u;
        std::memcpy(&value, buf.data() + static_cast<size_t>(off), sizeof(value));
        return value;
    };
    const auto seedGpuWord = [&](UINT64 titleOff, UINT64 uploadOff) {
        const auto toDest = TransitionBarrier(native.Get(), D3D12_RESOURCE_STATE_COMMON,
                                              D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1u, &toDest);
        list->CopyBufferRegion(native.Get(), nativeBase + titleOff, upload.Get(), uploadOff, wordBytes);
        const auto toCommon = TransitionBarrier(native.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1u, &toCommon);
    };
    const auto refreshSynced = [&]() {
        const auto result = RefreshRegisteredUmaBufferAtVa(refresh, native.Get(), titleVa,
                                                           windowBytes, view.Token());
        return result.status == UmaBufferRefreshStatus::SyncedDefaultHeap && result.recordedGpuCopy;
    };
    std::vector<std::byte> actual;

    if (!refreshSynced()) return fail("initial cross-XMem landing");
    seedGpuWord(0ull, 0ull);
    seedGpuWord(2ull * wordBytes, 2ull * wordBytes);
    seedGpuWord(xmemPageBytes, 4ull * wordBytes);
    seedGpuWord(xmemPageBytes + 2ull * wordBytes, 6ull * wordBytes);
    if (!readWindow(actual) || wordAt(actual, 0ull) != gpuSeeds[0] ||
        wordAt(actual, xmemPageBytes) != gpuSeeds[4]) {
        return fail("cross-XMem GPU seed landing");
    }
    auto& tracker = GpuWrittenResourceTracker::Instance();
    tracker.MarkWritten(native.Get(), nativeBase, nativeBase + wordBytes);
    tracker.MarkWritten(native.Get(), nativeBase + 2ull * wordBytes,
                        nativeBase + 3ull * wordBytes);
    tracker.MarkWritten(native.Get(), nativeBase + xmemPageBytes,
                        nativeBase + xmemPageBytes + wordBytes);
    tracker.MarkWritten(native.Get(), nativeBase + xmemPageBytes + 2ull * wordBytes,
                        nativeBase + xmemPageBytes + 3ull * wordBytes);

    titleWords[0] = 0xAA100001u;
    titleWords[1] = 0xAA100002u;
    titleWords[page1Words] = 0xBB200001u;
    if (!refreshSynced() || !readWindow(actual)) return fail("cross-XMem projected refresh");
    if (wordAt(actual, 0ull) != 0xAA100001u || wordAt(actual, wordBytes) != 0xAA100002u ||
        wordAt(actual, 2ull * wordBytes) != gpuSeeds[2] ||
        wordAt(actual, xmemPageBytes) != 0xBB200001u ||
        wordAt(actual, xmemPageBytes + wordBytes) != 0xB0000002u ||
        wordAt(actual, xmemPageBytes + 2ull * wordBytes) != gpuSeeds[6]) {
        return fail("cross-XMem readback words");
    }
    if (tracker.IsRangeWritten(native.Get(), nativeBase, wordBytes) ||
        !tracker.IsRangeWritten(native.Get(), nativeBase + 2ull * wordBytes, wordBytes) ||
        tracker.IsRangeWritten(native.Get(), nativeBase + xmemPageBytes, wordBytes) ||
        !tracker.IsRangeWritten(native.Get(), nativeBase + xmemPageBytes + 2ull * wordBytes, wordBytes)) {
        return fail("cross-XMem selective ownership reclaim");
    }
    std::printf("PASS: R66 cross-XMem projected refresh reclaims words across the mapping boundary and preserves siblings\n");
    return kTestRcPass;
}

// R67 ProbeCpuRangeIsWriteCombined classification coverage.
// ProbeCpuRangeIsWriteCombined is defined in an anonymous namespace in
// uma_buffer_refresh.cpp and is not declared in uma_buffer_refresh_internal.h,
// so this case cannot call it directly. It instead drives the existing
// projected refresh path over real VirtualQuery ranges and reads the
// production classification result (BufferSyncRecord::cpuPagesWriteCombined),
// which ClassifyBufferDomainLocked assigns from the probe result (or from the
// single-segment direct bit for a plain single-segment range). Each subcase
// first verifies its range construction with a test-side VirtualQuery walk.
int RunCpuRangeWriteCombinedClassification()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::test_fixtures;
    constexpr UINT64 pageBytes = 4096ull;
    constexpr UINT64 nativeBase = pageBytes;
    constexpr UINT64 wordBytes = sizeof(UINT32);
    constexpr UINT32 kSentinel = 0x5EED1234u;
    const auto fail = [](const char* step) {
        std::printf("FAIL: R67 classification %s\n", step);
        return kTestRcFail;
    };

    DirectQueueFixture gpu;
    if (!gpu.Init()) return ReturnTestBlocked("native D3D12 direct queue unavailable");
    ComPtr<ID3D12Resource> upload, readback;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    constexpr UINT64 maxSpanBytes = 513ull * pageBytes;
    if (FAILED(CreateSeededUploadBuffer(gpu.device.Get(), &kSentinel, sizeof(kSentinel), upload)) ||
        !gpu.CreateBuffer(maxSpanBytes, D3D12_HEAP_TYPE_READBACK,
                          D3D12_RESOURCE_STATE_COPY_DEST, readback) ||
        FAILED(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&allocator))) ||
        FAILED(gpu.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
        return fail("sentinel and readback creation");
    }
    ScarlettCommandSubmission submission(gpu.queue.Get());
    std::vector<ComPtr<ID3D12Resource>> transfers;
    const auto closeSubmitReset = [&](ID3D12Resource* nativeRes) -> bool {
        std::vector<IUnknown*> keep{allocator.Get(), list.Get(), nativeRes, upload.Get(), readback.Get()};
        for (const auto& resource : transfers) keep.push_back(resource.Get());
        ID3D12CommandList* batch[]{list.Get()};
        UINT64 value = 0ull;
        if (FAILED(list->Close()) || submission.Execute(1u, batch, &value, keep) != S_OK ||
            value == 0ull ||
            WaitForFenceProgress(submission.ReferenceCompletionFence().Get(), value, 5000u,
                                 gpu.device.Get()) != S_OK) {
            return false;
        }
        transfers.clear();
        return SUCCEEDED(allocator->Reset()) &&
               SUCCEEDED(list->Reset(allocator.Get(), nullptr));
    };
    const auto copyWindow = [&](ID3D12Resource* nativeRes, UINT64 bytes,
                                std::vector<std::byte>& out) -> bool {
        RecordCopyCommonBufferToReadback(list.Get(), readback.Get(), 0ull, nativeRes, nativeBase, bytes);
        if (!closeSubmitReset(nativeRes)) return false;
        out.resize(static_cast<size_t>(bytes));
        return SUCCEEDED(ReadbackBufferBytes(readback.Get(), 0ull, out.data(), out.size()));
    };
    const auto seedSentinelWord = [&](ID3D12Resource* nativeRes, UINT64 windowOff) -> bool {
        const auto toDest = TransitionBarrier(nativeRes, D3D12_RESOURCE_STATE_COMMON,
                                              D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1u, &toDest);
        list->CopyBufferRegion(nativeRes, nativeBase + windowOff, upload.Get(), 0ull, wordBytes);
        const auto toCommon = TransitionBarrier(nativeRes, D3D12_RESOURCE_STATE_COPY_DEST,
                                                D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1u, &toCommon);
        return closeSubmitReset(nativeRes);
    };
    const auto wordAt = [](const std::vector<std::byte>& buf, UINT64 off) {
        UINT32 value = 0u;
        std::memcpy(&value, buf.data() + static_cast<size_t>(off), sizeof(value));
        return value;
    };
    struct SegFacts {
        UINT count = 0u;
        bool wc = false;
        bool mappedCommit = false;
        bool nonMappedCommit = false;
        bool reserve = false;
        bool freeSpan = false;
    };
    const auto walkSegments = [&](UINT64 va, UINT64 bytes, SegFacts& facts) -> bool {
        facts = {};
        UINT64 cursor = va;
        const UINT64 end = va + bytes;
        while (cursor < end) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (::VirtualQuery(reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(cursor)),
                               &mbi, sizeof(mbi)) != sizeof(mbi)) {
                return false;
            }
            ++facts.count;
            if (mbi.State == MEM_COMMIT) {
                if ((mbi.Protect & PAGE_WRITECOMBINE) != 0u) facts.wc = true;
                if (mbi.Type == MEM_MAPPED) facts.mappedCommit = true;
                else facts.nonMappedCommit = true;
            } else if (mbi.State == MEM_RESERVE) {
                facts.reserve = true;
            } else if (mbi.State == MEM_FREE) {
                facts.freeSpan = true;
            }
            const UINT64 segBase = static_cast<UINT64>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
            const UINT64 segSize = static_cast<UINT64>(mbi.RegionSize);
            if (segSize == 0ull || segBase > cursor) return false;
            const UINT64 segEnd = segBase + segSize;
            if (segEnd <= cursor) return false;
            cursor = segEnd < end ? segEnd : end;
        }
        return cursor >= end;
    };
    struct ClassifyOutcome {
        UmaBufferRefreshResult refresh{};
        bool classified = false;
        bool writeCombined = true;
        UINT domain = 0u;
    };
    const auto refreshAndClassify = [&](
            ID3D12Resource* nativeRes,
            const std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry>& registry,
            UINT64 token, UINT64 titleVa, UINT64 span) {
        ClassifyOutcome out{};
        UmaBufferRefreshContext ctx{};
        ctx.device = gpu.device.Get();
        ctx.cmdList = list.Get();
        ctx.transferResources = &transfers;
        ctx.resourceRegistry = registry.get();
        out.refresh = RefreshRegisteredUmaBufferAtVa(ctx, nativeRes, titleVa, span, token);
        UmaBufferBinding binding{};
        binding.registry = registry;
        binding.token = token;
        binding.nativeBaseOffset = nativeBase;
        binding.isProjectedBuffer = true;
        auto rec = pc_compat::d3d12_internal::uma_refresh_detail::AcquireBufferRecord(nativeRes, binding);
        if (rec) {
            std::shared_lock<std::shared_mutex> lock(rec->syncMutex);
            out.writeCombined = rec->cpuPagesWriteCombined;
            out.domain = static_cast<UINT>(rec->domain);
            out.classified = rec->initialized.load(std::memory_order_acquire) &&
                rec->domain != pc_compat::d3d12_internal::uma_refresh_detail::SyncDomain::Unclassified;
        }
        return out;
    };
    const auto setupProjected = [&](
            UINT64 span, UINT64 titleVa, ComPtr<ID3D12Resource>& native,
            std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry>& registry,
            pc_compat::ScarlettResourceAddressRegistry::Registration& view) -> bool {
        if (!gpu.CreateBuffer(nativeBase + span, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_STATE_COMMON, native)) {
            return false;
        }
        registry = pc_compat::ScarlettResourceAddressRegistry::Create();
        if (!registry) return false;
        view = registry->RegisterProjectedBuffer(titleVa, span, native.Get(), nativeBase);
        return view.Valid();
    };
    const auto reportFacts = [&](const char* name, const SegFacts& facts, const ClassifyOutcome& out) {
        std::printf("R67 %-16s segments=%u wc=%u reserve=%u free=%u mapped=%u nonmapped=%u "
                    "domain=%u cpuPagesWriteCombined=%u status=%u\n",
                    name, facts.count, facts.wc ? 1u : 0u, facts.reserve ? 1u : 0u,
                    facts.freeSpan ? 1u : 0u, facts.mappedCommit ? 1u : 0u,
                    facts.nonMappedCommit ? 1u : 0u, out.domain, out.writeCombined ? 1u : 0u,
                    static_cast<UINT>(out.refresh.status));
    };
    struct ReserveGuard {
        void* base = nullptr;
        ~ReserveGuard() { if (base) VirtualFree(base, 0u, MEM_RELEASE); }
    };
    struct FileViewGuard {
        void* view = nullptr;
        HANDLE mapping = nullptr;
        ~FileViewGuard()
        {
            if (view) UnmapViewOfFile(view);
            if (mapping) CloseHandle(mapping);
        }
    };
    std::vector<std::byte> actual;

    // Subcase 1: plain private WB pages, one VirtualQuery segment. The single
    // segment covers the span, so classification uses the direct protect bit.
    {
        ScopedVirtualMem title;
        if (!title.Allocate(static_cast<SIZE_T>(2ull * pageBytes))) return fail("wb allocation");
        const UINT64 titleVa = reinterpret_cast<UINT64>(title.ptr);
        auto* words = static_cast<UINT32*>(title.ptr);
        words[0] = 0xE1000001u;
        words[pageBytes / wordBytes] = 0xE1000002u;
        SegFacts facts{};
        if (!walkSegments(titleVa, 2ull * pageBytes, facts) || facts.count != 1u ||
            !facts.nonMappedCommit || facts.wc) {
            return ReturnTestBlocked("plain WB range is not a single non-WC segment");
        }
        ComPtr<ID3D12Resource> native;
        std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> registry;
        pc_compat::ScarlettResourceAddressRegistry::Registration view;
        if (!setupProjected(2ull * pageBytes, titleVa, native, registry, view)) return fail("wb setup");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        const auto out = refreshAndClassify(native.Get(), registry, view.Token(), titleVa, 2ull * pageBytes);
        reportFacts("wb-plain", facts, out);
        if (!out.classified || out.writeCombined || !out.refresh.DidSync() ||
            !copyWindow(native.Get(), 2ull * pageBytes, actual) ||
            wordAt(actual, 0ull) != 0xE1000001u || wordAt(actual, pageBytes) != 0xE1000002u) {
            return fail("wb-plain classification or landing");
        }
    }

    // Subcase 2: RW page plus PAGE_READONLY page. Two segments force the probe
    // walk; the RO split must still classify as Write-Back (not WC).
    {
        ScopedVirtualMem title;
        if (!title.Allocate(static_cast<SIZE_T>(2ull * pageBytes))) return fail("ro allocation");
        const UINT64 titleVa = reinterpret_cast<UINT64>(title.ptr);
        auto* words = static_cast<UINT32*>(title.ptr);
        words[0] = 0xE2000001u;
        words[pageBytes / wordBytes] = 0xE2000002u;
        DWORD ignored = 0u;
        if (!VirtualProtect(title.ptr, pageBytes, PAGE_READWRITE, &ignored) ||
            !VirtualProtect(static_cast<std::byte*>(title.ptr) + pageBytes, pageBytes,
                            PAGE_READONLY, &ignored)) {
            return ReturnTestBlocked("RO-split protection setup unavailable");
        }
        SegFacts facts{};
        if (!walkSegments(titleVa, 2ull * pageBytes, facts) || facts.count != 2u || facts.wc ||
            !facts.nonMappedCommit) {
            return ReturnTestBlocked("RO-split range is not two non-WC segments");
        }
        ComPtr<ID3D12Resource> native;
        std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> registry;
        pc_compat::ScarlettResourceAddressRegistry::Registration view;
        if (!setupProjected(2ull * pageBytes, titleVa, native, registry, view)) return fail("ro setup");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        const auto out = refreshAndClassify(native.Get(), registry, view.Token(), titleVa, 2ull * pageBytes);
        reportFacts("ro-split", facts, out);
        if (!out.classified || out.writeCombined || !out.refresh.DidSync() ||
            !copyWindow(native.Get(), 2ull * pageBytes, actual) ||
            wordAt(actual, 0ull) != 0xE2000001u || wordAt(actual, pageBytes) != 0xE2000002u) {
            return fail("ro-split classification or landing");
        }
    }

    // Subcase 3: committed / MEM_RESERVE hole / committed. The hole contributes
    // no cache policy, so the range classifies as WB and hole bytes are not
    // uploaded (the pre-seeded sentinel survives).
    {
        ReserveGuard guard{VirtualAlloc(nullptr, static_cast<SIZE_T>(3ull * pageBytes),
                                        MEM_RESERVE, PAGE_READWRITE)};
        if (!guard.base ||
            !VirtualAlloc(guard.base, static_cast<SIZE_T>(pageBytes), MEM_COMMIT, PAGE_READWRITE) ||
            !VirtualAlloc(static_cast<std::byte*>(guard.base) + 2ull * pageBytes,
                          static_cast<SIZE_T>(pageBytes), MEM_COMMIT, PAGE_READWRITE)) {
            return ReturnTestBlocked("reserve-hole construction unavailable");
        }
        const UINT64 titleVa = reinterpret_cast<UINT64>(guard.base);
        auto* words = static_cast<UINT32*>(guard.base);
        words[0] = 0xE4000001u;
        words[(2ull * pageBytes) / wordBytes] = 0xE4000003u;
        SegFacts facts{};
        if (!walkSegments(titleVa, 3ull * pageBytes, facts) || facts.count != 3u ||
            !facts.reserve || !facts.nonMappedCommit || facts.wc) {
            return ReturnTestBlocked("reserve-hole range does not expose commit/reserve/commit");
        }
        ComPtr<ID3D12Resource> native;
        std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> registry;
        pc_compat::ScarlettResourceAddressRegistry::Registration view;
        if (!setupProjected(3ull * pageBytes, titleVa, native, registry, view)) return fail("reserve-hole setup");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        if (!seedSentinelWord(native.Get(), pageBytes)) return fail("reserve-hole sentinel seed");
        const auto out = refreshAndClassify(native.Get(), registry, view.Token(), titleVa, 3ull * pageBytes);
        reportFacts("reserve-hole", facts, out);
        if (!out.classified || out.writeCombined || !out.refresh.DidSync() ||
            !copyWindow(native.Get(), 3ull * pageBytes, actual) ||
            wordAt(actual, 0ull) != 0xE4000001u || wordAt(actual, pageBytes) != kSentinel ||
            wordAt(actual, 2ull * pageBytes) != 0xE4000003u) {
            return fail("reserve-hole classification or landing");
        }
    }

    // Subcase 4: MEM_RESERVE only. No committed segment exists, so the probe
    // rejects the fast path and classifies the range as write-combined.
    {
        ReserveGuard guard{VirtualAlloc(nullptr, static_cast<SIZE_T>(pageBytes),
                                        MEM_RESERVE, PAGE_READWRITE)};
        if (!guard.base) return ReturnTestBlocked("reserve-only construction unavailable");
        const UINT64 titleVa = reinterpret_cast<UINT64>(guard.base);
        SegFacts facts{};
        if (!walkSegments(titleVa, pageBytes, facts) || facts.count != 1u || !facts.reserve ||
            facts.nonMappedCommit || facts.mappedCommit) {
            return ReturnTestBlocked("reserve-only range is not a single reserve segment");
        }
        ComPtr<ID3D12Resource> native;
        std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> registry;
        pc_compat::ScarlettResourceAddressRegistry::Registration view;
        if (!setupProjected(pageBytes, titleVa, native, registry, view)) return fail("reserve-only setup");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        if (!seedSentinelWord(native.Get(), 0ull)) return fail("reserve-only sentinel seed");
        const auto out = refreshAndClassify(native.Get(), registry, view.Token(), titleVa, pageBytes);
        reportFacts("reserve-only", facts, out);
        if (!out.classified || !out.writeCombined ||
            !copyWindow(native.Get(), pageBytes, actual) || wordAt(actual, 0ull) != kSentinel) {
            return fail("reserve-only classification or sentinel preservation");
        }
    }

    // Subcase 5: committed page followed by a MEM_FREE page. The walk meets a
    // free segment and must reject the fast path (write-combined result).
    {
        ScopedVirtualMem title;
        if (!title.Allocate(static_cast<SIZE_T>(pageBytes))) return fail("free-tail allocation");
        const UINT64 titleVa = reinterpret_cast<UINT64>(title.ptr);
        auto* words = static_cast<UINT32*>(title.ptr);
        words[0] = 0xE6000001u;
        SegFacts facts{};
        if (!walkSegments(titleVa, 2ull * pageBytes, facts) || !facts.freeSpan ||
            !facts.nonMappedCommit || facts.count != 2u) {
            return ReturnTestBlocked("free-tail range does not expose commit/free segments");
        }
        ComPtr<ID3D12Resource> native;
        std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> registry;
        pc_compat::ScarlettResourceAddressRegistry::Registration view;
        if (!setupProjected(2ull * pageBytes, titleVa, native, registry, view)) return fail("free-tail setup");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        if (!seedSentinelWord(native.Get(), pageBytes)) return fail("free-tail sentinel seed");
        const auto out = refreshAndClassify(native.Get(), registry, view.Token(), titleVa, 2ull * pageBytes);
        reportFacts("free-tail", facts, out);
        if (!out.classified || !out.writeCombined || !out.refresh.DidSync() ||
            !copyWindow(native.Get(), 2ull * pageBytes, actual) ||
            wordAt(actual, 0ull) != 0xE6000001u || wordAt(actual, pageBytes) != kSentinel) {
            return fail("free-tail classification or landing");
        }
    }

    // Subcase 6: 513 alternating private segments (commit/reserve), above the
    // 512-segment probe cap. A non-mapped commit was seen, so the over-cap
    // range still rejects the fast path (write-combined result).
    {
        constexpr UINT64 segmentPages = 513ull;
        ReserveGuard guard{VirtualAlloc(nullptr, static_cast<SIZE_T>(segmentPages * pageBytes),
                                        MEM_RESERVE, PAGE_READWRITE)};
        if (!guard.base) return ReturnTestBlocked("over-cap private reservation unavailable");
        bool commitsOk = true;
        for (UINT64 page = 0ull; page < segmentPages && commitsOk; page += 2ull) {
            commitsOk = VirtualAlloc(static_cast<std::byte*>(guard.base) + page * pageBytes,
                                     static_cast<SIZE_T>(pageBytes), MEM_COMMIT,
                                     PAGE_READWRITE) != nullptr;
        }
        if (!commitsOk) return ReturnTestBlocked("over-cap private commits unavailable");
        const UINT64 titleVa = reinterpret_cast<UINT64>(guard.base);
        auto* words = static_cast<UINT32*>(guard.base);
        words[0] = 0xE7000001u;
        words[((segmentPages - 1ull) * pageBytes) / wordBytes] = 0xE7000201u;
        SegFacts facts{};
        if (!walkSegments(titleVa, segmentPages * pageBytes, facts) || facts.count <= 512u ||
            !facts.reserve || !facts.nonMappedCommit || facts.wc) {
            return ReturnTestBlocked("over-cap private range does not exceed 512 segments");
        }
        ComPtr<ID3D12Resource> native;
        std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> registry;
        pc_compat::ScarlettResourceAddressRegistry::Registration view;
        if (!setupProjected(segmentPages * pageBytes, titleVa, native, registry, view)) return fail("over-cap private setup");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        if (!seedSentinelWord(native.Get(), pageBytes)) return fail("over-cap private sentinel seed");
        const auto out = refreshAndClassify(native.Get(), registry, view.Token(), titleVa,
                                            segmentPages * pageBytes);
        reportFacts("private-over512", facts, out);
        if (!out.classified || !out.writeCombined || !out.refresh.DidSync() ||
            !copyWindow(native.Get(), segmentPages * pageBytes, actual) ||
            wordAt(actual, 0ull) != 0xE7000001u || wordAt(actual, pageBytes) != kSentinel ||
            wordAt(actual, (segmentPages - 1ull) * pageBytes) != 0xE7000201u) {
            return fail("over-cap private classification or landing");
        }
    }

    // Subcase 7: 513 MEM_MAPPED segments (file-mapping view with alternating
    // RW/RO pages), above the probe cap. Every commit is mapped, so the
    // over-cap special case still classifies as Write-Back.
    {
        constexpr UINT64 segmentPages = 513ull;
        const UINT64 spanBytes = segmentPages * pageBytes;
        FileViewGuard guard;
        guard.mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u,
                                           static_cast<DWORD>(spanBytes), nullptr);
        guard.view = guard.mapping ? MapViewOfFile(guard.mapping, FILE_MAP_ALL_ACCESS, 0u, 0u,
                                                   static_cast<SIZE_T>(spanBytes)) : nullptr;
        if (!guard.view) return ReturnTestBlocked("over-cap mapped view unavailable");
        auto* words = static_cast<UINT32*>(guard.view);
        for (UINT64 page = 0ull; page < segmentPages; ++page) {
            words[(page * pageBytes) / wordBytes] = 0xD0000000u | static_cast<UINT32>(page);
        }
        bool protectOk = true;
        for (UINT64 page = 1ull; page < segmentPages && protectOk; page += 2ull) {
            DWORD ignored = 0u;
            protectOk = VirtualProtect(static_cast<std::byte*>(guard.view) + page * pageBytes,
                                       static_cast<SIZE_T>(pageBytes), PAGE_READONLY, &ignored) != FALSE;
        }
        if (!protectOk) return ReturnTestBlocked("over-cap mapped protection setup unavailable");
        const UINT64 titleVa = reinterpret_cast<UINT64>(guard.view);
        SegFacts facts{};
        if (!walkSegments(titleVa, spanBytes, facts) || facts.count <= 512u ||
            !facts.mappedCommit || facts.nonMappedCommit || facts.wc) {
            return ReturnTestBlocked("over-cap mapped range does not exceed 512 mapped segments");
        }
        ComPtr<ID3D12Resource> native;
        std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> registry;
        pc_compat::ScarlettResourceAddressRegistry::Registration view;
        if (!setupProjected(spanBytes, titleVa, native, registry, view)) return fail("over-cap mapped setup");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        const auto out = refreshAndClassify(native.Get(), registry, view.Token(), titleVa, spanBytes);
        reportFacts("mapped-over512", facts, out);
        if (!out.classified || out.writeCombined || !out.refresh.DidSync() ||
            !copyWindow(native.Get(), spanBytes, actual) ||
            wordAt(actual, 0ull) != 0xD0000000u ||
            wordAt(actual, 256ull * pageBytes) != (0xD0000000u | 256u) ||
            wordAt(actual, (segmentPages - 1ull) * pageBytes) != (0xD0000000u | 512u)) {
            return fail("over-cap mapped classification or landing");
        }
    }
    // Subcase 8: adjacent WB and WC pages drive the multi-segment probe.
    // VirtualProtect can preserve the original cache type despite succeeding.
    // Choose each cache type at allocation and run this last so a platform
    // without placeholder replacement can still exercise the other ranges.
    {
        using VirtualAlloc2Fn = decltype(&VirtualAlloc2);
        const HMODULE kernelBase = GetModuleHandleW(L"KernelBase.dll");
        const auto alloc2 = kernelBase
            ? reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kernelBase, "VirtualAlloc2"))
            : nullptr;
        if (!alloc2) return ReturnTestBlocked("VirtualAlloc2 unavailable for adjacent WB/WC allocations");
        ReserveGuard wb{alloc2(nullptr, nullptr, 2ull * pageBytes,
                              MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0u)};
        if (!wb.base || !VirtualFree(wb.base, pageBytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            return ReturnTestBlocked("cannot split adjacent WB/WC placeholders");
        }
        ReserveGuard wc{static_cast<std::byte*>(wb.base) + pageBytes};
        constexpr DWORD replaceFlags = MEM_RESERVE | MEM_REPLACE_PLACEHOLDER | MEM_COMMIT;
        if (alloc2(nullptr, wb.base, pageBytes, replaceFlags, PAGE_READWRITE, nullptr, 0u) != wb.base ||
            alloc2(nullptr, wc.base, pageBytes, replaceFlags,
                   PAGE_READWRITE | PAGE_WRITECOMBINE, nullptr, 0u) != wc.base) {
            return ReturnTestBlocked("cannot commit adjacent WB/WC placeholders");
        }
        const UINT64 titleVa = reinterpret_cast<UINT64>(wb.base);
        SegFacts facts{}, wbFacts{}, wcFacts{};
        if (!walkSegments(titleVa, 2ull * pageBytes, facts) || facts.count != 2u ||
            !walkSegments(titleVa, pageBytes, wbFacts) || !wbFacts.nonMappedCommit || wbFacts.wc ||
            !walkSegments(titleVa + pageBytes, pageBytes, wcFacts) || !wcFacts.nonMappedCommit || !wcFacts.wc) {
            return ReturnTestBlocked("adjacent pages do not expose separate WB and WC protections");
        }
        *static_cast<UINT32*>(wb.base) = 0xE3000001u;
        *static_cast<UINT32*>(wc.base) = 0xE3000002u;
        ComPtr<ID3D12Resource> native;
        std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> registry;
        pc_compat::ScarlettResourceAddressRegistry::Registration view;
        if (!setupProjected(2ull * pageBytes, titleVa, native, registry, view)) return fail("wc setup");
        ScopedUmaResourceHygiene hygiene({native.Get()}, {list.Get()});
        const auto out = refreshAndClassify(native.Get(), registry, view.Token(), titleVa, 2ull * pageBytes);
        reportFacts("wc-split", facts, out);
        if (!out.classified || !out.writeCombined || !out.refresh.DidSync() ||
            !copyWindow(native.Get(), 2ull * pageBytes, actual) ||
            wordAt(actual, 0ull) != 0xE3000001u || wordAt(actual, pageBytes) != 0xE3000002u) {
            return fail("wc-split classification or landing");
        }
    }
    std::puts("PASS: R67 production classification matches real range segment combinations");
    return kTestRcPass;
}

} // namespace

void RegisterProjectedAndAliasCoherencyCases(std::vector<pc_compat::test_runner::CaseSpec>& cases)
{
    using pc_compat::test_runner::kDepGpu;

    cases.push_back(MakeCaseSpec(
        "r66-projected-uma-mixed-ownership", "r66-nominal", nullptr, kDepGpu, false, false, true,
        "Projected WB: ordinary CPU writes update one GPU-owned word and preserve its sibling",
        &RunProjectedUmaMixedOwnershipNominal));
    cases.push_back(MakeCaseSpec(
        "r66-projected-uma-unaligned-extremes", "r66-extremes", "uma", kDepGpu, false, false, true,
        "Projected WB: unaligned writes, no-baseline whole page, and empty/whole/partial-byte ownership",
        &RunProjectedUmaUnalignedAndExtremes));
    cases.push_back(MakeCaseSpec(
        "r66-projected-uma-cross-xmem-ownership", "r66-xmem", "uma,xmem", kGpuXmemDeps, false, false, true,
        "Projected XMem: changed words reclaim across two physical mappings, siblings preserved",
        &RunProjectedUmaCrossXmemOwnership));
    cases.push_back(MakeCaseSpec(
        "r67-probe-cpu-range-write-combined", "r67-nominal", "uma", kDepGpu, false, false, true,
        "ProbeCpuRangeIsWriteCombined classification via production projected refresh over real ranges",
        &RunCpuRangeWriteCombinedClassification));
    cases.push_back(MakeCaseSpec(
        "h05-gpu-optimal-l1-admission", "integration", "uma,budget", kGpuXmemDeps, false, false, false,
        "Ordinary committed buffer heaps and footprints with synthetic ordinary/optimal budget windows", &RunGpuOptimalL1Admission));
    cases.push_back(MakeCaseSpec(
        "projected-uma-refresh", "integration", "projected,uma", kDepGpu, true, true, false,
        "Projected UMA buffer refresh",
        []() { return RunProjectedUmaRefresh(); }));
    cases.push_back(MakeCaseSpec(
        "projected-buffer-copies", "integration", "projected", kDepGpu, true, true, false,
        "Projected buffer copies",
        []() { return RunProjectedBufferCopies(); }));
    cases.push_back(MakeCaseSpec(
        "projected-compute-readback-xmem", "integration", "projected,readback", kGpuXmemDeps, true, true, false,
        "Projected compute readback with XMem aliases",
        []() { return RunProjectedComputeReadback(false, false, false); }));
    cases.push_back(MakeCaseSpec(
        "projected-compute-readback-leased", "integration", "projected,readback", kGpuXmemDeps, true, true, false,
        "Leased projected compute readback",
        []() { return RunProjectedComputeReadback(true, false, false); }));
    cases.push_back(MakeCaseSpec(
        "projected-compute-readback-retired-page", "integration", "projected,readback", kGpuXmemDeps, true, true, false,
        "Leased projected compute readback with retired page",
        []() { return RunProjectedComputeReadback(true, true, false); }));
    cases.push_back(MakeCaseSpec(
        "projected-compute-readback-protected-neighbor", "integration", "projected,readback", kGpuXmemDeps, true, true, false,
        "Projected compute readback with protected neighbor",
        []() { return RunProjectedComputeReadback(false, false, true); }));
    cases.push_back(MakeCaseSpec(
        "projected-buffer-view-publication", "integration", "projected,descriptors", kDepGpu, true, true, false,
        "Projected buffer view publication",
        []() { return RunProjectedBufferViewPublication(false); }));
    cases.push_back(MakeCaseSpec(
        "projected-pointer-view-publication", "integration", "projected,descriptors", kDepGpu, true, true, false,
        "Projected pointer view publication",
        []() { return RunProjectedBufferViewPublication(true); }));
    cases.push_back(MakeCaseSpec(
        "aliaspool-wbf-skip-and-projected-coherency", "integration", "uma,alias,projected", kGpuXmemDeps, true, true, false,
        "0x2040_2000 WBF GPU-owned UMA/readback skip, projected tracking, and tile-aware deferred overlap",
        []() { return RunAliasPoolWbfSkipAndProjectedCoherency(); }));
}

} // namespace pc_compat::uma_coherency_test
