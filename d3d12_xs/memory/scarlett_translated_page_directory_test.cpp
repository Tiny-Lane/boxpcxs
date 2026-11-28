#include "scarlett_translated_page_directory.h"

#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_registry.h"

#include <d3d12sdklayers.h>
#include <dxgi1_6.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

using Microsoft::WRL::ComPtr;
namespace cache = pc_compat::translated_shader_cache;

void Check(bool ok, const char* expr, int line)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        std::exit(1);
    }
}

void CheckHr(HRESULT hr, const char* expr, int line)
{
    if (FAILED(hr)) {
        std::fprintf(stderr, "FAIL line %d: HRESULT 0x%08lx (%s)\n",
            line, static_cast<unsigned long>(hr), expr);
        std::exit(1);
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)
#define CHECK_HR(expr) CheckHr((expr), #expr, __LINE__)

struct DummyLease final : public IUnknown {
    explicit DummyLease(std::atomic<uint32_t>& destroyedCounter) noexcept
        : destroyedCounter_(destroyedCounter)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (iid != __uuidof(IUnknown)) {
            return E_NOINTERFACE;
        }
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG rem = --refs_;
        if (rem == 0u) {
            destroyedCounter_.fetch_add(1u, std::memory_order_relaxed);
            delete this;
        }
        return rem;
    }

    std::atomic<ULONG> refs_{1u};
    std::atomic<uint32_t>& destroyedCounter_;
};

struct WarpContext {
    WarpContext() = default;
    WarpContext(const WarpContext&) = delete;
    WarpContext& operator=(const WarpContext&) = delete;
    WarpContext(WarpContext&& other) noexcept
        : device(std::move(other.device)),
          infoQueue(std::move(other.infoQueue)),
          directQueue(std::move(other.directQueue)),
          directAlloc(std::move(other.directAlloc)),
          directList(std::move(other.directList)),
          computeQueue(std::move(other.computeQueue)),
          computeAlloc(std::move(other.computeAlloc)),
          computeList(std::move(other.computeList)),
          fence(std::move(other.fence)),
          fenceEvent(std::exchange(other.fenceEvent, nullptr)),
          fenceValue(other.fenceValue)
    {
    }

    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> infoQueue;
    ComPtr<ID3D12CommandQueue> directQueue;
    ComPtr<ID3D12CommandAllocator> directAlloc;
    ComPtr<ID3D12GraphicsCommandList> directList;
    ComPtr<ID3D12CommandQueue> computeQueue;
    ComPtr<ID3D12CommandAllocator> computeAlloc;
    ComPtr<ID3D12GraphicsCommandList> computeList;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceValue = 0ull;

    ~WarpContext()
    {
        if (fenceEvent) {
            ::CloseHandle(fenceEvent);
        }
    }

    void ExecuteAndWait(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list,
                        ID3D12CommandAllocator* alloc)
    {
        CHECK_HR(list->Close());
        ID3D12CommandList* lists[1] = {list};
        queue->ExecuteCommandLists(1u, lists);
        const UINT64 target = ++fenceValue;
        CHECK_HR(queue->Signal(fence.Get(), target));
        if (fence->GetCompletedValue() < target) {
            CHECK_HR(fence->SetEventOnCompletion(target, fenceEvent));
            CHECK(::WaitForSingleObject(fenceEvent, 15000u) == WAIT_OBJECT_0);
        }
        CHECK_HR(alloc->Reset());
        CHECK_HR(list->Reset(alloc, nullptr));
    }

    void AssertNoDebugErrors() const
    {
        if (!infoQueue) {
            return;
        }
        const UINT64 count = infoQueue->GetNumStoredMessages();
        uint32_t bad = 0u;
        for (UINT64 i = 0u; i < count; ++i) {
            SIZE_T len = 0u;
            if (FAILED(infoQueue->GetMessage(i, nullptr, &len)) || len == 0u) {
                continue;
            }
            std::vector<uint8_t> storage(len);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (SUCCEEDED(infoQueue->GetMessage(i, msg, &len))) {
                if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                    msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                    msg->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
                    std::fprintf(stderr, "D3D12 DEBUG [sev=%d id=%d]: %s\n",
                        static_cast<int>(msg->Severity),
                        static_cast<int>(msg->ID),
                        msg->pDescription ? msg->pDescription : "");
                    ++bad;
                }
            }
        }
        infoQueue->ClearStoredMessages();
        CHECK(bad == 0u);
    }
};

void InitWarpContext(WarpContext& ctx)
{
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(debug.GetAddressOf()))) && debug) {
        debug->EnableDebugLayer();
    }

    ComPtr<IDXGIFactory4> factory;
    CHECK_HR(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())));
    ComPtr<IDXGIAdapter> warp;
    CHECK_HR(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.GetAddressOf())));

    CHECK_HR(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(ctx.device.GetAddressOf())));
    (void)ctx.device.As(&ctx.infoQueue);

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK_HR(ctx.device->CreateCommandQueue(&qd, IID_PPV_ARGS(ctx.directQueue.GetAddressOf())));
    CHECK_HR(ctx.device->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(ctx.directAlloc.GetAddressOf())));
    CHECK_HR(ctx.device->CreateCommandList(
        0u, D3D12_COMMAND_LIST_TYPE_DIRECT, ctx.directAlloc.Get(), nullptr,
        IID_PPV_ARGS(ctx.directList.GetAddressOf())));

    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    CHECK_HR(ctx.device->CreateCommandQueue(&qd, IID_PPV_ARGS(ctx.computeQueue.GetAddressOf())));
    CHECK_HR(ctx.device->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(ctx.computeAlloc.GetAddressOf())));
    CHECK_HR(ctx.device->CreateCommandList(
        0u, D3D12_COMMAND_LIST_TYPE_COMPUTE, ctx.computeAlloc.Get(), nullptr,
        IID_PPV_ARGS(ctx.computeList.GetAddressOf())));

    CHECK_HR(ctx.device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(ctx.fence.GetAddressOf())));
    ctx.fenceEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(ctx.fenceEvent != nullptr);
}

ComPtr<ID3D12Resource> CreateUavBuffer(ID3D12Device* device, UINT64 bytes)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1u;
    hp.VisibleNodeMask = 1u;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> res;
    CHECK_HR(device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(res.GetAddressOf())));
    return res;
}

void ReadbackBufferSlice(
    WarpContext& ctx,
    ID3D12Resource* src,
    D3D12_RESOURCE_STATES srcCurrentState,
    UINT64 srcOffset,
    void* dst,
    UINT64 bytes)
{
    D3D12_HEAP_PROPERTIES rbHeap{};
    rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
    rbHeap.CreationNodeMask = 1u;
    rbHeap.VisibleNodeMask = 1u;
    D3D12_RESOURCE_DESC rbDesc{};
    rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbDesc.Width = bytes;
    rbDesc.Height = 1u;
    rbDesc.DepthOrArraySize = 1u;
    rbDesc.MipLevels = 1u;
    rbDesc.SampleDesc.Count = 1u;
    rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> rb;
    CHECK_HR(ctx.device->CreateCommittedResource(
        &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(rb.GetAddressOf())));

    if (srcCurrentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = src;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = srcCurrentState;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        ctx.directList->ResourceBarrier(1u, &b);
    }
    ctx.directList->CopyBufferRegion(rb.Get(), 0ull, src, srcOffset, bytes);
    if (srcCurrentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = src;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = srcCurrentState;
        ctx.directList->ResourceBarrier(1u, &b);
    }
    ctx.ExecuteAndWait(ctx.directQueue.Get(), ctx.directList.Get(), ctx.directAlloc.Get());

    void* mapped = nullptr;
    const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(bytes)};
    CHECK_HR(rb->Map(0u, &readRange, &mapped));
    std::memcpy(dst, mapped, static_cast<size_t>(bytes));
    const D3D12_RANGE noWrite{0u, 0u};
    rb->Unmap(0u, &noWrite);
}

struct FakeTitleMemory {
    std::unordered_map<uint64_t, std::vector<uint8_t>> pages;
    bool rejectReads = false;

    static bool Probe(void* ctx, uint64_t va, size_t bytes) noexcept
    {
        auto* self = static_cast<FakeTitleMemory*>(ctx);
        if (!self || bytes == 0u) {
            return false;
        }
        const uint64_t pageBase = va & ~uint64_t{0xFFFFull};
        const auto it = self->pages.find(pageBase);
        return it != self->pages.end() && (va - pageBase) + bytes <= it->second.size();
    }

    static bool Read(void* ctx, uint64_t va, void* dst, size_t bytes) noexcept
    {
        auto* self = static_cast<FakeTitleMemory*>(ctx);
        if (!self || self->rejectReads || !dst || bytes == 0u) {
            return false;
        }
        const uint64_t pageBase = va & ~uint64_t{0xFFFFull};
        const auto it = self->pages.find(pageBase);
        if (it == self->pages.end() || (va - pageBase) + bytes > it->second.size()) {
            return false;
        }
        std::memcpy(dst, it->second.data() + (va - pageBase), bytes);
        return true;
    }
};

void TestEmptyDirectoryCannotActivate(WarpContext& ctx)
{
    auto emptyRes = cache::AcquireEmptyPageDirectoryResources(ctx.device.Get());
    CHECK(emptyRes != nullptr);
    CHECK(emptyRes->Valid());
    CHECK(!emptyRes->HasPopulatedBacking());

    cache::TranslatedMemoryBindings req{};
    req.slotMemoryParamIndex = 1u;
    req.slotFaultsParamIndex = 2u;
    req.usesMemoryBaseUserData = true;
    CHECK(req.IsContractComplete());

    const auto binding = emptyRes->BuildBinding(100u, 64u, true);
    CHECK(!binding.ready);
    CHECK(!binding.Satisfies(req, 1024u));
}

void TestRealPageDirectoryLifecycle(WarpContext& ctx)
{
    auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
    CHECK(registry != nullptr);
    auto ranges = std::make_shared<pc_compat::ScarlettAddressRangeTable>();
    FakeTitleMemory fakeMem{};

    const uint64_t kRawPageAddr = 0x100200000ull; // page 0x10020
    const uint64_t kRawPageIdx = kRawPageAddr >> 16u;
    const uint64_t kFaultPageAddr = 0x100300000ull; // page 0x10030
    const uint64_t kFaultPageIdx = kFaultPageAddr >> 16u;
    const uint64_t kTitleBufAddr = 0x100100000ull; // page 0x10010..0x10013 (256 KiB)
    const uint64_t kTitleBufPage = kTitleBufAddr >> 16u;

    fakeMem.pages[kRawPageAddr].assign(65536u, 0x3Au);
    {
        const uint32_t magic = 0xDEADBEEFu;
        std::memcpy(fakeMem.pages[kRawPageAddr].data() + 128u, &magic, sizeof(magic));
    }
    fakeMem.pages[kFaultPageAddr].assign(65536u, 0x5Cu);

    pc_compat::ScarlettTranslatedPageDirectory::Config cfg{};
    cfg.arenaBytes = 1024ull * 1024ull; // 1 MiB (16 pages) for fast test
    cfg.maxArenaPages = 64u;
    cfg.useSharedWriteWatchJournal = false;
    cfg.probeReadable = &FakeTitleMemory::Probe;
    cfg.readTitleBytes = &FakeTitleMemory::Read;
    cfg.memoryHookContext = &fakeMem;

    pc_compat::ScarlettTranslatedPageDirectory dir;
    CHECK_HR(dir.Initialize(ctx.device.Get(), registry, ranges, nullptr, cfg));
    CHECK(dir.IsInitialized());
    // Fail-closed: unwired and unpopulated cannot enable production slot memory.
    CHECK(!dir.IsRuntimeWiringReady());
    CHECK(!dir.CanEnableSlotMemoryPsoCreation());
    CHECK(!dir.IsProductionReady());
    CHECK(dir.SnapshotPopulatedResources() == nullptr);

    // Create shader-visible CBV_SRV_UAV descriptor heap and register a 64-slot run.
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 512u;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> viewHeap;
    CHECK_HR(ctx.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(viewHeap.GetAddressOf())));
    const UINT inc = ctx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    std::atomic<uint32_t> leaseDestroyed{0u};
    ComPtr<IUnknown> lease;
    lease.Attach(new DummyLease(leaseDestroyed));

    pc_compat::ScarlettTranslatedPageDirectory::HeapRunAllocation run{};
    run.visibleHeap = viewHeap.Get();
    run.baseSlot = 128u;
    run.slotCount = 64u;
    run.descriptorIncrement = inc;
    run.cpuStart.ptr = viewHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T{run.baseSlot} * SIZE_T{inc};
    run.leaseKeepAlive = lease;
    CHECK_HR(dir.RegisterHeapRun(run));
    run.leaseKeepAlive.Reset();
    lease.Reset();
    CHECK(leaseDestroyed.load() == 0u);

    // Still empty -> binding must refuse ready=true.
    {
        const auto emptyBind = dir.BuildBindingForHeap(viewHeap.Get());
        CHECK(!emptyBind.ready);
        CHECK(emptyBind.populatedPageCount == 0u);
    }

    // Clamp sentinel must never be mapped.
    CHECK(!dir.MapPage(pc_compat::ScarlettTranslatedPageDirectory::kClampSentinelPage, true));
    cache::PageDirectoryEntry sentinelEntry{};
    CHECK(!dir.LookupPageEntry(pc_compat::ScarlettTranslatedPageDirectory::kClampSentinelPage, sentinelEntry));
    CHECK(sentinelEntry.copyIndexAndFlags == 0u && sentinelEntry.byteOffsetInCopy == 0u);

    // Register a real 256 KiB UAV buffer in ScarlettResourceAddressRegistry.
    const UINT64 kTitleBufBytes = 256ull * 1024ull;
    ComPtr<ID3D12Resource> titleBuf = CreateUavBuffer(ctx.device.Get(), kTitleBufBytes);
    const D3D12_RESOURCE_DESC titleDesc = titleBuf->GetDesc();
    auto reg = registry->Register(kTitleBufAddr, kTitleBufBytes, titleBuf.Get(), &titleDesc);
    CHECK(reg.Valid());

    // Map first page via registry -> populates all 4 pages as read-only!
    CHECK(dir.MapPage(kTitleBufPage, false));
    uint32_t titleCopyIndex = 0u;
    for (uint64_t i = 0u; i < 4u; ++i) {
        cache::PageDirectoryEntry e{};
        CHECK(dir.LookupPageEntry(kTitleBufPage + i, e));
        const uint32_t copyIdx = cache::DecodePageDirectoryCopyIndex(e.copyIndexAndFlags);
        CHECK(copyIdx >= 1u);
        if (i == 0u) {
            titleCopyIndex = copyIdx;
        } else {
            CHECK(copyIdx == titleCopyIndex);
        }
        CHECK(cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
        CHECK(e.byteOffsetInCopy == static_cast<uint32_t>(i * 65536u));
    }

    // A page can become unreadable between probing and copying it.
    fakeMem.rejectReads = true;
    CHECK(!dir.MapPage(kRawPageIdx));
    CHECK(!dir.LookupPageEntry(kRawPageIdx, sentinelEntry));
    CHECK(dir.SnapshotStats().arenaPageCount == 0u);
    fakeMem.rejectReads = false;

    // Before GPU sync, binding must STILL be ready=false!
    CHECK(!dir.BuildBindingForHeap(viewHeap.Get()).ready);

    // Inject a simulated GPU fault into u253 (when CPU-mapped) to verify fault draining.
    if (uint32_t* faults = dir.MappedFaultBufferForTesting()) {
        faults[1] = static_cast<uint32_t>(kFaultPageIdx);
        faults[2] = static_cast<uint32_t>(kFaultPageIdx); // duplicate
        faults[3] = pc_compat::ScarlettTranslatedPageDirectory::kClampSentinelPage; // sentinel rejected
    }

    // Exercise PrepareForDispatch on a Direct command list with root constants naming kRawPageAddr.
    std::vector<ComPtr<ID3D12Resource>> keepAlive;
    const uint32_t rootConsts[2] = {
        static_cast<uint32_t>(kRawPageAddr & 0xFFFFFFFFull),
        static_cast<uint32_t>(kRawPageAddr >> 32u)
    };
    D3D12_RESOURCE_STATES dirState = D3D12_RESOURCE_STATE_COMMON;
    pc_compat::ScarlettTranslatedPageDirectory::DispatchPrepareRequest req{};
    req.cmdList = ctx.directList.Get();
    req.listType = D3D12_COMMAND_LIST_TYPE_DIRECT;
    req.visibleHeap = viewHeap.Get();
    req.transferKeepAlive = &keepAlive;
    req.frameIndex = 1ull;
    req.rootConstants = rootConsts;
    req.rootConstantCount = 2u;
    req.inoutDirectoryState = &dirState;

    const auto binding = dir.PrepareForDispatch(req);
    cache::TranslatedMemoryBindings memReq{};
    memReq.slotMemoryParamIndex = 1u;
    memReq.slotFaultsParamIndex = 2u;
    memReq.usesMemoryBaseUserData = true;
    CHECK(binding.ready);
    CHECK(binding.Satisfies(memReq, 512u));
    CHECK(binding.memoryHeapBaseSlot == 128u);
    CHECK(binding.memoryHeapSlotCount == 64u);
    CHECK(binding.populatedCopyCount >= 2u);
    CHECK(binding.populatedPageCount >= 5u);
    CHECK(!keepAlive.empty());

    // Mutate the CPU directory before submitting the recorded GPU copy.
    // That copy must still hold the old read-only entry.
    // Open title buffer for raw-address writes -> read-only bit cleared on all 4 pages.
    CHECK(dir.OpenTitleBufferForWrites(kTitleBufAddr + 12345ull));
    for (uint64_t i = 0u; i < 4u; ++i) {
        cache::PageDirectoryEntry e{};
        CHECK(dir.LookupPageEntry(kTitleBufPage + i, e));
        CHECK(cache::DecodePageDirectoryCopyIndex(e.copyIndexAndFlags) == titleCopyIndex);
        CHECK(!cache::IsPageDirectoryEntryReadOnly(e.copyIndexAndFlags));
    }

    // Execute sync commands on WARP and check zero Debug Layer errors.
    ctx.ExecuteAndWait(ctx.directQueue.Get(), ctx.directList.Get(), ctx.directAlloc.Get());
    ctx.AssertNoDebugErrors();

    // Verify GPU arena buffer received initial title page bytes via readback!
    {
        ID3D12Resource* arenaGpu = dir.ArenaGpuResourceForTesting(0u);
        CHECK(arenaGpu != nullptr);
        cache::PageDirectoryEntry rawEntry{};
        CHECK(dir.LookupPageEntry(kRawPageIdx, rawEntry));
        uint32_t gpuMagic = 0u;
        ReadbackBufferSlice(
            ctx,
            arenaGpu,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            uint64_t{rawEntry.byteOffsetInCopy} + 128u,
            &gpuMagic,
            sizeof(gpuMagic));
        CHECK(gpuMagic == 0xDEADBEEFu);
    }

    // Verify GPU directory buffer actually received the entries via readback!
    cache::PageDirectoryEntry gpuTitleEntry{};
    ReadbackBufferSlice(
        ctx,
        dir.DirectoryGpuResourceForTesting(),
        D3D12_RESOURCE_STATE_COMMON,
        kTitleBufPage * sizeof(cache::PageDirectoryEntry),
        &gpuTitleEntry,
        sizeof(gpuTitleEntry));
    CHECK(cache::DecodePageDirectoryCopyIndex(gpuTitleEntry.copyIndexAndFlags) == titleCopyIndex);
    CHECK(cache::IsPageDirectoryEntryReadOnly(gpuTitleEntry.copyIndexAndFlags));

    CHECK_HR(dir.RecordSync(ctx.directList.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, &keepAlive));
    ctx.ExecuteAndWait(ctx.directQueue.Get(), ctx.directList.Get(), ctx.directAlloc.Get());
    ReadbackBufferSlice(
        ctx, dir.DirectoryGpuResourceForTesting(), D3D12_RESOURCE_STATE_COMMON,
        kTitleBufPage * sizeof(cache::PageDirectoryEntry), &gpuTitleEntry, sizeof(gpuTitleEntry));
    CHECK(cache::DecodePageDirectoryCopyIndex(gpuTitleEntry.copyIndexAndFlags) == titleCopyIndex);
    CHECK(!cache::IsPageDirectoryEntryReadOnly(gpuTitleEntry.copyIndexAndFlags));
    CHECK(gpuTitleEntry.byteOffsetInCopy == 0u);

    cache::PageDirectoryEntry gpuArenaEntry{};
    ReadbackBufferSlice(
        ctx,
        dir.DirectoryGpuResourceForTesting(),
        D3D12_RESOURCE_STATE_COMMON,
        kRawPageIdx * sizeof(cache::PageDirectoryEntry),
        &gpuArenaEntry,
        sizeof(gpuArenaEntry));
    CHECK(cache::DecodePageDirectoryCopyIndex(gpuArenaEntry.copyIndexAndFlags) >= 2u);
    CHECK(!cache::IsPageDirectoryEntryReadOnly(gpuArenaEntry.copyIndexAndFlags));

    if (dir.MappedFaultBufferForTesting() != nullptr) {
        cache::PageDirectoryEntry faultMappedEntry{};
        CHECK(dir.LookupPageEntry(kFaultPageIdx, faultMappedEntry));
        CHECK(cache::DecodePageDirectoryCopyIndex(faultMappedEntry.copyIndexAndFlags) >= 2u);
    }

    // Simulate a BVH write between two CPU updates in the same page.
    const uint32_t gpuOnlyWord = 0xA123B456u;
    cache::PageDirectoryEntry rawEntry{};
    CHECK(dir.LookupPageEntry(kRawPageIdx, rawEntry));
    ID3D12Resource* arenaGpu = dir.ArenaGpuResourceForTesting(0u);
    CHECK(arenaGpu != nullptr);
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;
        auto desc = arenaGpu->GetDesc();
        desc.Width = sizeof(gpuOnlyWord);
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> upload;
        CHECK_HR(ctx.device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, IID_PPV_ARGS(upload.GetAddressOf())));
        void* data = nullptr;
        const D3D12_RANGE noRead{0u, 0u};
        CHECK_HR(upload->Map(0u, &noRead, &data));
        std::memcpy(data, &gpuOnlyWord, sizeof(gpuOnlyWord));
        upload->Unmap(0u, nullptr);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {arenaGpu, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST};
        ctx.directList->ResourceBarrier(1u, &barrier);
        ctx.directList->CopyBufferRegion(arenaGpu, uint64_t{rawEntry.byteOffsetInCopy} + 132u,
                                         upload.Get(), 0ull, sizeof(gpuOnlyWord));
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        ctx.directList->ResourceBarrier(1u, &barrier);
        ctx.ExecuteAndWait(ctx.directQueue.Get(), ctx.directList.Get(), ctx.directAlloc.Get());
    }

    // Mutate 2 dwords in fake title memory and verify incremental Compute-queue sync.
    const uint32_t patched0 = 0x11223344u;
    const uint32_t patched1 = 0x55667788u;
    std::memcpy(fakeMem.pages[kRawPageAddr].data() + 128u, &patched0, sizeof(patched0));
    std::memcpy(fakeMem.pages[kRawPageAddr].data() + 4096u, &patched1, sizeof(patched1));
    const uint64_t mergedBefore = dir.SnapshotStats().arenaDwordsMerged;
    const uint32_t refreshed = dir.RefreshArenaPages(kRawPageIdx, kRawPageIdx + 1ull, 2ull);
    CHECK(refreshed == 1u);
    CHECK(dir.SnapshotStats().arenaDwordsMerged - mergedBefore == 2ull);
    CHECK_HR(dir.RecordSync(ctx.computeList.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE, &keepAlive));
    ctx.ExecuteAndWait(ctx.computeQueue.Get(), ctx.computeList.Get(), ctx.computeAlloc.Get());
    ctx.AssertNoDebugErrors();

    // Verify GPU arena buffer received the 2 merged dwords!
    {
        uint32_t read0[2]{};
        uint32_t read1 = 0u;
        ReadbackBufferSlice(
            ctx,
            arenaGpu,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            uint64_t{rawEntry.byteOffsetInCopy} + 128u,
            read0,
            sizeof(read0));
        ReadbackBufferSlice(
            ctx,
            arenaGpu,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            uint64_t{rawEntry.byteOffsetInCopy} + 4096u,
            &read1,
            sizeof(read1));
        CHECK(read0[0] == patched0);
        CHECK(read0[1] == gpuOnlyWord);
        CHECK(read1 == patched1);
    }

    // Verify PopulatedResources snapshot & runtime wiring gate.
    auto snap = dir.SnapshotPopulatedResources();
    CHECK(snap != nullptr && snap->HasPopulatedBacking());
    CHECK(!dir.IsProductionReady());
    dir.SetRuntimeWiringReady(true);
    CHECK(dir.CanEnableSlotMemoryPsoCreation());
    CHECK(dir.IsProductionReady());

    // Unmap arena page and unregister title buffer -> entries cleared back to 0.
    CHECK(dir.UnmapArenaPage(kRawPageIdx));
    cache::PageDirectoryEntry clearedArena{};
    CHECK(!dir.LookupPageEntry(kRawPageIdx, clearedArena));
    CHECK(dir.UnregisterTitleBuffer(titleBuf.Get()));
    for (uint64_t i = 0u; i < 4u; ++i) {
        cache::PageDirectoryEntry e{};
        CHECK(!dir.LookupPageEntry(kTitleBufPage + i, e));
    }

    // UnregisterHeap releases DynamicTableLease keep-alive.
    dir.UnregisterHeap(viewHeap.Get());
    CHECK(leaseDestroyed.load() == 1u);

    // Shutdown cleanly drops all state and resets readiness.
    dir.Shutdown();
    CHECK(!dir.IsInitialized());
    CHECK(!dir.CanEnableSlotMemoryPsoCreation());
    CHECK(!dir.IsProductionReady());
    ctx.AssertNoDebugErrors();
}

} // namespace

int main()
{
    WarpContext ctx{};
    InitWarpContext(ctx);
    TestEmptyDirectoryCannotActivate(ctx);
    TestRealPageDirectoryLifecycle(ctx);
    std::printf("scarlett_translated_page_directory_test: ALL PASS\n");
    return 0;
}
