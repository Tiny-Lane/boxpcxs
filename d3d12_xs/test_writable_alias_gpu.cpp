#include "core/d3d12_xs_internal.h"
#include "core/cmdlist/cmdlist_core_internal.h"
#include "core/queue_state/queue_state_internal.h"
#include "core/uma/uma_buffer_refresh.h"
#include "memory/scarlett_texture_readback.h"
#include "memory/scarlett_writable_buffer_initialization.h"
#include "memory/scarlett_writable_buffer_publication.h"
#include "memory/scarlett_writable_buffer_tiles.h"
#include "memory/scarlett_writable_buffer_use.h"
#include "../common/scarlett_page_mapping_abi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <d3dcompiler.h>
#include <dxcapi.h>
#include <exception>
#include <memory>
#include <numeric>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace pc_compat;
using namespace pc_compat::d3d12_internal;
using Microsoft::WRL::ComPtr;
using mapped_identity::PhysicalLayoutLease;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "FAIL writable alias GPU oracle line %d: %s\n", __LINE__, #condition); \
    return false; \
} } while (false)

constexpr UINT64 kPage = 65536ull;
constexpr UINT64 kFamilyBytes = 6ull * kPage;
constexpr size_t kPhysicalPageCount = 9u;
constexpr size_t kLeft = 0u;
constexpr size_t kBridge = 1u;
constexpr size_t kRight = 2u;
constexpr size_t kJoin = 3u;
constexpr size_t kSink = 4u;
constexpr UINT64 kSharedWordOffset = 2ull * kPage + 0x120ull;
constexpr UINT64 kBridgeWordOffset = kSharedWordOffset - 2ull * kPage;
constexpr std::array<uint32_t, 4u> kGpuMarker{0x007FFBA1u, 0x8EF403BBu, 0xF3AC2282u, 0x0AE0AABCu};
constexpr UINT64 kArgumentOffset = 0x1200ull;
constexpr UINT64 kCountOffset = 0x1600ull;
constexpr std::array<D3D12_DISPATCH_ARGUMENTS, 3u> kCpuIndirectArgs{{{1u, 1u, 1u}, {2u, 1u, 1u}, {3u, 1u, 1u}}};

struct PhysicalWindowDesc {
    std::array<size_t, 4u> pages;
    ULONG_PTR pageCount;
    UINT64 width;
    UINT64 nativeOrigin;
};

// The left view is scattered. The right view is reachable from it only via
// the bridge. Page 1 is outside the family and page 8 is a remap replacement.
constexpr std::array kWindows{
    PhysicalWindowDesc{{0u, 2u, 4u, 0u}, 3u, 3ull * kPage, 0ull},
    PhysicalWindowDesc{{4u, 5u, 6u, 7u}, 4u, 4ull * kPage, 2ull * kPage},
    PhysicalWindowDesc{{6u, 7u, 0u, 0u}, 2u, 2ull * kPage - 16ull, 4ull * kPage},
    PhysicalWindowDesc{{2u, 4u, 0u, 0u}, 2u, 2ull * kPage - 32ull, kPage},
    PhysicalWindowDesc{{1u, 0u, 0u, 0u}, 1u, kPage, 0ull},
};

D3D12_RESOURCE_DESC BufferDesc(UINT64 bytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) noexcept
{
    return {D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN,
            {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
}

constexpr D3D12_HEAP_PROPERTIES Heap(D3D12_HEAP_TYPE type) noexcept
{
    return {type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
}

HRESULT CreateBuffer(ID3D12Device& device, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
    const D3D12_RESOURCE_DESC& desc, ComPtr<ID3D12Resource>& out) noexcept
{
    const auto heap = Heap(type);
    return device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
        IID_PPV_ARGS(out.GetAddressOf()));
}

class PhysicalFixture final {
public:
    ~PhysicalFixture()
    {
        for (size_t i = 0; i < windows_.size(); ++i) CloseWindow(i);
        if (pageCount_) free_(pageCount_, pages_.data());
        if (module_) FreeLibrary(module_);
    }

    bool Load()
    {
        module_ = LoadLibraryW(L"..\\..\\xmem\\build\\xmem.dll");
        if (!module_) return false;
        reserve_ = std::bit_cast<Reserve>(GetProcAddress(module_, "XMemVirtualAlloc"));
        allocate_ = std::bit_cast<Allocate>(GetProcAddress(module_, "XMemAllocatePhysicalPages"));
        map_ = std::bit_cast<Map>(GetProcAddress(module_, "XMemMapPhysicalPages"));
        free_ = std::bit_cast<Free>(GetProcAddress(module_, "XMemFreePhysicalPages"));
        return reserve_ && allocate_ && map_ && free_ &&
            GetProcAddress(module_, "XMemCompatAcquireDirectPhysicalLayoutLease");
    }

    bool AllocatePages(size_t pageCount = kPhysicalPageCount)
    {
        pages_.resize(pageCount);
        ULONG_PTR count = pages_.size();
        if (!allocate_(kXbox64K | PAGE_READWRITE, &count, pages_.data())) return false;
        pageCount_ = count;
        return count == pages_.size();
    }

    bool OpenWindow(size_t index)
    {
        const auto& desc = kWindows[index];
        return OpenWindow(index, std::span{desc.pages}.first(desc.pageCount));
    }

    bool OpenWindow(size_t index, std::span<const size_t> pageIndices)
    {
        void*& window = windows_[index];
        if (window || pageIndices.empty()) return false;
        std::vector<ULONG_PTR> mapping;
        mapping.reserve(pageIndices.size());
        for (const auto pageIndex : pageIndices) mapping.push_back(pages_.at(pageIndex));
        window = reserve_(nullptr, mapping.size() * kPage, MEM_RESERVE | kXbox64K, 0x21ull, PAGE_READWRITE);
        if (!window) return false;
        windowPageCounts_[index] = mapping.size();
        return map_(window, mapping.size(), mapping.data()) == window;
    }

    bool CloseWindow(size_t index) noexcept
    {
        void*& window = windows_[index];
        if (!window) return true;
        if (map_(window, windowPageCounts_[index], nullptr) != window ||
            !VirtualFree(window, 0u, MEM_RELEASE)) return false;
        window = nullptr;
        return true;
    }

    bool RemapPage(size_t window, size_t offset, size_t physical) noexcept
    {
        auto* const address = Data(window) + offset * kPage;
        return map_(address, 1u, pages_.data() + physical) == address;
    }

    bool ReportUnchangedMapping(size_t index, page_mapping::ChangedRangeFn report, void* context) const noexcept
    {
        using namespace page_mapping;
        const auto update = std::bit_cast<UpdateGpuPageMappingsFn>(
            GetProcAddress(module_, "XMemCompatUpdateGpuPageMappingsV2"));
        const ScarlettVmMappingOp operation{kIncrementing, 0u, 1u};
        const ScarlettVmRange range{Va(index), 1u, 0u, &operation};
        return update && update(1u, &range, Va(index), 1u, 0u, nullptr, nullptr, report, context);
    }

    std::byte* Data(size_t index) const noexcept { return static_cast<std::byte*>(windows_[index]); }
    UINT64 Va(size_t index) const noexcept { return reinterpret_cast<UINT64>(Data(index)); }

private:
    using Reserve = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
    using Allocate = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using Map = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    using Free = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    static constexpr DWORD kXbox64K = 0x20400000u;

    HMODULE module_ = nullptr;
    Reserve reserve_ = nullptr;
    Allocate allocate_ = nullptr;
    Map map_ = nullptr;
    Free free_ = nullptr;
    std::vector<ULONG_PTR> pages_;
    std::array<void*, kWindows.size()> windows_{};
    std::array<size_t, kWindows.size()> windowPageCounts_{};
    ULONG_PTR pageCount_ = 0u;
};

struct FamilyFixture {
    ID3D12Device& device;
    PhysicalFixture& physical;
    const std::shared_ptr<ScarlettResourceAddressRegistry> registry = ScarlettResourceAddressRegistry::Create();
    ScarlettDevice titleDevice{};
    std::array<ComPtr<ID3D12Resource>, kWindows.size()> views{};
    std::vector<std::byte> expected = std::vector<std::byte>(kFamilyBytes);

    FamilyFixture(ID3D12Device& device, PhysicalFixture& physical) : device(device), physical(physical)
    {
        titleDevice.desktop = &device;
        titleDevice.resourceRegistry = registry;
        titleDevice.vramBudget = std::make_shared<ScarlettVramBudget>();
        titleDevice.lifecycleState = std::make_shared<ResourceLifecycleState>(device, registry);
        titleDevice.lifecycleState->vramBudget = titleDevice.vramBudget;
    }

    bool CreateDeferred(size_t index)
    {
        const auto& window = kWindows[index];
        CHECK(registry && physical.Data(index));
        const auto titleDesc = BufferDesc(window.width, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        CHECK(SUCCEEDED(ScarlettDevice::CreateUmaResource(&titleDevice, physical.Data(index), &titleDesc,
            IID_PPV_ARGS(views[index].GetAddressOf()), "0x428")));
        CHECK(ScarlettResource::TryFromResource(views[index].Get()) &&
              !ScarlettResource::UnwrapIfMaterialized(views[index].Get()));
        return true;
    }

    bool InitializeColdFamily()
    {
        for (size_t i = kLeft; i <= kRight; ++i) CHECK(physical.OpenWindow(i) && CreateDeferred(i));
        for (size_t i = 0u; i < expected.size(); ++i) {
            expected[i] = static_cast<std::byte>((i / kPage * 71u + i * 13u + (i >> 8u) * 3u + 0x5Bu) & 255u);
        }
        // Wrong offsets and stale title bytes still describe bounded work.
        // The consumer can distinguish them without issuing a runaway dispatch.
        constexpr UINT oneRecord = 1u;
        for (const UINT64 origin : {0ull, kWindows[kBridge].nativeOrigin}) {
            std::memcpy(expected.data() + origin + kArgumentOffset, kCpuIndirectArgs.data(), sizeof(kCpuIndirectArgs));
        }
        for (const UINT64 origin : {0ull, kWindows[kRight].nativeOrigin}) {
            std::memcpy(expected.data() + origin + kCountOffset, &oneRecord, sizeof(oneRecord));
        }
        std::memcpy(physical.Data(kLeft), expected.data(), static_cast<size_t>(kWindows[kLeft].width));
        std::memcpy(physical.Data(kBridge) + kPage, expected.data() + 3ull * kPage, 3ull * kPage);
        const auto before = titleDevice.vramBudget->SnapshotStats();
        CHECK(before.liveUmaL1Bytes == 0ull &&
              before.liveLazyDeferredUmaBytes == kWindows[kLeft].width + kWindows[kBridge].width + kWindows[kRight].width);
        // Starting from the non-overlapping end requires transitive discovery.
        auto* parent = ScarlettResource::Unwrap(views[kRight].Get());
        CHECK(parent && parent->GetDesc().Width == kFamilyBytes);
        for (size_t i = kLeft; i <= kRight; ++i) CHECK(CheckWindow(i, parent));
        CHECK(GetWritableBufferBackingLayout(*parent));
        const auto desc = parent->GetDesc();
        const UINT64 allocationBytes = device.GetResourceAllocationInfo(0u, 1u, &desc).SizeInBytes;
        const auto after = titleDevice.vramBudget->SnapshotStats();
        CHECK(allocationBytes && allocationBytes != UINT64_MAX &&
              after.liveUmaL1Bytes == allocationBytes && after.liveLazyDeferredUmaBytes == 0ull);
        std::puts("PASS: title UMA creation publishes one native allocation and retires the deferred charges");
        return true;
    }

    bool CheckWindow(size_t index, ID3D12Resource* parent) const
    {
        auto* proxy = ScarlettResource::TryFromResource(views[index].Get());
        UINT64 offset = 0ull;
        CHECK(proxy && proxy->EnsureNative() == parent && proxy->HasBufferProjection() &&
              proxy->GetDesc().Width == kWindows[index].width &&
              proxy->TranslateBufferRange(offset, kWindows[index].width) && offset == kWindows[index].nativeOrigin);
        ScarlettResourceAddressRegistry::SpanMetadata binding{};
        CHECK(registry->TryPeekBufferMetadataAtAddress(parent, physical.Va(index), binding,
            proxy->BufferProjectionToken()) && binding.isProjectedBuffer &&
            binding.nativeBaseOffset == kWindows[index].nativeOrigin && binding.backingBytes == kWindows[index].width);
        return true;
    }

    ID3D12Resource* Parent() const noexcept { return ScarlettResource::UnwrapIfMaterialized(views[kRight].Get()); }
};

bool EnableAsyncInitialUploads(FamilyFixture& fixture)
{
    fixture.titleDevice.umaUploader = ScarlettUmaUploader::Create(&fixture.device);
    CHECK(fixture.titleDevice.umaUploader);
    uma_upload::RegisterAsyncImmediateUploader(fixture.titleDevice.umaUploader);
    return true;
}

struct Queue {
    ComPtr<ID3D12CommandQueue> native;
    std::unique_ptr<ScarlettCommandSubmission> submission;

    bool Initialize(ID3D12Device& device, D3D12_COMMAND_LIST_TYPE type)
    {
        const D3D12_COMMAND_QUEUE_DESC desc{type, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        CHECK(SUCCEEDED(device.CreateCommandQueue(&desc, IID_PPV_ARGS(native.GetAddressOf()))));
        submission = std::make_unique<ScarlettCommandSubmission>(native.Get());
        return true;
    }

    bool WaitOn(Queue& source, UINT64 value)
    {
        const auto fence = source.submission->ReferenceCompletionFence();
        CHECK(value && fence && SUCCEEDED(native->Wait(fence.Get(), value)));
        return true;
    }
};

struct ReleaseRecording {
    void operator()(ScarlettCommandList* list) const noexcept { ScarlettCommandList::Release(list); }
};

struct Recording {
    ComPtr<ID3D12CommandAllocator> allocator;
    std::unique_ptr<ScarlettCommandList, ReleaseRecording> list;

    bool Open(FamilyFixture& fixture, D3D12_COMMAND_LIST_TYPE type)
    {
        ComPtr<ID3D12GraphicsCommandList> desktop;
        CHECK(SUCCEEDED(fixture.device.CreateCommandAllocator(type, IID_PPV_ARGS(allocator.GetAddressOf()))) &&
              SUCCEEDED(fixture.device.CreateCommandList(0u, type, allocator.Get(), nullptr, IID_PPV_ARGS(&desktop))));
        list.reset(new ScarlettCommandList(std::move(desktop), allocator.Get(), false, nullptr));
        list->titleListType = type;
        CHECK(list->stream.Initialize(GetScarlettCommandListVTable(type == D3D12_COMMAND_LIST_TYPE_DIRECT,
            type != D3D12_COMMAND_LIST_TYPE_COPY, false), 64u));
        list->resourceRegistry = fixture.registry;
        return true;
    }

    void Copy(ID3D12Resource* dst, UINT64 dstOffset, ID3D12Resource* src, UINT64 srcOffset, UINT64 bytes)
    {
        ScarlettCommandList::CopyBufferRegionX(list.get(), dst, dstOffset, src, srcOffset, bytes);
    }

    HRESULT Submit(Queue& queue, std::span<const PhysicalLayoutLease> layouts, UINT64& fence,
        DeferredCompletionOptions completion = {}, bool* executed = nullptr)
    {
        ID3D12CommandList* const lists[]{list->desktop.Get()};
        std::vector<IUnknown*> retained{allocator.Get(), reinterpret_cast<IUnknown*>(list.get())};
        for (const auto& resource : list->transferResources) retained.push_back(resource.Get());
        const SubmissionLayoutAdmission admission{.writableBufferOwnership = list->writableBufferOwnership};
        return queue.submission->ExecuteWithCompletion(1u, lists, std::move(completion), &fence, retained,
            false, false, nullptr, executed, 0u, {}, layouts, admission);
    }

    bool Close() { return SUCCEEDED(ScarlettCommandList::Close(list.get())); }
};

bool MakeUpload(ID3D12Device& device, std::span<const std::byte> payload, ComPtr<ID3D12Resource>& out)
{
    CHECK(SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
        BufferDesc(payload.size()), out)));
    constexpr D3D12_RANGE noRead{};
    void* mapped = nullptr;
    CHECK(SUCCEEDED(out->Map(0u, &noRead, &mapped)) && mapped);
    std::memcpy(mapped, payload.data(), payload.size());
    const D3D12_RANGE written{0u, payload.size()};
    out->Unmap(0u, &written);
    return true;
}

bool CheckReadback(ID3D12Resource& readback, std::span<const std::byte> expected)
{
    const D3D12_RANGE range{0u, expected.size()};
    void* mapped = nullptr;
    CHECK(SUCCEEDED(readback.Map(0u, &range, &mapped)) && mapped);
    const bool same = std::memcmp(mapped, expected.data(), expected.size()) == 0;
    if (!same) {
        const auto* actual = static_cast<const std::byte*>(mapped);
        size_t first = 0u;
        while (actual[first] == expected[first]) ++first;
        std::fprintf(stderr, "GPU readback mismatch at byte %zu (expected %02x, got %02x)\n",
            first, std::to_integer<unsigned>(expected[first]), std::to_integer<unsigned>(actual[first]));
    }
    constexpr D3D12_RANGE noWrite{};
    readback.Unmap(0u, &noWrite);
    CHECK(same);
    return true;
}

bool RunSkinningLayoutOracle(ID3D12Device& device, bool writerFirst)
{
    // Recreate the four windows from the failed skinning dispatch. The 8 MiB
    // peer has three PFN spans and the middle peer stops inside its last page.
    struct Window {
        UINT64 origin;
        UINT64 bytes;
    };
    constexpr std::array windows{
        Window{0x000000ull, 0x800000ull}, Window{0x750000ull, 0xC00000ull},
        Window{0x800000ull, 0x5A42D2ull}, Window{0xDB0000ull, 0x400000ull},
    };
    constexpr UINT64 backingBytes = windows[kBridge].origin + windows[kBridge].bytes;
    std::vector<size_t> pages(backingBytes / kPage);
    for (size_t i = 0u; i < pages.size(); ++i) {
        pages[i] = i + (i >= 9u ? 3u : 0u) + (i >= 0x75u ? 5u : 0u);
    }

    PhysicalFixture physical;
    CHECK(physical.Load() && physical.AllocatePages(pages.back() + 1u));
    FamilyFixture fixture{device, physical};
    std::vector<std::byte> expected(backingBytes);
    for (size_t page = 0u; page < pages.size(); ++page) {
        std::fill_n(expected.data() + page * kPage, kPage, static_cast<std::byte>(page & 255u));
    }
    auto order = std::array{kLeft, kBridge, kRight, kJoin};
    if (writerFirst) std::swap(order[0], order[1]);
    for (size_t index : order) {
        const auto& [origin, bytes] = windows[index];
        const auto mapping = std::span(pages).subspan(origin / kPage, (bytes + kPage - 1ull) / kPage);
        CHECK(physical.OpenWindow(index, mapping));
        std::memcpy(physical.Data(index), expected.data() + origin, static_cast<size_t>(bytes));
        const auto desc = BufferDesc(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        CHECK(SUCCEEDED(ScarlettDevice::CreateUmaResource(&fixture.titleDevice, physical.Data(index), &desc,
            IID_PPV_ARGS(fixture.views[index].GetAddressOf()), "0x428")));
        CHECK(!ScarlettResource::UnwrapIfMaterialized(fixture.views[index].Get()));
    }
    auto* const backing = ScarlettResource::Unwrap(fixture.views[order.front()].Get());
    CHECK(backing && backing->GetDesc().Width == backingBytes);
    const std::array layouts{GetWritableBufferBackingLayout(*backing)};
    CHECK(layouts.front());
    for (size_t index : order) {
        const auto* proxy = ScarlettResource::TryFromResource(fixture.views[index].Get());
        CHECK(proxy);
        const auto binding = proxy->SnapshotNativeBufferBinding();
        CHECK(binding.native.Get() == backing && binding.origin == windows[index].origin &&
              binding.logicalBytes == windows[index].bytes);
    }

    const auto marker = std::as_bytes(std::span(kGpuMarker));
    ComPtr<ID3D12Resource> upload;
    Queue producer, consumer;
    Recording write;
    CHECK(MakeUpload(device, marker, upload) && producer.Initialize(device, D3D12_COMMAND_LIST_TYPE_DIRECT) &&
          consumer.Initialize(device, D3D12_COMMAND_LIST_TYPE_COPY) && write.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    for (UINT64 offset : {0x120ull, 0xB0120ull, 0x660120ull}) {
        write.Copy(fixture.views[kBridge].Get(), offset, upload.Get(), 0ull, marker.size());
        std::memcpy(expected.data() + windows[kBridge].origin + offset, marker.data(), marker.size());
    }
    UINT64 fence = 0ull;
    CHECK(write.Close() && SUCCEEDED(write.Submit(producer, layouts, fence)) && consumer.WaitOn(producer, fence));

    std::array<ComPtr<ID3D12Resource>, windows.size()> readbacks;
    Recording read;
    CHECK(read.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    for (size_t index : order) {
        const UINT64 bytes = windows[index].bytes;
        CHECK(SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
            BufferDesc(bytes), readbacks[index])));
        read.Copy(readbacks[index].Get(), 0ull, fixture.views[index].Get(), 0ull, bytes);
    }
    CHECK(read.Close() && SUCCEEDED(read.Submit(consumer, layouts, fence)) && fence &&
          SUCCEEDED(consumer.submission->Wait(fence)));
    for (size_t index : order) {
        const auto& [origin, bytes] = windows[index];
        CHECK(CheckReadback(*readbacks[index].Get(), std::span(expected).subspan(origin, bytes)));
    }
    std::printf("PASS: skinning layout shares one backing and reads all four windows (%s first)\n",
        writerFirst ? "writer" : "peer");
    return true;
}

bool WriteGpuMarker(FamilyFixture& fixture, Queue& producer, UINT64& fence)
{
    const auto data = std::as_bytes(std::span(kGpuMarker));
    ComPtr<ID3D12Resource> source;
    CHECK(MakeUpload(fixture.device, data, source));
    Recording record;
    CHECK(record.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    record.Copy(fixture.views[kBridge].Get(), kBridgeWordOffset, source.Get(), 0ull, data.size());
    CHECK(record.Close());
    const std::array layouts{GetWritableBufferBackingLayout(*fixture.Parent())};
    CHECK(layouts.front() && SUCCEEDED(record.Submit(producer, layouts, fence)) && fence);
    std::memcpy(fixture.expected.data() + kSharedWordOffset, data.data(), data.size());
    // The upload source is a native staging buffer. The texture/buffer
    // recorder retains it with the submitted list until the copy completes.
    return true;
}

bool RunCrossQueueOracle(FamilyFixture& fixture, Queue& producer, Queue& consumer)
{
    const auto* const titleMarker = fixture.physical.Data(kLeft) + kSharedWordOffset;
    std::array<std::byte, sizeof(kGpuMarker)> before{};
    std::memcpy(before.data(), titleMarker, before.size());
    UINT64 produced = 0ull;
    CHECK(WriteGpuMarker(fixture, producer, produced) && consumer.WaitOn(producer, produced));
    CHECK(fixture.physical.OpenWindow(kSink));
    constexpr int canary = 0xA7;
    constexpr UINT64 sinkOffset = 132ull;
    constexpr UINT64 rowStart = kSharedWordOffset - 4ull;
    constexpr UINT64 rowBytes = 24ull;
    std::memset(fixture.physical.Data(kSink), canary, kPage);

    ComPtr<ID3D12Resource> sink, fullReadback;
    const auto sinkDesc = BufferDesc(kPage);
    CHECK(SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, sinkDesc, sink)) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(kFamilyBytes), fullReadback)) &&
          SUCCEEDED(ScarlettResource::Wrap(sink.Get(), fixture.physical.Va(kSink), kPage, true,
              IID_PPV_ARGS(fixture.views[kSink].GetAddressOf()), fixture.registry, &sinkDesc)));

    Recording record;
    // Use the other producer-visible desktop queue for normal title readback.
    CHECK(record.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    record.Copy(fullReadback.Get(), 0ull, fixture.views[kLeft].Get(), 0ull, 3ull * kPage);
    record.Copy(fullReadback.Get(), 3ull * kPage, fixture.views[kBridge].Get(), kPage, 3ull * kPage);
    record.Copy(fixture.views[kSink].Get(), sinkOffset, fixture.views[kLeft].Get(), rowStart, rowBytes);
    CHECK(record.Close());
    const auto placed = RecordedPlacedBufferReadbacks(record.list.get());
    CHECK(placed.size() == 1u && placed.front().destinationOffset == sinkOffset && placed.front().rowBytes == rowBytes);
    ComPtr<ID3D12Fence> publicationFence;
    CHECK(SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&publicationFence))));
    DeferredCompletionOptions completion{};
    completion.waitForCpuVisibility = true;
    completion.publication = {publicationFence, 1ull, std::make_shared<std::atomic<HRESULT>>(S_OK)};
    completion.onGpuComplete = CompletionCallback::Create([write = placed.front()](HRESULT hr) noexcept {
        return SUCCEEDED(hr) ? write.Publish() : hr;
    });
    UINT64 fence = 0ull;
    const std::array layouts{GetWritableBufferBackingLayout(*fixture.Parent())};
    CHECK(layouts.front() && SUCCEEDED(record.Submit(consumer, layouts, fence, std::move(completion))) &&
          fence && publicationFence->GetCompletedValue() == 1ull);
    CHECK(CheckReadback(*fullReadback.Get(), fixture.expected));
    CHECK(std::memcmp(titleMarker, before.data(), before.size()) == 0);

    std::vector<std::byte> expectedTitle(kPage, std::byte{canary});
    std::memcpy(expectedTitle.data() + sinkOffset, fixture.expected.data() + rowStart, rowBytes);
    CHECK(std::memcmp(fixture.physical.Data(kSink), expectedTitle.data(), expectedTitle.size()) == 0);
    std::puts("PASS: cross-queue GPU writes reach a transitive scattered alias and publish exact title bytes");
    return true;
}

bool RunExactStandaloneJoinOracle(FamilyFixture& fixture)
{
    constexpr UINT64 width = kPage - 16ull;
    constexpr UINT64 offset = 0x120u;
    constexpr std::array<UINT, 1> gpuValue{0x8f2371bau};
    const auto marker = std::as_bytes(std::span(gpuValue));
    const auto desc = BufferDesc(width, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE,
        D3D12_MEMORY_POOL_L0, 1u, 1u};
    CHECK(fixture.physical.AllocatePages() && fixture.physical.OpenWindow(kSink));
    std::memset(fixture.physical.Data(kSink), 0x51, kPage);
    const XMemCompatPhysicalAliasQuery window{fixture.physical.Va(kSink), width};
    PhysicalLayoutLease originalLayout;
    UINT64 generation = 0ull;
    CHECK(mapped_identity::TryGetStableMappingGeneration(generation) &&
          mapped_identity::AcquireDirectPhysicalLayoutLease({&window, 1u}, generation, originalLayout) == S_OK);
    ComPtr<ID3D12Resource> original, oldTitle, newTitle, remappedTitle, upload, readback;
    CHECK(SUCCEEDED(fixture.device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
              D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&original))) &&
          SUCCEEDED(TrackWritableBufferUses(*original.Get(), originalLayout)) &&
          SUCCEEDED(ScarlettResource::Wrap(original.Get(), window.startTitleVa, kPage, true,
              IID_PPV_ARGS(&oldTitle), fixture.registry, &desc)) &&
          MakeUpload(fixture.device, marker, upload) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(marker.size()), readback)));
    Queue copy;
    Recording write;
    UINT64 fence = 0ull;
    CHECK(copy.Initialize(fixture.device, D3D12_COMMAND_LIST_TYPE_COPY) &&
          write.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    // Native GPU write deliberately keeps CPU bytes stale.
    write.list->desktop->CopyBufferRegion(original.Get(), offset, upload.Get(), 0u, marker.size());
    CHECK(write.Close() && SUCCEEDED(write.Submit(copy, {&originalLayout, 1u}, fence)) &&
          SUCCEEDED(copy.submission->Wait(fence)));
    CHECK(std::memcmp(fixture.physical.Data(kSink) + offset, marker.data(), marker.size()) != 0);
    const auto createDeferred = [&](ComPtr<ID3D12Resource>& title) {
        return SUCCEEDED(ScarlettDevice::CreateUmaResource(&fixture.titleDevice, fixture.physical.Data(kSink),
            &desc, IID_PPV_ARGS(title.GetAddressOf()), "0x428")) &&
            !ScarlettResource::UnwrapIfMaterialized(title.Get());
    };
    CHECK(createDeferred(newTitle));
    const auto* oldProxy = ScarlettResource::TryFromResource(oldTitle.Get());
    auto* newProxy = ScarlettResource::TryFromResource(newTitle.Get());
    CHECK(oldProxy && newProxy && oldProxy->TitleRegistrationToken() != newProxy->TitleRegistrationToken() &&
          newProxy->EnsureNative() == original.Get());
    ScarlettResourceAddressRegistry::ResolvedEntry binding;
    CHECK(fixture.registry->ResolveBufferRegistration(newProxy->TitleRegistrationToken(), binding));
    const auto joinedLayout = GetWritableBufferRegistrationLayout(binding);
    CHECK(joinedLayout && binding.nativeBaseOffset == 0ull && binding.backingBytes == width);
    const UINT64 originalToken = oldProxy->TitleRegistrationToken();
    {
        ScarlettResourceAddressRegistry::ResolvedEntry originalBinding;
        CHECK(fixture.registry->ResolveBufferRegistration(originalToken, originalBinding) &&
              !originalBinding.isProjectedBuffer && originalBinding.backingBytes == kPage &&
              GetWritableBufferRegistrationLayout(originalBinding) == originalLayout);
        originalBinding.backingBytes = width;
        CHECK(!GetWritableBufferRegistrationLayout(originalBinding));
        originalBinding.backingBytes = kPage;
        originalBinding.token = binding.token;
        CHECK(!GetWritableBufferRegistrationLayout(originalBinding));
    }
    {
        Recording bounded;
        CHECK(bounded.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
        const ComputeBufferAliasWriter writer{original.Get(), offset, offset + marker.size()};
        ID3D12Resource* const resources[]{original.Get()};
        PrepareSelectiveComputeUavReadbacks(bounded.list.get(), {&writer, 1u}, resources);
        const auto recorded = RecordedPlacedBufferReadbacks(bounded.list.get());
        for (const UINT64 token : {originalToken, binding.token}) {
            CHECK(std::any_of(recorded.begin(), recorded.end(), [&](const auto& rb) {
                return rb.selectiveRegistrationToken == token && rb.SelectiveNativeOffset() == offset &&
                    rb.destinationOffset == offset && rb.rowBytes == marker.size();
            }));
        }
        CHECK(bounded.Close());
    }
    oldTitle.Reset();
    ScarlettResourceAddressRegistry::ResolvedEntry retired;
    CHECK(!fixture.registry->ResolveBufferRegistration(originalToken, retired));
    Recording read;
    CHECK(read.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    read.Copy(readback.Get(), 0ull, newTitle.Get(), offset, marker.size());
    const std::array layouts{originalLayout, joinedLayout};
    CHECK(read.Close() && SUCCEEDED(read.Submit(copy, layouts, fence)) &&
          SUCCEEDED(copy.submission->Wait(fence)) && CheckReadback(*readback.Get(), marker));
    CHECK(fixture.physical.RemapPage(kSink, 0u, 8u));
    const XMemCompatPhysicalLayoutLease* const oldLease = originalLayout.get();
    CHECK(mapped_identity::WithPhysicalLayoutLeases({&oldLease, 1u},
              [](void*) noexcept -> HRESULT { return S_OK; }, nullptr) == HRESULT_FROM_WIN32(ERROR_RETRY) &&
          createDeferred(remappedTitle) &&
          ScarlettResource::Unwrap(remappedTitle.Get()) != original.Get());
    std::puts("PASS: exact same-VA CUSTOM join preserves GPU bytes and rejects reuse after remap");
    return true;
}

bool RunLateJoinOracle(FamilyFixture& fixture, Queue& consumer)
{
    constexpr auto window = kWindows[kJoin];
    constexpr UINT64 markerOffset = kSharedWordOffset - window.nativeOrigin;
    constexpr size_t rounds = 6u;
    const auto baseLayout = GetWritableBufferBackingLayout(*fixture.Parent());
    const auto initialBudget = fixture.titleDevice.vramBudget->SnapshotStats();
    ComPtr<ID3D12Fence> progress;
    CHECK(baseLayout && SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&progress))));
    const std::unique_ptr<void, decltype(&CloseHandle)> done(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    CHECK(done);
    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> titleQueue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, D3D12_COMMAND_LIST_TYPE_COPY, consumer.native, {}},
        ScarlettCommandQueue::Release);
    const auto wait = [&](UINT64 value) {
        return SUCCEEDED(progress->SetEventOnCompletion(value, done.get())) &&
            WaitForSingleObject(done.get(), 5000u) == WAIT_OBJECT_0;
    };
    for (size_t i = 0u; i < rounds; ++i) {
        CHECK(fixture.physical.OpenWindow(kJoin) && fixture.CreateDeferred(kJoin));
        CHECK(fixture.CheckWindow(kJoin, fixture.Parent()));
        const auto budget = fixture.titleDevice.vramBudget->SnapshotStats();
        CHECK(budget.liveUmaL1Bytes == initialBudget.liveUmaL1Bytes &&
              budget.liveLazyDeferredUmaBytes == initialBudget.liveLazyDeferredUmaBytes);
        ScarlettResourceAddressRegistry::ResolvedEntry entry;
        const auto* proxy = ScarlettResource::TryFromResource(fixture.views[kJoin].Get());
        CHECK(fixture.registry->ResolveBufferRegistration(proxy->TitleRegistrationToken(), entry));
        const auto joinedLayout = GetWritableBufferRegistrationLayout(entry);
        CHECK(joinedLayout && joinedLayout != baseLayout);
        entry = {};
        const auto expected = std::span(fixture.expected).subspan(window.nativeOrigin, window.width);
        // The producer's GPU-only write deliberately has no CPU publication.
        // Joining a window must preserve the GPU data visible through both views.
        CHECK(std::memcmp(fixture.physical.Data(kJoin) + markerOffset,
            expected.data() + markerOffset, sizeof(kGpuMarker)) != 0);
        ComPtr<ID3D12Resource> readback;
        CHECK(SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
            BufferDesc(window.width), readback)));
        Recording record;
        CHECK(record.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
        record.Copy(readback.Get(), 0ull, fixture.views[kJoin].Get(), 0ull, window.width);
        CHECK(record.Close());
        CHECK(record.list->recordedJoinedLayouts.size() == 1u &&
              record.list->recordedJoinedLayouts.front() == joinedLayout);
        void* const lists[]{record.list.get()};
        ScarlettCommandQueue::ExecuteCommandListsX(titleQueue.get(), 1u, lists, 0ull, 0u);
        const UINT64 value = i + 1u;
        CHECK(SUCCEEDED(ScarlettCommandQueue::Signal(titleQueue.get(), progress.Get(), value)) &&
              wait(value) && CheckReadback(*readback.Get(), expected));

        Recording stale;
        if (i + 1u == rounds) {
            // The closed list still refers to this exact alias window. Its
            // attempted overwrite must be rejected after the alias unmaps.
            CHECK(stale.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
            stale.Copy(readback.Get(), 0ull, fixture.views[kJoin].Get(), 256ull, 24ull);
            CHECK(stale.Close());
        }
        fixture.views[kJoin].Reset();
        CHECK(fixture.physical.CloseWindow(kJoin));
        IUnknown* const backingObjects[]{fixture.Parent()};
        std::vector<PhysicalLayoutLease> activeLayouts;
        AppendWritableBufferBackingLayouts(backingObjects, activeLayouts);
        CHECK(activeLayouts.size() == 1u && activeLayouts.front() == baseLayout);
        if (i + 1u == rounds) {
            const auto& counters = GetPhaseProfileCounters();
            const UINT64 failedBefore = counters.execListsFailedCount.load(std::memory_order_relaxed);
            void* const staleLists[]{stale.list.get()};
            ScarlettCommandQueue::ExecuteCommandListsX(titleQueue.get(), 1u, staleLists, 0ull, 0u);
            DrainOrderedAsyncSubmitLaneForGlobalSync();
            CHECK(SUCCEEDED(consumer.native->Signal(progress.Get(), value + 1ull)) && wait(value + 1ull) &&
                  counters.execListsFailedCount.load(std::memory_order_relaxed) == failedBefore + 1ull &&
                  CheckReadback(*readback.Get(), expected));
        }
    }
    std::puts("PASS: late title aliases preserve GPU bytes and reject a retired window's closed recording");
    return true;
}

struct GpuGate {
    ComPtr<ID3D12Fence> fence;
    ~GpuGate() { if (fence) fence->Signal(1ull); }
};

struct CompletionProbe {
    std::unique_ptr<void, decltype(&CloseHandle)> event{CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle};
    std::atomic<bool> retained{false};
};

bool RunRemapOracle(FamilyFixture& fixture, Queue& consumer)
{
    constexpr size_t bytes = 24u;
    const auto offset = kSharedWordOffset - 4ull;
    ComPtr<ID3D12Resource> liveReadback, rejectedReadback;
    CHECK(SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(bytes), liveReadback)) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(bytes), rejectedReadback)));
    Recording live, stale;
    CHECK(live.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY) && stale.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    live.Copy(liveReadback.Get(), 0ull, fixture.views[kLeft].Get(), offset, bytes);
    stale.Copy(rejectedReadback.Get(), 0ull, fixture.views[kLeft].Get(), offset, bytes);
    CHECK(live.Close() && stale.Close());

    const XMemCompatPhysicalAliasQuery window{fixture.physical.Va(kLeft), kWindows[kLeft].width};
    UINT64 generation = 0ull;
    std::array<PhysicalLayoutLease, 2u> layouts{GetWritableBufferBackingLayout(*fixture.Parent()), {}};
    CHECK(layouts.front() && mapped_identity::TryGetStableMappingGeneration(generation) &&
          mapped_identity::AcquireDirectPhysicalLayoutLease({&window, 1u}, generation, layouts.back()) == S_OK);
    // A separate lease with no owner other than the accepted batch proves
    // retirement ownership even while the family backing itself stays alive.
    const std::weak_ptr<XMemCompatPhysicalLayoutLease> batchLease = layouts.back();
    const auto probe = std::make_shared<CompletionProbe>();
    CHECK(probe->event);
    DeferredCompletionOptions completion{};
    completion.onGpuComplete = CompletionCallback::Create([probe, batchLease](HRESULT hr) noexcept {
        probe->retained.store(SUCCEEDED(hr) && !batchLease.expired(), std::memory_order_release);
        SetEvent(probe->event.get());
        return hr;
    });

    GpuGate gate;
    CHECK(SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.fence))) &&
          SUCCEEDED(consumer.native->Wait(gate.fence.Get(), 1ull)));
    UINT64 accepted = 0ull;
    bool executed = false;
    CHECK(SUCCEEDED(live.Submit(consumer, layouts, accepted, std::move(completion), &executed)) && executed && accepted);
    layouts.back().reset();
    CHECK(!batchLease.expired() && WaitForSingleObject(probe->event.get(), 0u) == WAIT_TIMEOUT);
    // Reinstall the original PFN. Matching PFNs alone must not authorize a
    // list that still references the old physical view serial.
    CHECK(fixture.physical.RemapPage(kLeft, 2u, 8u) && fixture.physical.RemapPage(kLeft, 2u, 4u));
    UINT64 rejected = UINT64_MAX;
    executed = true;
    CHECK(stale.Submit(consumer, std::span(layouts).first(1u), rejected, {}, &executed) ==
          HRESULT_FROM_WIN32(ERROR_RETRY) && !executed && rejected == 0ull && !batchLease.expired());

    CHECK(SUCCEEDED(gate.fence->Signal(1ull)) && SUCCEEDED(consumer.submission->Wait(accepted)) &&
          WaitForSingleObject(probe->event.get(), 5000u) == WAIT_OBJECT_0 &&
          probe->retained.load(std::memory_order_acquire) &&
          CheckReadback(*liveReadback.Get(), std::span(fixture.expected).subspan(offset, bytes)));
    CHECK(SUCCEEDED(consumer.submission->Collect()) && batchLease.expired());
    std::puts("PASS: remap rejects stale GPU enqueue while accepted work retains its lease and data through completion");
    return true;
}

bool RunQueueDependencyOracle(FamilyFixture& fixture)
{
    constexpr auto type = D3D12_COMMAND_LIST_TYPE_COPY;
    constexpr UINT64 offset = kSharedWordOffset - 4ull;
    constexpr UINT64 staleOffset = offset + 256ull;
    constexpr UINT64 bytes = 24ull;
    constexpr UINT64 acceptedWrite = 0x2200ull;
    constexpr UINT64 rejectedWrite = 0x2400ull;
    const auto marker = std::as_bytes(std::span(kGpuMarker));
    const auto expected = std::span(fixture.expected).subspan(offset, bytes);
    CHECK(std::memcmp(expected.data(), fixture.expected.data() + staleOffset, bytes) != 0);

    ComPtr<ID3D12CommandQueue> native;
    ComPtr<ID3D12Resource> readback, upload;
    ComPtr<ID3D12Fence> fence;
    const D3D12_COMMAND_QUEUE_DESC desc{type, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    CHECK(SUCCEEDED(fixture.device.CreateCommandQueue(&desc, IID_PPV_ARGS(&native))) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(bytes), readback)) &&
          SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
          MakeUpload(fixture.device, marker, upload));
    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, type, native, {}},
        ScarlettCommandQueue::Release);
    const std::unique_ptr<void, decltype(&CloseHandle)> event(
        CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    CHECK(event);
    const auto wait = [&](UINT64 value) {
        return SUCCEEDED(fence->SetEventOnCompletion(value, event.get())) &&
            WaitForSingleObject(event.get(), 5000u) == WAIT_OBJECT_0;
    };

    Recording live, stale;
    CHECK(live.Open(fixture, type) && stale.Open(fixture, type));
    live.Copy(readback.Get(), 0ull, fixture.views[kLeft].Get(), offset, bytes);
    live.Copy(fixture.views[kLeft].Get(), acceptedWrite, upload.Get(), 0ull, marker.size());
    stale.Copy(readback.Get(), 0ull, fixture.views[kLeft].Get(), staleOffset, bytes);
    stale.Copy(fixture.views[kLeft].Get(), rejectedWrite, upload.Get(), 0ull, marker.size());
    CHECK(live.Close() && stale.Close());
    void* const liveLists[]{live.list.get()};
    void* const staleLists[]{stale.list.get()};
    // Go through the title queue entry point. The test supplies no layout;
    // the queue must discover it from the native object retained by the copy.
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, liveLists, 0ull, 0u);
    CHECK(SUCCEEDED(ScarlettCommandQueue::Signal(queue.get(), fence.Get(), 1ull)) &&
          wait(1ull) && CheckReadback(*readback.Get(), expected));
    CHECK(fixture.physical.RemapPage(kLeft, 2u, 8u) && fixture.physical.RemapPage(kLeft, 2u, 4u));
    const auto& counters = GetPhaseProfileCounters();
    const UINT64 failedBefore = counters.execListsFailedCount.load(std::memory_order_relaxed);
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, staleLists, 0ull, 0u);
    DrainOrderedAsyncSubmitLaneForGlobalSync();
    // Fence the native queue independently. The rejected list would have
    // overwritten the readback with different bytes if it had reached D3D12.
    CHECK(SUCCEEDED(native->Signal(fence.Get(), 2ull)) && wait(2ull) &&
          CheckReadback(*readback.Get(), expected));
    CHECK(counters.execListsFailedCount.load(std::memory_order_relaxed) == failedBefore + 1ull &&
          counters.execListsLastFailedHr.value.load(std::memory_order_relaxed) ==
              static_cast<UINT32>(HRESULT_FROM_WIN32(ERROR_RETRY)));
    ID3D12Resource* const source[]{fixture.Parent()};
    WritableBufferMigrationReservation reservation;
    std::vector<WritableBufferRange> admitted;
    CHECK(SUCCEEDED(reservation.Acquire(source)) &&
          SUCCEEDED(reservation.GetAdmittedWrites(*source[0], admitted)) && admitted.size() == 2u &&
          admitted[0].begin == acceptedWrite && admitted[0].end == acceptedWrite + marker.size() &&
          admitted[1].begin == kSharedWordOffset);
    std::puts("PASS: rejected title submission does not acquire GPU write ownership");
    std::puts("PASS: title queue finds the recorded alias lease and rejects stale work before native execution");
    return true;
}

bool RunWholeBufferCopyOracle(FamilyFixture& fixture, bool cpuStaged)
{
    CHECK(EnableAsyncInitialUploads(fixture) && fixture.physical.AllocatePages() &&
          fixture.physical.OpenWindow(kSink));
    std::memset(fixture.physical.Data(kSink), 0xA7, kPage);
    CHECK(fixture.CreateDeferred(kSink));
    auto* const title = fixture.views[kSink].Get();
    auto* const proxy = ScarlettResource::TryFromResource(title);
    auto* const backing = proxy->EnsureNative();
    CHECK(backing && !proxy->HasBufferProjection() && IsWritableBufferUseTracked(backing));

    std::vector<std::byte> expected(kPage);
    for (size_t i = 0u; i < expected.size(); ++i) {
        expected[i] = static_cast<std::byte>((i * 13u + (i >> 8u) * 3u + 0x5Bu) & 255u);
    }
    struct RestoreCpuProtection {
        void* address = nullptr;
        DWORD oldProtect = 0u;
        ~RestoreCpuProtection()
        {
            DWORD ignored = 0u;
            if (address) VirtualProtect(address, kPage, oldProtect, &ignored);
        }
    } restore;
    ComPtr<ID3D12Resource> cpuSource;
    if (cpuStaged) {
        const size_t sourcePage = 2u;
        CHECK(fixture.physical.OpenWindow(kJoin, {&sourcePage, 1u}));
        auto* const sourceBytes = fixture.physical.Data(kJoin);
        std::memcpy(sourceBytes, expected.data(), expected.size());
        const auto sourceDesc = BufferDesc(kPage);
        constexpr auto sourceHeap = Heap(D3D12_HEAP_TYPE_UPLOAD);
        CHECK(SUCCEEDED(ScarlettDevice::CreateUmaResource(&fixture.titleDevice, sourceBytes, &sourceDesc,
                  IID_PPV_ARGS(&cpuSource), "0x428", &sourceHeap)) &&
              !ScarlettResource::UnwrapIfMaterialized(cpuSource.Get()));
        // A title may have a read-only CPU view of a GPU-writable allocation.
        auto* const titleBytes = fixture.physical.Data(kSink);
        CHECK(VirtualProtect(titleBytes, kPage, PAGE_READONLY, &restore.oldProtect));
        restore.address = titleBytes;
    }
    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    constexpr D3D12_COMMAND_QUEUE_DESC desc{type, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    ComPtr<ID3D12Resource> upload, readback;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandQueue> native;
    CHECK((cpuStaged || MakeUpload(fixture.device, expected, upload)) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(kPage), readback)) &&
          SUCCEEDED(fixture.device.CreateCommandQueue(&desc, IID_PPV_ARGS(&native))) &&
          SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, type, native, {}},
        ScarlettCommandQueue::Release);
    const std::unique_ptr<void, decltype(&CloseHandle)> event(
        CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    CHECK(event);

    const auto queryOwnership = [backing](std::vector<WritableBufferRange>& writes) -> HRESULT {
        WritableBufferMigrationReservation reservation;
        ID3D12Resource* const sources[]{backing};
        const HRESULT hr = reservation.Acquire(sources);
        return FAILED(hr) ? hr : reservation.GetAdmittedWrites(*backing, writes);
    };
    std::vector<WritableBufferRange> before, after;
    CHECK(SUCCEEDED(queryOwnership(before)) && before.empty());

    Recording record;
    CHECK(record.Open(fixture, type));
    if (cpuStaged) {
        ScarlettCommandList::CopyResourceFlagsX(record.list.get(), title, cpuSource.Get(), 0u);
        CHECK(!ScarlettResource::UnwrapIfMaterialized(cpuSource.Get()));
    } else {
        ScarlettCommandList::CopyResourceX(record.list.get(), title, upload.Get());
    }
    record.Copy(readback.Get(), 0ull, title, 0ull, kPage);
    CHECK(record.Close());
    // Probe the closed list without blocking the actual title submission.
    const HRESULT beforeHr = queryOwnership(before);
    void* const lists[]{record.list.get()};
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
    CHECK(SUCCEEDED(ScarlettCommandQueue::Signal(queue.get(), fence.Get(), 1ull)) &&
          SUCCEEDED(fence->SetEventOnCompletion(1ull, event.get())) &&
          WaitForSingleObject(event.get(), 5000u) == WAIT_OBJECT_0 &&
          CheckReadback(*readback.Get(), expected));
    const HRESULT afterHr = queryOwnership(after);
    const bool unproven = GpuWrittenResourceTracker::Instance().HasUnprovenMigrationOwnership(backing);
    if (after.size() != 1u || unproven) {
        std::fprintf(stderr, "Whole-buffer ownership after admission: 0x%08lX, ranges=%zu, unproven=%u\n",
            static_cast<DWORD>(afterHr), after.size(), static_cast<unsigned>(unproven));
    }
    CHECK(SUCCEEDED(beforeHr) && before.empty() && SUCCEEDED(afterHr) && !unproven && after.size() == 1u &&
          after.front().begin == 0ull && after.front().end == kPage);
    if (cpuStaged) {
        const auto* const titleBytes = fixture.physical.Data(kSink);
        CHECK(std::all_of(titleBytes, titleBytes + kPage, [](auto byte) { return byte == std::byte{0xA7}; }));
    }
    std::puts(cpuStaged
        ? "PASS: CPU-staged title CopyResource retains GPU ownership when the CPU view is read-only"
        : "PASS: whole-buffer title CopyResource acquires exact UMA ownership at native admission");
    return true;
}

bool RunPredicatedBufferCopyOracle(FamilyFixture& fixture)
{
    using namespace cmdlist_core_detail;
    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    constexpr auto op = D3D12_PREDICATION_OP_EQUAL_ZERO;
    constexpr UINT64 offset = 0x190u;
    constexpr size_t bytes = sizeof(kGpuMarker);
    constexpr std::byte initial{0xA7}, cpuCanary{0xDA};
    const auto stagedPayload = std::as_bytes(std::span(kGpuMarker));
    std::array<std::byte, bytes> nativePayload{};
    std::ranges::fill(nativePayload, std::byte{0xE5});
    CHECK(EnableAsyncInitialUploads(fixture) && fixture.physical.AllocatePages() &&
          fixture.physical.OpenWindow(kSink) && fixture.physical.OpenWindow(kJoin));
    auto* const sinkBytes = fixture.physical.Data(kSink);
    auto* const cpuBytes = fixture.physical.Data(kJoin);
    std::fill_n(sinkBytes, kPage, initial);
    std::memcpy(cpuBytes, stagedPayload.data(), bytes);
    CHECK(fixture.CreateDeferred(kSink));
    auto* const sink = fixture.views[kSink].Get();
    auto* const backing = ScarlettResource::Unwrap(sink);
    CHECK(backing && IsWritableBufferUseTracked(backing));
    constexpr auto heap = Heap(D3D12_HEAP_TYPE_UPLOAD);
    const auto cpuDesc = BufferDesc(kWindows[kJoin].width);
    ComPtr<ID3D12Resource> cpuSource, nativeSource, predicate, predicateUpload, readback;
    CHECK(SUCCEEDED(ScarlettDevice::CreateUmaResource(&fixture.titleDevice, cpuBytes, &cpuDesc,
              IID_PPV_ARGS(&cpuSource), "0x428", &heap)) &&
          MakeUpload(fixture.device, nativePayload, nativeSource) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
              BufferDesc(sizeof(UINT64)), predicate)) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(bytes), readback)));
    constexpr std::array<UINT64, 2u> predicateValues{0ull, 1ull};
    CHECK(MakeUpload(fixture.device, std::as_bytes(std::span(predicateValues)), predicateUpload));
    ComPtr<ID3D12Fence> fence, gate;
    ComPtr<ID3D12CommandQueue> native;
    constexpr D3D12_COMMAND_QUEUE_DESC queueDesc{type, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    CHECK(SUCCEEDED(fixture.device.CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&native))) &&
          SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
          SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))));
    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, type, native, {}},
        ScarlettCommandQueue::Release);
    const std::unique_ptr<void, decltype(&CloseHandle)> event(
        CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    CHECK(event);

    UINT64 point = 0ull;
    const auto queryOwnership = [&](std::vector<WritableBufferRange>& out) {
        WritableBufferMigrationReservation reservation;
        ID3D12Resource* const sources[]{backing};
        const HRESULT hr = reservation.Acquire(sources);
        return FAILED(hr) ? hr : reservation.GetAdmittedWrites(*backing, out);
    };
    std::array<std::byte, bytes> expectedGpu{};
    std::ranges::fill(expectedGpu, initial);
    bool gpuOwnsCopy = false;
    const auto run = [&](ID3D12Resource* source, std::span<const std::byte> payload) {
        std::fill_n(sinkBytes + offset, bytes, cpuCanary);
        Recording copy;
        CHECK(copy.Open(fixture, type));
        VTableSetPredicationX(copy.list.get(), predicate.Get(), 0ull, op);
        copy.Copy(sink, offset, source, 0ull, bytes);
        VTableSetPredicationX(copy.list.get(), nullptr, 0ull, op);
        copy.Copy(readback.Get(), 0ull, sink, offset, bytes);
        CHECK(copy.Close());

        // EQUAL_ZERO suppresses the copy on zero. Replay the same GPU value
        // twice, then check that a prior execution cannot publish on false.
        const auto cpuUnchanged = [&] {
            return std::all_of(sinkBytes + offset, sinkBytes + offset + bytes,
                [](auto value) { return value == cpuCanary; });
        };
        const bool beforeSubmission = cpuUnchanged();
        for (const UINT64 value : {0ull, 1ull, 1ull, 0ull}) {
            std::fill_n(sinkBytes + offset, bytes, cpuCanary);
            Recording update;
            CHECK(update.Open(fixture, type));
            update.Copy(predicate.Get(), 0ull, predicateUpload.Get(), value * sizeof(UINT64), sizeof(UINT64));
            CHECK(update.Close());
            void* const lists[]{update.list.get(), copy.list.get()};
            ++point;
            CHECK(SUCCEEDED(native->Wait(gate.Get(), point)));
            ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 2u, lists, 0ull, 0u);
            const bool beforeGpu = cpuUnchanged();
            CHECK(SUCCEEDED(gate->Signal(point)) && beforeGpu);
            CHECK(SUCCEEDED(ScarlettCommandQueue::Signal(queue.get(), fence.Get(), point)) &&
                  SUCCEEDED(fence->SetEventOnCompletion(point, event.get())) &&
                  WaitForSingleObject(event.get(), 5000u) == WAIT_OBJECT_0);
            if (value) {
                std::ranges::copy(payload, expectedGpu.begin());
                gpuOwnsCopy = true;
            }
            CHECK(CheckReadback(*readback.Get(), expectedGpu));
            CHECK(value ? std::memcmp(sinkBytes + offset, payload.data(), bytes) == 0 : cpuUnchanged());
            CHECK(sinkBytes[offset - 1ull] == initial && sinkBytes[offset + bytes] == initial);
            std::vector<WritableBufferRange> written;
            const HRESULT ownershipHr = queryOwnership(written);
            if (FAILED(ownershipHr)) {
                std::fprintf(stderr, "Predicate %llu left migration ownership unresolved: 0x%08lX\n",
                    static_cast<unsigned long long>(value), static_cast<DWORD>(ownershipHr));
            }
            CHECK(SUCCEEDED(ownershipHr));
            CHECK(gpuOwnsCopy ? written.size() == 1u && written[0].begin == offset && written[0].end == offset + bytes
                             : written.empty());
        }
        CHECK(beforeSubmission);
        return true;
    };
    CHECK(run(cpuSource.Get(), stagedPayload) && !ScarlettResource::UnwrapIfMaterialized(cpuSource.Get()));
    CHECK(run(nativeSource.Get(), nativePayload));

    constexpr UINT64 block = 0x2100ull, cpuStart = 4ull, cpuSize = 8ull;
    Recording ordered;
    CHECK(ordered.Open(fixture, type));
    ordered.Copy(predicate.Get(), 0ull, predicateUpload.Get(), sizeof(UINT64), sizeof(UINT64));
    VTableSetPredicationX(ordered.list.get(), predicate.Get(), 0ull, op);
    // A native-only destination still needs execution evidence for migration.
    ordered.Copy(backing, block, nativeSource.Get(), 0ull, bytes);
    VTableSetPredicationX(ordered.list.get(), nullptr, 0ull, op);
    ordered.Copy(sink, block + cpuStart, cpuSource.Get(), 0ull, cpuSize);
    ordered.Copy(readback.Get(), 0ull, backing, block, bytes);
    CHECK(ordered.Close());
    void* const lists[]{ordered.list.get()};
    ++point;
    CHECK(SUCCEEDED(native->Wait(gate.Get(), point)));
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
    std::vector<WritableBufferRange> written;
    const HRESULT beforeGpu = queryOwnership(written);
    CHECK(SUCCEEDED(gate->Signal(point)) && beforeGpu == HRESULT_FROM_WIN32(ERROR_BUSY));
    CHECK(SUCCEEDED(ScarlettCommandQueue::Signal(queue.get(), fence.Get(), point)) &&
          SUCCEEDED(fence->SetEventOnCompletion(point, event.get())) &&
          WaitForSingleObject(event.get(), 5000u) == WAIT_OBJECT_0);
    expectedGpu = nativePayload;
    std::memcpy(expectedGpu.data() + cpuStart, stagedPayload.data(), cpuSize);
    CHECK(CheckReadback(*readback.Get(), expectedGpu));
    CHECK(SUCCEEDED(queryOwnership(written)) && written.size() == 3u &&
          written[1].begin == block && written[1].end == block + cpuStart &&
          written[2].begin == block + cpuStart + cpuSize && written[2].end == block + bytes);
    std::puts("PASS: predicate suppresses title publication and native Copy on initial and replayed lists");
    std::puts("PASS: admitted conditional writes preserve a later CPU upload in the same native list");
    return true;
}

bool RunProjectedQueryOracle(FamilyFixture& fixture, Queue& producer, Queue& reader)
{
    using namespace cmdlist_core_detail;
    constexpr UINT64 offset = 0x2D0ull;
    constexpr UINT64 origin = kWindows[kRight].nativeOrigin;
    constexpr UINT64 endOfWindow = kWindows[kRight].width;
    constexpr auto type = D3D12_QUERY_TYPE_BINARY_OCCLUSION;
    constexpr UINT64 zero = 0ull, before = 0x6F552CC2922F7C13ull, after = 0x21AA871990E3D2B5ull;
    CHECK(std::memcmp(fixture.expected.data() + offset, &zero, sizeof(zero)) != 0 &&
          std::memcmp(fixture.expected.data() + origin + offset, &zero, sizeof(zero)) != 0);
    std::array<std::byte, sizeof(UINT64)> cpuNeighbor{};
    std::memcpy(cpuNeighbor.data(), fixture.physical.Data(kRight) + offset + sizeof(UINT64), cpuNeighbor.size());

    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> upload, predicateResult, familyResult;
    ComPtr<ID3D12Fence> published;
    const D3D12_QUERY_HEAP_DESC heapDesc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1u, 0u};
    constexpr std::array input{before, after};
    CHECK(SUCCEEDED(fixture.device.CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&heap))) &&
          MakeUpload(fixture.device, std::as_bytes(std::span(input)), upload) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(2u * sizeof(UINT64)), predicateResult)) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(kFamilyBytes), familyResult)) &&
          SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&published))));

    Recording record;
    CHECK(record.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    auto* const list = record.list.get();
    auto* const projected = fixture.views[kRight].Get();
    // No draws are visible to this query, so its binary occlusion result is zero.
    VTableBeginQueryX(list, heap.Get(), type, 0u);
    VTableEndQueryX(list, heap.Get(), type, 0u);
    VTableResolveQueryDataX(list, heap.Get(), type, 0u, 1u, projected, offset);
    // This qword is inside the native capacity but outside the title view.
    VTableResolveQueryDataX(list, heap.Get(), type, 0u, 1u, projected, endOfWindow);
    list->desktop->CopyBufferRegion(predicateResult.Get(), 0ull, upload.Get(), 0ull, sizeof(UINT64));
    list->desktop->CopyBufferRegion(predicateResult.Get(), sizeof(UINT64), upload.Get(), 0ull, sizeof(UINT64));
    VTableSetPredicationX(list, projected, offset, D3D12_PREDICATION_OP_EQUAL_ZERO);
    list->desktop->CopyBufferRegion(predicateResult.Get(), 0ull, upload.Get(), sizeof(UINT64), sizeof(UINT64));
    VTableSetPredicationX(list, projected, offset, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    list->desktop->CopyBufferRegion(predicateResult.Get(), sizeof(UINT64), upload.Get(), sizeof(UINT64), sizeof(UINT64));
    VTableSetPredicationX(list, nullptr, 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
    CHECK(record.Close());

    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u,
            D3D12_COMMAND_LIST_TYPE_DIRECT, producer.native, {}}, ScarlettCommandQueue::Release);
    void* const lists[]{list};
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
    const std::unique_ptr<void, decltype(&CloseHandle)> event(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    CHECK(event && SUCCEEDED(ScarlettCommandQueue::Signal(queue.get(), published.Get(), 1ull)) &&
          SUCCEEDED(published->SetEventOnCompletion(1ull, event.get())) &&
          WaitForSingleObject(event.get(), 5000u) == WAIT_OBJECT_0);
    CHECK(CheckReadback(*predicateResult.Get(), std::as_bytes(std::span(input))) &&
          std::memcmp(fixture.physical.Data(kRight) + offset, &zero, sizeof(zero)) == 0 &&
          std::memcmp(fixture.physical.Data(kRight) + offset + sizeof(UINT64), cpuNeighbor.data(), cpuNeighbor.size()) == 0);

    Recording verify;
    CHECK(verify.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    verify.Copy(familyResult.Get(), 0ull, fixture.Parent(), 0ull, kFamilyBytes);
    UINT64 fence = 0ull;
    const std::array layouts{GetWritableBufferBackingLayout(*fixture.Parent())};
    std::memcpy(fixture.expected.data() + origin + offset, &zero, sizeof(zero));
    CHECK(verify.Close() && SUCCEEDED(verify.Submit(reader, layouts, fence)) && fence &&
          SUCCEEDED(reader.submission->Wait(fence)) && CheckReadback(*familyResult.Get(), fixture.expected));
    std::puts("PASS: projected query resolves and predicates at the same qword and preserves adjacent GPU and CPU bytes");
    return true;
}

bool RunBusyAdmissionOracle(FamilyFixture& fixture, Queue& consumer)
{
    constexpr UINT64 offset = kSharedWordOffset - 4ull;
    constexpr UINT64 bytes = 24ull;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12Fence> followingFence, publicationFence;
    CHECK(SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(bytes), readback)) &&
          SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&followingFence))) &&
          SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&publicationFence))));
    Recording recording;
    CHECK(recording.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    recording.Copy(readback.Get(), 0ull, fixture.views[kLeft].Get(), offset, bytes);
    CHECK(recording.Close());
    const std::array layouts{GetWritableBufferBackingLayout(*fixture.Parent())};
    CHECK(layouts.front());

    using Event = std::unique_ptr<void, decltype(&CloseHandle)>;
    const auto makeEvent = [] { return Event(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle); };
    const Event entered = makeEvent(), resume = makeEvent(), followingStarted = makeEvent(),
        followingReturned = makeEvent(), observeReturned = makeEvent(), gpuDone = makeEvent();
    CHECK(entered && resume && followingStarted && followingReturned && observeReturned && gpuDone);
    const auto publicationStatus = std::make_shared<std::atomic<HRESULT>>(S_OK);
    const auto completionRuns = std::make_shared<std::atomic<UINT>>(0u);
    DeferredCompletionOptions completion{};
    completion.waitForCpuVisibility = true;
    completion.publication = {publicationFence, 1ull, publicationStatus};
    completion.onGpuComplete = CompletionCallback::Create([completionRuns](HRESULT status) noexcept {
        completionRuns->fetch_add(1u, std::memory_order_relaxed);
        return status;
    });
    struct MappingPause {
        HANDLE entered;
        HANDLE resume;
        DWORD waitResult = WAIT_FAILED;
        static void Report(void* context, UINT64, UINT64, bool) noexcept
        {
            auto& self = *static_cast<MappingPause*>(context);
            SetEvent(self.entered);
            self.waitResult = WaitForSingleObject(self.resume, 3000u);
        }
    } pause{entered.get(), resume.get()};
    bool mappingOk = false;
    std::jthread mapping([&] {
        // Pause inside a real XMem batch on an unrelated page. The captured
        // family remains valid once that batch has published its generation.
        mappingOk = fixture.physical.ReportUnchangedMapping(kSink, &MappingPause::Report, &pause);
    });
    CHECK(WaitForSingleObject(entered.get(), 1000u) == WAIT_OBJECT_0);

    const auto& profile = GetScarlettSubmissionWaitProfile();
    const UINT64 before = profile.layoutAdmissionRetries.load(std::memory_order_acquire);
    HRESULT firstStatus = E_FAIL;
    UINT64 firstFence = 0ull;
    bool executed = false;
    std::jthread submit([&] {
        firstStatus = recording.Submit(consumer, layouts, firstFence, std::move(completion), &executed);
    });
    const UINT64 deadline = GetTickCount64() + 1000ull;
    while (profile.layoutAdmissionRetries.load(std::memory_order_acquire) == before && GetTickCount64() < deadline) Sleep(1u);
    const bool observedRetry = profile.layoutAdmissionRetries.load(std::memory_order_acquire) > before;

    HRESULT followingStatus = E_FAIL;
    std::jthread following([&] {
        SetEvent(followingStarted.get());
        followingStatus = consumer.submission->SignalExternalFence(followingFence.Get(), 1ull);
        SetEvent(followingReturned.get());
    });
    HRESULT observedStatus = E_FAIL;
    std::jthread observe([&] {
        observedStatus = consumer.submission->Collect();
        SetEvent(observeReturned.get());
    });
    const bool keptOrder = WaitForSingleObject(followingStarted.get(), 250u) == WAIT_OBJECT_0 &&
        WaitForSingleObject(followingReturned.get(), 50u) == WAIT_TIMEOUT;
    const bool couldRetire = WaitForSingleObject(observeReturned.get(), 250u) == WAIT_OBJECT_0;
    const bool publicationWaited = publicationFence->GetCompletedValue() == 0ull &&
        completionRuns->load(std::memory_order_relaxed) == 0u;
    SetEvent(resume.get());
    mapping.join();
    submit.join();
    following.join();
    observe.join();
    CHECK(observedRetry && keptOrder && couldRetire && publicationWaited && SUCCEEDED(observedStatus));
    CHECK(mappingOk && pause.waitResult == WAIT_OBJECT_0 && SUCCEEDED(firstStatus) && firstFence && executed &&
          publicationFence->GetCompletedValue() == 1ull && SUCCEEDED(publicationStatus->load()) &&
          completionRuns->load(std::memory_order_relaxed) == 1u &&
          SUCCEEDED(followingStatus) && SUCCEEDED(followingFence->SetEventOnCompletion(1ull, gpuDone.get())) &&
          WaitForSingleObject(gpuDone.get(), 5000u) == WAIT_OBJECT_0 &&
          CheckReadback(*readback.Get(), std::span(fixture.expected).subspan(offset, bytes)));
    std::puts("PASS: busy XMem admission preserves the GPU copy, native signal order and one CPU publication");
    return true;
}

bool RunDirectHeapQueueOracle(FamilyFixture& fixture, const char* compilerPath, bool standalone = false)
{
    static constexpr char shader[] =
        "cbuffer Params : register(b0) { uint offset; };\n"
        "RWByteAddressBuffer result : register(u0);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "    ByteAddressBuffer input = ResourceDescriptorHeap[0];\n"
        "    result.Store(0, input.Load(offset));\n"
        "}\n";
    const HMODULE compiler = LoadLibraryExA(compilerPath, nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    const auto createCompiler = compiler ? std::bit_cast<DxcCreateInstanceProc>(
        GetProcAddress(compiler, "DxcCreateInstance")) : nullptr;
    ComPtr<IDxcCompiler3> dxc;
    CHECK(createCompiler && SUCCEEDED(createCompiler(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc))));
    const DxcBuffer source{shader, sizeof(shader) - 1u, DXC_CP_UTF8};
    LPCWSTR arguments[]{L"-E", L"main", L"-T", L"cs_6_6"};
    ComPtr<IDxcResult> result;
    ComPtr<IDxcBlob> bytecode;
    HRESULT compileStatus = E_FAIL;
    CHECK(SUCCEEDED(dxc->Compile(&source, arguments, static_cast<UINT>(std::size(arguments)), nullptr,
              IID_PPV_ARGS(&result))) && SUCCEEDED(result->GetStatus(&compileStatus)) && SUCCEEDED(compileStatus) &&
          SUCCEEDED(result->GetResult(bytecode.GetAddressOf())));

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0u, 0u, 1u};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{static_cast<UINT>(std::size(params)), params, 0u, nullptr,
        D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED};
    const HMODULE runtime = GetModuleHandleW(L"d3d12.dll");
    const auto serialize = std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(runtime, "D3D12SerializeRootSignature"));
    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3D12RootSignature> root;
    CHECK(serialize && SUCCEEDED(serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.GetAddressOf(), nullptr)) &&
          SUCCEEDED(fixture.device.CreateRootSignature(0u, serialized->GetBufferPointer(), serialized->GetBufferSize(),
              IID_PPV_ARGS(root.GetAddressOf()))));
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode->GetBufferPointer(), bytecode->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pso;
    CHECK(SUCCEEDED(fixture.device.CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))));

    constexpr UINT bytes = sizeof(UINT);
    const size_t window = standalone ? kSink : kLeft;
    const UINT offset = standalone ? 0x120u : static_cast<UINT>(kSharedWordOffset);
    const UINT staleOffset = offset + 256u;
    const auto expected = standalone ? std::span<const std::byte>{fixture.physical.Data(kSink) + offset, bytes} :
        std::span<const std::byte>(fixture.expected).subspan(offset, bytes);
    const auto* staleBytes = standalone ? fixture.physical.Data(kSink) + staleOffset : fixture.expected.data() + staleOffset;
    CHECK(std::memcmp(expected.data(), staleBytes, bytes) != 0);
    const auto bridge = std::make_shared<ScarlettDescriptorBridge>(&fixture.device, fixture.registry);
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<ScarlettDescriptorBridge::Heap> translated;
    CHECK(SUCCEEDED(bridge->CreateHeap(heapDesc, {}, translated)) && translated->DirectVisibleCount() > 0u);
    const D3D12_CPU_DESCRIPTOR_HANDLE slot{translated->CpuStart()};
    const std::unique_ptr<ScarlettDescriptorHeap, decltype(&ScarlettDescriptorHeap::Release)> heap(
        new ScarlettDescriptorHeap{GetScarlettDescriptorHeapVTable(), {}, 0u, {}, bridge, std::move(translated)},
        ScarlettDescriptorHeap::Release);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer = {0ull, static_cast<UINT>(kWindows[window].width / sizeof(UINT)), 0u, D3D12_BUFFER_SRV_FLAG_RAW};
    CHECK(SUCCEEDED(bridge->CreateShaderResourceView(nullptr, &srv, slot)));

    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const D3D12_COMMAND_QUEUE_DESC queueDesc{type, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    ComPtr<ID3D12CommandQueue> native;
    ComPtr<ID3D12Resource> output, readback;
    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(fixture.device.CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&native))) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
              BufferDesc(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), output)) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(bytes), readback)) && SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, type, native, {}},
        ScarlettCommandQueue::Release);
    const std::unique_ptr<void, decltype(&CloseHandle)> event(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    CHECK(event);
    const auto wait = [&](UINT64 value) {
        return SUCCEEDED(fence->SetEventOnCompletion(value, event.get())) && WaitForSingleObject(event.get(), 5000u) == WAIT_OBJECT_0;
    };
    const auto record = [&](Recording& recording, UINT readOffset) {
        CHECK(recording.Open(fixture, type));
        auto& list = *recording.list;
        list.descriptors = bridge;
        void* const heaps[]{heap.get()};
        ScarlettCommandList::SetDescriptorHeapsX(&list, 1u, heaps);
        CHECK(list.RetainDirectlyIndexedHeap(heap->Visible()));
        list.desktop->SetComputeRootSignature(root.Get());
        list.desktop->SetPipelineState(pso.Get());
        list.desktop->SetComputeRoot32BitConstant(0u, readOffset, 0u);
        list.desktop->SetComputeRootUnorderedAccessView(1u, output->GetGPUVirtualAddress());
        list.desktop->Dispatch(1u, 1u, 1u);
        const D3D12_RESOURCE_BARRIER toCopy{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_FLAG_NONE,
            {.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE}}};
        list.desktop->ResourceBarrier(1u, &toCopy);
        list.desktop->CopyBufferRegion(readback.Get(), 0ull, output.Get(), 0ull, bytes);
        return recording.Close();
    };
    Recording live, stale;
    CHECK(record(live, offset) && record(stale, staleOffset));
    // Publish the backing after Close, then let the title queue discover it
    // from the live heap without any direct resource references in the list.
    auto* input = ScarlettResource::Unwrap(fixture.views[window].Get());
    CHECK(input && SUCCEEDED(bridge->CreateShaderResourceView(fixture.views[window].Get(), &srv, slot)));
    WritableBufferMigrationReservation reservation;
    ID3D12Resource* const inputs[]{input};
    WritableBufferFencePoint initialUpload{};
    if (standalone) {
        CHECK(!GetWritableBufferBackingLayout(*input) && GetStandaloneWritableBufferLayout(*input));
        CHECK(SUCCEEDED(reservation.Acquire(inputs)) && reservation.LastUses().size() == 1u);
        initialUpload = reservation.LastUses().front();
        reservation.Release();
    }
    void* const liveLists[]{live.list.get()};
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, liveLists, 0ull, 0u);
    CHECK(SUCCEEDED(ScarlettCommandQueue::Signal(queue.get(), fence.Get(), 1ull)) &&
          wait(1ull) && CheckReadback(*readback.Get(), expected));
    if (standalone) {
        CHECK(SUCCEEDED(reservation.Acquire(inputs)) && reservation.LastUses().size() == 2u);
        const auto submissionFence = queue->submission.ReferenceCompletionFence();
        const auto hasUse = [&](ID3D12Fence* point) {
            return std::any_of(reservation.LastUses().begin(), reservation.LastUses().end(),
                [&](const auto& use) { return use.fence.Get() == point && use.value; });
        };
        CHECK(submissionFence && hasUse(submissionFence.Get()) && hasUse(initialUpload.fence.Get()));
        reservation.Retire();
    } else {
        CHECK(fixture.physical.RemapPage(kLeft, 2u, 8u) && fixture.physical.RemapPage(kLeft, 2u, 4u));
    }
    const auto& counters = GetPhaseProfileCounters();
    const auto failures = counters.execListsFailedCount.load(std::memory_order_relaxed);
    void* const staleLists[]{stale.list.get()};
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, staleLists, 0ull, 0u);
    DrainOrderedAsyncSubmitLaneForGlobalSync();
    CHECK(SUCCEEDED(native->Signal(fence.Get(), 2ull)) && wait(2ull) && CheckReadback(*readback.Get(), expected));
    CHECK(counters.execListsFailedCount.load(std::memory_order_relaxed) == failures + 1ull &&
          counters.execListsLastFailedHr.value.load(std::memory_order_relaxed) ==
              static_cast<UINT32>(HRESULT_FROM_WIN32(ERROR_RETRY)));
    std::puts(standalone ?
        "PASS: standalone title buffer tracks its upload and late direct-heap use, and retirement rejects the old list" :
        "PASS: direct indexing sees the heap published after Close and rejects its stale physical layout before enqueue");
    return true;
}

bool CreateCounterPipeline(ID3D12Device& device, ComPtr<ID3D12RootSignature>& root,
    ComPtr<ID3D12PipelineState>& pipeline, bool typed = false)
{
    constexpr char rawShader[] =
        "RWByteAddressBuffer counters : register(u0);"
        "[numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) {"
        "  uint prior; counters.InterlockedAdd(id.x * 4u, 1u, prior);"
        "}";
    constexpr char typedShader[] =
        "RWBuffer<uint> counters : register(u0);"
        "[numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) {"
        "  uint prior; InterlockedAdd(counters[id.x], 1u, prior);"
        "}";
    const std::string_view shader = typed ? typedShader : rawShader;
    static const HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static const HMODULE runtime = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto compile = compiler ? std::bit_cast<decltype(&D3DCompile)>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    const auto serialize = runtime ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(runtime, "D3D12SerializeRootSignature")) : nullptr;
    CHECK(compile && serialize);
    ComPtr<ID3DBlob> bytecode, serialized;
    CHECK(SUCCEEDED(compile(shader.data(), shader.size(), "writable_alias_gpu.cs", nullptr, nullptr, "main", "cs_5_0",
        0u, 0u, bytecode.GetAddressOf(), nullptr)));
    D3D12_ROOT_PARAMETER parameter{};
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0u, 0u};
    if (typed) {
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.DescriptorTable = {1u, &range};
    } else {
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        parameter.Descriptor = {0u, 0u};
    }
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{1u, &parameter, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    CHECK(SUCCEEDED(serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.GetAddressOf(), nullptr)) &&
          SUCCEEDED(device.CreateRootSignature(0u, serialized->GetBufferPointer(), serialized->GetBufferSize(),
              IID_PPV_ARGS(root.GetAddressOf()))));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
    pipelineDesc.pRootSignature = root.Get();
    pipelineDesc.CS = {bytecode->GetBufferPointer(), bytecode->GetBufferSize()};
    return SUCCEEDED(device.CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(pipeline.GetAddressOf())));
}

bool RunReservedBufferAliasOracle(ID3D12Device& device)
{
    // Two windows see the same physical tiles in opposite orders. A single
    // affine projection cannot satisfy both windows.
    PhysicalFixture physical;
    constexpr std::array<size_t, 2u> forward{0u, 1u}, reverse{1u, 0u};
    constexpr UINT64 windowBytes = 2ull * kPage;
    CHECK(physical.Load() && physical.AllocatePages(forward.size()) &&
          physical.OpenWindow(kLeft, forward) && physical.OpenWindow(kBridge, reverse));
    const auto module = GetModuleHandleW(L"xmem.dll");
    const auto queryLayout = std::bit_cast<decltype(&XMemCompatQueryPhysicalLayoutBatch)>(
        GetProcAddress(module, "XMemCompatQueryPhysicalLayoutBatch"));
    const std::array queries{XMemCompatPhysicalAliasQuery{physical.Va(kLeft), windowBytes},
        XMemCompatPhysicalAliasQuery{physical.Va(kBridge), windowBytes}};
    std::array<XMemCompatPhysicalLayoutSpan, 4u> spans{};
    std::array<XMemCompatPhysicalAliasSlice, 2u> slices{};
    UINT32 spanCount = 0u;
    UINT64 generation = 0ull;
    CHECK(queryLayout && queryLayout(queries.data(), static_cast<UINT32>(queries.size()), spans.data(),
        static_cast<UINT32>(spans.size()), slices.data(), &spanCount, &generation) && generation);
    const std::array windows{
        WritableBufferAliasWindow{windowBytes, std::span(spans).subspan(slices[0].firstSpan, slices[0].spanCount)},
        WritableBufferAliasWindow{windowBytes, std::span(spans).subspan(slices[1].firstSpan, slices[1].spanCount)},
    };
    std::array<UINT64, 2u> affineOrigins{};
    UINT64 affineBytes = 0ull;
    const auto layout = std::make_shared<WritableBufferTileLayout>();
    const std::vector<UINT> expectedTiles{0u, 1u, 1u, 0u};
    CHECK(SolveWritableBufferAliasLayout(windows, affineOrigins, affineBytes) == DXGI_ERROR_UNSUPPORTED &&
          BuildWritableBufferTileLayout(windows, *layout) == S_OK && layout->heapTileOffsets == expectedTiles &&
          layout->uniqueTileCount == 2u && layout->nativeOrigins[0] == 0u && layout->nativeOrigins[1] == windowBytes);
    const UINT64 virtualBytes = layout->NativeBytes();
    const UINT64 physicalBytes = layout->StorageBytes();
    constexpr UINT64 wordOffset = 0x120ull;
    const auto desc = BufferDesc(windowBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> buffer, upload, readback;
    ComPtr<ID3D12Heap> heap;
    CHECK(AllocateWritableBufferTiles(device, desc, layout, buffer, heap) == S_OK);
    {
        const auto allocatedHeap = ReferenceWritableBufferTileHeap(*buffer.Get());
        CHECK(allocatedHeap && allocatedHeap->GetDesc().SizeInBytes == physicalBytes &&
              GetWritableBufferTileLayout(*buffer.Get()) == layout);
    }
    std::array<PhysicalLayoutLease, 1u> leases;
    CHECK(mapped_identity::AcquireDirectPhysicalLayoutLease(queries, generation, leases.front()) == S_OK);

    std::vector<std::byte> initial(physicalBytes, std::byte{0x55});
    std::fill_n(initial.data(), kPage, std::byte{0x27});
    CHECK(MakeUpload(device, initial, upload) &&
          SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(virtualBytes), readback)));
    Queue producer, reader;
    CHECK(producer.Initialize(device, D3D12_COMMAND_LIST_TYPE_DIRECT) &&
          reader.Initialize(device, D3D12_COMMAND_LIST_TYPE_COPY));
    const std::vector<UINT> tileCounts(layout->heapTileOffsets.size(), 1u);
    const InitialBufferTileMapping mappings{buffer.Get(), heap.Get(), layout->heapTileOffsets,
        tileCounts, static_cast<UINT>(tileCounts.size())};

    ComPtr<ID3D12RootSignature> rawRoot, typedRoot;
    ComPtr<ID3D12PipelineState> rawPipeline, typedPipeline;
    CHECK(CreateCounterPipeline(device, rawRoot, rawPipeline) && CreateCounterPipeline(device, typedRoot, typedPipeline, true));
    ComPtr<ID3D12DescriptorHeap> descriptors;
    const D3D12_DESCRIPTOR_HEAP_DESC viewHeap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1u,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    CHECK(SUCCEEDED(device.CreateDescriptorHeap(&viewHeap, IID_PPV_ARGS(descriptors.GetAddressOf()))));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    const UINT64 aliasWord = layout->nativeOrigins[1] + kPage + wordOffset;
    uav.Buffer.FirstElement = aliasWord / sizeof(UINT32);
    uav.Buffer.NumElements = 1u;
    device.CreateUnorderedAccessView(buffer.Get(), nullptr, &uav, descriptors->GetCPUDescriptorHandleForHeapStart());

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    CHECK(SUCCEEDED(device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf()))) &&
          SUCCEEDED(device.CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
              IID_PPV_ARGS(commands.GetAddressOf()))));
    D3D12_RESOURCE_BARRIER transition{};
    transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    transition.Transition = {buffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    D3D12_RESOURCE_BARRIER alias{};
    alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    commands->CopyBufferRegion(buffer.Get(), 0ull, upload.Get(), 0ull, physicalBytes);
    commands->ResourceBarrier(1u, &transition);
    commands->SetComputeRootSignature(rawRoot.Get());
    commands->SetPipelineState(rawPipeline.Get());
    commands->SetComputeRootUnorderedAccessView(0u, buffer->GetGPUVirtualAddress() + layout->nativeOrigins[0] + wordOffset);
    commands->Dispatch(2u, 1u, 1u);
    // Flush before addressing the same tile through a different GPU VA.
    commands->ResourceBarrier(1u, &alias);
    ID3D12DescriptorHeap* const bound[]{descriptors.Get()};
    commands->SetDescriptorHeaps(1u, bound);
    commands->SetComputeRootSignature(typedRoot.Get());
    commands->SetPipelineState(typedPipeline.Get());
    commands->SetComputeRootDescriptorTable(0u, descriptors->GetGPUDescriptorHandleForHeapStart());
    commands->Dispatch(1u, 1u, 1u);
    transition.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    transition.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    const std::array endBarriers{alias, transition};
    commands->ResourceBarrier(static_cast<UINT>(endBarriers.size()), endBarriers.data());
    CHECK(SUCCEEDED(commands->Close()));
    ID3D12CommandList* const lists[]{commands.Get()};
    const std::array writes{
        WritableBufferOwnershipChange{buffer.Get(), {wordOffset, wordOffset + 8ull}, WritableBufferOwner::Gpu},
        WritableBufferOwnershipChange{buffer.Get(), {aliasWord, aliasWord + 4ull}, WritableBufferOwner::Gpu},
    };
    IUnknown* const retained[]{buffer.Get(), heap.Get(), upload.Get(), allocator.Get(), descriptors.Get(),
        rawRoot.Get(), typedRoot.Get(), rawPipeline.Get(), typedPipeline.Get()};
    const SubmissionLayoutAdmission admission{.writableBufferOwnership = writes, .initialTiles = &mappings};
    UINT64 produced = 0ull;
    CHECK(SUCCEEDED(producer.submission->Execute(1u, lists, &produced, retained, false, false,
        nullptr, nullptr, 0u, {}, leases, admission)) && produced &&
        reader.WaitOn(producer, produced) && SUCCEEDED(producer.submission->Wait(produced)));
    auto& tracker = GpuWrittenResourceTracker::Instance();
    tracker.MarkRecordedWrite(buffer.Get(), aliasWord, aliasWord + 4ull);
    tracker.MarkRecordedWrite(buffer.Get(), wordOffset + 4ull, wordOffset + 8ull);
    CHECK(tracker.IsRangeWritten(buffer.Get(), wordOffset, 4ull) &&
          tracker.IsRangeWritten(buffer.Get(), aliasWord + 4ull, 4ull) &&
          !tracker.IsRangeWritten(buffer.Get(), wordOffset + 8ull, 4ull));
    heap.Reset();
    const auto retainedHeap = ReferenceWritableBufferTileHeap(*buffer.Get());
    CHECK(retainedHeap && retainedHeap->GetDesc().SizeInBytes == physicalBytes);
    WritableBufferMigrationReservation reservation;
    ID3D12Resource* const tracked[]{buffer.Get()};
    std::vector<WritableBufferRange> owned;
    CHECK(SUCCEEDED(reservation.Acquire(tracked)) && SUCCEEDED(reservation.GetAdmittedWrites(*buffer.Get(), owned)) &&
          owned.size() == 1u && owned[0].begin == wordOffset && owned[0].end == wordOffset + 8ull);
    reservation.Release();

    ComPtr<ID3D12CommandAllocator> copyAllocator;
    ComPtr<ID3D12GraphicsCommandList> copy;
    CHECK(SUCCEEDED(device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(copyAllocator.GetAddressOf()))) &&
          SUCCEEDED(device.CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_COPY, copyAllocator.Get(), nullptr,
              IID_PPV_ARGS(copy.GetAddressOf()))));
    copy->CopyBufferRegion(readback.Get(), 0ull, buffer.Get(), 0ull, virtualBytes);
    CHECK(SUCCEEDED(copy->Close()));
    ID3D12CommandList* const copies[]{copy.Get()};
    IUnknown* const readRetained[]{buffer.Get(), readback.Get(), copyAllocator.Get()};
    const auto read = [&] {
        UINT64 point = 0ull;
        return SUCCEEDED(reader.submission->Execute(1u, copies, &point, readRetained,
            false, false, nullptr, nullptr, 0u, {}, leases)) && point && SUCCEEDED(reader.submission->Wait(point));
    };
    CHECK(read() && SUCCEEDED(device.GetDeviceRemovedReason()));

    const std::array<UINT32, 2u> incremented{0x27272729u, 0x27272728u};
    std::memcpy(initial.data() + wordOffset, incremented.data(), sizeof(incremented));
    const auto matches = [&] {
        auto expected = initial;
        expected.insert(expected.end(), initial.begin() + kPage, initial.end());
        expected.insert(expected.end(), initial.begin(), initial.begin() + kPage);
        return CheckReadback(*readback.Get(), expected);
    };
    CHECK(matches());

    // A CPU upload through the second virtual view reclaims only those bytes
    // from the same canonical owner. The adjacent GPU-written word survives.
    constexpr UINT32 cpuWord = 0x01806C3Bu;
    ComPtr<ID3D12Resource> reclaimUpload;
    CHECK(MakeUpload(device, std::as_bytes(std::span(&cpuWord, 1u)), reclaimUpload) &&
          SUCCEEDED(copyAllocator->Reset()) && SUCCEEDED(copy->Reset(copyAllocator.Get(), nullptr)));
    copy->CopyBufferRegion(buffer.Get(), aliasWord, reclaimUpload.Get(), 0ull, sizeof(cpuWord));
    CHECK(SUCCEEDED(copy->Close()));
    const WritableBufferOwnershipChange reclaim{buffer.Get(), {aliasWord, aliasWord + sizeof(cpuWord)},
        WritableBufferOwner::CpuUpload};
    IUnknown* const reclaimRetained[]{buffer.Get(), reclaimUpload.Get(), copyAllocator.Get()};
    UINT64 reclaimed = 0ull;
    CHECK(SUCCEEDED(reader.submission->Execute(1u, copies, &reclaimed, reclaimRetained, false, false,
          nullptr, nullptr, 0u, {}, leases, {.writableBufferOwnership = {&reclaim, 1u}})) && reclaimed &&
          SUCCEEDED(reader.submission->Wait(reclaimed)) && SUCCEEDED(reservation.Acquire(tracked)) &&
          SUCCEEDED(reservation.GetAdmittedWrites(*buffer.Get(), owned)) && owned.size() == 1u &&
          owned[0].begin == wordOffset + sizeof(cpuWord) && owned[0].end == wordOffset + 8ull);
    reservation.Release();
    CHECK(tracker.ClearWrittenRange(buffer.Get(), aliasWord, aliasWord + sizeof(cpuWord)) &&
          !tracker.IsRangeWritten(buffer.Get(), wordOffset, sizeof(cpuWord)) &&
          tracker.IsRangeWritten(buffer.Get(), aliasWord + sizeof(cpuWord), sizeof(cpuWord)));
    CHECK(SUCCEEDED(copyAllocator->Reset()) && SUCCEEDED(copy->Reset(copyAllocator.Get(), nullptr)));
    copy->CopyBufferRegion(readback.Get(), 0ull, buffer.Get(), 0ull, virtualBytes);
    CHECK(SUCCEEDED(copy->Close()) && read());
    std::memcpy(initial.data() + wordOffset, &cpuWord, sizeof(cpuWord));
    CHECK(matches());
    const auto luid = device.GetAdapterLuid();
    std::printf("PASS: reserved buffer shares a tile across nonadjacent GPU windows (LUID %08lx%08lx)\n",
        static_cast<unsigned long>(luid.HighPart), static_cast<unsigned long>(luid.LowPart));
    std::puts("PASS: native admission and CPU reclaim use one ownership interval for tiled aliases");
    return true;
}

bool RunTiledFamilyOracle(ID3D12Device& device, bool migrateLivePeer)
{
    // The bridge forces two different physical tiles to the same affine
    // offset. The same conflict occurs in larger transitive XMem families.
    constexpr std::array<size_t, 3u> left{0u, 1u, 2u}, right{3u, 4u, 5u};
    constexpr std::array<size_t, 2u> bridge{2u, 4u};
    const std::array<std::span<const size_t>, 3u> windows{left, bridge, right};
    PhysicalFixture physical;
    FamilyFixture fixture{device, physical};
    CHECK(physical.Load() && physical.AllocatePages(6u));
    std::vector<std::byte> expected(6ull * kPage);
    for (size_t i = 0u; i < 6u; ++i) {
        std::fill_n(expected.data() + i * kPage, kPage, static_cast<std::byte>(0x2Cu + 31u * i));
    }
    const auto create = [&](size_t index) {
        const auto pages = windows[index];
        CHECK(physical.OpenWindow(index, pages));
        for (size_t i = 0u; i < pages.size(); ++i) {
            std::memcpy(physical.Data(index) + i * kPage, expected.data() + pages[i] * kPage, kPage);
        }
        const auto desc = BufferDesc(pages.size() * kPage, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        CHECK(SUCCEEDED(ScarlettDevice::CreateUmaResource(&fixture.titleDevice, physical.Data(index), &desc,
            IID_PPV_ARGS(fixture.views[index].GetAddressOf()), "0x428")) &&
            !ScarlettResource::UnwrapIfMaterialized(fixture.views[index].Get()));
        return true;
    };
    Queue producer, reader;
    CHECK(producer.Initialize(device, D3D12_COMMAND_LIST_TYPE_DIRECT) &&
          reader.Initialize(device, D3D12_COMMAND_LIST_TYPE_COPY));

    ID3D12Resource* oldBacking = nullptr;
    WritableBufferMigrationSource old;
    constexpr UINT64 markerOffset = 0x180ull;
    const auto marker = std::as_bytes(std::span(kGpuMarker));
    if (migrateLivePeer) {
        CHECK(EnableAsyncInitialUploads(fixture) && create(kRight));
        oldBacking = ScarlettResource::Unwrap(fixture.views[kRight].Get());
        CHECK(oldBacking && oldBacking->GetDesc().Width == right.size() * kPage);
        const auto* proxy = ScarlettResource::TryFromResource(fixture.views[kRight].Get());
        CHECK(proxy && fixture.registry->ResolveBufferRegistration(proxy->TitleRegistrationToken(), old.binding));
        old.originalLayout = GetStandaloneWritableBufferLayout(*oldBacking);
        CHECK(old.originalLayout);
    }
    CHECK(create(kLeft) && create(kBridge));
    if (!migrateLivePeer) CHECK(create(kRight));
    const auto* seed = ScarlettResource::TryFromResource(fixture.views[kLeft].Get());
    WritableBufferFamilyPlan plan;
    CHECK(seed && PlanWritableBufferFamily(*fixture.registry, seed->TitleRegistrationToken(), plan) == S_OK &&
          plan.tiles && plan.members.size() == windows.size() && plan.storageBytes == 6ull * kPage);

    ComPtr<ID3D12Resource> replacement;
    ID3D12Resource* backing = nullptr;
    const std::array layouts{plan.physicalLayout};
    if (migrateLivePeer) {
        // Submit through the tracked native backing. The old XMem mirror
        // purposely retains its initial bytes, so a CPU copy cannot pass.
        ComPtr<ID3D12Resource> upload;
        Recording writer;
        CHECK(MakeUpload(device, marker, upload) && writer.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
        writer.Copy(oldBacking, kPage + markerOffset, upload.Get(), 0ull, marker.size());
        WritableBufferMigrationReservation reservation;
        ID3D12Resource* const source[]{oldBacking};
        CHECK(SUCCEEDED(reservation.Acquire(source)));
        for (const auto& use : reservation.LastUses()) {
            CHECK(SUCCEEDED(producer.submission->WaitExternalFence(use.fence.Get(), use.value)));
        }
        reservation.Release();
        UINT64 produced = 0ull;
        CHECK(writer.Close() && SUCCEEDED(writer.Submit(producer, {}, produced)) && produced &&
              SUCCEEDED(reservation.Acquire(source)));
        CHECK(PrepareWritableBufferReplacement(device, *reader.submission, plan, old.binding.scarlettDesc,
            {&old, 1u}, reservation, replacement) == S_OK && replacement);
        backing = replacement.Get();
        std::memcpy(expected.data() + 4ull * kPage + markerOffset, marker.data(), marker.size());
    } else {
        backing = ScarlettResource::Unwrap(fixture.views[kLeft].Get());
        CHECK(backing && fixture.titleDevice.vramBudget->SnapshotStats().liveUmaL1Bytes == plan.storageBytes);
        const auto lease = GetWritableBufferBackingLayout(*backing);
        CHECK(lease);
        ComPtr<ID3D12Resource> upload;
        Recording writer;
        CHECK(MakeUpload(device, marker, upload) && writer.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
        const auto memberOrigin = [&](size_t index) {
            const auto* proxy = ScarlettResource::TryFromResource(fixture.views[index].Get());
            return proxy->SnapshotNativeBufferBinding().origin.value();
        };
        const UINT64 rightWord = memberOrigin(kRight) + kPage + markerOffset;
        const UINT64 bridgeWord = memberOrigin(kBridge) + kPage + markerOffset;
        CHECK(rightWord != bridgeWord);
        const ComputeBufferAliasWriter direct{backing, rightWord, rightWord + marker.size()};
        std::vector<ComputeBufferAliasCopy> copies;
        CHECK(PrepareComputeUavCrossAliasCopies(writer.list.get(), {&direct, 1u}, copies) == S_OK &&
              copies.empty());

        // A detached UAV shadow that writes the same physical bytes still
        // conflicts even though its copy-back has a different native offset.
        ComPtr<ID3D12Resource> shadow;
        CHECK(SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
            BufferDesc(marker.size(), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), shadow)));
        const ComputeBufferAliasWriter shadowed{backing, bridgeWord, bridgeWord + marker.size(), shadow.Get()};
        const std::array writes{direct, shadowed};
        ComputeBufferAliasFailure failure{};
        CHECK(PrepareComputeUavCrossAliasCopies(writer.list.get(), writes, copies, &failure) ==
              DXGI_ERROR_UNSUPPORTED && failure.reason && std::strcmp(failure.reason, "shadow-overlap") == 0 &&
              copies.empty());

        writer.Copy(fixture.views[kRight].Get(), kPage + markerOffset, upload.Get(), 0ull, marker.size());
        UINT64 produced = 0ull;
        CHECK(writer.Close() && SUCCEEDED(writer.Submit(producer, {&lease, 1u}, produced)) &&
              reader.WaitOn(producer, produced));
        std::memcpy(expected.data() + 4ull * kPage + markerOffset, marker.data(), marker.size());
    }
    CHECK(backing && GetWritableBufferTileLayout(*backing) && backing->GetDesc().Width == plan.nativeBytes);

    Recording copy;
    std::array<ComPtr<ID3D12Resource>, windows.size()> readbacks;
    CHECK(copy.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    for (size_t index = 0u; index < windows.size(); ++index) {
        const auto bytes = windows[index].size() * kPage;
        const auto member = std::find_if(plan.members.begin(), plan.members.end(), [&](const auto& candidate) {
            return candidate.binding.baseAddress == physical.Va(index);
        });
        CHECK(member != plan.members.end() &&
              SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                  BufferDesc(bytes), readbacks[index])));
        if (migrateLivePeer) {
            copy.Copy(readbacks[index].Get(), 0ull, backing, member->nativeOrigin, bytes);
        } else {
            const auto* proxy = ScarlettResource::TryFromResource(fixture.views[index].Get());
            const auto binding = proxy->SnapshotNativeBufferBinding();
            CHECK(binding.native.Get() == backing && binding.origin == member->nativeOrigin);
            copy.Copy(readbacks[index].Get(), 0ull, fixture.views[index].Get(), 0ull, bytes);
        }
    }
    UINT64 completed = 0ull;
    CHECK(copy.Close() && SUCCEEDED(copy.Submit(reader, layouts, completed)) &&
          completed && SUCCEEDED(reader.submission->Wait(completed)));
    for (size_t index = 0u; index < windows.size(); ++index) {
        std::vector<std::byte> ordered;
        for (size_t page : windows[index]) {
            const auto bytes = std::span(expected).subspan(page * kPage, kPage);
            ordered.insert(ordered.end(), bytes.begin(), bytes.end());
        }
        CHECK(CheckReadback(*readbacks[index].Get(), ordered));
    }
    std::puts(migrateLivePeer ?
        "PASS: tiled replacement migrates admitted GPU bytes and initializes the remaining physical storage" :
        "PASS: CreateUmaResource publishes a non-affine family with one charged physical heap");
    return true;
}

bool CreateIndirectConsumer(ID3D12Device& device, ComPtr<ID3D12RootSignature>& root,
    ComPtr<ID3D12PipelineState>& pipeline, ComPtr<ID3D12CommandSignature>& signature)
{
    CHECK(CreateCounterPipeline(device, root, pipeline));
    D3D12_INDIRECT_ARGUMENT_DESC argument{};
    argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    const D3D12_COMMAND_SIGNATURE_DESC signatureDesc{sizeof(D3D12_DISPATCH_ARGUMENTS), 1u, &argument, 0u};
    CHECK(SUCCEEDED(device.CreateCommandSignature(&signatureDesc, nullptr, IID_PPV_ARGS(signature.GetAddressOf()))));
    RegisterCommandSignatureMeta(signature.Get(), signatureDesc);
    return true;
}

bool RunJoinedShaderOracle(FamilyFixture& fixture, Queue& producer)
{
    using namespace cmdlist_core_detail;
    CHECK(fixture.physical.OpenWindow(kJoin) && fixture.CreateDeferred(kJoin) &&
          fixture.CheckWindow(kJoin, fixture.Parent()));
    const auto* const proxy = ScarlettResource::TryFromResource(fixture.views[kJoin].Get());
    const UINT64 token = proxy->TitleRegistrationToken();
    ScarlettResourceAddressRegistry::ResolvedEntry binding;
    CHECK(fixture.registry->ResolveBufferRegistration(token, binding));
    const auto joinedLayout = GetWritableBufferRegistrationLayout(binding);
    const auto originalLayout = GetWritableBufferBackingLayout(*fixture.Parent());
    CHECK(joinedLayout && originalLayout && joinedLayout != originalLayout);

    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12Resource> predicate, upload;
    constexpr UINT64 zero = 0ull;
    Recording initialize;
    CHECK(CreateCounterPipeline(fixture.device, root, pipeline) &&
          MakeUpload(fixture.device, std::as_bytes(std::span(&zero, 1u)), upload) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
              BufferDesc(sizeof(zero)), predicate)) && initialize.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    initialize.Copy(predicate.Get(), 0ull, upload.Get(), 0ull, sizeof(zero));
    UINT64 initialized = 0ull;
    CHECK(initialize.Close() && SUCCEEDED(initialize.Submit(producer, {}, initialized)) &&
          SUCCEEDED(producer.submission->Wait(initialized)));

    auto* const native = fixture.Parent();
    const ComputeBufferAliasWriter writer{native, kSharedWordOffset, kSharedWordOffset + sizeof(UINT32)};
    ID3D12Resource* const resources[]{native};
    constexpr UINT64 titleOffset = kSharedWordOffset - kWindows[kJoin].nativeOrigin;
    auto* const title = fixture.physical.Data(kJoin) + titleOffset;
    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u,
            D3D12_COMMAND_LIST_TYPE_DIRECT, producer.native, {}}, ScarlettCommandQueue::Release);
    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));

    for (const bool suppress : {false, true}) {
        Recording record;
        CHECK(record.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
        auto* const list = record.list.get();
        if (suppress) VTableSetPredicationX(list, predicate.Get(), 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
        PrepareSelectiveComputeUavReadbacks(list, {&writer, 1u}, resources);
        const auto recorded = RecordedPlacedBufferReadbacks(list);
        CHECK(std::any_of(recorded.begin(), recorded.end(), [&](const auto& readback) {
            return readback.selectiveRegistrationToken == token && readback.SelectiveNativeOffset() == kSharedWordOffset &&
                readback.destinationOffset == titleOffset && readback.rowBytes == sizeof(UINT32);
        }));

        D3D12_RESOURCE_BARRIER transition{};
        transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        transition.Transition = {native, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        list->desktop->ResourceBarrier(1u, &transition);
        list->desktop->SetComputeRootSignature(root.Get());
        list->desktop->SetPipelineState(pipeline.Get());
        list->desktop->SetComputeRootUnorderedAccessView(0u, native->GetGPUVirtualAddress() + kSharedWordOffset);
        list->desktop->Dispatch(1u, 1u, 1u);
        std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
        list->desktop->ResourceBarrier(1u, &transition);
        if (suppress) VTableSetPredicationX(list, nullptr, 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
        CHECK(record.Close());

        // The shader can change only the low byte. The title has independent
        // data in the other bytes of that word, including after suppression.
        const UINT32 cpuWord = suppress ? 0xD81536BCu : 0xCE5617AAu;
        std::memcpy(title, &cpuWord, sizeof(cpuWord));
        void* const lists[]{list};
        ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
        const UINT64 point = suppress ? 2ull : 1ull;
        CHECK(SUCCEEDED(ScarlettCommandQueue::Signal(queue.get(), fence.Get(), point)) &&
              WaitForFenceProgress(fence.Get(), point, 5000u, &fixture.device) == S_OK);
        UINT32 actual = 0u;
        std::memcpy(&actual, title, sizeof(actual));
        const UINT32 expected = suppress ? cpuWord : (cpuWord & 0xFFFFFF00u) | ((kGpuMarker[0] + 1u) & 0xFFu);
        CHECK(actual == expected);
    }
    std::puts("PASS: late-joined XMem publication keeps adjacent CPU bytes and honors GPU predication");
    return true;
}

bool RunProjectedIndirectOracle(FamilyFixture& fixture, Queue& producer)
{
    constexpr std::array<D3D12_DISPATCH_ARGUMENTS, 3u> gpuArguments{{{4u, 1u, 1u}, {7u, 1u, 1u}, {9u, 1u, 1u}}};
    constexpr uint32_t gpuCount = 2u;
    constexpr uint32_t canary = 0x39BC0EB8u;
    std::array<uint32_t, 10u> initialOutput{};
    initialOutput.fill(canary);
    const auto outputSize = sizeof(initialOutput);
    ComPtr<ID3D12Resource> arguments, count, outputUpload, output;
    CHECK(MakeUpload(fixture.device, std::as_bytes(std::span(gpuArguments)), arguments) &&
          MakeUpload(fixture.device, std::as_bytes(std::span(&gpuCount, 1u)), count) &&
          MakeUpload(fixture.device, std::as_bytes(std::span(initialOutput)), outputUpload) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
              BufferDesc(outputSize, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), output)));
    const auto releaseVirtual = [](void* ptr) { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); };
    const std::unique_ptr<void, decltype(releaseVirtual)> outputTitle(
        VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), releaseVirtual);
    CHECK(outputTitle);
    const auto outputVa = reinterpret_cast<UINT64>(outputTitle.get());
    const auto outputRegistration = fixture.registry->Register(outputVa, outputSize, output.Get());
    CHECK(outputRegistration.Valid());

    Recording produce;
    CHECK(produce.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    produce.Copy(fixture.views[kBridge].Get(), kArgumentOffset, arguments.Get(), 0ull, sizeof(gpuArguments));
    produce.Copy(fixture.views[kRight].Get(), kCountOffset, count.Get(), 0ull, sizeof(gpuCount));
    produce.Copy(output.Get(), 0ull, outputUpload.Get(), 0ull, outputSize);
    CHECK(produce.Close());
    const std::array layouts{GetWritableBufferBackingLayout(*fixture.Parent())};
    UINT64 produced = 0ull;
    CHECK(layouts.front() && SUCCEEDED(produce.Submit(producer, layouts, produced)));

    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12CommandSignature> signature;
    ComPtr<ID3D12Resource> readback;
    Queue consumer;
    CHECK(CreateIndirectConsumer(fixture.device, root, pipeline, signature) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(outputSize), readback)) &&
          consumer.Initialize(fixture.device, D3D12_COMMAND_LIST_TYPE_COMPUTE) && consumer.WaitOn(producer, produced));
    Recording consume;
    CHECK(consume.Open(fixture, D3D12_COMMAND_LIST_TYPE_COMPUTE));
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK(SUCCEEDED(fixture.device.CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.GetAddressOf()))));
    auto& list = *consume.list;
    list.activeDesktopDescriptorHeaps[0] = heap.Get();
    list.activeDesktopDescriptorHeapCount = 1u;
    auto rootEntry = std::make_shared<scarlett_compute::RootSignatureCatalog::Entry>();
    rootEntry->root = root;
    rootEntry->params.resize(1u);
    rootEntry->params[0].type = D3D12_ROOT_PARAMETER_TYPE_UAV;
    auto plan = std::make_shared<translated_shader_cache::TranslatedComputePlan>();
    plan->rootDescriptors.push_back({0u, 0u, D3D12_ROOT_PARAMETER_TYPE_UAV, false});
    auto psoEntry = std::make_shared<scarlett_compute::ComputePipelineRegistry::Entry>();
    psoEntry->pipeline = pipeline;
    psoEntry->root = root;
    psoEntry->translatedRoot = root;
    psoEntry->translatedPlan = std::move(plan);
    list.computeRecording.BindComputeRootSignature(root.Get(), rootEntry);
    list.computeRecording.BindComputePipeline(psoEntry, pipeline.Get());
    list.computeRecording.StageRootUav(0u, outputVa);

    // Use the resource-pointer argument form and the title-VA count form to
    // cover both projection resolution paths in the same native dispatch.
    CHECK(list.TryRecordTranslatedExecuteIndirect(signature.Get(), static_cast<UINT>(gpuArguments.size()),
        fixture.views[kBridge].Get(), kArgumentOffset, reinterpret_cast<void*>(fixture.physical.Va(kRight)), kCountOffset) &&
        list.indirectClampScratch && SUCCEEDED(list.recordingStatus));
    D3D12_RESOURCE_BARRIER toSource{};
    toSource.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toSource.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list.desktop->ResourceBarrier(1u, &toSource);
    list.desktop->CopyBufferRegion(readback.Get(), 0u, output.Get(), 0u, outputSize);
    CHECK(consume.Close());
    UINT64 consumed = 0ull;
    CHECK(SUCCEEDED(consume.Submit(consumer, layouts, consumed)) && consumed &&
          SUCCEEDED(consumer.submission->Wait(consumed)));
    for (const auto& dispatch : std::span(gpuArguments).first(gpuCount)) {
        for (uint32_t i = 0u; i < dispatch.ThreadGroupCountX; ++i) ++initialOutput[i];
    }
    CHECK(CheckReadback(*readback.Get(), std::as_bytes(std::span(initialOutput))));
    std::puts("PASS: projected GPU argument and count buffers drive the expected indirect dispatch workgroups");
    return true;
}

bool CreateNativeDevice(ComPtr<ID3D12Device>& out)
{
    const HMODULE module = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = module ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(module, "D3D12CreateDevice")) : nullptr;
    return create && SUCCEEDED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(out.GetAddressOf()))) && out;
}

bool CheckExpansionPublication(FamilyFixture& fixture, Queue& reader, const WritableBufferFamilyPlan& plan,
    const WritableBufferMigrationSource& source, const ComPtr<ID3D12Resource>& prepared,
    const WritableBufferMigrationReservation& reservation, UINT64 sourceOrigin, UINT64 marker,
    size_t markerBytes, std::span<const std::byte> expectedBacking)
{
    using Registry = ScarlettResourceAddressRegistry;
    // Exercise the registry's cutover separately from the title proxy and
    // descriptor rebinding. Both registrations use the real expanded fixture.
    const auto registry = Registry::Create();
    CHECK(registry);
    const UINT64 sourceVa = fixture.physical.Va(kBridge);
    const UINT64 peerVa = fixture.physical.Va(kLeft);
    const auto& sourceDesc = source.binding.scarlettDesc;
    const auto* const peer = ScarlettResource::TryFromResource(fixture.views[kLeft].Get());
    CHECK(peer);
    const auto& peerDesc = peer->ScarlettDesc();
    auto* const oldNative = source.binding.native.Get();
    auto* const newNative = prepared.Get();
    auto warm = registry->Register(sourceVa, source.binding.backingBytes, oldNative,
        &sourceDesc, fixture.views[kBridge].Get(), nullptr, true);
    auto cold = registry->RegisterLazy(peerVa, peerDesc.Width, fixture.views[kLeft].Get(),
        peer->PlannedNativeDesc(), &peerDesc);
    CHECK(warm.Valid() && cold.Valid() && newNative && plan.physicalLayout && source.originalLayout);
    const std::array<Registry::ProjectedAttachment, 2u> attachments{{
        {&warm, sourceOrigin, oldNative, source.binding.nativeBaseOffset},
        {&cold, 0ull},
    }};
    struct Owners {
        std::array<ComPtr<ID3D12Resource>, 2u> active;
        std::array<ComPtr<ID3D12Resource>, 2u> staged;
        std::array<ComPtr<ID3D12Resource>, 2u> previous;
    } owners{{ComPtr<ID3D12Resource>(oldNative), {}}, {prepared, prepared}, {}};
    Registry::BindingRemoval retirement{};
    const Registry::ProjectedFamilyPublication publish{
        .publish = [](void* context) noexcept {
            auto& owners = *static_cast<Owners*>(context);
            owners.previous.swap(owners.active);
            owners.active.swap(owners.staged);
        }, .context = &owners, .reservation = &reservation, .retired = {&retirement, 1u}};
    const std::array<const XMemCompatPhysicalLayoutLease*, 2u> layouts{
        plan.physicalLayout.get(), source.originalLayout.get()};
    const auto attach = [&](UINT64 generation) noexcept {
        return registry->AttachProjectedFamily(attachments, newNative, newNative->GetDesc(),
            registry->BufferMutationEpoch(), layouts, generation, publish);
    };
    Registry::ResolvedEntry warmBinding, coldBinding;
    const auto stillOriginal = [&] {
        return registry->ResolveBufferRegistration(warm.Token(), warmBinding) &&
            registry->ResolveBufferRegistration(cold.Token(), coldBinding) &&
            warmBinding.native.Get() == oldNative && !coldBinding.native && !retirement.native &&
            owners.active[0].Get() == oldNative && !owners.active[1] &&
            !registry->IsNativeBindingCurrent(newNative, warm.Token());
    };
    {
        // A second proxy owner can appear without a new VA registration.
        CHECK(registry->AcquireNativeOwner(oldNative));
        CHECK(attach(plan.mappingGeneration) == HRESULT_FROM_WIN32(ERROR_RETRY) && stillOriginal());
        const auto owner = registry->ReleaseNativeOwner(oldNative, false);
        CHECK(owner.native == oldNative && owner.remainingNativeOwners == 1u);
    }

    constexpr size_t tempPhysicalPage = 0u;
    CHECK(fixture.physical.OpenWindow(kSink, {&tempPhysicalPage, 1u}));
    CHECK(attach(plan.mappingGeneration) == HRESULT_FROM_WIN32(ERROR_RETRY) && stillOriginal());
    CHECK(fixture.physical.CloseWindow(kSink));
    UINT64 generation = 0ull;
    Registry::SpanMetadata oldMetadata{};
    CHECK(registry->TryPeekByNativeMetadata(oldNative, oldMetadata) && oldMetadata.token == warm.Token() &&
          mapped_identity::TryGetStableMappingGeneration(generation) && generation != plan.mappingGeneration &&
          attach(generation) == S_OK && retirement.native == oldNative && retirement.retirement &&
          owners.previous[0].Get() == oldNative && owners.active[0].Get() == newNative &&
          owners.active[1].Get() == newNative);
    CHECK(!registry->AcquireNativeOwner(oldNative) && !registry->TryPeekByNativeMetadata(oldNative, oldMetadata));
    CHECK(registry->ResolveBufferRegistration(warm.Token(), warmBinding) &&
          registry->ResolveBufferRegistration(cold.Token(), coldBinding) &&
          warmBinding.native.Get() == newNative && warmBinding.nativeBaseOffset == sourceOrigin &&
          warmBinding.backingBytes == sourceDesc.Width && coldBinding.native.Get() == newNative &&
          coldBinding.nativeBaseOffset == 0ull && coldBinding.backingBytes == peerDesc.Width &&
          warmBinding.isProjectedBuffer && coldBinding.isProjectedBuffer);

    ComPtr<ID3D12Resource> readback;
    Recording record;
    const auto expected = expectedBacking.subspan(sourceOrigin + marker, markerBytes);
    CHECK(SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
        BufferDesc(2u * expected.size()), readback)) && record.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    const UINT64 nativeMarker = warmBinding.nativeBaseOffset + marker;
    record.Copy(readback.Get(), 0ull, warmBinding.native.Get(), nativeMarker, expected.size());
    record.Copy(readback.Get(), expected.size(), coldBinding.native.Get(),
        coldBinding.nativeBaseOffset + sourceOrigin + marker, expected.size());
    const std::array leases{plan.physicalLayout};
    UINT64 fence = 0ull;
    std::vector<std::byte> both(expected.begin(), expected.end());
    both.insert(both.end(), expected.begin(), expected.end());
    CHECK(record.Close() && SUCCEEDED(record.Submit(reader, leases, fence)) && fence &&
          SUCCEEDED(reader.submission->Wait(fence)) && CheckReadback(*readback.Get(), both));

    // A later window shares the last page of this replacement and extends it
    // by one more page. CPU views of both previously copied GPU markers are stale.
    constexpr auto newTailByte = std::byte{0x62};
    const size_t oldPages = expectedBacking.size() / kPage;
    const std::array tailPages{oldPages - 1u, oldPages};
    CHECK(fixture.physical.OpenWindow(kJoin, tailPages) && fixture.CreateDeferred(kJoin));
    std::memset(fixture.physical.Data(kJoin) + kPage, std::to_integer<int>(newTailByte), kPage);
    auto* const tail = ScarlettResource::TryFromResource(fixture.views[kJoin].Get());
    const auto& tailDesc = tail->ScarlettDesc();
    const auto growth = registry->RegisterLazy(fixture.physical.Va(kJoin), tailDesc.Width,
        fixture.views[kJoin].Get(), tail->PlannedNativeDesc(), &tailDesc);
    WritableBufferFamilyPlan secondPlan;
    const UINT64 extra = tailDesc.Width - kPage;
    CHECK(growth.Valid() && PlanWritableBufferFamily(*registry, growth.Token(), secondPlan) == S_OK &&
          secondPlan.nativeBytes == expectedBacking.size() + extra && secondPlan.members.size() == 3u);
    const std::array sources{
        WritableBufferMigrationSource{warmBinding, plan.physicalLayout},
        WritableBufferMigrationSource{coldBinding, plan.physicalLayout}};
    WritableBufferMigrationReservation nextReservation;
    ID3D12Resource* const nextSources[]{newNative};
    const HRESULT nextReservationHr = nextReservation.Acquire(nextSources);
    if (FAILED(nextReservationHr)) {
        std::fprintf(stderr, "First replacement has no successor-use state: 0x%08lX\n",
            static_cast<DWORD>(nextReservationHr));
    }
    CHECK(SUCCEEDED(nextReservationHr));
    ComPtr<ID3D12Resource> next;
    CHECK(SUCCEEDED(PrepareWritableBufferReplacement(fixture.device, *reader.submission, secondPlan,
              newNative->GetDesc(), sources, nextReservation, next)) && next);
    std::vector<std::byte> expandedAgain(expectedBacking.begin(), expectedBacking.end());
    expandedAgain.resize(static_cast<size_t>(secondPlan.nativeBytes), newTailByte);
    ComPtr<ID3D12Resource> secondReadback;
    Recording secondCopy;
    CHECK(SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
        BufferDesc(secondPlan.nativeBytes), secondReadback)) && secondCopy.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    secondCopy.Copy(secondReadback.Get(), 0ull, next.Get(), 0ull, secondPlan.nativeBytes);
    const std::array secondLeases{secondPlan.physicalLayout};
    CHECK(secondCopy.Close() && SUCCEEDED(secondCopy.Submit(reader, secondLeases, fence)) &&
          SUCCEEDED(reader.submission->Wait(fence)) && CheckReadback(*secondReadback.Get(), expandedAgain));
    std::puts("PASS: second physical expansion preserves GPU data inherited from the first replacement");

    retirement.retirement.reset();
    CHECK(registry->AcquireNativeOwner(oldNative));
    const auto oldOwner = registry->ReleaseNativeOwner(oldNative, false);
    const auto warmRemoval = warm.Reset();
    const auto coldRemoval = cold.Reset();
    const auto firstOwner = registry->ReleaseNativeOwner(newNative, false);
    const auto lastOwner = registry->ReleaseNativeOwner(newNative, false);
    CHECK(oldOwner.native == oldNative && !oldOwner.remainingNativeOwners &&
          warmRemoval.remainingNativeBindings == 1u && coldRemoval.remainingNativeBindings == 0u &&
          firstOwner.remainingNativeOwners == 1u && lastOwner.remainingNativeOwners == 0u);
    std::puts("PASS: expansion publishes both title tokens atomically and gates old owners after rollback");
    return true;
}

bool CheckExpansionCpuReclaim(FamilyFixture& fixture, Queue& producer, Queue& migrationQueue,
    const WritableBufferFamilyPlan& plan, const WritableBufferMigrationSource& source, UINT64 nativeOrigin)
{
    constexpr UINT64 pageBytes = 4096ull;
    constexpr UINT64 firstPage = 0x18000ull;
    constexpr UINT64 reclaimPage = firstPage + pageBytes;
    constexpr UINT64 rewriteOffset = 32ull;
    constexpr UINT64 newCpuOffset = 256ull;
    constexpr size_t newCpuBytes = 128u;
    auto* const native = source.binding.native.Get();
    const auto rewrite = std::as_bytes(std::span(kGpuMarker));
    std::vector<std::byte> gpuPages(3ull * pageBytes, std::byte{0xCB});
    ComPtr<ID3D12Resource> upload, rewriteUpload;
    Recording initialRefresh, gpuWriter, laterGpuWriter;
    CHECK(MakeUpload(fixture.device, gpuPages, upload) && MakeUpload(fixture.device, rewrite, rewriteUpload) &&
          initialRefresh.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT) &&
          gpuWriter.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT) &&
          laterGpuWriter.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    UmaBufferRefreshContext refresh{};
    refresh.device = &fixture.device;
    refresh.cmdList = initialRefresh.list->desktop.Get();
    refresh.resourceRegistry = fixture.registry.get();
    refresh.transferResources = &initialRefresh.list->transferResources;
    refresh.writableBufferOwnership = &initialRefresh.list->writableBufferOwnership;
    // The first consumer creates the radix leaves that later DirectStorage
    // notifications stamp without allocating.
    const auto initial = RefreshRegisteredUmaBufferAtVa(refresh, native,
        source.binding.baseAddress + firstPage, gpuPages.size(), source.binding.token);
    UINT64 initialPoint = 0ull;
    CHECK((initial.DidSync() || initial.status == UmaBufferRefreshStatus::UpToDate) && initialRefresh.Close() &&
          SUCCEEDED(initialRefresh.Submit(producer, {}, initialPoint)) &&
          SUCCEEDED(producer.submission->Wait(initialPoint)));
    gpuWriter.Copy(native, firstPage, upload.Get(), 0ull, gpuPages.size());
    UINT64 producerPoint = 0ull;
    CHECK(gpuWriter.Close() && SUCCEEDED(gpuWriter.Submit(producer, {}, producerPoint)) &&
          SUCCEEDED(producer.submission->Wait(producerPoint)));

    const UINT64 reclaimVa = source.binding.baseAddress + reclaimPage;
    auto* const cpuPage = fixture.physical.Data(kBridge) + reclaimPage;
    // DirectStorage signals the title write, which refreshes only this dirty page.
    MarkDirectStorageDirtyRange(reclaimVa, pageBytes);
    std::memset(cpuPage, 0xE2, pageBytes);
    MarkDirectStorageDirtyRange(reclaimVa, pageBytes);
    refresh.cmdList = laterGpuWriter.list->desktop.Get();
    refresh.transferResources = &laterGpuWriter.list->transferResources;
    refresh.writableBufferOwnership = &laterGpuWriter.list->writableBufferOwnership;
    refresh.deferGpuCopyToPrologue = true;
    const auto staged = RefreshRegisteredUmaBufferAtVa(refresh, native, reclaimVa, pageBytes, source.binding.token);
    CHECK(staged.DidSync() && staged.recordedGpuCopy);

    WritableBufferMigrationReservation reservation;
    ID3D12Resource* const sources[]{native};
    std::vector<WritableBufferRange> admitted;
    CHECK(SUCCEEDED(reservation.Acquire(sources)) && SUCCEEDED(reservation.GetAdmittedWrites(*native, admitted)) &&
          std::any_of(admitted.begin(), admitted.end(), [](const auto& range) {
              return range.begin == firstPage && range.end == firstPage + 3ull * pageBytes;
          }));
    reservation.Release();
    laterGpuWriter.Copy(native, reclaimPage + rewriteOffset, rewriteUpload.Get(), 0ull, rewrite.size());
    CHECK(laterGpuWriter.Close());
    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u,
            D3D12_COMMAND_LIST_TYPE_DIRECT, producer.native, {}}, ScarlettCommandQueue::Release);
    ComPtr<ID3D12Fence> completed;
    const std::unique_ptr<void, decltype(&CloseHandle)> event(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    CHECK(event && SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&completed))));
    void* const lists[]{laterGpuWriter.list.get()};
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
    CHECK(SUCCEEDED(ScarlettCommandQueue::Signal(queue.get(), completed.Get(), 1ull)) &&
          SUCCEEDED(completed->SetEventOnCompletion(1ull, event.get())) &&
          WaitForSingleObject(event.get(), 5000u) == WAIT_OBJECT_0);

    // Use newer CPU bytes than the uploaded snapshot so a GPU read of the old
    // backing cannot accidentally satisfy the migration test.
    std::memset(cpuPage + newCpuOffset, 0xA9, newCpuBytes);
    std::memset(gpuPages.data() + pageBytes, 0xE2, pageBytes);
    std::memcpy(gpuPages.data() + pageBytes + rewriteOffset, rewrite.data(), rewrite.size());
    std::memset(gpuPages.data() + pageBytes + newCpuOffset, 0xA9, newCpuBytes);
    ComPtr<ID3D12Resource> replacement;
    CHECK(SUCCEEDED(reservation.Acquire(sources)) &&
          SUCCEEDED(PrepareWritableBufferReplacement(fixture.device, *migrationQueue.submission, plan,
              source.binding.scarlettDesc, {&source, 1u}, reservation, replacement)) && replacement);
    ComPtr<ID3D12Resource> readback;
    Recording verify;
    CHECK(verify.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(gpuPages.size()), readback)));
    verify.Copy(readback.Get(), 0ull, replacement.Get(), nativeOrigin + firstPage, gpuPages.size());
    UINT64 point = 0ull;
    CHECK(verify.Close() && SUCCEEDED(verify.Submit(migrationQueue, {}, point)) &&
          SUCCEEDED(migrationQueue.submission->Wait(point)) && CheckReadback(*readback.Get(), gpuPages));
    std::puts("PASS: admitted UMA prologue reclaims one page and preserves adjacent and later GPU writes");
    return true;
}

bool RunExpansionMigrationOracle(FamilyFixture& fixture)
{
    // The last skinning failure put the first 0xB0000 bytes of the 12 MiB
    // window at offset 0x750000 in the 8 MiB window.
    constexpr UINT64 sourceBytes = 0xC00000ull;
    constexpr UINT64 peerBytes = 0x800000ull;
    constexpr UINT64 sourceOrigin = 0x750000ull;
    constexpr UINT64 overlap = peerBytes - sourceOrigin;
    constexpr UINT64 expandedBytes = sourceOrigin + sourceBytes;
    Queue direct, secondWriter, migrationQueue;
    GpuGate initialUploadGate;
    CHECK(SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&initialUploadGate.fence))));
    std::vector<size_t> pages(expandedBytes / kPage + 1u);
    std::iota(pages.begin(), pages.end(), 0u);
    CHECK(EnableAsyncInitialUploads(fixture) && fixture.physical.AllocatePages(pages.size()) &&
          fixture.physical.OpenWindow(kBridge, std::span(pages).subspan(sourceOrigin / kPage, sourceBytes / kPage)) &&
          fixture.physical.OpenWindow(kLeft, std::span(pages).first(peerBytes / kPage)));
    std::memset(fixture.physical.Data(kLeft), 0xA5, peerBytes);
    std::memset(fixture.physical.Data(kBridge) + overlap, 0x5C, sourceBytes - overlap);

    const auto desc = BufferDesc(sourceBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const auto peerDesc = BufferDesc(peerBytes, desc.Flags);
    auto& source = fixture.views[kBridge];
    auto& peer = fixture.views[kLeft];
    const auto createTitleBuffer = [&](size_t window, const D3D12_RESOURCE_DESC& shape, auto& out) {
        return ScarlettDevice::CreateUmaResource(&fixture.titleDevice, fixture.physical.Data(window), &shape,
            IID_PPV_ARGS(out.GetAddressOf()), "0x428");
    };
    CHECK(SUCCEEDED(createTitleBuffer(kBridge, desc, source)));
    ID3D12Resource* oldBacking = nullptr;
    {
        // Delay the real initial upload before it is enqueued. The auxiliary
        // wait uses the same hook as the uploader's other GPU dependencies.
        static thread_local ID3D12Fence* initialGate = nullptr;
        auto& pool = srv_backing::UmaReservedTilePool::Instance();
        initialGate = initialUploadGate.fence.Get();
        const auto previous = pool.RegisterAuxiliaryQueueWait(+[](ID3D12CommandQueue* queue) noexcept {
            return queue->Wait(initialGate, 1ull);
        });
        oldBacking = ScarlettResource::Unwrap(source.Get());
        pool.RegisterAuxiliaryQueueWait(previous);
        initialGate = nullptr;
    }
    CHECK(oldBacking && oldBacking->GetDesc().Width == sourceBytes);
    const auto sourceToken = ScarlettResource::TryFromResource(source.Get())->TitleRegistrationToken();
    WritableBufferMigrationSource migrationSource;
    migrationSource.originalLayout = GetStandaloneWritableBufferLayout(*oldBacking);
    CHECK(fixture.registry->ResolveBufferRegistration(sourceToken, migrationSource.binding) && migrationSource.originalLayout);
    CHECK(SUCCEEDED(createTitleBuffer(kLeft, peerDesc, peer)));
    WritableBufferFamilyPlan plan;
    const auto peerToken = ScarlettResource::TryFromResource(peer.Get())->TitleRegistrationToken();
    CHECK(PlanWritableBufferFamily(*fixture.registry, peerToken, plan) == S_OK &&
          plan.nativeBytes == expandedBytes && plan.members.size() == 2u &&
          plan.members.back().binding.token == sourceToken && plan.members.back().nativeOrigin == sourceOrigin);

    CHECK(direct.Initialize(fixture.device, D3D12_COMMAND_LIST_TYPE_DIRECT) &&
          secondWriter.Initialize(fixture.device, D3D12_COMMAND_LIST_TYPE_COPY) &&
          migrationQueue.Initialize(fixture.device, D3D12_COMMAND_LIST_TYPE_COPY));
    WritableBufferMigrationReservation reservation;
    ID3D12Resource* const original[]{oldBacking};
    CHECK(SUCCEEDED(reservation.Acquire(original)) && reservation.LastUses().size() == 1u);
    const auto initialUpload = reservation.LastUses().front();
    CHECK(initialUpload.fence->GetCompletedValue() < initialUpload.value &&
          SUCCEEDED(direct.submission->WaitExternalFence(initialUpload.fence.Get(), initialUpload.value)));
    reservation.Release();
    GpuGate gate;
    CHECK(SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.fence))) &&
          SUCCEEDED(secondWriter.submission->WaitExternalFence(gate.fence.Get(), 1ull)));
    constexpr UINT64 markerA = 0x120ull;
    constexpr UINT64 markerB = sourceBytes - 0x100ull;
    constexpr UINT64 cpuOnlyOffset = 0x1800ull;
    constexpr UINT64 suppressedOffset = 0x2200ull;
    const auto payloadA = std::as_bytes(std::span(kGpuMarker));
    constexpr auto markerWordsB = std::array{0x62748516u, 0x97A83B4Cu, 0xFD1EA273u, 0x625D9A0Bu};
    const auto payloadB = std::as_bytes(std::span(markerWordsB));
    constexpr auto cpuWords = std::array{0xC26F8991u, 0x1162BBC5u, 0x588DC4CBu, 0x69A211BEu};
    const auto cpuPayload = std::as_bytes(std::span(cpuWords));
    ComPtr<ID3D12Resource> uploadA, uploadB, predicate, predicateUpload;
    constexpr UINT64 nonzeroPredicate = 1ull;
    CHECK(MakeUpload(fixture.device, payloadA, uploadA) && MakeUpload(fixture.device, payloadB, uploadB) &&
          MakeUpload(fixture.device, std::as_bytes(std::span(&nonzeroPredicate, 1u)), predicateUpload) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
              BufferDesc(sizeof(UINT64)), predicate)));
    Recording writerA, writerB, unsubmitted;
    CHECK(writerA.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT) &&
          writerB.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY) &&
          unsubmitted.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    writerA.Copy(predicate.Get(), 0ull, predicateUpload.Get(), 0ull, sizeof(UINT64));
    cmdlist_core_detail::VTableSetPredicationX(
        writerA.list.get(), predicate.Get(), 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
    writerA.Copy(oldBacking, markerA, uploadA.Get(), 0ull, payloadA.size());
    cmdlist_core_detail::VTableSetPredicationX(
        writerA.list.get(), predicate.Get(), 0ull, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    writerA.Copy(oldBacking, suppressedOffset, uploadA.Get(), 0ull, payloadA.size());
    writerB.Copy(oldBacking, markerB, uploadB.Get(), 0ull, payloadB.size());
    // Initial upload has already snapshotted the CPU bytes. A closed list
    // which never reaches the queue cannot take ownership of the later write.
    std::memcpy(fixture.physical.Data(kBridge) + cpuOnlyOffset, cpuPayload.data(), cpuPayload.size());
    std::memcpy(fixture.physical.Data(kBridge) + suppressedOffset, cpuPayload.data(), cpuPayload.size());
    unsubmitted.Copy(oldBacking, cpuOnlyOffset, uploadA.Get(), 0ull, payloadA.size());
    CHECK(writerA.Close() && writerB.Close() && unsubmitted.Close());
    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> titleQueue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u,
            D3D12_COMMAND_LIST_TYPE_DIRECT, direct.native, {}}, ScarlettCommandQueue::Release);
    void* const lists[]{writerA.list.get()};
    ScarlettCommandQueue::ExecuteCommandListsX(titleQueue.get(), 1u, lists, 0ull, 0u);
    DrainOrderedAsyncSubmitLaneForGlobalSync();
    const auto directFence = writerA.list->translatedSubmitFence;
    const UINT64 directValue = writerA.list->translatedSubmitValue;
    UINT64 copyValue = 0ull;
    CHECK(directFence && directValue && SUCCEEDED(secondWriter.submission->WaitExternalFence(directFence.Get(), directValue)) &&
          SUCCEEDED(writerB.Submit(secondWriter, {}, copyValue)));
    const auto copyFence = secondWriter.submission->ReferenceCompletionFence();
    CHECK(directFence && directValue && copyFence && copyValue && copyFence->GetCompletedValue() < copyValue);
    CHECK(SUCCEEDED(reservation.Acquire(original)));
    const auto hasFence = [&](ID3D12Fence* fence, UINT64 value) {
        return std::any_of(reservation.LastUses().begin(), reservation.LastUses().end(), [&](const auto& point) {
            return point.fence.Get() == fence && point.value == value;
        });
    };
    CHECK(reservation.LastUses().size() == 4u && hasFence(directFence.Get(), directValue) &&
          hasFence(copyFence.Get(), copyValue) && hasFence(initialUpload.fence.Get(), initialUpload.value) &&
          hasFence(writerA.list->translatedReadbackFence.Get(), writerA.list->translatedReadbackValue));

    ComPtr<ID3D12Resource> prepared;
    CHECK(PrepareWritableBufferReplacement(fixture.device, *migrationQueue.submission,
              plan, desc, {&migrationSource, 1u}, reservation, prepared, 25u) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) &&
          !prepared && !migrationQueue.submission->ReferenceCompletionFence());
    HRESULT migrationHr = E_FAIL;
    const std::unique_ptr<void, decltype(&CloseHandle)> done(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
    const std::unique_ptr<void, decltype(&CloseHandle)> started(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
    CHECK(done && started);
    std::jthread migrate([&] {
        SetEvent(started.get());
        migrationHr = PrepareWritableBufferReplacement(fixture.device, *migrationQueue.submission,
            plan, desc, {&migrationSource, 1u}, reservation, prepared);
        SetEvent(done.get());
    });
    const bool waited = WaitForSingleObject(started.get(), 1000u) == WAIT_OBJECT_0 &&
        WaitForSingleObject(done.get(), 25u) == WAIT_TIMEOUT && !migrationQueue.submission->ReferenceCompletionFence();
    const HRESULT uploaded = initialUploadGate.fence->Signal(1ull);
    const HRESULT signal = gate.fence->Signal(1ull);
    migrate.join();
    CHECK(waited && SUCCEEDED(uploaded) && SUCCEEDED(signal) && migrationHr == S_OK);
    CHECK(prepared && prepared.Get() != oldBacking && prepared->GetDesc().Width == expandedBytes);
    CHECK(ScarlettResource::UnwrapIfMaterialized(source.Get()) == oldBacking &&
          !ScarlettResource::UnwrapIfMaterialized(peer.Get()));
    CHECK(std::memcmp(fixture.physical.Data(kBridge) + markerA, payloadA.data(), payloadA.size()) != 0 &&
          std::memcmp(fixture.physical.Data(kBridge) + markerB, payloadB.data(), payloadB.size()) != 0);

    std::vector<std::byte> expected(expandedBytes, std::byte{0x5C});
    std::fill_n(expected.begin(), peerBytes, std::byte{0xA5});
    std::memcpy(expected.data() + sourceOrigin + markerA, payloadA.data(), payloadA.size());
    std::memcpy(expected.data() + sourceOrigin + markerB, payloadB.data(), payloadB.size());
    std::memcpy(expected.data() + sourceOrigin + cpuOnlyOffset, cpuPayload.data(), cpuPayload.size());
    std::memcpy(expected.data() + sourceOrigin + suppressedOffset, cpuPayload.data(), cpuPayload.size());
    CHECK(CheckExpansionPublication(fixture, migrationQueue, plan, migrationSource,
        prepared, reservation, sourceOrigin, markerA, payloadA.size(), expected));
    fixture.views[kJoin].Reset();
    CHECK(fixture.physical.CloseWindow(kJoin));
    reservation.Release();
    ComPtr<ID3D12Resource> readback;
    CHECK(SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
        BufferDesc(expandedBytes), readback)));
    Recording reader;
    CHECK(reader.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    reader.Copy(readback.Get(), 0ull, prepared.Get(), 0ull, expandedBytes);
    UINT64 readValue = 0ull;
    CHECK(reader.Close() && SUCCEEDED(reader.Submit(migrationQueue, {}, readValue)) &&
          SUCCEEDED(migrationQueue.submission->Wait(readValue)) && CheckReadback(*readback.Get(), expected));
    ID3D12Resource* const replacementSources[]{prepared.Get()};
    std::vector<WritableBufferRange> inherited;
    CHECK(SUCCEEDED(reservation.Acquire(replacementSources)) &&
          SUCCEEDED(reservation.GetAdmittedWrites(*prepared.Get(), inherited)) &&
          inherited.size() == 2u &&
          inherited[0].begin == sourceOrigin + markerA &&
          inherited[0].end == sourceOrigin + markerA + payloadA.size() &&
          inherited[1].begin == sourceOrigin + markerB &&
          inherited[1].end == sourceOrigin + markerB + payloadB.size());
    reservation.Release();
    std::puts("PASS: expanded title alias replacement preserves both GPU writers and CPU bytes under a suppressed copy");
    CHECK(CheckExpansionCpuReclaim(fixture, direct, migrationQueue, plan, migrationSource, sourceOrigin));

    // The overlapping byte range now has an independent GPU producer on
    // each backing. Neither snapshot establishes which contents are authoritative.
    auto* peerBacking = ScarlettResource::Unwrap(peer.Get());
    CHECK(peerBacking && peerBacking != oldBacking);
    WritableBufferMigrationSource peerSource;
    peerSource.originalLayout = GetStandaloneWritableBufferLayout(*peerBacking);
    CHECK(fixture.registry->ResolveBufferRegistration(peerToken, peerSource.binding) && peerSource.originalLayout);
    ID3D12Resource* const peerBuffers[]{peerBacking};
    CHECK(SUCCEEDED(reservation.Acquire(peerBuffers)) && reservation.LastUses().size() == 1u);
    const auto peerUpload = reservation.LastUses().front();
    CHECK(SUCCEEDED(secondWriter.submission->WaitExternalFence(peerUpload.fence.Get(), peerUpload.value)));
    reservation.Release();
    Recording conflictingWriter;
    CHECK(conflictingWriter.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    conflictingWriter.Copy(peerBacking, sourceOrigin + markerA, uploadB.Get(), 0ull, payloadB.size());
    UINT64 peerValue = 0ull;
    CHECK(conflictingWriter.Close() && SUCCEEDED(conflictingWriter.Submit(secondWriter, {}, peerValue)) &&
          SUCCEEDED(secondWriter.submission->Wait(peerValue)));
    CHECK(PlanWritableBufferFamily(*fixture.registry, peerToken, plan) == S_OK &&
          plan.nativeBytes == expandedBytes);
    const std::array conflictingSources{migrationSource, peerSource};
    ID3D12Resource* const conflictingBackings[]{oldBacking, peerBacking};
    CHECK(SUCCEEDED(reservation.Acquire(conflictingBackings)));
    auto* const accepted = prepared.Get();
    CHECK(PrepareWritableBufferReplacement(fixture.device, *migrationQueue.submission, plan, desc,
              conflictingSources, reservation, prepared) == DXGI_ERROR_UNSUPPORTED &&
          prepared.Get() == accepted);
    std::puts("PASS: expansion rejects conflicting GPU ownership across independent backings");
    return true;
}

bool RunMigrationAdmissionOracle(FamilyFixture& fixture)
{
    auto* backing = fixture.Parent();
    const std::array layouts{GetWritableBufferBackingLayout(*backing)};
    ID3D12Resource* const buffers[]{backing};
    WritableBufferMigrationReservation reservation;
    CHECK(layouts.front() && SUCCEEDED(reservation.Acquire(buffers)));
    WritableBufferMigrationReservation competitor;
    CHECK(competitor.Acquire(buffers) == HRESULT_FROM_WIN32(ERROR_BUSY));

    constexpr UINT64 offset = kSharedWordOffset - 4ull;
    constexpr UINT64 bytes = 24ull;
    Queue queue;
    ComPtr<ID3D12Resource> readback;
    CHECK(queue.Initialize(fixture.device, D3D12_COMMAND_LIST_TYPE_COPY) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(bytes), readback)));
    Recording live, stale;
    CHECK(live.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY) && stale.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    live.Copy(readback.Get(), 0ull, fixture.views[kLeft].Get(), offset, bytes);
    stale.Copy(readback.Get(), 0ull, fixture.views[kLeft].Get(), offset + 256ull, bytes);
    CHECK(live.Close() && stale.Close());

    const auto& retries = GetScarlettSubmissionWaitProfile().layoutAdmissionRetries;
    const UINT64 before = retries.load(std::memory_order_acquire);
    HRESULT liveHr = E_FAIL;
    UINT64 liveFence = 0ull;
    bool liveExecuted = false;
    std::jthread submit([&] { liveHr = live.Submit(queue, layouts, liveFence, {}, &liveExecuted); });
    const UINT64 deadline = GetTickCount64() + 1000ull;
    while (retries.load(std::memory_order_acquire) == before && GetTickCount64() < deadline) Sleep(1u);
    const bool observed = retries.load(std::memory_order_acquire) > before;
    reservation.Release();
    submit.join();
    CHECK(observed && SUCCEEDED(liveHr) && liveExecuted && liveFence && SUCCEEDED(queue.submission->Wait(liveFence)));
    const auto expected = std::span(fixture.expected).subspan(offset, bytes);
    CHECK(CheckReadback(*readback.Get(), expected));

    CHECK(SUCCEEDED(reservation.Acquire(buffers)));
    const auto fence = queue.submission->ReferenceCompletionFence();
    CHECK(std::any_of(reservation.LastUses().begin(), reservation.LastUses().end(), [&](const auto& point) {
        return point.fence.Get() == fence.Get() && point.value == liveFence;
    }));
    reservation.Retire();
    UINT64 rejected = UINT64_MAX;
    bool staleExecuted = true;
    CHECK(stale.Submit(queue, layouts, rejected, {}, &staleExecuted) == HRESULT_FROM_WIN32(ERROR_RETRY) &&
          !staleExecuted && rejected == 0ull && CheckReadback(*readback.Get(), expected));
    std::puts("PASS: old backing reservation gates new GPU use and retirement rejects a closed recording");
    return true;
}

} // namespace

int main(int argc, char** argv)
try {
    const bool lateJoin = argc == 2 && std::strcmp(argv[1], "--join") == 0;
    const bool exactStandaloneJoin = argc == 2 && std::strcmp(argv[1], "--exact-standalone-join") == 0;
    const bool skinningLayout = argc == 2 && std::strcmp(argv[1], "--skinning-layout") == 0;
    const bool reservedBuffer = argc == 2 && std::strcmp(argv[1], "--reserved-buffer") == 0;
    const bool tiledFamily = argc == 2 && std::strcmp(argv[1], "--tiled-family") == 0;
    const bool joinedShader = argc == 2 && std::strcmp(argv[1], "--join-shader") == 0;
    const bool expand = argc == 2 && std::strcmp(argv[1], "--expand") == 0;
    const bool reserve = argc == 2 && std::strcmp(argv[1], "--reserve") == 0;
    const bool indirect = argc == 2 && std::strcmp(argv[1], "--indirect") == 0;
    const bool query = argc == 2 && std::strcmp(argv[1], "--query") == 0;
    const bool titleQueue = argc == 2 && std::strcmp(argv[1], "--queue") == 0;
    const bool wholeCopy = argc == 2 && std::strcmp(argv[1], "--whole-copy") == 0;
    const bool stagedCopy = argc == 2 && std::strcmp(argv[1], "--staged-copy") == 0;
    const bool predicatedCopy = argc == 2 && std::strcmp(argv[1], "--predicated-copy") == 0;
    const bool busy = argc == 2 && std::strcmp(argv[1], "--busy-admission") == 0;
    const bool directHeap = argc == 3 && std::strcmp(argv[1], "--direct-heap") == 0;
    const bool standaloneHeap = argc == 3 && std::strcmp(argv[1], "--standalone-heap") == 0;
    const bool requireDependencies = argc == 2 && std::strcmp(argv[1], "--require") == 0;
    if (argc != 1 && !lateJoin && !exactStandaloneJoin && !skinningLayout && !reservedBuffer && !tiledFamily && !joinedShader && !expand && !reserve && !indirect && !query && !titleQueue && !wholeCopy && !stagedCopy && !predicatedCopy && !busy && !directHeap &&
        !standaloneHeap && !requireDependencies) {
        std::fputs("usage: d3d12_xs_writable_alias_gpu_test.exe [--require|--join|--skinning-layout|--reserved-buffer|--tiled-family|--join-shader|--expand|--reserve|--indirect|--query|--queue|--whole-copy|--staged-copy|--predicated-copy|--busy-admission|--direct-heap <dxcompiler.dll>|--standalone-heap <dxcompiler.dll>]\n", stderr);
        return 2;
    }
    const bool strict = lateJoin || skinningLayout || joinedShader || expand || reserve || indirect || query || titleQueue || wholeCopy || stagedCopy || predicatedCopy || busy || directHeap ||
        standaloneHeap || requireDependencies;
    ComPtr<ID3D12Device> device;
    if (reservedBuffer) return CreateNativeDevice(device) && RunReservedBufferAliasOracle(*device.Get()) ? 0 : 1;
    if (tiledFamily) {
        return CreateNativeDevice(device) && RunTiledFamilyOracle(*device.Get(), false) &&
            RunTiledFamilyOracle(*device.Get(), true) ? 0 : 1;
    }
    if (skinningLayout) {
        return CreateNativeDevice(device) && RunSkinningLayoutOracle(*device.Get(), true) &&
            RunSkinningLayoutOracle(*device.Get(), false) ? 0 : 1;
    }
    PhysicalFixture physical;
    if (!physical.Load() || !CreateNativeDevice(device)) {
        std::puts((strict || exactStandaloneJoin) ? "FAIL: XMem or a native D3D12 device unavailable" :
            "SKIP: XMem or a native D3D12 device unavailable");
        return (strict || exactStandaloneJoin) ? 2 : 0;
    }
    FamilyFixture fixture{*device.Get(), physical};
    if (exactStandaloneJoin) return RunExactStandaloneJoinOracle(fixture) ? 0 : 1;
    if (wholeCopy || stagedCopy) return RunWholeBufferCopyOracle(fixture, stagedCopy) ? 0 : 1;
    if (predicatedCopy) return RunPredicatedBufferCopyOracle(fixture) ? 0 : 1;
    if (expand) return RunExpansionMigrationOracle(fixture) ? 0 : 1;
    if (standaloneHeap) {
        if (!EnableAsyncInitialUploads(fixture) || !physical.AllocatePages() || !physical.OpenWindow(kSink)) return 1;
        std::memset(physical.Data(kSink), 0xA7, kPage);
        std::memset(physical.Data(kSink) + 0x120u, 0x3B, sizeof(UINT));
        if (!fixture.CreateDeferred(kSink)) return 1;
        return RunDirectHeapQueueOracle(fixture, argv[2], /*standalone=*/true) ? 0 : 1;
    }
    Queue producer, reader;
    if (!physical.AllocatePages() || !fixture.InitializeColdFamily() ||
        !producer.Initialize(*device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT) ||
        !reader.Initialize(*device.Get(), D3D12_COMMAND_LIST_TYPE_COPY) ||
        !RunCrossQueueOracle(fixture, producer, reader)) return 1;
    if (lateJoin) return RunLateJoinOracle(fixture, reader) ? 0 : 1;
    if (joinedShader) return RunJoinedShaderOracle(fixture, producer) ? 0 : 1;
    if (reserve) return RunMigrationAdmissionOracle(fixture) ? 0 : 1;
    if (indirect) return RunProjectedIndirectOracle(fixture, producer) ? 0 : 1;
    if (query) return RunProjectedQueryOracle(fixture, producer, reader) ? 0 : 1;
    if (titleQueue) return RunQueueDependencyOracle(fixture) ? 0 : 1;
    if (busy) return RunBusyAdmissionOracle(fixture, reader) ? 0 : 1;
    if (directHeap) return RunDirectHeapQueueOracle(fixture, argv[2]) ? 0 : 1;
    return RunRemapOracle(fixture, reader) ? 0 : 1;
} catch (const std::exception& error) {
    std::fprintf(stderr, "FAIL writable alias GPU oracle: %s\n", error.what());
    return 1;
}
