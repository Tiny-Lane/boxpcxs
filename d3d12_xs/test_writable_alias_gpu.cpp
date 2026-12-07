#include "core/d3d12_xs_internal.h"
#include "core/cmdlist/cmdlist_core_internal.h"
#include "core/queue_state/queue_state_internal.h"
#include "core/uma/uma_buffer_refresh.h"
#include "hwrt/scarlett_hwrt.h"
#include "memory/resource_alias_manager.h"
#include "memory/scarlett_alias_pool_heap.h"
#include "memory/scarlett_texture_readback.h"
#include "memory/scarlett_writable_buffer_initialization.h"
#include "memory/scarlett_writable_buffer_publication.h"
#include "memory/scarlett_writable_buffer_tiles.h"
#include "memory/scarlett_writable_buffer_use.h"
#include "srv_backing/uma_reserved_tile_pool.h"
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
        const HRESULT prepHr = PrepareWritableBufferReplacement(device, *reader.submission, plan, old.binding.scarlettDesc,
            {&old, 1u}, reservation, replacement);
        if (prepHr != S_OK || !replacement) {
            std::fprintf(stderr,
                "PrepareWritableBufferReplacement failed hr=0x%08lX repl=%p devRemoved=0x%08lX unproven=%d lastUses=%zu\n",
                static_cast<unsigned long>(prepHr), static_cast<void*>(replacement.Get()),
                static_cast<unsigned long>(device.GetDeviceRemovedReason()),
                GpuWrittenResourceTracker::Instance().HasUnprovenMigrationOwnership(oldBacking) ? 1 : 0,
                reservation.LastUses().size());
        }
        CHECK(prepHr == S_OK && replacement);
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

bool RunM1BudgetAndInPlaceSafetyChecks(ID3D12Device* optionalDevice) noexcept {
    // 1. Verify ScarlettVramBudget constants and partitioned domain ceilings (R1).
    static_assert(ScarlettVramBudget::kDxgiLocalTargetPercent == 82ull);
    static_assert(ScarlettVramBudget::kDiscreteSrvLocalTargetPercent == 85ull);
    static_assert(ScarlettVramBudget::kStagingTrimThresholdBytes == 128ull * 1024ull * 1024ull);
    static_assert(ScarlettVramBudget::kStagingTrimTargetBytes == 48ull * 1024ull * 1024ull);
    static_assert(ScarlettVramBudget::kStagingIdleTrimFrames == 8ull);
    static_assert(ScarlettVramBudget::kXssUmaL1CeilingBytes == 1400ull * 1024ull * 1024ull);
    static_assert(ScarlettVramBudget::kXssSrvTexCeilingBytes == 1800ull * 1024ull * 1024ull);
    static_assert(ScarlettVramBudget::kXssHwRtCeilingBytes == 700ull * 1024ull * 1024ull);
    static_assert(ScarlettVramBudget::kXssInternalL1CeilingBytes == 300ull * 1024ull * 1024ull);
    static_assert(ScarlettVramBudget::kXssStagingCeilingBytes == 384ull * 1024ull * 1024ull);

    auto budget = std::make_shared<ScarlettVramBudget>();
    AdapterMemoryConfig cfg{};
    cfg.isUma = false;
    cfg.dedicatedVideoMemoryBytes = 8188ull * 1024ull * 1024ull;
    cfg.sharedSystemMemoryBytes = 8192ull * 1024ull * 1024ull;
    budget->Initialize(cfg);

    if (budget->HwRtCeilingBytes() != ScarlettVramBudget::kXssHwRtCeilingBytes ||
        budget->UmaL1CeilingBytes() != ScarlettVramBudget::kXssUmaL1CeilingBytes ||
        budget->SrvTexCeilingBytes() != ScarlettVramBudget::kXssSrvTexCeilingBytes ||
        budget->StagingCeilingBytes() != ScarlettVramBudget::kXssStagingCeilingBytes) {
        std::fputs("FAIL: ScarlettVramBudget XSS/8GB ceilings mismatch\n", stderr);
        return false;
    }

    // 2. Verify HwRt allocation/eviction accounting & 700 MiB cap enforcement.
    budget->RecordHwRtAlloc(ScarlettVramBudget::kXssHwRtCeilingBytes);
    if (budget->LiveHwRtBytes() != ScarlettVramBudget::kXssHwRtCeilingBytes ||
        budget->CanAllocateHwRt(256ull)) {
        std::fputs("FAIL: HwRt ceiling failed to block over-cap allocation\n", stderr);
        return false;
    }
    budget->RecordHwRtFree(128ull * 1024ull * 1024ull);
    if (!budget->CanAllocateHwRt(64ull * 1024ull * 1024ull)) {
        std::fputs("FAIL: HwRt free failed to restore headroom\n", stderr);
        return false;
    }
    budget->RecordHwRtFree(ScarlettVramBudget::kXssHwRtCeilingBytes - 128ull * 1024ull * 1024ull);

    // 3. Verify staging trim trigger >= 128 MiB and SRV ceiling <= 1800 MiB.
    budget->RecordStagingAlloc(130ull * 1024ull * 1024ull);
    const auto plan = budget->ComputeSmoothColdTrimPlan(false);
    if (!plan.shouldTrimIdleStaging) {
        std::fputs("FAIL: staging >= 128 MiB failed to trigger smooth staging trim\n", stderr);
        return false;
    }
    budget->RecordStagingFree(130ull * 1024ull * 1024ull);
    if (budget->ComputeDynamicSrvTextureCapBytes(false) > ScarlettVramBudget::kXssSrvTexCeilingBytes) {
        std::fputs("FAIL: dynamic SRV cap exceeded 1800 MiB XSS ceiling\n", stderr);
        return false;
    }

    // 3a. Verify LiveSubBreakdown symmetric alloc/free accounting + RootPool 4-bucket histogram.
    budget->RecordInternalL1SubAlloc(ScarlettVramBudget::InternalL1Sub::ShadowHeap, 16ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubAlloc(ScarlettVramBudget::InternalL1Sub::AliasMgr, 8ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubAlloc(ScarlettVramBudget::InternalL1Sub::RootPool, 512ull * 1024ull);
    budget->RecordInternalL1SubAlloc(ScarlettVramBudget::InternalL1Sub::RootPool, 2ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubAlloc(ScarlettVramBudget::InternalL1Sub::RootPool, 12ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubAlloc(ScarlettVramBudget::InternalL1Sub::RootPool, 24ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubAlloc(ScarlettVramBudget::InternalL1Sub::DetileUav, 4ull * 1024ull * 1024ull);
    budget->RecordStagingSubAlloc(ScarlettVramBudget::StagingSub::SlabPool, 24ull * 1024ull * 1024ull);
    const auto subMid = budget->SnapshotLiveSubBreakdown();
    if (subMid.intL1ShadowHeapBytes != 16ull * 1024ull * 1024ull ||
        subMid.intL1AliasMgrBytes != 8ull * 1024ull * 1024ull ||
        subMid.intL1RootPoolBytes != (512ull * 1024ull + 38ull * 1024ull * 1024ull) ||
        subMid.rootPoolSmallBytes != 512ull * 1024ull ||
        subMid.rootPoolMedBytes != 2ull * 1024ull * 1024ull ||
        subMid.rootPoolLargeBytes != 12ull * 1024ull * 1024ull ||
        subMid.rootPoolXLargeBytes != 24ull * 1024ull * 1024ull ||
        subMid.rootPoolLiveCount != 4ull ||
        subMid.intL1DetileUavBytes != 4ull * 1024ull * 1024ull ||
        subMid.stgSlabPoolBytes != 24ull * 1024ull * 1024ull) {
        std::fputs("FAIL: LiveSubBreakdown alloc/histogram tracking mismatch\n", stderr);
        return false;
    }
    budget->RecordInternalL1SubFree(ScarlettVramBudget::InternalL1Sub::ShadowHeap, 16ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubFree(ScarlettVramBudget::InternalL1Sub::AliasMgr, 8ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubFree(ScarlettVramBudget::InternalL1Sub::RootPool, 512ull * 1024ull);
    budget->RecordInternalL1SubFree(ScarlettVramBudget::InternalL1Sub::RootPool, 2ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubFree(ScarlettVramBudget::InternalL1Sub::RootPool, 12ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubFree(ScarlettVramBudget::InternalL1Sub::RootPool, 24ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubFree(ScarlettVramBudget::InternalL1Sub::DetileUav, 4ull * 1024ull * 1024ull);
    budget->RecordStagingSubFree(ScarlettVramBudget::StagingSub::SlabPool, 24ull * 1024ull * 1024ull);
    const auto subZero = budget->SnapshotLiveSubBreakdown();
    if (subZero.intL1ShadowHeapBytes != 0ull || subZero.intL1AliasMgrBytes != 0ull ||
        subZero.intL1RootPoolBytes != 0ull || subZero.rootPoolSmallBytes != 0ull ||
        subZero.rootPoolMedBytes != 0ull || subZero.rootPoolLargeBytes != 0ull ||
        subZero.rootPoolXLargeBytes != 0ull || subZero.rootPoolLiveCount != 0ull ||
        subZero.intL1DetileUavBytes != 0ull || subZero.stgSlabPoolBytes != 0ull) {
        std::fputs("FAIL: LiveSubBreakdown free tracking did not return to zero\n", stderr);
        return false;
    }

    // 3b. Verify projected umaL1 ceiling (including RT/DS reserve for non-RT/DS spill)
    //     and XSS Non-Local 1800 MiB ceiling enforcement.
    const UINT64 nonRtCeiling = budget->UmaL1NonRtDsCeilingBytes();
    if (nonRtCeiling != ScarlettVramBudget::kXssUmaL1CeilingBytes - ScarlettVramBudget::kXssUmaL1RtDsReserveBytes) {
        std::fputs("FAIL: UmaL1NonRtDsCeilingBytes did not reserve RT/DS headroom\n", stderr);
        return false;
    }
    budget->RecordUmaAlloc(nonRtCeiling - 32ull * 1024ull * 1024ull, true);
    if (budget->WouldExceedUmaL1Ceiling(16ull * 1024ull * 1024ull, false) ||
        !budget->WouldExceedUmaL1Ceiling(64ull * 1024ull * 1024ull, false) ||
        budget->WouldExceedUmaL1Ceiling(64ull * 1024ull * 1024ull, true)) {
        std::fputs("FAIL: WouldExceedUmaL1Ceiling RT/DS reserve mismatch\n", stderr);
        return false;
    }
    budget->RecordUmaFree(nonRtCeiling - 32ull * 1024ull * 1024ull, true);

    budget->RecordUmaAlloc(ScarlettVramBudget::kXssUmaL1CeilingBytes - 64ull * 1024ull * 1024ull, true);
    if (budget->IsUmaL1OverCeiling() ||
        budget->WouldExceedUmaL1Ceiling(32ull * 1024ull * 1024ull, true) ||
        !budget->WouldExceedUmaL1Ceiling(128ull * 1024ull * 1024ull, true)) {
        std::fputs("FAIL: WouldExceedUmaL1Ceiling failed projected L1 check\n", stderr);
        return false;
    }
    budget->RecordUmaFree(ScarlettVramBudget::kXssUmaL1CeilingBytes - 64ull * 1024ull * 1024ull, true);

    budget->RecordUmaAlloc(ScarlettVramBudget::kXssNonLocalTotalCeilingBytes - 64ull * 1024ull * 1024ull, false);
    if (budget->IsNonLocalUnderPressure(32ull * 1024ull * 1024ull) ||
        !budget->IsNonLocalUnderPressure(128ull * 1024ull * 1024ull)) {
        std::fputs("FAIL: IsNonLocalUnderPressure failed 1800 MiB XSS L0 ceiling check\n", stderr);
        return false;
    }
    budget->RecordUmaFree(ScarlettVramBudget::kXssNonLocalTotalCeilingBytes - 64ull * 1024ull * 1024ull, false);

    // 3c. Verify StaticGeoGpuUpload BAR slabs count toward local headroom & total pooled BAR
    //     without double-charging InternalL1 (which tracks translator overhead only).
    {
        const auto preGeo = budget->SnapshotStats();
        const UINT64 geoBytes = 384ull * 1024ull * 1024ull;
        budget->RecordStaticGeoGpuUploadAlloc(geoBytes);
        const auto midGeo = budget->SnapshotStats();
        if (budget->LiveStaticGeoGpuUploadBytes() != geoBytes ||
            budget->LivePooledGpuUploadBytes() != preGeo.livePooledGpuUploadBytes + geoBytes ||
            midGeo.liveStaticGeoGpuUploadBytes != geoBytes ||
            midGeo.liveInternalL1Bytes != preGeo.liveInternalL1Bytes ||
            midGeo.availableLocalHeadroomBytes >= preGeo.availableLocalHeadroomBytes) {
            std::fputs("FAIL: StaticGeoGpuUpload BAR accounting mismatch\n", stderr);
            return false;
        }
        budget->RecordStaticGeoGpuUploadFree(geoBytes);
        const auto postGeo = budget->SnapshotStats();
        if (budget->LiveStaticGeoGpuUploadBytes() != 0ull ||
            budget->LivePooledGpuUploadBytes() != preGeo.livePooledGpuUploadBytes ||
            postGeo.liveInternalL1Bytes != preGeo.liveInternalL1Bytes ||
            postGeo.availableLocalHeadroomBytes != preGeo.availableLocalHeadroomBytes) {
            std::fputs("FAIL: StaticGeoGpuUpload BAR free did not restore baseline\n", stderr);
            return false;
        }
    }

    // 3d. Verify discrete L0-only pressure does NOT trigger L1 SRV texture reclaim,
    //     while genuine L1 SRV excess DOES trigger reclaim.
    {
        struct ReclaimProbe {
            std::atomic<uint32_t> calls{0u};
            bool lastL0Press = false;
        } probe{};
        budget->RegisterReclaimCallback(
            [](void* raw, UINT64 /*targetSrvTexBytes*/, bool l0Press) {
                auto* p = static_cast<ReclaimProbe*>(raw);
                p->lastL0Press = l0Press;
                p->calls.fetch_add(1u, std::memory_order_relaxed);
            },
            &probe);
        const UINT64 excessL0 = ScarlettVramBudget::kXssNonLocalTotalCeilingBytes + 128ull * 1024ull * 1024ull;
        const UINT64 healthySrvL1 = 512ull * 1024ull * 1024ull;
        budget->RecordUmaAlloc(excessL0, false);
        budget->RecordSrvTextureAlloc(healthySrvL1);
        const bool l0UnderPress = budget->IsNonLocalUnderPressure(0ull);
        const bool triggeredOnL0Only = budget->TriggerReclaimIfNeeded(0ull);
        if (!l0UnderPress || triggeredOnL0Only || probe.calls.load(std::memory_order_relaxed) != 0u) {
            budget->RecordSrvTextureFree(healthySrvL1);
            budget->RecordUmaFree(excessL0, false);
            budget->RegisterReclaimCallback(nullptr, nullptr);
            std::fputs("FAIL: discrete L0-only pressure unexpectedly triggered L1 SRV reclaim\n", stderr);
            return false;
        }
        const UINT64 excessSrvL1 = 1536ull * 1024ull * 1024ull;
        budget->RecordSrvTextureAlloc(excessSrvL1);
        const bool triggeredOnL1Excess = budget->TriggerReclaimIfNeeded(0ull);
        const uint32_t callsAfterL1 = probe.calls.load(std::memory_order_relaxed);
        budget->RecordSrvTextureFree(healthySrvL1 + excessSrvL1);
        budget->RecordUmaFree(excessL0, false);
        budget->RegisterReclaimCallback(nullptr, nullptr);
        if (!triggeredOnL1Excess || callsAfterL1 != 1u || !probe.lastL0Press) {
            std::fputs("FAIL: genuine L1 SRV excess did not trigger reclaim callback\n", stderr);
            return false;
        }
    }

    // 3e. Verify UmaBufferSlabPool sparse & disjoint non-promotion, overlap-only 64 KiB promotion
    //     with congruence-preserving 12 B stride alignment, and range invalidation non-dynamic reset.
    if (optionalDevice) {
        constexpr SIZE_T kTestRegionBytes = 256u * 1024u;
        auto* const rawMem = static_cast<std::byte*>(
            VirtualAlloc(nullptr, kTestRegionBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!rawMem) {
            std::fputs("FAIL: VirtualAlloc for UmaBufferSlabPool test failed\n", stderr);
            return false;
        }
        for (SIZE_T i = 0u; i < kTestRegionBytes; ++i) {
            rawMem[i] = static_cast<std::byte>((i * 131u + 17u) & 0xFFu);
        }
        const UINT64 baseVa = static_cast<UINT64>(reinterpret_cast<std::uintptr_t>(rawMem));
        const UINT64 sparsePage = baseVa;
        const UINT64 disjointPage = baseVa + 65536ull;
        const UINT64 overlapPage = (((baseVa + 131072ull) % 48ull) != 0ull)
            ? (baseVa + 131072ull)
            : (baseVa + 196608ull);

        auto registry = ScarlettResourceAddressRegistry::Create();
        auto resolver = ScarlettSrvBackingResolver::Create(optionalDevice, registry);
        if (!resolver) {
            VirtualFree(rawMem, 0u, MEM_RELEASE);
            std::fputs("FAIL: ScarlettSrvBackingResolver::Create failed\n", stderr);
            return false;
        }

        const auto decodeSlice = [&](UINT64 addr, UINT numElems, UINT stride, DXGI_FORMAT fmt,
                                     D3D12_BUFFER_SRV_FLAGS flags,
                                     ScarlettDescriptorBridge::NativeSrv& outSrv) -> HRESULT {
            D3D12_RESOURCE_DESC resDesc{};
            resDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            resDesc.Width = static_cast<UINT64>(numElems) * (stride ? stride : 4u);
            resDesc.Height = 1u;
            resDesc.DepthOrArraySize = 1u;
            resDesc.MipLevels = 1u;
            resDesc.SampleDesc = {1u, 0u};
            resDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            std::array<std::byte, 64u> viewBuf{};
            const auto writeU32 = [&](size_t off, UINT v) {
                std::memcpy(viewBuf.data() + off, &v, sizeof(v));
            };
            const auto writeU64 = [&](size_t off, UINT64 v) {
                std::memcpy(viewBuf.data() + off, &v, sizeof(v));
            };
            writeU32(0x00u, static_cast<UINT>(fmt));
            writeU32(0x04u, static_cast<UINT>(D3D12_SRV_DIMENSION_BUFFER));
            writeU32(0x08u, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
            writeU64(0x10u, 0ull);
            writeU32(0x18u, numElems);
            writeU32(0x1Cu, stride);
            writeU32(0x20u, static_cast<UINT>(flags));
            writeU64(0x28u, addr);

            return pc_compat::srv_backing::DecodeWithTrustedOption(
                *resolver, &resDesc, sizeof(resDesc), viewBuf.data(), viewBuf.size(),
                outSrv, nullptr, nullptr, /*trustedLocalBuffer=*/true, /*allowUmaBufferSlab=*/true);
        };

        bool slabOk = true;
        // (1) Sparse page: 8 x 256 B disjoint RAW views must NOT trigger 64 KiB promotion.
        for (UINT i = 0u; i < 8u && slabOk; ++i) {
            ScarlettDescriptorBridge::NativeSrv srv{};
            if (FAILED(decodeSlice(sparsePage + static_cast<UINT64>(i) * 4096ull,
                                   64u, 0u, DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, srv)) ||
                !srv.resource) {
                slabOk = false;
            }
        }
        const auto afterSparse = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
        if (!slabOk || afterSparse.promotedPages != 0ull || afterSparse.staticCopiedBytes != 2048ull) {
            std::fprintf(stderr, "FAIL: sparse page promoted or bloated (prom=%llu sBytes=%llu)\n",
                         static_cast<unsigned long long>(afterSparse.promotedPages),
                         static_cast<unsigned long long>(afterSparse.staticCopiedBytes));
            slabOk = false;
        }

        // (2) Exact-key hit must reuse slab with zero additional bytes copied.
        if (slabOk) {
            ScarlettDescriptorBridge::NativeSrv srv{};
            if (FAILED(decodeSlice(sparsePage + 4096ull, 64u, 0u,
                                   DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, srv)) || !srv.resource) {
                slabOk = false;
            }
            const auto afterExact = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
            if (!slabOk || afterExact.exactHits != afterSparse.exactHits + 1ull ||
                afterExact.staticCopiedBytes != afterSparse.staticCopiedBytes) {
                std::fputs("FAIL: UmaBufferSlabPool exact-key hit mismatch\n", stderr);
                slabOk = false;
            }
        }

        // (3a) Dense DISJOINT page (4 x 12 KiB + 4 KiB = 52 KiB) must NOT trigger 64 KiB promotion.
        if (slabOk) {
            for (UINT i = 0u; i < 4u && slabOk; ++i) {
                ScarlettDescriptorBridge::NativeSrv srv{};
                if (FAILED(decodeSlice(disjointPage + static_cast<UINT64>(i) * 12288ull,
                                       3072u, 0u, DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, srv)) ||
                    !srv.resource) {
                    slabOk = false;
                }
            }
            ScarlettDescriptorBridge::NativeSrv tailSrv{};
            if (slabOk &&
                (FAILED(decodeSlice(disjointPage + 49152ull, 1024u, 0u,
                                    DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, tailSrv)) ||
                 !tailSrv.resource)) {
                slabOk = false;
            }
            const auto afterDisjoint = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
            if (!slabOk || afterDisjoint.promotedPages != 0ull) {
                std::fprintf(stderr, "FAIL: disjoint 64 KiB page unexpectedly promoted (prom=%llu)\n",
                             static_cast<unsigned long long>(afterDisjoint.promotedPages));
                slabOk = false;
            }
        }

        // (3b) Overlapping static page (4 x 16 KiB overlapping views >= 48 KiB) triggers 64 KiB
        //      promotion once, and a 12 B structured view (align=48) at a 48-byte-aligned address
        //      inside the non-48-aligned 64 KiB page hits promoted cover reuse with zero extra copy.
        if (slabOk) {
            for (UINT i = 0u; i < 4u && slabOk; ++i) {
                ScarlettDescriptorBridge::NativeSrv srv{};
                if (FAILED(decodeSlice(overlapPage + static_cast<UINT64>(i) * 8192ull,
                                       4096u, 0u, DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, srv)) ||
                    !srv.resource) {
                    slabOk = false;
                }
            }
            const auto afterPromote = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
            if (!slabOk || afterPromote.promotedPages != 1ull) {
                std::fprintf(stderr, "FAIL: overlapping 64 KiB page did not promote once (prom=%llu)\n",
                             static_cast<unsigned long long>(afterPromote.promotedPages));
                slabOk = false;
            }
            if (slabOk) {
                const UINT64 rem48 = overlapPage % 48ull;
                const UINT64 alignOff48 = (rem48 ? (48ull - rem48) : 0ull) + 4800ull;
                ScarlettDescriptorBridge::NativeSrv stride12Srv{};
                if (FAILED(decodeSlice(overlapPage + alignOff48, 32u, 12u,
                                       DXGI_FORMAT_UNKNOWN, D3D12_BUFFER_SRV_FLAG_NONE, stride12Srv)) ||
                    !stride12Srv.resource) {
                    slabOk = false;
                }
                const auto afterStride12 = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                if (!slabOk || afterStride12.coverHits != afterPromote.coverHits + 1ull ||
                    afterStride12.staticCopiedBytes != afterPromote.staticCopiedBytes) {
                    std::fprintf(stderr, "FAIL: 12 B structured view missed promoted page cover (cov=%llu->%llu)\n",
                                 static_cast<unsigned long long>(afterPromote.coverHits),
                                 static_cast<unsigned long long>(afterStride12.coverHits));
                    slabOk = false;
                }
            }
        }

        // (4) InvalidateUmaBufferSlabPoolRanges resets stale metadata so rewritten memory
        //     after an unmap/remap stays in static tier instead of misclassifying as dynamic.
        if (slabOk) {
            const auto preInv = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
            std::byte* const overlapPtr = reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(overlapPage));
            for (SIZE_T i = 0u; i < 65536u; ++i) {
                overlapPtr[i] = static_cast<std::byte>((i * 73u + 99u) & 0xFFu);
            }
            const std::pair<UINT64, UINT64> invRange{overlapPage, overlapPage + 65536ull};
            pc_compat::srv_backing::InvalidateUmaBufferSlabPoolRanges(&invRange, 1u);
            ScarlettDescriptorBridge::NativeSrv freshSrv{};
            if (FAILED(decodeSlice(overlapPage + 49152ull, 1024u, 0u,
                                   DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, freshSrv)) ||
                !freshSrv.resource) {
                slabOk = false;
            }
            const auto postInv = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
            if (!slabOk || postInv.missDynamic != preInv.missDynamic ||
                postInv.missStatic != preInv.missStatic + 1ull) {
                std::fprintf(stderr, "FAIL: InvalidateUmaBufferSlabPoolRanges misclassified remap (mDyn=%llu->%llu mStat=%llu->%llu)\n",
                             static_cast<unsigned long long>(preInv.missDynamic),
                             static_cast<unsigned long long>(postInv.missDynamic),
                             static_cast<unsigned long long>(preInv.missStatic),
                             static_cast<unsigned long long>(postInv.missStatic));
                slabOk = false;
            }
        }

        // 3f. Verify cold-static-slab rotation at the 192 MiB (24-slab) static L0 ceiling:
        //     - First 12 boot/global static slabs are pinned and NEVER rotated out.
        //     - Rotation #1 rotates oldest non-pinned slab (slab 12), sets
        //       IsColdStaticSlabEvictionInProgress() during mirror eviction, and recycles cleanly.
        //     - Rotation #2 reuses the recycled slab with zero spills/dyn detaches and prioritizes
        //       a partially-dead low-live-ratio slab (slab 18, 33% live) ahead of older 100%-live slab 13.
        if (slabOk) {
            if (pc_compat::srv_backing::IsColdStaticSlabEvictionInProgress()) {
                std::fputs("FAIL: IsColdStaticSlabEvictionInProgress unexpectedly true before eviction\n", stderr);
                slabOk = false;
            }
            // 2.5 MiB guarantees exactly 3 slices fit per 8 MiB slab even with
            // <= 768 B congruence padding on arbitrary VirtualAlloc 64 KiB addresses.
            constexpr SIZE_T kRotBufBytes = 2560u * 1024u;
            constexpr uint32_t kSlicesPerSlab = 3u;
            constexpr uint32_t kStaticL0SlabCap = 24u;
            constexpr uint32_t kPinnedBootSlabs = 12u;
            auto* const rotMem = static_cast<std::byte*>(
                VirtualAlloc(nullptr, 4u * 1024u * 1024u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (!rotMem) {
                std::fputs("FAIL: VirtualAlloc for cold static rotation test failed\n", stderr);
                slabOk = false;
            } else {
                resolver->Clear();
                const UINT64 rotVa = static_cast<UINT64>(reinterpret_cast<std::uintptr_t>(rotMem));
                const std::pair<UINT64, UINT64> rotRange{rotVa, rotVa + kRotBufBytes};
                std::vector<ComPtr<ID3D12Resource>> keptSlabs;
                struct ColdEvictProbe {
                    std::vector<ComPtr<ID3D12Resource>>* kept = nullptr;
                    std::vector<ID3D12Resource*> evicted;
                    std::atomic<uint32_t> calls{0u};
                    std::atomic<bool> sawColdFlag{false};
                } evictProbe{&keptSlabs};
                resolver->SetTextureEvictionCallback(
                    [](void* raw, ID3D12Resource* res) {
                        auto* p = static_cast<ColdEvictProbe*>(raw);
                        if (pc_compat::srv_backing::IsColdStaticSlabEvictionInProgress()) {
                            p->sawColdFlag.store(true, std::memory_order_relaxed);
                        }
                        p->calls.fetch_add(1u, std::memory_order_relaxed);
                        if (res) {
                            p->evicted.push_back(res);
                        }
                        if (p->kept && res) {
                            for (auto& k : *p->kept) {
                                if (k.Get() == res) {
                                    k.Reset();
                                }
                            }
                        }
                    },
                    &evictProbe);
                const auto decodeFreshSlice = [&](uint32_t tag, ComPtr<ID3D12Resource>& outRes) -> bool {
                    std::memcpy(rotMem, &tag, sizeof(tag));
                    pc_compat::srv_backing::InvalidateUmaBufferSlabPoolRanges(&rotRange, 1u);
                    ScarlettDescriptorBridge::NativeSrv srv{};
                    const HRESULT hr = decodeSlice(
                        rotVa, static_cast<UINT>(kRotBufBytes / 4u), 0u,
                        DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, srv);
                    outRes = std::move(srv.resource);
                    return SUCCEEDED(hr) && outRes != nullptr;
                };
                // Fill all 24 static L0 slabs (24 x 8 MiB = 192 MiB ceiling, 3 x 2.5 MiB per slab).
                for (uint32_t i = 0u; i < kStaticL0SlabCap * kSlicesPerSlab && slabOk; ++i) {
                    ComPtr<ID3D12Resource> r;
                    if (!decodeFreshSlice(0x1000u + i, r)) {
                        slabOk = false;
                        break;
                    }
                    keptSlabs.push_back(std::move(r));
                }
                std::vector<ID3D12Resource*> pinnedBootPtrs;
                ID3D12Resource* slab12Ptr = nullptr;
                ID3D12Resource* slab13Ptr = nullptr;
                ID3D12Resource* slab18Ptr = nullptr;
                if (slabOk && keptSlabs.size() == kStaticL0SlabCap * kSlicesPerSlab) {
                    for (uint32_t s = 0u; s < kPinnedBootSlabs; ++s) {
                        pinnedBootPtrs.push_back(keptSlabs[s * kSlicesPerSlab].Get());
                    }
                    slab12Ptr = keptSlabs[12u * kSlicesPerSlab].Get();
                    slab13Ptr = keptSlabs[13u * kSlicesPerSlab].Get();
                    slab18Ptr = keptSlabs[18u * kSlicesPerSlab].Get();
                }
                const auto atFull = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                if (!slabOk || atFull.liveStaticSlabs != kStaticL0SlabCap ||
                    atFull.liveStaticL0Bytes != 192ull * 1024ull * 1024ull ||
                    atFull.staticRotated != 0ull ||
                    atFull.staticCapSpills != 0ull || atFull.totalDynDetached != 0ull) {
                    std::fprintf(stderr, "FAIL: cold-rotation setup mismatch (st=%llu l0=%llu rot=%llu sp=%llu dDet=%llu)\n",
                                 static_cast<unsigned long long>(atFull.liveStaticSlabs),
                                 static_cast<unsigned long long>(atFull.liveStaticL0Bytes),
                                 static_cast<unsigned long long>(atFull.staticRotated),
                                 static_cast<unsigned long long>(atFull.staticCapSpills),
                                 static_cast<unsigned long long>(atFull.totalDynDetached));
                    slabOk = false;
                }
                const auto wasEvicted = [&](ID3D12Resource* ptr) -> bool {
                    for (ID3D12Resource* e : evictProbe.evicted) {
                        if (e == ptr) return true;
                    }
                    return false;
                };
                const auto flushColdDetached = [&]() {
                    pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                    pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                    ::Sleep(160u);
                    pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                };
                // Age all 24 slabs past kMinStaticRotateAgeMs (2000 ms), then trigger rotation #1.
                if (slabOk) {
                    ::Sleep(2050u);
                    for (uint32_t j = 0u; j < kSlicesPerSlab && slabOk; ++j) {
                        ComPtr<ID3D12Resource> rot1;
                        if (!decodeFreshSlice(0x2001u + j, rot1)) {
                            slabOk = false;
                        } else {
                            keptSlabs.push_back(std::move(rot1));
                        }
                    }
                    const auto afterRot1 = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                    if (!slabOk || afterRot1.liveStaticSlabs != kStaticL0SlabCap ||
                        afterRot1.liveStaticL0Bytes != 192ull * 1024ull * 1024ull ||
                        afterRot1.staticRotated != 1ull ||
                        afterRot1.detachedStaticSlabs != 1ull ||
                        afterRot1.staticCapSpills != 0ull ||
                        afterRot1.totalDynDetached != 0ull) {
                        std::fprintf(stderr, "FAIL: cold static rotation #1 mismatch (st=%llu l0=%llu rot=%llu sDet=%llu sp=%llu dDet=%llu)\n",
                                     static_cast<unsigned long long>(afterRot1.liveStaticSlabs),
                                     static_cast<unsigned long long>(afterRot1.liveStaticL0Bytes),
                                     static_cast<unsigned long long>(afterRot1.staticRotated),
                                     static_cast<unsigned long long>(afterRot1.detachedStaticSlabs),
                                     static_cast<unsigned long long>(afterRot1.staticCapSpills),
                                     static_cast<unsigned long long>(afterRot1.totalDynDetached));
                        slabOk = false;
                    }
                }
                // Mature detached cold static slab -> verify boot slabs 0..11 were skipped,
                // slab 12 was rotated out with IsColdStaticSlabEvictionInProgress()==true, and recycled.
                if (slabOk) {
                    flushColdDetached();
                    const auto afterFlush = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                    bool evictedAnyPinned = false;
                    for (ID3D12Resource* bp : pinnedBootPtrs) {
                        if (wasEvicted(bp)) {
                            evictedAnyPinned = true;
                            break;
                        }
                    }
                    if (!evictProbe.sawColdFlag.load(std::memory_order_relaxed) ||
                        pc_compat::srv_backing::IsColdStaticSlabEvictionInProgress() ||
                        afterFlush.detachedStaticSlabs != 0ull ||
                        evictedAnyPinned ||
                        !wasEvicted(slab12Ptr)) {
                        std::fprintf(stderr, "FAIL: cold static eviction #1 mismatch (sawCold=%u sDet=%llu pinnedEvict=%u slab12Evict=%u)\n",
                                     evictProbe.sawColdFlag.load(std::memory_order_relaxed) ? 1u : 0u,
                                     static_cast<unsigned long long>(afterFlush.detachedStaticSlabs),
                                     evictedAnyPinned ? 1u : 0u,
                                     wasEvicted(slab12Ptr) ? 1u : 0u);
                        slabOk = false;
                    }
                }
                // Drop 2 of 3 refs on slab 18 (33% live < 50%), then trigger rotation #2 ->
                // must reuse recycled slab with zero spills/dyn detaches and evict slab 18 ahead of slab 13.
                if (slabOk) {
                    keptSlabs[18u * kSlicesPerSlab + 0u].Reset();
                    keptSlabs[18u * kSlicesPerSlab + 1u].Reset();
                    ComPtr<ID3D12Resource> rot2;
                    if (!decodeFreshSlice(0x2010u, rot2)) {
                        slabOk = false;
                    } else {
                        keptSlabs.push_back(std::move(rot2));
                    }
                    const auto afterRot2 = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                    if (!slabOk || afterRot2.staticRotated != 2ull ||
                        afterRot2.staticCapSpills != 0ull || afterRot2.totalDynDetached != 0ull) {
                        std::fprintf(stderr, "FAIL: recycled cold static rotation #2 mismatch (rot=%llu sp=%llu dDet=%llu)\n",
                                     static_cast<unsigned long long>(afterRot2.staticRotated),
                                     static_cast<unsigned long long>(afterRot2.staticCapSpills),
                                     static_cast<unsigned long long>(afterRot2.totalDynDetached));
                        slabOk = false;
                    }
                    if (slabOk) {
                        flushColdDetached();
                        const auto afterFlush2 = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                        bool evictedAnyPinned = false;
                        for (ID3D12Resource* bp : pinnedBootPtrs) {
                            if (wasEvicted(bp)) {
                                evictedAnyPinned = true;
                                break;
                            }
                        }
                        if (afterFlush2.detachedStaticSlabs != 0ull ||
                            evictedAnyPinned ||
                            !wasEvicted(slab18Ptr) ||
                            wasEvicted(slab13Ptr)) {
                            std::fprintf(stderr, "FAIL: low-live-ratio cold static eviction #2 mismatch (sDet=%llu pinnedEvict=%u slab18=%u slab13=%u)\n",
                                         static_cast<unsigned long long>(afterFlush2.detachedStaticSlabs),
                                         evictedAnyPinned ? 1u : 0u,
                                         wasEvicted(slab18Ptr) ? 1u : 0u,
                                         wasEvicted(slab13Ptr) ? 1u : 0u);
                            slabOk = false;
                        }
                    }
                }
                resolver->SetTextureEvictionCallback(nullptr, nullptr);
                keptSlabs.clear();
                VirtualFree(rotMem, 0u, MEM_RELEASE);
            }
        }

        resolver->Clear();
        resolver.reset();
        VirtualFree(rawMem, 0u, MEM_RELEASE);
        if (!slabOk) {
            return false;
        }
    }

    // 3g. Verify HWRT-1 (meshlet index decode winding swap when (vertexStride & 0x8000) != 0
    //     and exact tail bound against a PAGE_NOACCESS guard page) and HWRT-2 (real-GPU
    //     RemapInstancesMain masking d3.y &= 0x0FFFFFFFu to strip Xbox-only InstanceFlags bits).
    {
        auto* const guardMem = static_cast<std::byte*>(
            VirtualAlloc(nullptr, 8192u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!guardMem) {
            std::fputs("FAIL: VirtualAlloc for HWRT-1 meshlet test failed\n", stderr);
            return false;
        }
        DWORD oldProt = 0u;
        const bool guardOk = (VirtualProtect(guardMem + 4096u, 4096u, PAGE_NOACCESS, &oldProt) != 0);
        constexpr size_t kMeshletBufBytes = 12u + 16u + 8u + 12u; // 48 bytes, ends exactly at page boundary
        std::byte* const ibPtr = guardMem + 4096u - kMeshletBufBytes;
        const uint32_t hdr[3]{1u, 2u, 0u};
        const uint32_t mHdr[4]{0u, 0u, 0u, 0u};
        const uint32_t tris[2]{
            0u | (1u << 7u) | (2u << 14u),
            3u | (4u << 7u) | (5u << 14u)
        };
        const uint16_t vi[6]{10u, 20u, 30u, 40u, 50u, 60u};
        std::memcpy(ibPtr + 0u, hdr, sizeof(hdr));
        std::memcpy(ibPtr + 12u, mHdr, sizeof(mHdr));
        std::memcpy(ibPtr + 28u, tris, sizeof(tris));
        std::memcpy(ibPtr + 36u, vi, sizeof(vi));

        const uint64_t ibVa = static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(ibPtr));
        uint16_t normIdx[6]{};
        uint16_t swapIdx[6]{};
        uint32_t normCnt = 0u;
        uint32_t swapCnt = 0u;
        const bool normOk = guardOk && pc_compat::hwrt::DecodeMeshletIndexBufferForTest(
            ibVa, 6u, 100u, 12ull, normIdx, 6u, normCnt);
        const bool swapOk = guardOk && pc_compat::hwrt::DecodeMeshletIndexBufferForTest(
            ibVa, 6u, 100u, 12ull | 0x8000ull, swapIdx, 6u, swapCnt);
        VirtualFree(guardMem, 0u, MEM_RELEASE);

        if (!normOk || normCnt != 6u ||
            normIdx[0] != 10u || normIdx[1] != 20u || normIdx[2] != 30u ||
            normIdx[3] != 40u || normIdx[4] != 50u || normIdx[5] != 60u) {
            std::fputs("FAIL: HWRT-1 normal meshlet index decode mismatch\n", stderr);
            return false;
        }
        if (!swapOk || swapCnt != 6u ||
            swapIdx[0] != 30u || swapIdx[1] != 20u || swapIdx[2] != 10u ||
            swapIdx[3] != 60u || swapIdx[4] != 50u || swapIdx[5] != 40u) {
            std::fputs("FAIL: HWRT-1 swapped-winding (vertexStride & 0x8000) meshlet decode mismatch\n", stderr);
            return false;
        }
        if (optionalDevice && !pc_compat::hwrt::VerifyRemapInstancesShaderGpuForTest(optionalDevice)) {
            std::fputs("FAIL: HWRT-2 RemapInstancesMain GPU d3.y &= 0x0FFFFFFFu mask check failed\n", stderr);
            return false;
        }
    }

    // 4. Verify ScarlettResource::EnsureNative() atomic isDefaultHeap_ flip + preserveTitleAddressIdentity
    //    (invariant GetGPUVirtualAddress + balanced Map/Unmap + extraDestroyOwner lifetime).
    if (optionalDevice) {
        struct OwnerProbe {
            std::atomic<bool>* destroyedFlag = nullptr;
            explicit OwnerProbe(std::atomic<bool>* flag) noexcept : destroyedFlag(flag) {}
            OwnerProbe(const OwnerProbe&) = delete;
            OwnerProbe& operator=(const OwnerProbe&) = delete;
            ~OwnerProbe() noexcept {
                if (destroyedFlag) destroyedFlag->store(true, std::memory_order_release);
            }
        };
        std::atomic<bool> ownerDestroyed{false};
        ComPtr<ID3D12Resource> nativeRes;
        D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC bufDesc{};
        bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufDesc.Width = 65536ull;
        bufDesc.Height = 1u;
        bufDesc.DepthOrArraySize = 1u;
        bufDesc.MipLevels = 1u;
        bufDesc.SampleDesc = {1u, 0u};
        bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(optionalDevice->CreateCommittedResource(
                &uploadHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(nativeRes.GetAddressOf())))) {
            std::fputs("FAIL: CreateCommittedResource for EnsureNative probe failed\n", stderr);
            return false;
        }
        void* const titleMem = VirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!titleMem) {
            std::fputs("FAIL: VirtualAlloc for title backing failed\n", stderr);
            return false;
        }
        const UINT64 titleVa = static_cast<UINT64>(reinterpret_cast<std::uintptr_t>(titleMem));
        struct MatCtx {
            ComPtr<ID3D12Resource> res;
            std::shared_ptr<OwnerProbe> probe;
        };
        auto ctx = std::make_shared<MatCtx>();
        ctx->res = std::move(nativeRes);
        ctx->probe = std::make_shared<OwnerProbe>(&ownerDestroyed);
        ScarlettResourceLazySpec spec{};
        spec.fn = [](void* raw, ScarlettResource&, ScarlettResourceMaterialization& out) noexcept -> HRESULT {
            auto* c = static_cast<MatCtx*>(raw);
            out.native = c->res;
            out.isDefaultHeapOverride = false;
            out.preserveTitleAddressIdentity = true;
            out.extraDestroyOwner = std::move(c->probe);
            return S_OK;
        };
        spec.owner = ctx;
        spec.ctx = ctx.get();
        spec.desktopDevice = optionalDevice;
        spec.nativeDesc = bufDesc;
        spec.estBytes = 65536ull;
        ComPtr<ID3D12Resource> proxyRes;
        if (FAILED(ScarlettResource::CreateLazy(
                spec, titleVa, 65536ull, /*isDefaultHeap=*/true,
                IID_PPV_ARGS(proxyRes.GetAddressOf())))) {
            VirtualFree(titleMem, 0u, MEM_RELEASE);
            std::fputs("FAIL: ScarlettResource::CreateLazy failed\n", stderr);
            return false;
        }
        ctx.reset();
        auto sr = ScarlettResource::AcquireFromResource(proxyRes.Get());
        void* preMapped = nullptr;
        if (!sr || !sr->IsDefaultHeap() || proxyRes->GetGPUVirtualAddress() != titleVa ||
            ownerDestroyed.load(std::memory_order_acquire) ||
            FAILED(proxyRes->Map(0u, nullptr, &preMapped)) || preMapped != titleMem) {
            VirtualFree(titleMem, 0u, MEM_RELEASE);
            std::fputs("FAIL: lazy proxy pre-EnsureNative state mismatch\n", stderr);
            return false;
        }
        ID3D12Resource* const natAfter = sr->EnsureNative();
        if (!natAfter || sr->IsDefaultHeap() || sr->HasBufferProjection() ||
            proxyRes->GetGPUVirtualAddress() != titleVa || ownerDestroyed.load(std::memory_order_acquire)) {
            VirtualFree(titleMem, 0u, MEM_RELEASE);
            std::fprintf(stderr,
                "FAIL: EnsureNative state mismatch nat=%p isDef=%u proj=%u vaMatch=%u destroyed=%u\n",
                static_cast<void*>(natAfter), sr->IsDefaultHeap() ? 1u : 0u,
                sr->HasBufferProjection() ? 1u : 0u,
                proxyRes->GetGPUVirtualAddress() == titleVa ? 1u : 0u,
                ownerDestroyed.load(std::memory_order_acquire) ? 1u : 0u);
            return false;
        }
        // Unmap matched to pre-EnsureNative Map must remain a no-op (no unmatched native_->Unmap),
        // and subsequent Map must still return the title L0 address directly.
        proxyRes->Unmap(0u, nullptr);
        void* postMapped = nullptr;
        if (FAILED(proxyRes->Map(0u, nullptr, &postMapped)) || postMapped != titleMem) {
            VirtualFree(titleMem, 0u, MEM_RELEASE);
            std::fputs("FAIL: post-EnsureNative Map did not return title L0 address\n", stderr);
            return false;
        }
        proxyRes->Unmap(0u, nullptr);
        sr.Reset();
        proxyRes.Reset();
        VirtualFree(titleMem, 0u, MEM_RELEASE);
        if (!ownerDestroyed.load(std::memory_order_acquire)) {
            std::fputs("FAIL: extraDestroyOwner leaked after proxy destruction\n", stderr);
            return false;
        }

        // 5. Verify UmaReservedTilePool separates permanent packed mip-tail heaps (4 MiB)
        //    from demotable top-mip heaps (16 MiB) so demotion actually releases top-mip heaps.
        auto& tilePool = pc_compat::srv_backing::UmaReservedTilePool::Instance();
        D3D12_RESOURCE_DESC tiledDesc{};
        tiledDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        tiledDesc.Width = 1024ull;
        tiledDesc.Height = 1024u;
        tiledDesc.DepthOrArraySize = 1u;
        tiledDesc.MipLevels = 11u;
        tiledDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        tiledDesc.SampleDesc = {1u, 0u};
        tiledDesc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
        if (tilePool.IsEligibleAndSupported(optionalDevice, tiledDesc, 6ull * 1024ull * 1024ull)) {
            const UINT64 heapBefore = tilePool.LiveHeapCapacityBytes();
            ComPtr<ID3D12Resource> reservedTex;
            UINT mappedBase = 0u, tailBase = 0u;
            UINT64 mappedBytes = 0ull;
            if (SUCCEEDED(tilePool.CreateReservedTexture(
                    optionalDevice, tiledDesc, 0u, reservedTex, mappedBase, tailBase, mappedBytes)) &&
                reservedTex && tailBase > 0u) {
                const UINT64 heapAfterCreate = tilePool.LiveHeapCapacityBytes();
                const UINT64 expectedCreateDelta =
                    pc_compat::srv_backing::UmaReservedTilePool::kTileHeapBytes +
                    pc_compat::srv_backing::UmaReservedTilePool::kTailTileHeapBytes;
                UINT newTail = 0u;
                UINT64 demotedBytes = 0ull;
                const bool demoted = tilePool.DemoteTopMipsToTail(reservedTex.Get(), 100ull, newTail, demotedBytes);
                static_cast<void>(tilePool.DrainPendingUnmaps(optionalDevice, 200ull, /*forceImmediate=*/true, budget));
                const UINT64 heapAfterDemote = tilePool.LiveHeapCapacityBytes();
                static_cast<void>(tilePool.ReleaseTexture(reservedTex.Get(), budget));
                reservedTex.Reset();
                tilePool.ReleaseForDevice(optionalDevice);
                const UINT64 heapAfterRelease = tilePool.LiveHeapCapacityBytes();
                if (heapAfterCreate != heapBefore + expectedCreateDelta ||
                    !demoted || demotedBytes == 0ull ||
                    heapAfterDemote != heapBefore + pc_compat::srv_backing::UmaReservedTilePool::kTailTileHeapBytes ||
                    heapAfterRelease != heapBefore) {
                    std::fprintf(stderr,
                        "FAIL: UmaReservedTilePool tail/top heap separation mismatch before=%llu afterCreate=%llu afterDemote=%llu afterRelease=%llu demoted=%u bytes=%llu\n",
                        static_cast<unsigned long long>(heapBefore),
                        static_cast<unsigned long long>(heapAfterCreate),
                        static_cast<unsigned long long>(heapAfterDemote),
                        static_cast<unsigned long long>(heapAfterRelease),
                        demoted ? 1u : 0u,
                        static_cast<unsigned long long>(demotedBytes));
                    return false;
                }
            }
        }

        // 6. Verify UnalignedRawShadowCache detaches non-exclusive placed shadows on ForgetResource
        //    and sweeps/recycles them once caller refs drop (no placed-heap loss or liveBytes_ leak).
        {
            ComPtr<ID3D12Resource> srcBuf;
            if (FAILED(optionalDevice->CreateCommittedResource(
                    &uploadHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(srcBuf.GetAddressOf()))) || !srcBuf) {
                std::fputs("FAIL: CreateCommittedResource for UnalignedRawShadowCache probe failed\n", stderr);
                return false;
            }
            pc_compat::memory::UnalignedRawShadowCache shadowCache;
            ComPtr<ID3D12Resource> shA, shB;
            if (!shadowCache.GetOrCreate(optionalDevice, srcBuf.Get(), 4ull, 4096ull, false, shA, false) || !shA) {
                std::fputs("FAIL: UnalignedRawShadowCache initial GetOrCreate failed\n", stderr);
                return false;
            }
            ID3D12Resource* const firstShadowPtr = shA.Get();
            // Forget while caller still holds shA (non-exclusive) -> placed shadow moves to detached_.
            if (!shadowCache.ForgetResource(srcBuf.Get())) {
                std::fputs("FAIL: UnalignedRawShadowCache ForgetResource failed\n", stderr);
                return false;
            }
            // Drop caller ref -> next GetOrCreate sweeps detached_ and recycles the exact placed buffer.
            shA.Reset();
            if (!shadowCache.GetOrCreate(optionalDevice, srcBuf.Get(), 20ull, 4096ull, false, shB, false) || !shB) {
                std::fputs("FAIL: UnalignedRawShadowCache post-detach GetOrCreate failed\n", stderr);
                return false;
            }
            const bool recycledSame = (shB.Get() == firstShadowPtr);
            const auto st = shadowCache.SnapshotStats();
            shB.Reset();
            static_cast<void>(shadowCache.TrimTo(0ull));
            if (!recycledSame || st.placed != 1ull || st.recycled < 1ull || st.committed != 0ull ||
                shadowCache.LiveBytes() != 0ull) {
                std::fprintf(stderr,
                    "FAIL: UnalignedRawShadowCache detach-recycle mismatch same=%u placed=%llu rec=%llu com=%llu live=%llu\n",
                    recycledSame ? 1u : 0u,
                    static_cast<unsigned long long>(st.placed),
                    static_cast<unsigned long long>(st.recycled),
                    static_cast<unsigned long long>(st.committed),
                    static_cast<unsigned long long>(shadowCache.LiveBytes()));
                return false;
            }
        }

        // 7. Verify ScarlettAliasPoolHeap PFN-overlap packing, non-overlapping disjoint
        //    safety, explicit-target & same-VA guards, unrelated mapGen stability,
        //    partial single-member remap isolation, incremental late placement,
        //    hard global cap enforcement, and zero-leak teardown.
        {
            struct FakePfnTable {
                struct Entry {
                    UINT64 va = 0ull;
                    UINT64 firstPfn = 0ull;
                    UINT64 bytes = 0ull;
                };
                static std::vector<Entry>& Entries() noexcept
                {
                    static std::vector<Entry> s_entries;
                    return s_entries;
                }
                static std::atomic<UINT64>& Gen() noexcept
                {
                    static std::atomic<UINT64> s_gen{42ull};
                    return s_gen;
                }
                static BOOL WINAPI QueryGen(UINT64* outGen) noexcept
                {
                    if (!outGen) return FALSE;
                    *outGen = Gen().load(std::memory_order_acquire);
                    return TRUE;
                }
                static BOOL WINAPI QueryBatch(
                    const XMemCompatPhysicalAliasQuery* queries, UINT32 queryCount,
                    XMemCompatPhysicalLayoutSpan* outSpans, UINT32 maxSpans,
                    XMemCompatPhysicalAliasSlice* outSlices, UINT32* requiredCount,
                    UINT64* outMappingGen) noexcept
                {
                    if (!queries || !outSlices || !requiredCount || !outMappingGen) return FALSE;
                    std::vector<XMemCompatPhysicalLayoutSpan> built;
                    std::vector<XMemCompatPhysicalAliasSlice> slices(queryCount);
                    const auto& table = Entries();
                    for (UINT32 i = 0u; i < queryCount; ++i) {
                        const UINT32 first = static_cast<UINT32>(built.size());
                        for (const auto& e : table) {
                            if (e.va == queries[i].startTitleVa) {
                                XMemCompatPhysicalLayoutSpan sp{};
                                sp.firstPfn = e.firstPfn;
                                sp.bytes = e.bytes;
                                built.push_back(sp);
                            }
                        }
                        slices[i] = XMemCompatPhysicalAliasSlice{first, static_cast<UINT32>(built.size()) - first};
                    }
                    *requiredCount = static_cast<UINT32>(built.size());
                    *outMappingGen = Gen().load(std::memory_order_acquire);
                    if (!outSpans || maxSpans < built.size()) return FALSE;
                    for (size_t i = 0u; i < built.size(); ++i) outSpans[i] = built[i];
                    for (UINT32 i = 0u; i < queryCount; ++i) outSlices[i] = slices[i];
                    return TRUE;
                }
            };

            FakePfnTable::Gen().store(42ull, std::memory_order_release);
            const UINT64 umaBefore = budget->LiveUmaL1Bytes();
            auto aliasPool = std::make_shared<ScarlettAliasPoolHeap>();
            aliasPool->SetPhysicalLayoutHooksForTesting(&FakePfnTable::QueryBatch, &FakePfnTable::QueryGen);

            auto makeTexDesc = [](DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags) noexcept {
                D3D12_RESOURCE_DESC d{};
                d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d.Width = 1024ull;
                d.Height = 1024u;
                d.DepthOrArraySize = 1u;
                d.MipLevels = 1u;
                d.Format = fmt;
                d.SampleDesc = {1u, 0u};
                d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                d.Flags = flags;
                return d;
            };
            const D3D12_RESOURCE_DESC rtA = makeTexDesc(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
            const D3D12_RESOURCE_DESC rtB = makeTexDesc(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
            const D3D12_RESOURCE_DESC uavF = makeTexDesc(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            const D3D12_RESOURCE_DESC dsC = makeTexDesc(DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
            const D3D12_RESOURCE_DESC roD = makeTexDesc(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
            const D3D12_RESOURCE_DESC roE = makeTexDesc(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);

            // Layout topology:
            // - A  (VA 0x10000000): PFNs [1000..2024) (4 MiB)
            // - B  (VA 0x11000000): PFNs [1000..1512) (overlaps A, DISJOINT from C!)
            // - C  (VA 0x12000000): PFNs [1512..2024) (overlaps A, DISJOINT from B and M4!)
            // - M4 (VA 0x17000000): PFNs [1000..1512) (overlaps A/B, DISJOINT from C; remapped at gen=44!)
            // - Iso (VA 0x13000000): PFNs [5000..6024) (isolated, degree 0)
            // - D/E (VA 0x14000000/0x15000000): PFNs [8000..8512) but explicitGpuTarget=false
            // - F_rt / F_uav (SAME VA 0x16000000): PFNs [1000..2024) -> primary F_rt packs into Layout0,
            //   secondary same-VA view F_uav MUST be rejected so two same-VA views never overlap in heap!
            FakePfnTable::Entries() = {
                {0x10000000ull, 1000ull, 4ull * 1024ull * 1024ull},
                {0x11000000ull, 1000ull, 2ull * 1024ull * 1024ull},
                {0x12000000ull, 1512ull, 2ull * 1024ull * 1024ull},
                {0x13000000ull, 5000ull, 4ull * 1024ull * 1024ull},
                {0x14000000ull, 8000ull, 2ull * 1024ull * 1024ull},
                {0x15000000ull, 8000ull, 2ull * 1024ull * 1024ull},
                {0x16000000ull, 1000ull, 4ull * 1024ull * 1024ull},
                {0x17000000ull, 1000ull, 2ull * 1024ull * 1024ull},
            };

            const uint64_t idA = aliasPool->RegisterCandidate(0x10000000ull, 4ull * 1024ull * 1024ull, rtA, rtA.Format, true);
            const uint64_t idB = aliasPool->RegisterCandidate(0x11000000ull, 4ull * 1024ull * 1024ull, rtB, rtB.Format, true);
            const uint64_t idC = aliasPool->RegisterCandidate(0x12000000ull, 4ull * 1024ull * 1024ull, dsC, dsC.Format, true);
            const uint64_t idM4 = aliasPool->RegisterCandidate(0x17000000ull, 4ull * 1024ull * 1024ull, rtA, rtA.Format, true);
            const uint64_t idIso = aliasPool->RegisterCandidate(0x13000000ull, 4ull * 1024ull * 1024ull, rtA, rtA.Format, true);
            const uint64_t idD = aliasPool->RegisterCandidate(0x14000000ull, 4ull * 1024ull * 1024ull, roD, roD.Format, false);
            const uint64_t idE = aliasPool->RegisterCandidate(0x15000000ull, 4ull * 1024ull * 1024ull, roE, roE.Format, false);
            const uint64_t idFRt = aliasPool->RegisterCandidate(0x16000000ull, 4ull * 1024ull * 1024ull, rtA, rtA.Format, true);
            const uint64_t idFUav = aliasPool->RegisterCandidate(0x16000000ull, 4ull * 1024ull * 1024ull, uavF, uavF.Format, true);
            if (!idA || !idB || !idC || !idM4 || !idIso || !idD || !idE || !idFRt || !idFUav) {
                std::fputs("FAIL: ScarlettAliasPoolHeap RegisterCandidate failed\n", stderr);
                return false;
            }

            ComPtr<ID3D12Heap> hIso, hD, hFUav;
            UINT64 offIso = 0ull, ownIso = 0ull, offD = 0ull, ownD = 0ull, offFUav = 0ull, ownFUav = 0ull;
            if (aliasPool->TryAcquirePlacement(*optionalDevice, idIso, rtA, rtA.Format, budget, hIso, offIso, ownIso)) {
                std::fputs("FAIL: isolated degree-0 candidate unexpectedly placed in alias heap\n", stderr);
                return false;
            }
            if (aliasPool->TryAcquirePlacement(*optionalDevice, idD, roD, roD.Format, budget, hD, offD, ownD)) {
                std::fputs("FAIL: non-target (explicitGpuTarget=false) pair unexpectedly merged in alias heap\n", stderr);
                return false;
            }
            if (aliasPool->TryAcquirePlacement(*optionalDevice, idFUav, uavF, uavF.Format, budget, hFUav, offFUav, ownFUav) ||
                aliasPool->SnapshotStats().sameVaRejectedCount < 1ull) {
                std::fputs("FAIL: secondary same-VA UAV view was not rejected by ScarlettAliasPoolHeap\n", stderr);
                return false;
            }
            aliasPool->UnregisterCandidate(idE);

            D3D12_CLEAR_VALUE rtClear{};
            rtClear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            D3D12_CLEAR_VALUE dsClear{};
            dsClear.Format = DXGI_FORMAT_D32_FLOAT;
            dsClear.DepthStencil.Depth = 1.0f;

            // Step 7a: Materialize A at gen=42 (builds Layout0, including primary F_rt!).
            ComPtr<ID3D12Heap> hA, hB, hC, hFRt, hM4, hL1, hL2;
            UINT64 offA = 0ull, ownA = 0ull, offB = 0ull, ownB = 0ull, offC = 0ull, ownC = 0ull;
            UINT64 offFRt = 0ull, ownFRt = 0ull, offM4 = 0ull, ownM4 = 0ull;
            UINT64 offL1 = 0ull, ownL1 = 0ull, offL2 = 0ull, ownL2 = 0ull;
            ComPtr<ID3D12Resource> resA, resB, resC, resFRt, resL1;
            if (!aliasPool->TryAcquirePlacement(*optionalDevice, idA, rtA, rtA.Format, budget, hA, offA, ownA) ||
                FAILED(CreatePlacedResourcePreferPackedHdrCast(*optionalDevice, *hA.Get(), offA, rtA, D3D12_RESOURCE_STATE_COMMON, &rtClear, rtA.Format, IID_PPV_ARGS(resA.GetAddressOf()))) ||
                !ScarlettAliasPoolHeap::AttachPlacedMetadata(resA.Get(), hA.Get()) ||
                !ScarlettResource::IsNativeAliasedPoolResource(resA.Get())) {
                std::fputs("FAIL: ScarlettAliasPoolHeap failed to place seed A at gen=42\n", stderr);
                return false;
            }
            // Primary RT from the same-VA pair (F_rt) MUST pack into Layout0, while a late
            // secondary same-VA UAV view at 0x16000000 MUST be rejected against Layout0!
            if (!aliasPool->TryAcquirePlacement(*optionalDevice, idFRt, rtA, rtA.Format, budget, hFRt, offFRt, ownFRt) ||
                hFRt.Get() != hA.Get() ||
                FAILED(CreatePlacedResourcePreferPackedHdrCast(*optionalDevice, *hFRt.Get(), offFRt, rtA, D3D12_RESOURCE_STATE_COMMON, &rtClear, rtA.Format, IID_PPV_ARGS(resFRt.GetAddressOf()))) ||
                !ScarlettAliasPoolHeap::AttachPlacedMetadata(resFRt.Get(), hFRt.Get())) {
                std::fputs("FAIL: primary RT from same-VA cluster did not pack into Layout0\n", stderr);
                return false;
            }
            const uint64_t idFUavLate = aliasPool->RegisterCandidate(0x16000000ull, 4ull * 1024ull * 1024ull, uavF, uavF.Format, true);
            const UINT64 vaRejBeforeLate = aliasPool->SnapshotStats().sameVaRejectedCount;
            if (!idFUavLate ||
                aliasPool->TryAcquirePlacement(*optionalDevice, idFUavLate, uavF, uavF.Format, budget, hFUav, offFUav, ownFUav) ||
                aliasPool->SnapshotStats().sameVaRejectedCount <= vaRejBeforeLate) {
                std::fputs("FAIL: late same-VA secondary view at 0x16000000 was not rejected against Layout0\n", stderr);
                return false;
            }

            // Step 7b: Unrelated global mapGen bump (42 -> 43) with unchanged PFNs -> B MUST reuse Layout0!
            FakePfnTable::Gen().store(43ull, std::memory_order_release);
            if (!aliasPool->TryAcquirePlacement(*optionalDevice, idB, rtB, rtB.Format, budget, hB, offB, ownB) ||
                hB.Get() != hA.Get() ||
                aliasPool->SnapshotStats().layoutsBuilt != 1ull ||
                aliasPool->SnapshotStats().liveHeapCount != 1ull ||
                FAILED(CreatePlacedResourcePreferPackedHdrCast(*optionalDevice, *hB.Get(), offB, rtB, D3D12_RESOURCE_STATE_COMMON, &rtClear, rtB.Format, IID_PPV_ARGS(resB.GetAddressOf()))) ||
                !ScarlettAliasPoolHeap::AttachPlacedMetadata(resB.Get(), hB.Get()) ||
                !ScarlettResource::IsNativeAliasedPoolResource(resB.Get())) {
                std::fputs("FAIL: unrelated mapGen bump caused duplicate heap or failed reuse for B\n", stderr);
                return false;
            }

            // Step 7c: Partial single-member remap at gen=44 (ONLY M4 moves to [9000..9512); A/B/C unchanged!).
            // C (disjoint from M4) MUST still reuse Layout0; M4 MUST fall back to standalone without rebuilding!
            for (auto& e : FakePfnTable::Entries()) {
                if (e.va == 0x17000000ull) {
                    e.firstPfn = 9000ull;
                }
            }
            FakePfnTable::Gen().store(44ull, std::memory_order_release);
            if (!aliasPool->TryAcquirePlacement(*optionalDevice, idC, dsC, dsC.Format, budget, hC, offC, ownC) ||
                hC.Get() != hA.Get() ||
                aliasPool->SnapshotStats().layoutsBuilt != 1ull ||
                aliasPool->SnapshotStats().liveHeapCount != 1ull ||
                FAILED(CreatePlacedResourcePreferPackedHdrCast(*optionalDevice, *hC.Get(), offC, dsC, D3D12_RESOURCE_STATE_COMMON, &dsClear, dsC.Format, IID_PPV_ARGS(resC.GetAddressOf()))) ||
                !ScarlettAliasPoolHeap::AttachPlacedMetadata(resC.Get(), hC.Get()) ||
                !ScarlettResource::IsNativeAliasedPoolResource(resC.Get())) {
                std::fputs("FAIL: partial remap of unrelated M4 broke Layout0 reuse for C\n", stderr);
                return false;
            }
            if (aliasPool->TryAcquirePlacement(*optionalDevice, idM4, rtA, rtA.Format, budget, hM4, offM4, ownM4) ||
                aliasPool->SnapshotStats().layoutsBuilt != 1ull ||
                aliasPool->SnapshotStats().liveHeapCount != 1ull) {
                std::fputs("FAIL: remapped M4 unexpectedly placed or triggered duplicate heap build\n", stderr);
                return false;
            }
            // B and C share ZERO PFNs with each other: they MUST be strictly non-overlapping in the heap!
            if (hB.Get() == hC.Get() && !(offB + ownB <= offC || offC + ownC <= offB)) {
                std::fprintf(stderr, "FAIL: PFN-disjoint B[%llu..%llu) and C[%llu..%llu) overlapped in alias heap\n",
                    static_cast<unsigned long long>(offB), static_cast<unsigned long long>(offB + ownB),
                    static_cast<unsigned long long>(offC), static_cast<unsigned long long>(offC + ownC));
                return false;
            }

            // Step 7d: Incremental late same-VA pair (L1_rt + L2_uav at VA 0x18000000, registered
            // AFTER Layout0 built & all initial places consumed!) sharing PFNs [1000..2024) with
            // A/B/C: L2_uav defers (rejected), L1_rt packs into existing Layout0 heap (0 extra bytes)!
            FakePfnTable::Entries().push_back({0x18000000ull, 1000ull, 4ull * 1024ull * 1024ull});
            const uint64_t idL1 = aliasPool->RegisterCandidate(0x18000000ull, 4ull * 1024ull * 1024ull, rtA, rtA.Format, true);
            const uint64_t idL2 = aliasPool->RegisterCandidate(0x18000000ull, 4ull * 1024ull * 1024ull, uavF, uavF.Format, true);
            if (!idL1 || !idL2 ||
                aliasPool->TryAcquirePlacement(*optionalDevice, idL2, uavF, uavF.Format, budget, hL2, offL2, ownL2) ||
                !aliasPool->TryAcquirePlacement(*optionalDevice, idL1, rtA, rtA.Format, budget, hL1, offL1, ownL1) ||
                hL1.Get() != hA.Get() ||
                FAILED(CreatePlacedResourcePreferPackedHdrCast(*optionalDevice, *hL1.Get(), offL1, rtA, D3D12_RESOURCE_STATE_COMMON, &rtClear, rtA.Format, IID_PPV_ARGS(resL1.GetAddressOf()))) ||
                !ScarlettAliasPoolHeap::AttachPlacedMetadata(resL1.Get(), hL1.Get())) {
                std::fputs("FAIL: late same-VA pair failed primary-only incremental placement into existing Layout0 heap\n", stderr);
                return false;
            }

            hA.Reset(); hB.Reset(); hC.Reset(); hFRt.Reset(); hL1.Reset();
            const auto apMid = aliasPool->SnapshotStats();
            const UINT64 umaMid = budget->LiveUmaL1Bytes();
            if (apMid.layoutsBuilt != 1ull || apMid.placedCount != 5ull || apMid.latePlacedCount != 1ull ||
                apMid.liveHeapCount != 1ull || apMid.liveHeapBytes == 0ull ||
                apMid.liveHeapBytes >= (ownA + ownB + ownC) ||
                umaMid != umaBefore + apMid.liveHeapBytes) {
                std::fprintf(stderr,
                    "FAIL: alias pool stats/budget mismatch lay=%llu pl=%llu late=%llu heaps=%llu live=%llu own=%llu umaDelta=%llu\n",
                    static_cast<unsigned long long>(apMid.layoutsBuilt),
                    static_cast<unsigned long long>(apMid.placedCount),
                    static_cast<unsigned long long>(apMid.latePlacedCount),
                    static_cast<unsigned long long>(apMid.liveHeapCount),
                    static_cast<unsigned long long>(apMid.liveHeapBytes),
                    static_cast<unsigned long long>(ownA + ownB + ownC),
                    static_cast<unsigned long long>(umaMid - umaBefore));
                return false;
            }

            // Step 7e: Zero-leak teardown when all placed resources (including F_rt and late L1) are destroyed.
            resA.Reset(); resB.Reset(); resC.Reset(); resFRt.Reset();
            if (aliasPool->SnapshotStats().liveHeapCount != 1ull) {
                std::fputs("FAIL: alias pool heap dropped prematurely while late resL1 still alive\n", stderr);
                return false;
            }
            resL1.Reset();
            const auto apEnd = aliasPool->SnapshotStats();
            const UINT64 umaEnd = budget->LiveUmaL1Bytes();
            if (apEnd.liveHeapCount != 0ull || apEnd.liveHeapBytes != 0ull || umaEnd != umaBefore) {
                std::fprintf(stderr,
                    "FAIL: alias pool heap leaked after placed resources destroyed heaps=%llu live=%llu umaDelta=%llu\n",
                    static_cast<unsigned long long>(apEnd.liveHeapCount),
                    static_cast<unsigned long long>(apEnd.liveHeapBytes),
                    static_cast<unsigned long long>(umaEnd - umaBefore));
                return false;
            }

            // Step 7f: Hard global alias-heap cap enforcement.
            aliasPool->SetMaxLiveHeapBytesForTesting(2ull * 1024ull * 1024ull);
            FakePfnTable::Gen().store(45ull, std::memory_order_release);
            FakePfnTable::Entries() = {
                {0x20000000ull, 20000ull, 4ull * 1024ull * 1024ull},
                {0x21000000ull, 20000ull, 4ull * 1024ull * 1024ull},
            };
            const uint64_t idP1 = aliasPool->RegisterCandidate(0x20000000ull, 4ull * 1024ull * 1024ull, rtA, rtA.Format, true);
            const uint64_t idP2 = aliasPool->RegisterCandidate(0x21000000ull, 4ull * 1024ull * 1024ull, rtB, rtB.Format, true);
            ComPtr<ID3D12Heap> hP1;
            UINT64 offP1 = 0ull, ownP1 = 0ull;
            if (!idP1 || !idP2 ||
                aliasPool->TryAcquirePlacement(*optionalDevice, idP1, rtA, rtA.Format, budget, hP1, offP1, ownP1) ||
                aliasPool->SnapshotStats().capRefusedCount < 1ull ||
                aliasPool->SnapshotStats().liveHeapCount != 0ull ||
                budget->LiveUmaL1Bytes() != umaBefore) {
                std::fputs("FAIL: ScarlettAliasPoolHeap hard global cap was not enforced\n", stderr);
                return false;
            }
            aliasPool->UnregisterCandidate(idP2);
            aliasPool->SetMaxLiveHeapBytesForTesting(ScarlettAliasPoolHeap::kDefaultMaxLiveHeapBytes);
            FakePfnTable::Entries().clear();
        }
    }
    std::puts("PASS: M1 VRAM budget ceilings, HwRt accounting, reserved tile heap split, shadow detach-recycle, alias pool heap packing, and atomic EnsureNative ownership verified");
    return true;
}

bool RunMappedTextureReadbackOracle(ID3D12Device& device)
{
    InstallMappedTextureReadbackHooks();

    const D3D12_COMMAND_QUEUE_DESC qDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    ComPtr<ID3D12CommandQueue> queue;
    CHECK(SUCCEEDED(device.CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue.GetAddressOf()))));

    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
    HANDLE fenceEv = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(fenceEv != nullptr);
    struct CloseHandleGuard {
        HANDLE h = nullptr;
        ~CloseHandleGuard() noexcept { if (h) ::CloseHandle(h); }
    } evGuard{fenceEv};

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(SUCCEEDED(device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))));
    CHECK(SUCCEEDED(device.CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))));
    CHECK(SUCCEEDED(list->Close()));

    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvHeapDesc.NumDescriptors = 2u;
    rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    CHECK(SUCCEEDED(device.CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(rtvHeap.GetAddressOf()))));
    const UINT rtvStride = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv1{rtv0.ptr + rtvStride};

    void* titleMem = ::VirtualAlloc(nullptr, kPage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(titleMem != nullptr);
    struct VFreeGuard {
        void* p = nullptr;
        ~VFreeGuard() noexcept { if (p) ::VirtualFree(p, 0u, MEM_RELEASE); }
    } memGuard{titleMem};

    UINT64 fenceVal = 0ull;
    const auto execAndWait = [&]() -> bool {
        ID3D12CommandList* rawList = list.Get();
        queue->ExecuteCommandLists(1u, &rawList);
        ++fenceVal;
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), fenceVal)));
        if (fence->GetCompletedValue() < fenceVal) {
            CHECK(SUCCEEDED(fence->SetEventOnCompletion(fenceVal, fenceEv)));
            CHECK(::WaitForSingleObject(fenceEv, 10000u) == WAIT_OBJECT_0);
        }
        return true;
    };

    const D3D12_HEAP_PROPERTIES defHeap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};

    // Test A: 5x1 RGBA32F GPU render/UAV target (mirrors GTA6 exposure readback texture).
    D3D12_RESOURCE_DESC texDesc{};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = 5ull;
    texDesc.Height = 1u;
    texDesc.DepthOrArraySize = 1u;
    texDesc.MipLevels = 1u;
    texDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    texDesc.SampleDesc = {1u, 0u};
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ComPtr<ID3D12Resource> tex;
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(tex.GetAddressOf()))));
    device.CreateRenderTargetView(tex.Get(), nullptr, rtv0);

    ComPtr<ID3D12Resource> proxy;
    CHECK(SUCCEEDED(ScarlettResource::Wrap(
        tex.Get(), reinterpret_cast<UINT64>(titleMem), kPage, true,
        IID_PPV_ARGS(proxy.GetAddressOf()), nullptr, &texDesc)));

    auto& hub = MappedTextureReadbackHub::Instance();
    const auto statsBefore = hub.SnapshotStats();

    // Write-only range (End == Begin == 0) must NOT enroll; returns titleMem.
    void* ptrWriteOnly = nullptr;
    const D3D12_RANGE writeOnlyRange{0u, 0u};
    CHECK(SUCCEEDED(proxy->Map(0u, &writeOnlyRange, &ptrWriteOnly)));
    CHECK(ptrWriteOnly == titleMem);
    CHECK(!hub.IsEnrolledFast(tex.Get()));
    proxy->Unmap(0u, nullptr);

    // Non-zero Begin range must NOT enroll; returns titleMem.
    void* ptrOffset = nullptr;
    const D3D12_RANGE offsetRange{16u, 32u};
    CHECK(SUCCEEDED(proxy->Map(0u, &offsetRange, &ptrOffset)));
    CHECK(ptrOffset == titleMem);
    CHECK(!hub.IsEnrolledFast(tex.Get()));
    proxy->Unmap(0u, nullptr);

    // Read Map (nullptr readRange) enrolls and returns zero-initialized persistent READBACK pointer.
    void* mappedPtr = nullptr;
    CHECK(SUCCEEDED(proxy->Map(0u, nullptr, &mappedPtr)));
    CHECK(mappedPtr != nullptr && mappedPtr != titleMem);
    CHECK(MappedTextureReadbackHub::HasEnrolledTextures());
    CHECK(hub.IsEnrolledFast(tex.Get()));
    const auto* floats = static_cast<const float*>(mappedPtr);
    for (UINT i = 0u; i < 20u; ++i) {
        CHECK(floats[i] == 0.0f);
    }
    proxy->Unmap(0u, nullptr);

    // Clear #1 on GPU + RecordPendingCopies (initial pending).
    CHECK(SUCCEEDED(alloc->Reset()));
    CHECK(SUCCEEDED(list->Reset(alloc.Get(), nullptr)));
    D3D12_RESOURCE_BARRIER toRt{};
    toRt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toRt.Transition = {tex.Get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET};
    list->ResourceBarrier(1u, &toRt);
    const float clear1[4] = {1.25f, 2.5f, 3.75f, 4.0f};
    list->ClearRenderTargetView(rtv0, clear1, 0u, nullptr);
    D3D12_RESOURCE_BARRIER toCommon = toRt;
    toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list->ResourceBarrier(1u, &toCommon);

    CHECK(hub.HasPendingWorkForSubmit(&device, {}, true));
    ComPtr<IUnknown> keepAlive1;
    UINT recCount1 = 0u;
    CHECK(hub.RecordPendingCopies(
        *list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, {}, true, keepAlive1, &recCount1) == S_OK);
    CHECK(recCount1 == 1u && keepAlive1 != nullptr);
    CHECK(SUCCEEDED(list->Close()));
    CHECK(execAndWait());

    void* mappedPtr2 = nullptr;
    CHECK(SUCCEEDED(proxy->Map(0u, nullptr, &mappedPtr2)));
    CHECK(mappedPtr2 == mappedPtr);
    for (UINT x = 0u; x < 5u; ++x) {
        CHECK(floats[x * 4u + 0u] == 1.25f);
        CHECK(floats[x * 4u + 1u] == 2.5f);
        CHECK(floats[x * 4u + 2u] == 3.75f);
        CHECK(floats[x * 4u + 3u] == 4.0f);
    }
    proxy->Unmap(0u, nullptr);
    const auto statsMid = hub.SnapshotStats();
    CHECK(statsMid.nonZeroMapReads >= statsBefore.nonZeroMapReads + 1ull);
    CHECK(statsMid.lastTinyF32[0] == 1.25f && statsMid.lastTinyF32[1] == 2.5f &&
          statsMid.lastTinyF32[2] == 3.75f && statsMid.lastTinyF32[3] == 4.0f);

    // Non-zero subresource must NOT enroll/return readback buffer; returns titleMem.
    void* ptrSub1 = nullptr;
    CHECK(SUCCEEDED(proxy->Map(1u, nullptr, &ptrSub1)));
    CHECK(ptrSub1 == titleMem);
    proxy->Unmap(1u, nullptr);

    // Idle submit with no writes must be a no-op.
    CHECK(!hub.HasPendingWorkForSubmit(&device, {}, true));

    // Clear #2 on GPU tracked via NoteCandidateWrite + RecordPendingCopies (persists past Unmap).
    CHECK(SUCCEEDED(alloc->Reset()));
    CHECK(SUCCEEDED(list->Reset(alloc.Get(), nullptr)));
    list->ResourceBarrier(1u, &toRt);
    const float clear2[4] = {0.5f, 0.25f, 0.125f, 1.0f};
    list->ClearRenderTargetView(rtv0, clear2, 0u, nullptr);
    list->ResourceBarrier(1u, &toCommon);

    std::vector<ID3D12Resource*> batchWrites;
    MappedTextureReadbackHub::NoteCandidateWrite(batchWrites, tex.Get());
    MappedTextureReadbackHub::NoteCandidateWrite(batchWrites, tex.Get()); // deduplicates
    CHECK(batchWrites.size() == 1u);
    CHECK(hub.HasPendingWorkForSubmit(&device, batchWrites, false));

    ComPtr<IUnknown> keepAlive2;
    UINT recCount2 = 0u;
    CHECK(hub.RecordPendingCopies(
        *list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, batchWrites, false, keepAlive2, &recCount2) == S_OK);
    CHECK(recCount2 == 1u && keepAlive2 != nullptr);
    CHECK(SUCCEEDED(list->Close()));
    CHECK(execAndWait());

    // Persistent mapping reflects GPU Clear #2 immediately without calling Map() again.
    for (UINT x = 0u; x < 5u; ++x) {
        CHECK(floats[x * 4u + 0u] == 0.5f);
        CHECK(floats[x * 4u + 1u] == 0.25f);
        CHECK(floats[x * 4u + 2u] == 0.125f);
        CHECK(floats[x * 4u + 3u] == 1.0f);
    }

    // Test B: 1x1 R32G32B32A32_TYPELESS texture (verifies typeless -> concrete bit-exact copy).
    D3D12_RESOURCE_DESC tlDesc = texDesc;
    tlDesc.Width = 1ull;
    tlDesc.Format = DXGI_FORMAT_R32G32B32A32_TYPELESS;
    ComPtr<ID3D12Resource> tlTex;
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defHeap, D3D12_HEAP_FLAG_NONE, &tlDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(tlTex.GetAddressOf()))));
    D3D12_RENDER_TARGET_VIEW_DESC tlRtvDesc{};
    tlRtvDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    tlRtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device.CreateRenderTargetView(tlTex.Get(), &tlRtvDesc, rtv1);

    ComPtr<ID3D12Resource> tlProxy;
    CHECK(SUCCEEDED(ScarlettResource::Wrap(
        tlTex.Get(), reinterpret_cast<UINT64>(titleMem) + 4096ull, kPage - 4096ull, true,
        IID_PPV_ARGS(tlProxy.GetAddressOf()), nullptr, &tlDesc)));
    void* tlPtr = nullptr;
    CHECK(SUCCEEDED(tlProxy->Map(0u, nullptr, &tlPtr)));
    CHECK(tlPtr != nullptr && tlPtr != static_cast<char*>(titleMem) + 4096u);
    CHECK(hub.IsEnrolledFast(tlTex.Get()));
    tlProxy->Unmap(0u, nullptr);

    CHECK(SUCCEEDED(alloc->Reset()));
    CHECK(SUCCEEDED(list->Reset(alloc.Get(), nullptr)));
    D3D12_RESOURCE_BARRIER tlToRt{};
    tlToRt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    tlToRt.Transition = {tlTex.Get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET};
    list->ResourceBarrier(1u, &tlToRt);
    const float clearTl[4] = {2.0f, 4.0f, 8.0f, 16.0f};
    list->ClearRenderTargetView(rtv1, clearTl, 0u, nullptr);
    D3D12_RESOURCE_BARRIER tlToCommon = tlToRt;
    tlToCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    tlToCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list->ResourceBarrier(1u, &tlToCommon);

    ComPtr<IUnknown> tlKeepAlive;
    UINT tlRecCount = 0u;
    CHECK(hub.RecordPendingCopies(
        *list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, {}, true, tlKeepAlive, &tlRecCount) == S_OK);
    CHECK(tlRecCount == 1u && tlKeepAlive != nullptr);
    CHECK(SUCCEEDED(list->Close()));
    CHECK(execAndWait());

    void* tlPtr2 = nullptr;
    CHECK(SUCCEEDED(tlProxy->Map(0u, nullptr, &tlPtr2)));
    CHECK(tlPtr2 == tlPtr);
    const auto* tlFloats = static_cast<const float*>(tlPtr);
    CHECK(tlFloats[0] == 2.0f && tlFloats[1] == 4.0f && tlFloats[2] == 8.0f && tlFloats[3] == 16.0f);
    tlProxy->Unmap(0u, nullptr);
    const auto statsAfterTl = hub.SnapshotStats();
    CHECK(statsAfterTl.lastTinyF32[0] == 2.0f && statsAfterTl.lastTinyF32[1] == 4.0f &&
          statsAfterTl.lastTinyF32[2] == 8.0f && statsAfterTl.lastTinyF32[3] == 16.0f);

    // Test C: Regression guard - a CPU-written DEFAULT texture whose nativeDesc has
    // synthetic ALLOW_UNORDERED_ACCESS (injected by BoxPCXS) but scarlettDesc.Flags
    // has NO RT/UAV bits (e.g. 0x300000 DENY_COMPRESSION_DATA) MUST NOT be enrolled.
    D3D12_RESOURCE_DESC cpuNativeDesc{};
    cpuNativeDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    cpuNativeDesc.Width = 64ull;
    cpuNativeDesc.Height = 64u;
    cpuNativeDesc.DepthOrArraySize = 1u;
    cpuNativeDesc.MipLevels = 1u;
    cpuNativeDesc.Format = DXGI_FORMAT_R8_UNORM;
    cpuNativeDesc.SampleDesc = {1u, 0u};
    cpuNativeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    cpuNativeDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_RESOURCE_DESC cpuScarlettDesc = cpuNativeDesc;
    cpuScarlettDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(0x300000u);
    ComPtr<ID3D12Resource> cpuTex;
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defHeap, D3D12_HEAP_FLAG_NONE, &cpuNativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(cpuTex.GetAddressOf()))));
    ComPtr<ID3D12Resource> cpuProxy;
    CHECK(SUCCEEDED(ScarlettResource::Wrap(
        cpuTex.Get(), reinterpret_cast<UINT64>(titleMem) + 8192ull, kPage - 8192ull, true,
        IID_PPV_ARGS(cpuProxy.GetAddressOf()), nullptr, &cpuScarlettDesc)));
    void* cpuPtr = nullptr;
    CHECK(SUCCEEDED(cpuProxy->Map(0u, nullptr, &cpuPtr)));
    CHECK(cpuPtr == static_cast<char*>(titleMem) + 8192u);
    CHECK(!hub.IsEnrolledFast(cpuTex.Get()));
    cpuProxy->Unmap(0u, nullptr);
    cpuProxy.Reset();
    cpuTex.Reset();

    // Test D: TEXTURE3D UAV target enrolls and records async readback cleanly.
    D3D12_RESOURCE_DESC tex3dDesc{};
    tex3dDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    tex3dDesc.Width = 4ull;
    tex3dDesc.Height = 4u;
    tex3dDesc.DepthOrArraySize = 2u;
    tex3dDesc.MipLevels = 1u;
    tex3dDesc.Format = DXGI_FORMAT_R32_UINT;
    tex3dDesc.SampleDesc = {1u, 0u};
    tex3dDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    tex3dDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> tex3d;
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defHeap, D3D12_HEAP_FLAG_NONE, &tex3dDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(tex3d.GetAddressOf()))));
    ComPtr<ID3D12Resource> tex3dProxy;
    CHECK(SUCCEEDED(ScarlettResource::Wrap(
        tex3d.Get(), reinterpret_cast<UINT64>(titleMem) + 12288ull, kPage - 12288ull, true,
        IID_PPV_ARGS(tex3dProxy.GetAddressOf()), nullptr, &tex3dDesc)));
    void* ptr3d = nullptr;
    CHECK(SUCCEEDED(tex3dProxy->Map(0u, nullptr, &ptr3d)));
    CHECK(ptr3d != nullptr && ptr3d != static_cast<char*>(titleMem) + 12288u);
    CHECK(hub.IsEnrolledFast(tex3d.Get()));
    tex3dProxy->Unmap(0u, nullptr);
    CHECK(SUCCEEDED(alloc->Reset()));
    CHECK(SUCCEEDED(list->Reset(alloc.Get(), nullptr)));
    ComPtr<IUnknown> keepAlive3d;
    UINT recCount3d = 0u;
    CHECK(hub.RecordPendingCopies(
        *list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, {}, true, keepAlive3d, &recCount3d) == S_OK);
    CHECK(recCount3d == 1u && keepAlive3d != nullptr);
    CHECK(SUCCEEDED(list->Close()));
    CHECK(execAndWait());

    // Test E: Release proxies while keepAlives are still held -> Forget unregisters cleanly with zero UAF.
    ID3D12Resource* const rawTexA = tex.Get();
    ID3D12Resource* const rawTexB = tlTex.Get();
    ID3D12Resource* const rawTex3d = tex3d.Get();
    proxy.Reset();
    tlProxy.Reset();
    tex3dProxy.Reset();
    tex.Reset();
    tlTex.Reset();
    tex3d.Reset();
    CHECK(!hub.IsEnrolledFast(rawTexA));
    CHECK(!hub.IsEnrolledFast(rawTexB));
    CHECK(!hub.IsEnrolledFast(rawTex3d));
    const auto statsAfter = hub.SnapshotStats();
    CHECK(statsAfter.liveCount == statsBefore.liveCount);
    CHECK(statsAfter.enrolledTotal >= statsBefore.enrolledTotal + 3ull);
    CHECK(statsAfter.copiesRecorded >= statsBefore.copiesRecorded + 4ull);
    CHECK(statsAfter.nonZeroMapReads >= statsBefore.nonZeroMapReads + 2ull);
    CHECK(statsAfter.skippedWriteOnly >= statsBefore.skippedWriteOnly + 1ull);
    CHECK(statsAfter.skippedOffset >= statsBefore.skippedOffset + 1ull);
    CHECK(statsAfter.skippedSubresource >= statsBefore.skippedSubresource + 1ull);
    CHECK(statsAfter.skippedNotTitleTarget >= statsBefore.skippedNotTitleTarget + 1ull);

    keepAlive1.Reset();
    keepAlive2.Reset();
    tlKeepAlive.Reset();
    keepAlive3d.Reset();

    std::puts("PASS: MappedTextureReadbackHub GPU oracle (5x1 RGBA32F, persistent Map, typeless, synthetic-UAV guard, TEXTURE3D, Forget/keepAlive lifecycle) verified");
    return true;
}

} // namespace

int main(int argc, char** argv)
try {
    const bool m1Budget = argc == 2 && std::strcmp(argv[1], "--m1-budget") == 0;
    const bool mappedTexReadback = argc == 2 && std::strcmp(argv[1], "--mapped-tex-readback") == 0;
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
    if (argc != 1 && !m1Budget && !mappedTexReadback && !lateJoin && !exactStandaloneJoin && !skinningLayout && !reservedBuffer && !tiledFamily && !joinedShader && !expand && !reserve && !indirect && !query && !titleQueue && !wholeCopy && !stagedCopy && !predicatedCopy && !busy && !directHeap &&
        !standaloneHeap && !requireDependencies) {
        std::fputs("usage: d3d12_xs_writable_alias_gpu_test.exe [--require|--m1-budget|--mapped-tex-readback|--join|--skinning-layout|--reserved-buffer|--tiled-family|--join-shader|--expand|--reserve|--indirect|--query|--queue|--whole-copy|--staged-copy|--predicated-copy|--busy-admission|--direct-heap <dxcompiler.dll>|--standalone-heap <dxcompiler.dll>]\n", stderr);
        return 2;
    }
    if (mappedTexReadback) {
        ComPtr<ID3D12Device> dev;
        if (!CreateNativeDevice(dev)) {
            std::puts("SKIP: native D3D12 device unavailable");
            return 0;
        }
        return RunMappedTextureReadbackOracle(*dev.Get()) ? 0 : 1;
    }
    if (m1Budget) {
        ComPtr<ID3D12Device> optDev;
        static_cast<void>(CreateNativeDevice(optDev));
        if (!RunM1BudgetAndInPlaceSafetyChecks(optDev.Get())) return 1;
        if (optDev && !RunMappedTextureReadbackOracle(*optDev.Get())) return 1;
        return 0;
    }
    const bool strict = lateJoin || skinningLayout || joinedShader || expand || reserve || indirect || query || titleQueue || wholeCopy || stagedCopy || predicatedCopy || busy || directHeap ||
        standaloneHeap || requireDependencies;
    ComPtr<ID3D12Device> device;
    if (!RunM1BudgetAndInPlaceSafetyChecks(nullptr)) return 1;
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
    if (!RunM1BudgetAndInPlaceSafetyChecks(device.Get())) return 1;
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
