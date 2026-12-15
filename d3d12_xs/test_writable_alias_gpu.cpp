#include "core/d3d12_xs_internal.h"
#include "core/binding/binding_internal.h"
#include "descriptors/descriptor_test_access.h"
#include "core/cmdlist/cmdlist_barriers_state.h"
#include "core/cmdlist/cmdlist_core_internal.h"
#include "core/device/device_internal.h"
#include "core/queue_state/queue_state_internal.h"
#include "core/queue_state/queue_direct_heap_admission.h"
#include "memory/scarlett_resource_pool_core.h"
#include "core/translated_gfx/translated_gfx_internal.h"
#include "core/uma/uma_buffer_refresh.h"
#include "hwrt/scarlett_hwrt.h"
#include "hwrt/scarlett_hwrt_test_access.h"
#include "memory/resource_alias_manager.h"
#include "memory/scarlett_alias_pool_heap.h"
#include "memory/scarlett_texture_readback.h"
#include "memory/scarlett_writable_buffer_initialization.h"
#include "memory/scarlett_writable_buffer_publication.h"
#include "memory/scarlett_writable_buffer_tiles.h"
#include "memory/scarlett_writable_buffer_use.h"
#include "memory/scarlett_write_watch_journal.h"
#include "memory/scarlett_sparse_buffer_pool.h"
#include "scarlett_resource_format_policy.h"
#include "srv_backing/srv_backing_layout.h"
#include "srv_backing/srv_backing_uma_texture.h"
#include "srv_backing/srv_backing_xcrdapi_notify.h"
#include "test_common_runner.h"
#include "tests/fixtures/buffer_readback_fixture.h"
#include "tests/fixtures/guard_clock_fixture.h"
#include "tests/fixtures/uma_upload_cache_fixture.h"
#include "tests/resources/c04_sparse_cross_queue_oracles.h"
#include "tests/resources/p06_aux_queue_overlap_oracles.h"
#include "translated/translated_runtime_helpers.h"
#include "uma_upload/uma_auxiliary_queue_wait.h"
#include "../common/scarlett_page_mapping_abi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <d3dcompiler.h>
#include <dxcapi.h>
#include <exception>
#include <functional>
#include <memory>
#include <new>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace pc_compat {

namespace srv_backing {
struct XcrdapiDirtyRangeTrackerTestAccess {
    XcrdapiDirtyRangeTracker tracker;

    // Returns the previous state; caller restores it (scope-exit) so the
    // singleton connection proof is explicit per test.
    static bool SetSingletonConnected(bool value) noexcept
    {
        auto& singleton = XcrdapiDirtyRangeTracker::Instance();
        const bool prev = singleton.callbackConnected_.load(std::memory_order_acquire);
        singleton.callbackConnected_.store(value, std::memory_order_release);
        return prev;
    }
};
} // namespace srv_backing

struct UploadBufferCacheTestAccess {
    static HRESULT GetUpload(ScarlettSrvBackingResolver& resolver, const void* src, UINT64 bytes,
        Microsoft::WRL::ComPtr<ID3D12Resource>& out, bool failReplacementInsert = false) noexcept
    {
        const ScarlettSrvBackingResolver::UploadBufferCacheTestHooks hooks{
            // Trim after lookup just as budget pressure can during upload preparation.
            [](ScarlettSrvBackingResolver& owner) noexcept { (void)owner.TrimUmaBuffersTo(0ull); },
            []() { throw std::bad_alloc{}; },
        };
        return resolver.GetOrCreateUploadBuffer(reinterpret_cast<UINT64>(src), bytes, out, false,
            failReplacementInsert ? &hooks : nullptr);
    }

    static bool CacheEmpty(ScarlettSrvBackingResolver& resolver) noexcept
    {
        std::lock_guard lock(resolver.mutex_);
        return resolver.umaBuffers_.empty() && resolver.umaBufferLru_.empty();
    }
};

} // namespace pc_compat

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

using test_fixtures::BufferDesc;

constexpr D3D12_HEAP_PROPERTIES Heap(D3D12_HEAP_TYPE type) noexcept
{
    return test_fixtures::HeapProps(type);
}

// Retire raw test-owned ID3D12Resource* pointers from process-global GpuWrittenResourceTracker
// on exact COM destruction so multi-case runs never hit heap-pointer-reuse ABA (unproven=1).
class TestTrackerRetireTag final : public IUnknown {
public:
    static void Attach(ID3D12Resource* res) noexcept
    {
        if (!res) return;
        constexpr GUID kKey{0x94c12f8au, 0x38d4u, 0x4b91u,
            {0xa7u, 0x51u, 0x2cu, 0x89u, 0x0eu, 0x44u, 0x62u, 0x1du}};
        ComPtr<TestTrackerRetireTag> tag;
        tag.Attach(new (std::nothrow) TestTrackerRetireTag(res));
        if (!tag) return;
        if (SUCCEEDED(res->SetPrivateDataInterface(kKey, tag.Get()))) {
            tag->attached_ = true;
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG rem = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) delete this;
        return rem;
    }

private:
    explicit TestTrackerRetireTag(ID3D12Resource* native) noexcept : native_(native) {}
    ~TestTrackerRetireTag() noexcept
    {
        if (attached_ && native_) {
            GpuWrittenResourceTracker::Instance().RetireNativeResource(native_);
        }
    }

    ID3D12Resource* const native_;
    std::atomic<ULONG> refs_{1u};
    bool attached_ = false;
};

HRESULT CreateBuffer(ID3D12Device& device, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
    const D3D12_RESOURCE_DESC& desc, ComPtr<ID3D12Resource>& out) noexcept
{
    const auto heap = Heap(type);
    const HRESULT hr = device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
        IID_PPV_ARGS(out.GetAddressOf()));
    if (SUCCEEDED(hr) && out) {
        TestTrackerRetireTag::Attach(out.Get());
    }
    return hr;
}

// Keep xmem.dll pinned once loaded so scarlett_mapped_identity's cached proc pointers remain
// valid across multiple sequential PhysicalFixture cases in a single process.
HMODULE AcquirePinnedXMemModule(const char* explicitPath = nullptr) noexcept
{
    static HMODULE s_module = nullptr;
    if (explicitPath && explicitPath[0] != '\0') {
        const std::wstring wpath = pc_compat::test_runner::Utf8ToWide(explicitPath);
        HMODULE loaded = test_fixtures::TryLoadXMemModule(wpath);
        if (loaded && !s_module) s_module = loaded;
        return loaded;
    }
    if (s_module) return s_module;
    s_module = test_fixtures::TryLoadXMemModule();
    return s_module;
}

class PhysicalFixture final {
public:
    ~PhysicalFixture()
    {
        for (size_t i = 0; i < windows_.size(); ++i) CloseWindow(i);
        if (pageCount_) free_(pageCount_, pages_.data());
    }

    bool Load(const char* explicitPath = nullptr)
    {
        module_ = AcquirePinnedXMemModule(explicitPath);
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

    bool UnmapPage(size_t window, size_t offset) noexcept
    {
        auto* const address = Data(window) + offset * kPage;
        return map_(address, 1u, nullptr) == address;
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

bool RunXcrdapiPhysicalAliasNotifyOracle(const char* xmemPath)
{
    PhysicalFixture physical;
    constexpr std::array<size_t, 2u> forward{0u, 1u}, reverse{1u, 0u};
    constexpr std::array<size_t, 1u> alias{0u}, unrelated{2u};
    CHECK(physical.Load(xmemPath) && physical.AllocatePages(3u) &&
          physical.OpenWindow(kLeft, forward) && physical.OpenWindow(kBridge, reverse) &&
          physical.OpenWindow(kRight, alias) && physical.OpenWindow(kSink, unrelated));

    // A directly writable range crosses two physical pages. The aliases in
    // the reversed view are disjoint, and page zero also appears in a third view.
    constexpr UINT64 partBytes = 0x20ull;
    const UINT64 start = physical.Va(kLeft) + kPage - partBytes;
    constexpr UINT64 bytes = 2u * partBytes;
    std::memset(physical.Data(kLeft) + kPage - partBytes, 0x7Bu, bytes);
    using Range = std::pair<UINT64, UINT64>;
    const std::array expected{
        Range{physical.Va(kBridge) + 2u * kPage - partBytes, partBytes},
        Range{physical.Va(kBridge), partBytes},
        Range{physical.Va(kRight) + kPage - partBytes, partBytes},
    };
    std::array<Range, expected.size()> visited{};
    size_t visitedCount = 0u;
    CHECK(srv_backing::VisitXcrdapiWriteAliases(start, bytes, [&](UINT64 va, UINT64 span) noexcept {
        if (visitedCount < visited.size()) visited[visitedCount] = {va, span};
        ++visitedCount;
    }));
    CHECK(visitedCount == visited.size() && std::is_permutation(visited.begin(), visited.end(), expected.begin()));

    srv_backing::XcrdapiDirtyRangeTrackerTestAccess isolated;
    auto& tracker = isolated.tracker;
    const auto before = tracker.CurrentEpoch();
    tracker.RecordCpuWriteRange(start, bytes);
    CHECK(tracker.CurrentEpoch() > before && tracker.WasRangeWrittenSince(start, bytes, before));
    for (const auto& [va, span] : expected) CHECK(tracker.WasRangeWrittenSince(va, span, before));

    // Park the first writer after its source mark but before its alias marks.
    // Two later writes finish meanwhile, one by reentering the callback for an
    // overlapping physical byte and one on a separate VA from this thread.
    struct WriteGate {
        srv_backing::XcrdapiDirtyRangeTracker& tracker;
        UINT64 sourceVa;
        UINT64 sourceBytes;
        UINT64 reentrantVa;
        UINT64 priorEpoch;
        std::barrier<> phases{2};
        bool reentrantVisible = false;
    } gate{tracker, start, bytes, expected[2].first, tracker.CurrentEpoch()};
    static thread_local WriteGate* activeGate = nullptr;
    tracker.RegisterExtraListeners(+[](uint64_t va, uint64_t span) noexcept {
        auto* const pending = activeGate;
        if (!pending || va != pending->sourceVa || span != pending->sourceBytes) return;
        pending->tracker.RecordCpuWriteRange(pending->reentrantVa, 1u);
        pending->reentrantVisible = pending->tracker.WasRangeWrittenSince(
            pending->reentrantVa, 1u, pending->priorEpoch);
        pending->phases.arrive_and_wait();
        pending->phases.arrive_and_wait();
    }, nullptr);
    std::jthread first([&] {
        activeGate = &gate;
        tracker.RecordCpuWriteRange(start, bytes);
        activeGate = nullptr;
    });
    gate.phases.arrive_and_wait();
    const UINT64 separateVa = physical.Va(kSink);
    tracker.RecordCpuWriteRange(separateVa, 1u);
    const auto inFlightEpoch = tracker.CurrentEpoch();
    const bool separateVisible = tracker.WasRangeWrittenSince(separateVa, 1u, gate.priorEpoch);
    gate.phases.arrive_and_wait();
    first.join();

    CHECK(gate.reentrantVisible && separateVisible && inFlightEpoch == gate.priorEpoch);
    CHECK(tracker.CurrentEpoch() == gate.priorEpoch + 3ull &&
          tracker.WasRangeWrittenSince(expected[1].first, expected[1].second, inFlightEpoch));
    return true;
}

struct FamilyFixture {
    ID3D12Device& device;
    PhysicalFixture& physical;
    const std::shared_ptr<ScarlettResourceAddressRegistry> registry = ScarlettResourceAddressRegistry::Create();
    ScarlettDevice titleDevice{};
    std::array<ComPtr<ID3D12Resource>, kWindows.size()> views{};
    std::vector<std::byte> expected = std::vector<std::byte>(kFamilyBytes);

    FamilyFixture(ID3D12Device& device, PhysicalFixture& physical) : device(device), physical(physical)
    {
        titleDevice.vtable = GetScarlettDeviceVTable();
        titleDevice.desktop = &device;
        titleDevice.resourceRegistry = registry;
        titleDevice.vramBudget = std::make_shared<PhysicalMemoryAccount>();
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
            0ull) && binding.isProjectedBuffer &&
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

bool RunAliasTwinRecordingRetirementOracle(ID3D12Device& device)
{
    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const auto props = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto desc = test_fixtures::Texture2DDesc(4u, 4u, DXGI_FORMAT_R32_UINT);
    ComPtr<ID3D12Resource> source, twin;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> desktop;
    CHECK(SUCCEEDED(device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
              D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(source.GetAddressOf()))) &&
          SUCCEEDED(device.CreateCommandAllocator(type, IID_PPV_ARGS(allocator.GetAddressOf()))) &&
          SUCCEEDED(device.CreateCommandList(0u, type, allocator.Get(), nullptr,
              IID_PPV_ARGS(desktop.GetAddressOf()))));

    auto& registry = srv_backing::CrossFormatAliasTwinRegistry::Instance();
    struct UnlinkSource {
        srv_backing::CrossFormatAliasTwinRegistry& registry;
        ID3D12Resource* source;
        ~UnlinkSource() { registry.OnSourceDestroyed(source); }
    } unlink{registry, source.Get()};
    D3D12_RESOURCE_DESC twinDesc{};
    CHECK(registry.GetOrCreateTwin(&device, source.Get(), desc, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, twin, twinDesc));
    ID3D12Resource* const bound[]{twin.Get()};

    // Reuse the live native object, not a stale pointer or a coincidental COM
    // allocation. Each new title wrapper begins at recording generation one.
    for (UINT i = 0u; i < 3u; ++i) {
        if (i != 0u) {
            CHECK(SUCCEEDED(allocator->Reset()) && SUCCEEDED(desktop->Reset(allocator.Get(), nullptr)));
        }
        auto nativeRef = desktop;
        std::unique_ptr<ScarlettCommandList, ReleaseRecording> list(
            new ScarlettCommandList(std::move(nativeRef), allocator.Get(), false, nullptr));
        list->titleListType = type;
        CHECK(list->stream.Initialize(GetScarlettCommandListVTable(true, true, false), 64u));
        CHECK(list->recordingGeneration == 1u);
        const auto sync = [&] {
            return registry.SyncBoundTwins(&device, list->desktop.Get(), list->recordingGeneration,
                bound, 1u, &list->transferResources);
        };
        CHECK(sync() == 1u && sync() == 0u);
        if (i == 1u) {
            CHECK(ScarlettCommandList::AddRef(list.get()) == 2u &&
                  ScarlettCommandList::Release(list.get()) == 1u && sync() == 0u);
            const auto keepAlive = std::move(list->transferResources);
            CHECK(!keepAlive.empty());
            list.reset(); // Abandon the title recording, without title Close().
            CHECK(SUCCEEDED(desktop->Close())); // Discard by Reset, never execute.
        } else {
            CHECK(SUCCEEDED(ScarlettCommandList::Close(list.get())));
        }
    }
    std::puts("PASS: HDR twin sync journal retires on Close and final abandoned-list Release.");
    return true;
}

// C02: the production last-owner hook, reached through ~ScarlettResource at
// the final wrapper release, must unlink the cross-format twin cache. An
// earlier surviving wrapper and an unwrapped native-only source must not
// disturb that cache.
bool RunAliasTwinLastOwnerUnlinkOracle(ID3D12Device& device)
{
    const auto props = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto desc = test_fixtures::Texture2DDesc(4u, 4u, DXGI_FORMAT_R32_UINT);
    auto& registry = srv_backing::CrossFormatAliasTwinRegistry::Instance();
    auto& tracker = GpuWrittenResourceTracker::Instance();

    ComPtr<ID3D12Resource> nativeSource, nativeOnly, onlyTwin;
    CHECK(SUCCEEDED(device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
              D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(nativeSource.GetAddressOf()))) &&
          SUCCEEDED(device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
              D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(nativeOnly.GetAddressOf()))));
    ID3D12Resource* const sourceRaw = nativeSource.Get();
    ID3D12Resource* const onlyRaw = nativeOnly.Get();
    const D3D12_RESOURCE_DESC nativeDesc = sourceRaw->GetDesc();
    const D3D12_RESOURCE_DESC onlyDesc = onlyRaw->GetDesc();

    // The native-only source has no wrapper to carry the production hook, so
    // this guard performs the same cache unlink directly at scope exit.
    struct UnlinkOnlySource {
        srv_backing::CrossFormatAliasTwinRegistry& registry;
        ID3D12Resource* source;
        ~UnlinkOnlySource() { if (source) registry.OnSourceDestroyed(source); }
    } unlinkOnly{registry, onlyRaw};

    auto addressRegistry = ScarlettResourceAddressRegistry::Create();
    auto lifecycle = std::make_shared<ResourceLifecycleState>();
    CHECK(addressRegistry && lifecycle);
    const ScarlettResourceDestroyHook hook{&ScarlettDevice::OnScarlettResourceDestroyed,
                                            lifecycle, nullptr};
    ComPtr<ID3D12Resource> wrapperA, wrapperB;
    constexpr UINT64 kTitleA = 0x200000000ull;
    constexpr UINT64 kTitleB = kTitleA + 0x100000ull;
    CHECK(SUCCEEDED(ScarlettResource::Wrap(sourceRaw, kTitleA, kPage, true,
              IID_PPV_ARGS(wrapperA.GetAddressOf()), addressRegistry, &nativeDesc, hook)) &&
          SUCCEEDED(ScarlettResource::Wrap(sourceRaw, kTitleB, kPage, true,
              IID_PPV_ARGS(wrapperB.GetAddressOf()), addressRegistry, &nativeDesc, hook)));
    // Distinct title identities must not exchange private data through their
    // shared native texture, even when both are already materialized.
    constexpr GUID kMetadata = {0xbe26e56au, 0xc917u, 0x4590u, {0xbcu, 0x44u, 0x20u, 0x6du, 0x2eu, 0x34u, 0xf5u, 0x90u}};
    constexpr UINT kTitleAData = 0xabc123u;
    UINT bytes = sizeof(kTitleAData);
    UINT observed = 0u;
    CHECK(SUCCEEDED(wrapperA->SetPrivateData(kMetadata, bytes, &kTitleAData)) &&
          wrapperB->GetPrivateData(kMetadata, &bytes, &observed) == DXGI_ERROR_NOT_FOUND);
    bytes = sizeof(observed);
    CHECK(SUCCEEDED(wrapperA->GetPrivateData(kMetadata, &bytes, &observed)) && observed == kTitleAData);
    nativeSource.Reset(); // The wrappers own the native until their destruction.

    ComPtr<ID3D12Resource> inFlight;
    D3D12_RESOURCE_DESC twinDesc{};
    CHECK(registry.GetOrCreateTwin(&device, sourceRaw, nativeDesc,
              DXGI_FORMAT_R9G9B9E5_SHAREDEXP, inFlight, twinDesc) && inFlight);
    ID3D12Resource* const cachedTwin = inFlight.Get();
    CHECK(registry.IsTrackedSource(sourceRaw) && registry.IsTrackedTwin(cachedTwin));
    CHECK(registry.GetOrCreateTwin(&device, onlyRaw, onlyDesc,
              DXGI_FORMAT_R9G9B9E5_SHAREDEXP, onlyTwin, twinDesc) && onlyTwin);
    ID3D12Resource* const onlyCachedTwin = onlyTwin.Get();
    CHECK(registry.IsTrackedSource(onlyRaw));

    wrapperA.Reset(); // A surviving binding keeps the cache reachable.
    {
        ComPtr<ID3D12Resource> probe;
        CHECK(registry.GetOrCreateTwin(&device, sourceRaw, nativeDesc,
                  DXGI_FORMAT_R9G9B9E5_SHAREDEXP, probe, twinDesc) &&
              probe.Get() == cachedTwin);
    }

    wrapperB.Reset(); // Last owner: the destroy hook unlinks the twin cache.
    // The in-flight holder keeps the twin entry, and the source it owns, alive.
    CHECK(registry.IsTrackedSource(sourceRaw) && registry.IsTrackedTwin(cachedTwin));
    ComPtr<ID3D12Resource> afterUnlink;
    CHECK(registry.GetOrCreateTwin(&device, sourceRaw, nativeDesc,
              DXGI_FORMAT_R9G9B9E5_SHAREDEXP, afterUnlink, twinDesc) &&
          afterUnlink && afterUnlink.Get() != cachedTwin);
    {
        ComPtr<ID3D12Resource> onlyProbe;
        CHECK(registry.GetOrCreateTwin(&device, onlyRaw, onlyDesc,
                  DXGI_FORMAT_R9G9B9E5_SHAREDEXP, onlyProbe, twinDesc) &&
              onlyProbe.Get() == onlyCachedTwin);
    }

    // Drop the probe twin's cache ownership so its entry can retire with
    // the original in-flight holder below.
    registry.OnSourceDestroyed(sourceRaw);
    inFlight.Reset();
    afterUnlink.Reset();
    CHECK(!registry.IsTrackedSource(sourceRaw) && !registry.IsTrackedTwin(cachedTwin) &&
          tracker.QueryWriteEpoch(sourceRaw) == 0ull);

    registry.OnSourceDestroyed(onlyRaw);
    onlyTwin.Reset();
    nativeOnly.Reset();
    CHECK(!registry.IsTrackedSource(onlyRaw) && !registry.HasActiveTwins());
    std::puts("PASS: HDR twin cache unlinks only on last wrapper release and recycles with its in-flight holders.");
    return true;
}

// Direct CopyOverlappingTextureMips oracle: the source desc is mip-clamped
// like production (16x16, 2 mips == global mips [2..4) of a 64x64 texture),
// so a queued overlap copy must land src subresources [0..2) in dst
// subresources [2..4) and leave the coarse dst mip 1 untouched. The S_FALSE
// guards must queue nothing, leaving the seeded coarse mip readable as-is.
bool RunMipOverlapCopyGpuOracle(ID3D12Device& device)
{
    using namespace pc_compat;
    auto resolver = ScarlettSrvBackingResolver::Create(&device, nullptr);
    CHECK(resolver != nullptr);
    test_fixtures::CommandQueueFixture queue;
    CHECK(SUCCEEDED(queue.Initialize(&device)));
    const D3D12_HEAP_PROPERTIES defaultHeap = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto srcDesc = test_fixtures::Texture2DDesc(16u, 16u, DXGI_FORMAT_R8G8B8A8_UNORM, 2u, 1u);
    const auto dstDesc = test_fixtures::Texture2DDesc(64u, 64u, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, 1u);
    ComPtr<ID3D12Resource> srcTex, dstTex;
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &srcDesc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(srcTex.GetAddressOf()))));
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &dstDesc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(dstTex.GetAddressOf()))));
    constexpr uint32_t kGlobalMip2Word = 0xC0A20002u;
    constexpr uint32_t kGlobalMip3Word = 0xC0A20003u;
    constexpr uint32_t kCoarseMip1Word = 0xC0A20001u;
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, srcTex.Get(), 0u, kGlobalMip2Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, srcTex.Get(), 1u, kGlobalMip3Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, dstTex.Get(), 1u, kCoarseMip1Word));

    // S_FALSE means no copy was queued: the destination must be unchanged.
    CHECK(srv_backing::CopyOverlappingTextureMips(
        *resolver, &device, nullptr, 2u, dstTex.Get(), 0u, 4u, 1u, false) == S_FALSE);
    CHECK(srv_backing::CopyOverlappingTextureMips(
        *resolver, &device, srcTex.Get(), 4u, dstTex.Get(), 0u, 4u, 1u, false) == S_FALSE);
    srv_backing::WaitForNeutralGrayIdle(&device);
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstTex.Get(), 1u, kCoarseMip1Word, "overlap S_FALSE guard leaves coarse mip"));

    // Actual overlap hit: global mips [2..4) move src->[0..2) into dst->[2..4).
    CHECK(srv_backing::CopyOverlappingTextureMips(
        *resolver, &device, srcTex.Get(), 2u, dstTex.Get(), 0u, 4u, 1u, false) == S_OK);
    srv_backing::WaitForNeutralGrayIdle(&device);
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstTex.Get(), 2u, kGlobalMip2Word, "overlap copied global mip 2"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstTex.Get(), 3u, kGlobalMip3Word, "overlap copied global mip 3"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstTex.Get(), 1u, kCoarseMip1Word, "overlap leaves coarse mip"));

    // R64(a) shrink direction: production coarsening passes srcBase < dstBase
    // (allocated base 1 -> new base 2 of a 4-mip chain). The overlap is global
    // mips [2..4); every destination mip is overwritten and the source is intact.
    const auto srcShrinkDesc = test_fixtures::Texture2DDesc(32u, 32u, DXGI_FORMAT_R8G8B8A8_UNORM, 3u, 1u);
    const auto dstShrinkDesc = test_fixtures::Texture2DDesc(16u, 16u, DXGI_FORMAT_R8G8B8A8_UNORM, 2u, 1u);
    ComPtr<ID3D12Resource> srcShrinkTex, dstShrinkTex;
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &srcShrinkDesc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(srcShrinkTex.GetAddressOf()))));
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &dstShrinkDesc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(dstShrinkTex.GetAddressOf()))));
    constexpr uint32_t kShrinkGlobalMip1Word = 0xC0641001u;
    constexpr uint32_t kShrinkGlobalMip2Word = 0xC0641002u;
    constexpr uint32_t kShrinkGlobalMip3Word = 0xC0641003u;
    constexpr uint32_t kShrinkSentinelWord = 0xC06410FFu;
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, srcShrinkTex.Get(), 0u, kShrinkGlobalMip1Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, srcShrinkTex.Get(), 1u, kShrinkGlobalMip2Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, srcShrinkTex.Get(), 2u, kShrinkGlobalMip3Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, dstShrinkTex.Get(), 0u, kShrinkSentinelWord));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, dstShrinkTex.Get(), 1u, kShrinkSentinelWord));
    CHECK(srv_backing::CopyOverlappingTextureMips(
        *resolver, &device, srcShrinkTex.Get(), 1u, dstShrinkTex.Get(), 2u, 4u, 1u, false) == S_OK);
    srv_backing::WaitForNeutralGrayIdle(&device);
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstShrinkTex.Get(), 0u, kShrinkGlobalMip2Word, "shrink copied global mip 2"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstShrinkTex.Get(), 1u, kShrinkGlobalMip3Word, "shrink copied global mip 3"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, srcShrinkTex.Get(), 0u, kShrinkGlobalMip1Word, "shrink leaves source global mip 1"));

    // R64(b) array slices: subresource index is slice * mipCount + mip on both
    // clamped resources, so slices=2 must land each slice independently and
    // preserve the unoverlapped coarse mip in both slices.
    const auto srcArrayDesc = test_fixtures::Texture2DDesc(16u, 16u, DXGI_FORMAT_R8G8B8A8_UNORM, 2u, 2u);
    const auto dstArrayDesc = test_fixtures::Texture2DDesc(64u, 64u, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, 2u);
    ComPtr<ID3D12Resource> srcArrayTex, dstArrayTex;
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &srcArrayDesc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(srcArrayTex.GetAddressOf()))));
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &dstArrayDesc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(dstArrayTex.GetAddressOf()))));
    constexpr uint32_t kArraySlice0Mip2Word = 0xC0642002u;
    constexpr uint32_t kArraySlice0Mip3Word = 0xC0642003u;
    constexpr uint32_t kArraySlice1Mip2Word = 0xC0642102u;
    constexpr uint32_t kArraySlice1Mip3Word = 0xC0642103u;
    constexpr uint32_t kArrayCoarseSentinelWord = 0xC06421FFu;
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, srcArrayTex.Get(), 0u, kArraySlice0Mip2Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, srcArrayTex.Get(), 1u, kArraySlice0Mip3Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, srcArrayTex.Get(), 2u, kArraySlice1Mip2Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, srcArrayTex.Get(), 3u, kArraySlice1Mip3Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, dstArrayTex.Get(), 1u, kArrayCoarseSentinelWord));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, dstArrayTex.Get(), 5u, kArrayCoarseSentinelWord));
    CHECK(srv_backing::CopyOverlappingTextureMips(
        *resolver, &device, srcArrayTex.Get(), 2u, dstArrayTex.Get(), 0u, 4u, 2u, false) == S_OK);
    srv_backing::WaitForNeutralGrayIdle(&device);
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstArrayTex.Get(), 2u, kArraySlice0Mip2Word, "array slice 0 global mip 2"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstArrayTex.Get(), 3u, kArraySlice0Mip3Word, "array slice 0 global mip 3"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstArrayTex.Get(), 6u, kArraySlice1Mip2Word, "array slice 1 global mip 2"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstArrayTex.Get(), 7u, kArraySlice1Mip3Word, "array slice 1 global mip 3"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstArrayTex.Get(), 1u, kArrayCoarseSentinelWord, "array slice 0 coarse preserved"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, dstArrayTex.Get(), 5u, kArrayCoarseSentinelWord, "array slice 1 coarse preserved"));

    // R64(b) volume: TEXTURE3D has one subresource per mip (all depth in the
    // copy box) and isVolume forces effSlices=1, so a slices argument above 1
    // must not produce extra slice copies or device removal.
    D3D12_RESOURCE_DESC volSrcDesc{};
    volSrcDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    volSrcDesc.Width = 16ull;
    volSrcDesc.Height = 16u;
    volSrcDesc.DepthOrArraySize = 2u;
    volSrcDesc.MipLevels = 3u;
    volSrcDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    volSrcDesc.SampleDesc = {1u, 0u};
    volSrcDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    D3D12_RESOURCE_DESC volDstDesc = volSrcDesc;
    volDstDesc.Width = 32ull;
    volDstDesc.Height = 32u;
    volDstDesc.DepthOrArraySize = 4u;
    volDstDesc.MipLevels = 4u;
    ComPtr<ID3D12Resource> volSrcTex, volDstTex;
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &volSrcDesc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(volSrcTex.GetAddressOf()))));
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &volDstDesc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(volDstTex.GetAddressOf()))));
    constexpr uint32_t kVolGlobalMip1Word = 0xC0643001u;
    constexpr uint32_t kVolGlobalMip2Word = 0xC0643002u;
    constexpr uint32_t kVolGlobalMip3Word = 0xC0643003u;
    constexpr uint32_t kVolCoarseSentinelWord = 0xC06430FFu;
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, volSrcTex.Get(), 0u, kVolGlobalMip1Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, volSrcTex.Get(), 1u, kVolGlobalMip2Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, volSrcTex.Get(), 2u, kVolGlobalMip3Word));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, volDstTex.Get(), 0u, kVolCoarseSentinelWord));
    CHECK(srv_backing::CopyOverlappingTextureMips(
        *resolver, &device, volSrcTex.Get(), 1u, volDstTex.Get(), 0u, 4u, 1u, true) == S_OK);
    srv_backing::WaitForNeutralGrayIdle(&device);
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, volDstTex.Get(), 1u, kVolGlobalMip1Word, "volume global mip 1"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, volDstTex.Get(), 2u, kVolGlobalMip2Word, "volume global mip 2"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, volDstTex.Get(), 3u, kVolGlobalMip3Word, "volume global mip 3"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, volDstTex.Get(), 0u, kVolCoarseSentinelWord, "volume coarse mip preserved"));
    CHECK(test_fixtures::SeedTextureSubresourceU32(queue, volDstTex.Get(), 1u, kVolCoarseSentinelWord));
    CHECK(srv_backing::CopyOverlappingTextureMips(
        *resolver, &device, volSrcTex.Get(), 1u, volDstTex.Get(), 0u, 4u, 7u, true) == S_OK);
    srv_backing::WaitForNeutralGrayIdle(&device);
    CHECK(device.GetDeviceRemovedReason() == S_OK);
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, volDstTex.Get(), 1u, kVolGlobalMip1Word, "volume slices ignored global mip 1"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, volDstTex.Get(), 0u, kVolCoarseSentinelWord, "volume slices ignored coarse preserved"));

    // R64(c) resolver-layer S_FALSE fallback. A tiled 256x256 RGBA8 texture is
    // first materialized with only the packed mip tail committed, so the
    // resolver allocates it mip-clamped and marks it uploaded. Committing and
    // filling the finer mips leaves the existing tail eligible for GPU copy.
    // The one-shot seam forces the full-upload fallback.
    {
        const auto upgradeDesc = test_fixtures::Texture2DDesc(
            256ull, 256u, DXGI_FORMAT_R8G8B8A8_UNORM, 9u, 1u,
            D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        ScarlettTextureLayout upgradeLayout{};
        CHECK(ComputeScarlettTextureLayout(upgradeDesc, upgradeLayout) == S_OK);
        CHECK(upgradeLayout.pattern2d != nullptr && upgradeLayout.mipLevels == 9u &&
              upgradeLayout.firstTailMip > 0u && upgradeLayout.firstTailMip < upgradeLayout.mipLevels);
        const size_t upgradeAllocBytes = (upgradeLayout.totalSizeBytes + 65535ull) & ~size_t{65535ull};
        const size_t tailCommitBytes = (upgradeLayout.MinResidentBytes() + 65535ull) & ~size_t{65535ull};
        CHECK(tailCommitBytes > 0u && tailCommitBytes < upgradeAllocBytes);
        test_fixtures::ScopedVirtualAlloc upgradeAlloc;
        CHECK(upgradeAlloc.Allocate(upgradeAllocBytes, MEM_RESERVE, PAGE_NOACCESS));
        CHECK(::VirtualAlloc(upgradeAlloc.Get(), tailCommitBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr);
        constexpr std::array<uint32_t, 9u> kUpgradeMipWords{
            0xC0644000u, 0xC0644001u, 0xC0644002u, 0xC0644003u, 0xC0644004u,
            0xC0644005u, 0xC0644006u, 0xC0644007u, 0xC0644008u};
        constexpr std::array<uint32_t, 9u> kUpgradedMipWords{
            0xC0645000u, 0xC0645001u, 0xC0645002u, 0xC0645003u, 0xC0645004u,
            0xC0645005u, 0xC0645006u, 0xC0645007u, 0xC0645008u};
        const auto fillPackedMip = [&](UINT mip, uint32_t word) -> bool {
            const size_t offset = upgradeLayout.mips[mip].offsetBytes;
            const size_t bytes = upgradeLayout.SubresourceBytes(upgradeLayout.mips[mip]);
            if (bytes == 0u || (bytes % sizeof(uint32_t)) != 0u ||
                offset > upgradeLayout.totalSizeBytes || bytes > upgradeLayout.totalSizeBytes - offset) {
                return false;
            }
            std::fill_n(reinterpret_cast<uint32_t*>(upgradeAlloc.StdBytes() + offset),
                bytes / sizeof(uint32_t), word);
            return true;
        };
        for (UINT mip = upgradeLayout.firstTailMip; mip < upgradeLayout.mipLevels; ++mip) {
            CHECK(fillPackedMip(mip, kUpgradeMipWords[mip]));
        }
        auto upgradeUploader = ScarlettUmaUploader::Create(&device);
        CHECK(upgradeUploader);
        resolver->SetTextureUploader(&ScarlettUmaUploader::UploadTextureCallback, upgradeUploader.get());
        ScarlettSrvBackingResolver::DeferredUmaTextureDesc deferred{};
        deferred.isDeferred = true;
        deferred.titleAddr = upgradeAlloc.Address();
        deferred.backingBytes = static_cast<UINT64>(upgradeLayout.totalSizeBytes);
        deferred.scarlettDesc = upgradeDesc;
        deferred.createFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        deferred.viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        deferred.expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        deferred.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
        deferred.width = 256u;
        deferred.height = 256u;
        deferred.depthOrArray = 1u;
        deferred.mipLevels = 9u;
        deferred.srvMipLevels = 9u;
        ComPtr<ID3D12Resource> clampedTex;
        CHECK(SUCCEEDED(resolver->MaterializeDeferredUmaTextureAndUpload(deferred, clampedTex)) && clampedTex);
        srv_backing::UmaTextureCoherencyEntry beforeUpgrade{};
        CHECK(srv_backing::UmaTextureCoherencyCache::Instance().Lookup(clampedTex.Get(), beforeUpgrade));
        const UINT initialAllocatedMip = beforeUpgrade.allocatedBaseMip;
        CHECK(beforeUpgrade.uploaded && initialAllocatedMip > 0u &&
              initialAllocatedMip < upgradeLayout.mipLevels);
        CHECK(clampedTex->GetDesc().MipLevels == upgradeLayout.mipLevels - initialAllocatedMip);
        CHECK(test_fixtures::VerifyTextureSubresourceU32(
            queue, clampedTex.Get(), 0u, kUpgradeMipWords[initialAllocatedMip],
            "clamped backing first resident mip"));

        CHECK(::VirtualAlloc(upgradeAlloc.Bytes() + tailCommitBytes,
            upgradeAllocBytes - tailCommitBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr);
        for (UINT mip = 0u; mip < initialAllocatedMip; ++mip) {
            CHECK(fillPackedMip(mip, kUpgradedMipWords[mip]));
        }
        auto& upgradeRecency = srv_backing::UmaTextureRecencyTracker::Instance();
        upgradeRecency.UpdateCurrentFrame(upgradeRecency.CurrentFrame() + 8ull);
        srv_backing::ArmNextClampedUpgradeOverlapCopyFalseForTest();
        const auto disarmUpgrade = test_fixtures::MakeScopeExit([]() noexcept {
            srv_backing::DisarmClampedUpgradeOverlapCopyFalseForTest();
        });
        ComPtr<ID3D12Resource> upgradedTex;
        CHECK(SUCCEEDED(resolver->MaterializeDeferredUmaTextureAndUpload(deferred, upgradedTex)) && upgradedTex);
        srv_backing::DisarmClampedUpgradeOverlapCopyFalseForTest();
        CHECK(upgradedTex.Get() != clampedTex.Get());
        CHECK(upgradedTex->GetDesc().MipLevels == upgradeLayout.mipLevels &&
              upgradedTex->GetDesc().Width == 256ull);
        srv_backing::UmaTextureCoherencyEntry afterUpgrade{};
        CHECK(srv_backing::UmaTextureCoherencyCache::Instance().Lookup(upgradedTex.Get(), afterUpgrade) &&
              afterUpgrade.allocatedBaseMip == 0u && afterUpgrade.uploaded);
        CHECK(test_fixtures::VerifyTextureSubresourceU32(
            queue, upgradedTex.Get(), 0u, kUpgradedMipWords[0], "fallback full upload fine mip 0"));
        CHECK(test_fixtures::VerifyTextureSubresourceU32(
            queue, upgradedTex.Get(), 1u, initialAllocatedMip > 1u ? kUpgradedMipWords[1] : kUpgradeMipWords[1],
            "fallback full upload mip 1"));
        CHECK(test_fixtures::VerifyTextureSubresourceU32(
            queue, upgradedTex.Get(), initialAllocatedMip, kUpgradeMipWords[initialAllocatedMip],
            "fallback full upload former overlap mip"));
        CHECK(test_fixtures::VerifyTextureSubresourceU32(
            queue, upgradedTex.Get(), upgradeLayout.mipLevels - 1u,
            kUpgradeMipWords[upgradeLayout.mipLevels - 1u], "fallback full upload coarsest mip"));
        CHECK(test_fixtures::VerifyTextureSubresourceU32(
            queue, clampedTex.Get(), 0u, kUpgradeMipWords[initialAllocatedMip],
            "old clamped backing preserved first mip"));
        CHECK(test_fixtures::VerifyTextureSubresourceU32(
            queue, clampedTex.Get(), upgradeLayout.mipLevels - initialAllocatedMip - 1u,
            kUpgradeMipWords[upgradeLayout.mipLevels - 1u], "old clamped backing preserved coarsest mip"));
        resolver->Clear();
        srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(&device);
    }
    std::puts("PASS: real-GPU mip overlap copy hit global mips [2..4), preserved coarse mip, S_FALSE queued nothing");
    std::puts("PASS: R64 shrink, array-slice, volume, and resolver S_FALSE fallback full upload verified by GPU readback");
    return true;
}

bool RunClampedMipSourceProvenanceGpuOracle(ID3D12Device& device)
{
    using namespace pc_compat;
    const auto desc = test_fixtures::Texture2DDesc(
        256ull, 256u, DXGI_FORMAT_R8G8B8A8_UNORM, 9u, 1u,
        D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    ScarlettTextureLayout layout{};
    CHECK(ComputeScarlettTextureLayout(desc, layout) == S_OK);
    CHECK(layout.pattern2d != nullptr && layout.firstTailMip > 0u && layout.firstTailMip < layout.mipLevels);
    const auto bytes = (layout.totalSizeBytes + 65535ull) & ~size_t{65535ull};
    const auto tailBytes = (layout.MinResidentBytes() + 65535ull) & ~size_t{65535ull};
    CHECK(tailBytes > 0u && tailBytes < bytes);
    test_fixtures::ScopedVirtualAlloc a, b;
    CHECK(a.Allocate(bytes, MEM_RESERVE, PAGE_NOACCESS) && b.Allocate(bytes, MEM_RESERVE, PAGE_NOACCESS));
    CHECK(a.Address() != b.Address());
    CHECK(::VirtualAlloc(a.Get(), tailBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr);
    CHECK(::VirtualAlloc(b.Get(), tailBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr);
    const auto fillMips = [&](test_fixtures::ScopedVirtualAlloc& source, UINT firstMip,
                              UINT endMip, uint32_t prefix) {
        for (UINT mip = firstMip; mip < endMip; ++mip) {
            const auto& placed = layout.mips[mip];
            const size_t mipBytes = layout.SubresourceBytes(placed);
            std::fill_n(reinterpret_cast<uint32_t*>(source.StdBytes() + placed.offsetBytes),
                        mipBytes / sizeof(uint32_t), prefix | mip);
        }
    };
    constexpr uint32_t kIdenticalTail = 0xC0647000u;
    constexpr uint32_t kAStreamed = 0xC0648000u;
    constexpr uint32_t kBStreamed = 0xC0649000u;
    fillMips(a, layout.firstTailMip, layout.mipLevels, kIdenticalTail);
    fillMips(b, layout.firstTailMip, layout.mipLevels, kIdenticalTail);

    auto uploader = ScarlettUmaUploader::Create(&device);
    auto resolver = ScarlettSrvBackingResolver::Create(&device, nullptr);
    CHECK(uploader && resolver);
    resolver->SetTextureUploader(&ScarlettUmaUploader::UploadTextureCallback, uploader.get());
    test_fixtures::CommandQueueFixture queue;
    CHECK(SUCCEEDED(queue.Initialize(&device)));
    ScarlettSrvBackingResolver::DeferredUmaTextureDesc deferred{};
    deferred.isDeferred = true;
    deferred.backingBytes = static_cast<UINT64>(layout.totalSizeBytes);
    deferred.scarlettDesc = desc;
    deferred.createFmt = deferred.viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    deferred.expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    deferred.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
    deferred.width = 256u;
    deferred.height = 256u;
    deferred.depthOrArray = 1u;
    deferred.mipLevels = 9u;
    deferred.srvMipLevels = 9u;
    const auto materialize = [&](UINT64 titleAddr, ComPtr<ID3D12Resource>& resource) {
        deferred.titleAddr = titleAddr;
        return SUCCEEDED(resolver->MaterializeDeferredUmaTextureAndUpload(deferred, resource)) && resource;
    };
    ComPtr<ID3D12Resource> aClamped, bClamped, aFull, bFull, bWhileOnlyAResident;
    CHECK(materialize(a.Address(), aClamped));
    CHECK(materialize(b.Address(), bClamped));
    const UINT clampedMips = aClamped->GetDesc().MipLevels;
    CHECK(clampedMips > 0u && clampedMips < layout.mipLevels && bClamped->GetDesc().MipLevels == clampedMips);
    const UINT initialBaseMip = layout.mipLevels - clampedMips;
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, bClamped.Get(), 0u, kIdenticalTail | initialBaseMip, "B initial resident mip"));

    // Stream A first, including new tail bytes. Resolving B first must not use
    // A's newly resident mips even though the two old tails were identical.
    CHECK(::VirtualAlloc(a.Bytes() + tailBytes, bytes - tailBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr);
    fillMips(a, 0u, layout.mipLevels, kAStreamed);
    auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
    recency.UpdateCurrentFrame(recency.CurrentFrame() + 8ull);
    CHECK(materialize(b.Address(), bWhileOnlyAResident));
    CHECK(bWhileOnlyAResident.Get() == bClamped.Get() && bWhileOnlyAResident->GetDesc().MipLevels == clampedMips);
    CHECK(aClamped.Get() != bClamped.Get());
    CHECK(materialize(a.Address(), aFull));
    CHECK(aFull->GetDesc().MipLevels == layout.mipLevels && aFull.Get() != aClamped.Get());
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, aFull.Get(), 0u, kAStreamed, "A streamed fine mip"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, aFull.Get(), initialBaseMip, kAStreamed | initialBaseMip, "A changed overlap mip"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, aClamped.Get(), 0u, kIdenticalTail | initialBaseMip, "A previous backing survives growth"));

    // B's tail stays byte-identical, so the overlap copy remains eligible.
    CHECK(::VirtualAlloc(b.Bytes() + tailBytes, bytes - tailBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr);
    fillMips(b, 0u, initialBaseMip, kBStreamed);
    recency.UpdateCurrentFrame(recency.CurrentFrame() + 8ull);
    CHECK(materialize(b.Address(), bFull));
    CHECK(bFull->GetDesc().MipLevels == layout.mipLevels && bFull.Get() != bClamped.Get() && bFull.Get() != aFull.Get());
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, bFull.Get(), 0u, kBStreamed, "B streamed fine mip"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(
        queue, bFull.Get(), initialBaseMip, kIdenticalTail | initialBaseMip, "B unchanged overlap mip"));
    resolver->Clear();
    srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(&device);
    std::puts("PASS: clamped UMA textures follow their own title storage and refresh changed overlap mips.");
    return true;
}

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
    size_t first = 0u;
    unsigned expByte = 0u;
    unsigned actByte = 0u;
    const HRESULT hr = test_fixtures::CompareReadbackBufferBytes(&readback, expected, &first, &expByte, &actByte);
    CHECK(SUCCEEDED(hr));
    if (hr == S_FALSE) {
        std::fprintf(stderr, "GPU readback mismatch at byte %zu (expected %02x, got %02x)\n",
            first, expByte, actByte);
        CHECK(false);
    }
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

// Shared E04 producer-seed fixture for downstream alias oracles: initializes the cold
// family, writes the GPU marker via producer, waits on consumer, and completes the GPU write
// without running RunCrossQueueOracle's full readback/sink oracle as an implicit side effect.
bool SeedWritableFamilyForOracle(FamilyFixture& fixture, Queue& producer, Queue& consumer)
{
    UINT64 produced = 0ull;
    CHECK(fixture.physical.AllocatePages() &&
          fixture.InitializeColdFamily() &&
          producer.Initialize(fixture.device, D3D12_COMMAND_LIST_TYPE_DIRECT) &&
          consumer.Initialize(fixture.device, D3D12_COMMAND_LIST_TYPE_COPY) &&
          WriteGpuMarker(fixture, producer, produced) &&
          consumer.WaitOn(producer, produced) &&
          SUCCEEDED(producer.submission->Wait(produced)));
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
            void* const staleLists[]{stale.list.get()};
            ScarlettCommandQueue::ExecuteCommandListsX(titleQueue.get(), 1u, staleLists, 0ull, 0u);
            DrainOrderedAsyncSubmitLaneForGlobalSync();
            CHECK(SUCCEEDED(consumer.native->Signal(progress.Get(), value + 1ull)) && wait(value + 1ull) &&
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
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, staleLists, 0ull, 0u);
    DrainOrderedAsyncSubmitLaneForGlobalSync();
    // Fence the native queue independently. The rejected list would have
    // overwritten the readback with different bytes if it had reached D3D12.
    CHECK(SUCCEEDED(native->Signal(fence.Get(), 2ull)) && wait(2ull) &&
          CheckReadback(*readback.Get(), expected));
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

bool RunOrderedCopyMemoryOracle(FamilyFixture& fixture, Queue& producer)
{
    constexpr UINT64 sourceOffset = 0x260ull;
    constexpr UINT64 destinationOffset = kWindows[kBridge].nativeOrigin + sourceOffset + 4ull;
    constexpr size_t markerBytes = 2u * sizeof(kGpuMarker);
    constexpr size_t copyBytes = sizeof(kGpuMarker);
    std::array<std::byte, markerBytes> original{};
    for (size_t index = 0u; index < original.size(); ++index) {
        original[index] = std::byte{static_cast<uint8_t>(0x10u + index)};
    }
    auto expected = original;
    std::memmove(expected.data() + 4u, expected.data(), copyBytes);

    ComPtr<ID3D12Resource> upload, gpuReadback;
    CHECK(MakeUpload(fixture.device, original, upload) &&
        SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
            BufferDesc(expected.size()), gpuReadback)));
    auto* const destCpu = fixture.physical.Data(kLeft) + destinationOffset;
    std::array<std::byte, copyBytes> before{};
    std::memcpy(before.data(), destCpu, before.size());
    CHECK(std::memcmp(before.data(), expected.data() + 4u, before.size()) != 0);

    Recording record;
    CHECK(record.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    record.Copy(fixture.views[kBridge].Get(), sourceOffset, upload.Get(), 0ull, markerBytes);
    // Two different title VAs project onto overlapping ranges of one GPU
    // buffer. The preceding producer wrote its native bytes this recording.
    ScarlettCommandList::CopyMemoryToMemoryX(record.list.get(),
        fixture.physical.Va(kLeft) + destinationOffset,
        fixture.physical.Va(kBridge) + sourceOffset, copyBytes, 0u);
    const auto* const side = cmdlist_core_detail::FindSideState(record.list.get());
    CHECK(SUCCEEDED(record.list->recordingStatus) && side && !side->placedBufferReadbacks.empty() &&
        side->placedBufferReadbacks.back().destinationOffset == destinationOffset);
    CHECK(std::memcmp(destCpu, before.data(), before.size()) == 0);
    record.Copy(gpuReadback.Get(), 0ull, fixture.Parent(), kWindows[kBridge].nativeOrigin + sourceOffset, expected.size());
    CHECK(record.Close());

    // Submit and publish through the real queue so the CPU mirror remains
    // unchanged until both GPU commands and their readback have completed.
    const auto* const nativeQueue = producer.native.Get();
    CHECK(nativeQueue);
    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, D3D12_COMMAND_LIST_TYPE_DIRECT,
            producer.native, {}}, ScarlettCommandQueue::Release);
    ComPtr<ID3D12Fence> fence;
    const std::unique_ptr<void, decltype(&CloseHandle)> event(
        CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    CHECK(event && SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    void* const lists[]{record.list.get()};
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
    CHECK(SUCCEEDED(ScarlettCommandQueue::Signal(queue.get(), fence.Get(), 1ull)) &&
        SUCCEEDED(fence->SetEventOnCompletion(1ull, event.get())) &&
        WaitForSingleObject(event.get(), 5000u) == WAIT_OBJECT_0 &&
        CheckReadback(*gpuReadback.Get(), expected) &&
        std::memcmp(destCpu, expected.data() + 4u, copyBytes) == 0);
    std::puts("PASS: CopyMemory uses the earlier GPU producer, preserves overlap, and publishes the title range at completion");
    return true;
}

bool RunUnregisteredCopyMemoryOracle(ID3D12Device& device, const char* xmemPath)
{
    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    constexpr SIZE_T copyBytes = 16u * 1024u;
    constexpr UINT64 sourceOffset = kPage - copyBytes / 2u;
    constexpr UINT64 destinationOffset = 0x1650ull;
    constexpr std::array<size_t, 2u> sourcePages{0u, 2u};
    PhysicalFixture physical;
    CHECK(physical.Load(xmemPath) && physical.AllocatePages(3u) &&
        physical.OpenWindow(kLeft, sourcePages) && physical.OpenWindow(kBridge, sourcePages));
    FamilyFixture fixture{device, physical};
    const std::unique_ptr<void, decltype([](void* p) { VirtualFree(p, 0u, MEM_RELEASE); })> privateMemory(
        VirtualAlloc(nullptr, 2u * kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(privateMemory);
    auto* const source = physical.Data(kLeft) + sourceOffset;
    auto* const destination = static_cast<std::byte*>(privateMemory.get()) + destinationOffset;
    std::vector<std::byte> expected(copyBytes, std::byte{0x12});
    std::fill_n(source, copyBytes, std::byte{0x78});
    std::fill_n(destination - 1u, copyBytes + 2u, std::byte{0x49});

    Recording record;
    CHECK(record.Open(fixture, type));
    ScarlettCommandList::CopyMemoryToMemoryX(record.list.get(), reinterpret_cast<UINT64>(destination),
        physical.Va(kLeft) + sourceOffset, copyBytes, 0u);
    CHECK(SUCCEEDED(record.list->recordingStatus) && record.list->recordedJoinedLayouts.size() == 1u &&
        record.list->recordedUnregisteredCopies.size() == 1u && record.list->transferResources.size() == 3u);
    CHECK(std::all_of(destination, destination + copyBytes, [](std::byte b) { return b == std::byte{0x49}; }));

    // Churn between dependency collection and queue admission may
    // concern a different page. A new reverse alias of the copied PFNs
    // changes the ordered ranges and must still reject that snapshot.
    queue_state_detail::ImportedCopyProof proof;
    ScarlettCommandList* imported[]{record.list.get()};
    CHECK(SUCCEEDED(proof.Capture(imported)));
    const auto originalGeneration = proof.mappingGeneration;
    constexpr std::array<size_t, 1> unrelated{1u};
    CHECK(physical.OpenWindow(kRight, unrelated));
    CHECK(SUCCEEDED(proof.Refresh(imported)) && proof.mappingGeneration != originalGeneration);
    CHECK(physical.RemapPage(kRight, 0u, 0u));
    CHECK(proof.Refresh(imported) == HRESULT_FROM_WIN32(ERROR_RETRY));
    CHECK(physical.CloseWindow(kRight));

    // Recorder retains the destination before the source. A GPU consumer in
    // the same list must see the imported private bytes before any retirement.
    ComPtr<ID3D12Resource> readback;
    CHECK(SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
        BufferDesc(copyBytes), readback)));
    record.Copy(readback.Get(), 0ull, record.list->transferResources.front().Get(), destinationOffset, copyBytes);
    CHECK(record.Close());

    Queue native;
    CHECK(native.Initialize(device, type));
    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, type, native.native, {}},
        ScarlettCommandQueue::Release);
    ComPtr<ID3D12Fence> fence;
    const std::unique_ptr<void, decltype(&CloseHandle)> event(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    CHECK(event && SUCCEEDED(device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    void* const lists[]{record.list.get()};
    for (UINT64 point = 1ull; point <= 2ull; ++point) {
        std::fill(expected.begin(), expected.end(), std::byte{static_cast<unsigned char>(0x40u + point)});
        std::memcpy(source, expected.data(), copyBytes);
        ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
        CHECK(SUCCEEDED(ScarlettCommandQueue::Signal(queue.get(), fence.Get(), point)) &&
            SUCCEEDED(fence->SetEventOnCompletion(point, event.get())) &&
            WaitForSingleObject(event.get(), 5000u) == WAIT_OBJECT_0 &&
            CheckReadback(*readback.Get(), expected) && std::memcmp(destination, expected.data(), copyBytes) == 0 &&
            destination[-1] == std::byte{0x49} && destination[copyBytes] == std::byte{0x49});
    }

    // The non-native DWORD producer targets an alias. A separate list in
    // the same submitted array must publish it before the original GPU copy.
    constexpr UINT32 marker = 0x782A45CDu;
    Recording writer;
    CHECK(writer.Open(fixture, type));
    writer.list->poolView = true;
    ScarlettCommandList::WriteFrameMarkerX(writer.list.get(), physical.Va(kBridge) + sourceOffset, marker, 0u, 0u);
    CHECK(writer.list->deferredCompletionWrites.size() == 1u && writer.Close());
    void* const ordered[]{writer.list.get(), record.list.get()};
    std::memcpy(expected.data(), &marker, sizeof(marker));
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 2u, ordered, 0ull, 0u);
    CHECK(SUCCEEDED(ScarlettCommandQueue::Signal(queue.get(), fence.Get(), 3ull)) &&
        SUCCEEDED(fence->SetEventOnCompletion(3ull, event.get())) &&
        WaitForSingleObject(event.get(), 5000u) == WAIT_OBJECT_0 &&
        CheckReadback(*readback.Get(), expected) && std::memcmp(destination, expected.data(), copyBytes) == 0);

    // A registration at a different VA still overlaps via the same PFNs.
    auto registration = fixture.registry->Register(physical.Va(kBridge) + sourceOffset, copyBytes, readback.Get());
    CHECK(registration.Valid());
    UINT64 generation = 0ull;
    std::vector<XMemCompatPhysicalAliasQuery> windows;
    CHECK(ValidateUnregisteredCopyWindows(*record.list, record.list->recordedUnregisteredCopies.front(),
        generation, windows) == DXGI_ERROR_UNSUPPORTED);
    registration.Reset();

    CHECK(physical.RemapPage(kLeft, 0u, 1u));
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
    DrainOrderedAsyncSubmitLaneForGlobalSync();
    CHECK(queue->dependencyFailure.load(std::memory_order_acquire) == HRESULT_FROM_WIN32(ERROR_RETRY) &&
        std::memcmp(destination, expected.data(), copyBytes) == 0);
    std::puts("PASS: unregistered XMem CopyMemory preserves GPU order and CPU bytes across replay, and rejects stale physical storage");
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

    const auto setPredicate = [](ScarlettCommandList* list, ID3D12Resource* buffer, UINT64 byteOffset,
                                 D3D12_PREDICATION_OP operation) {
        const auto* table = *reinterpret_cast<const FARPROC* const*>(list);
        const auto set = std::bit_cast<decltype(&VTableSetPredicationX)>(table[0xF8 / sizeof(FARPROC)]);
        set(list, buffer, byteOffset, operation);
    };
    const struct {
        ID3D12Resource* buffer;
        UINT64 offset;
        D3D12_PREDICATION_OP operation;
        HRESULT error;
    } invalidPredicates[]{
        {predicate.Get(), 1ull, op, E_INVALIDARG},
        {predicate.Get(), sizeof(UINT64), op, E_INVALIDARG},
        {predicate.Get(), 0ull, static_cast<D3D12_PREDICATION_OP>(2u), E_INVALIDARG},
        {predicateUpload.Get(), 0ull, op, DXGI_ERROR_UNSUPPORTED},
        {readback.Get(), 0ull, op, DXGI_ERROR_UNSUPPORTED},
    };
    // Keep each rejected list off the GPU, and confirm the earlier valid
    // predicate survives validation of the bad request.
    for (const auto& invalid : invalidPredicates) {
        Recording rejected;
        CHECK(rejected.Open(fixture, type));
        setPredicate(rejected.list.get(), predicate.Get(), 0ull, op);
        setPredicate(rejected.list.get(), invalid.buffer, invalid.offset, invalid.operation);
        const auto* side = FindSideState(rejected.list.get());
        CHECK(side && side->predicationBuffer == predicate.Get() &&
              side->predicationOffset == 0ull && side->predicationOp == op);
        CHECK(ScarlettCommandList::Close(rejected.list.get()) == invalid.error);
    }
    for (const auto invalidType : {D3D12_COMMAND_LIST_TYPE_COPY, D3D12_COMMAND_LIST_TYPE_BUNDLE}) {
        for (ID3D12Resource* buffer : {static_cast<ID3D12Resource*>(nullptr), predicate.Get()}) {
            Recording rejected;
            CHECK(rejected.Open(fixture, invalidType));
            setPredicate(rejected.list.get(), buffer, 0ull, op);
            CHECK(ScarlettCommandList::Close(rejected.list.get()) == DXGI_ERROR_INVALID_CALL);
        }
    }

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

bool CreateOcclusionPipeline(ID3D12Device& device, ComPtr<ID3D12RootSignature>& root,
    ComPtr<ID3D12PipelineState>& pipeline)
{
    constexpr char shader[] =
        "float4 main(uint id : SV_VertexID) : SV_Position {"
        "  float2 xy = float2((id << 1) & 2, id & 2);"
        "  return float4(xy * float2(2, -2) + float2(-1, 1), 0.5, 1);"
        "}";
    static const HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static const HMODULE runtime = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto compile = compiler ? std::bit_cast<decltype(&D3DCompile)>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    const auto serialize = runtime ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(runtime, "D3D12SerializeRootSignature")) : nullptr;
    CHECK(compile && serialize);
    ComPtr<ID3DBlob> bytecode, serialized;
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    CHECK(SUCCEEDED(compile(shader, sizeof(shader) - 1u, "writable_alias_gpu_query.vs", nullptr, nullptr,
              "main", "vs_5_0", 0u, 0u, bytecode.GetAddressOf(), nullptr)) &&
          SUCCEEDED(serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.GetAddressOf(), nullptr)) &&
          SUCCEEDED(device.CreateRootSignature(0u, serialized->GetBufferPointer(), serialized->GetBufferSize(),
              IID_PPV_ARGS(root.GetAddressOf()))));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root.Get();
    desc.VS = {bytecode->GetBufferPointer(), bytecode->GetBufferSize()};
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthEnable = TRUE;
    desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    desc.SampleDesc = {1u, 0u};
    return SUCCEEDED(device.CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pipeline.GetAddressOf())));
}

bool RunProjectedQueryOracle(FamilyFixture& fixture, Queue& producer, Queue& reader)
{
    using namespace cmdlist_core_detail;
    constexpr UINT64 offset = 0x2D0ull;
    constexpr UINT64 origin = kWindows[kRight].nativeOrigin;
    constexpr UINT64 endOfWindow = kWindows[kRight].width;
    constexpr auto type = D3D12_QUERY_TYPE_BINARY_OCCLUSION;
    constexpr UINT64 zero = 0ull, visible = 1ull, before = 0x6F552CC2922F7C13ull, after = 0x21AA871990E3D2B5ull;
    CHECK(std::memcmp(fixture.expected.data() + offset, &zero, sizeof(zero)) != 0 &&
          std::memcmp(fixture.expected.data() + origin + offset, &zero, sizeof(zero)) != 0);
    std::array<std::byte, sizeof(UINT64)> cpuNeighbor{};
    std::memcpy(cpuNeighbor.data(), fixture.physical.Data(kRight) + offset + sizeof(UINT64), cpuNeighbor.size());

    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> upload, predicateResult, familyResult, depth;
    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12Heap> aliasHeap;
    ComPtr<ID3D12Resource> aliasTarget;
    ComPtr<ID3D12Fence> published;
    const D3D12_QUERY_HEAP_DESC heapDesc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 2u, 0u};
    const D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u};
    constexpr UINT depthSize = 4u;
    const auto props = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto depthDesc = test_fixtures::Texture2DDesc(depthSize, depthSize, DXGI_FORMAT_D32_FLOAT, 1u, 1u,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    const auto aliasDesc = test_fixtures::Texture2DDesc(4u, 4u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, 1u,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const auto aliasAllocation = fixture.device.GetResourceAllocationInfo(0u, 1u, &aliasDesc);
    const D3D12_HEAP_DESC aliasHeapDesc{
        aliasAllocation.SizeInBytes, props, aliasAllocation.Alignment, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES};
    constexpr std::array input{before, after};
    constexpr std::array expectedMarkers{before, after, before, before, before, after};
    CHECK(SUCCEEDED(fixture.device.CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&heap))) &&
          CreateOcclusionPipeline(fixture.device, root, pipeline) &&
          SUCCEEDED(fixture.device.CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap))) &&
          SUCCEEDED(fixture.device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &depthDesc,
              D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&depth))) &&
          SUCCEEDED(fixture.device.CreateHeap(&aliasHeapDesc, IID_PPV_ARGS(&aliasHeap))) &&
          SUCCEEDED(fixture.device.CreatePlacedResource(aliasHeap.Get(), 0ull, &aliasDesc,
              D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&aliasTarget))) &&
          ScarlettResource::MarkNativeAliasedPoolResource(aliasTarget.Get()) &&
          MakeUpload(fixture.device, std::as_bytes(std::span(input)), upload) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(sizeof(expectedMarkers)), predicateResult)) &&
          SUCCEEDED(CreateBuffer(fixture.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(kFamilyBytes), familyResult)) &&
          SUCCEEDED(fixture.device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&published))));
    MarkScarlettClearResource(aliasTarget.Get());

    // This heap was created on the native device, so it lacks the count/type
    // records CreateQueryHeapSafe writes on title heaps; command-list query
    // validation only applies to recorded heaps. Record the same metadata
    // here (GUIDs kept in sync with CreateQueryHeapSafe and
    // TryGetRecordedQueryHeapCount/TryGetRecordedQueryHeapType).
    constexpr GUID kQueryHeapCountGuid{
        0x7b3f9a21, 0x4d8e, 0x4c6a, {0xa5, 0x38, 0x91, 0xe2, 0x66, 0x0d, 0xf7, 0x58}};
    constexpr GUID kQueryHeapTypeGuid{
        0x7b3f9a22, 0x4d8e, 0x4c6a, {0xa5, 0x38, 0x91, 0xe2, 0x66, 0x0d, 0xf7, 0x59}};
    const UINT recordedHeapCount = heapDesc.Count;
    const UINT recordedHeapType = static_cast<UINT>(heapDesc.Type);
    CHECK(SUCCEEDED(heap->SetPrivateData(kQueryHeapCountGuid, sizeof(recordedHeapCount), &recordedHeapCount)) &&
          SUCCEEDED(heap->SetPrivateData(kQueryHeapTypeGuid, sizeof(recordedHeapType), &recordedHeapType)));

    // Each invalid call gets a fresh recording. Rejected recordings never reach the GPU.
    const auto expectRejected = [&](auto&& recordCommand, HRESULT expected = E_INVALIDARG) {
        Recording rejected;
        return rejected.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT) &&
               (recordCommand(rejected.list.get()), ScarlettCommandList::Close(rejected.list.get()) == expected);
    };
    constexpr auto timestamp = D3D12_QUERY_TYPE_TIMESTAMP;
    CHECK(expectRejected([&](ScarlettCommandList* cmd) {
        VTableBeginQueryX(cmd, nullptr, type, 0u);
    }));
    CHECK(expectRejected([&](ScarlettCommandList* cmd) {
        VTableBeginQueryX(cmd, heap.Get(), timestamp, 0u);
    }));
    CHECK(expectRejected([&](ScarlettCommandList* cmd) {
        VTableEndQueryX(cmd, nullptr, type, 0u);
    }));
    CHECK(expectRejected([&](ScarlettCommandList* cmd) {
        VTableResolveQueryDataX(cmd, nullptr, type, 0u, 1u, familyResult.Get(), 0ull);
    }));
    CHECK(expectRejected([&](ScarlettCommandList* cmd) {
        VTableResolveQueryDataX(cmd, heap.Get(), type, 0u, 1u, familyResult.Get(), 1ull);
    }));
    CHECK(expectRejected([&](ScarlettCommandList* cmd) {
        VTableResolveQueryDataX(cmd, heap.Get(), type, 0u, 1u, familyResult.Get(), kFamilyBytes);
    }));
    CHECK(expectRejected([&](ScarlettCommandList* cmd) {
        VTableResolveQueryDataX(cmd, heap.Get(), type, 0u, 1u, upload.Get(), 0ull);
    }, E_FAIL));
    CHECK(expectRejected([&](ScarlettCommandList* cmd) {
        VTableBeginQueryX(cmd, heap.Get(), type, 2u);
    }));
    CHECK(expectRejected([&](ScarlettCommandList* cmd) {
        VTableBeginQueryX(cmd, heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0u);
    }));
    CHECK(expectRejected([&](ScarlettCommandList* cmd) {
        VTableBeginQueryX(cmd, heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 99u);
    }));
    CHECK(expectRejected([&](ScarlettCommandList* cmd) {
        VTableResolveQueryDataX(cmd, heap.Get(), type, 2u, 1u, familyResult.Get(), 0ull);
    }));

    Recording record;
    CHECK(record.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    auto* const list = record.list.get();
    auto* const projected = fixture.views[kRight].Get();
    // No draws are visible to this query, so its binary occlusion result is zero.
    VTableBeginQueryX(list, heap.Get(), type, 0u);
    VTableEndQueryX(list, heap.Get(), type, 0u);
    // A full-screen triangle with an ALWAYS depth test gives the other query a value of one.
    const auto dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    fixture.device.CreateDepthStencilView(depth.Get(), nullptr, dsv);
    constexpr D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<FLOAT>(depthSize), static_cast<FLOAT>(depthSize), 0.0f, 1.0f};
    constexpr D3D12_RECT scissor{0, 0, depthSize, depthSize};
    list->desktop->SetGraphicsRootSignature(root.Get());
    list->desktop->SetPipelineState(pipeline.Get());
    list->desktop->OMSetRenderTargets(0u, nullptr, FALSE, &dsv);
    list->desktop->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0u, 0u, nullptr);
    list->desktop->RSSetViewports(1u, &viewport);
    list->desktop->RSSetScissorRects(1u, &scissor);
    list->desktop->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    VTableBeginQueryX(list, heap.Get(), type, 1u);
    list->desktop->DrawInstanced(3u, 1u, 0u, 0u);
    VTableEndQueryX(list, heap.Get(), type, 1u);

    VTableResolveQueryDataX(list, heap.Get(), type, 0u, 1u, projected, offset);
    // This qword is inside the native capacity but outside the title view.
    VTableResolveQueryDataX(list, heap.Get(), type, 0u, 1u, projected, endOfWindow);
    for (size_t i = 0; i < expectedMarkers.size(); ++i) {
        list->desktop->CopyBufferRegion(predicateResult.Get(), i * sizeof(UINT64), upload.Get(), 0ull, sizeof(UINT64));
    }
    VTableSetPredicationX(list, projected, offset, D3D12_PREDICATION_OP_EQUAL_ZERO);
    list->desktop->CopyBufferRegion(predicateResult.Get(), 0ull, upload.Get(), sizeof(UINT64), sizeof(UINT64));
    VTableSetPredicationX(list, projected, offset, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    list->desktop->CopyBufferRegion(predicateResult.Get(), sizeof(UINT64), upload.Get(), sizeof(UINT64), sizeof(UINT64));
    VTableSetPredicationX(list, projected, offset, D3D12_PREDICATION_OP_EQUAL_ZERO);
    // Resolving into the predicate's own slot must leave the existing latch at zero.
    VTableResolveQueryDataX(list, heap.Get(), type, 1u, 1u, projected, offset);
    list->desktop->CopyBufferRegion(predicateResult.Get(), 2u * sizeof(UINT64), upload.Get(), sizeof(UINT64), sizeof(UINT64));

    // Aliased RT activation discards metadata while the current latch still holds zero.
    D3D12_TEXTURE_BARRIER activation{};
    activation.SyncBefore = D3D12_BARRIER_SYNC_NONE;
    activation.SyncAfter = D3D12_BARRIER_SYNC_RENDER_TARGET;
    activation.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
    activation.AccessAfter = D3D12_BARRIER_ACCESS_RENDER_TARGET;
    activation.LayoutBefore = D3D12_BARRIER_LAYOUT_UNDEFINED;
    activation.LayoutAfter = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
    activation.pResource = aliasTarget.Get();
    activation.Subresources.IndexOrFirstMipLevel = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    activation.Flags = D3D12_TEXTURE_BARRIER_FLAG_DISCARD;
    const ScarlettCommandList::ScarlettBarrierGroup group{D3D12_BARRIER_TYPE_TEXTURE, 1u, &activation};
    ScarlettCommandList::BarrierX(list, 1u, &group);
    FlushPendingBarriersIfAny(list);
    list->desktop->CopyBufferRegion(predicateResult.Get(), 3u * sizeof(UINT64), upload.Get(), sizeof(UINT64), sizeof(UINT64));

    // Establish the same mismatch independently for the explicit COMMON-bracketed discard.
    VTableResolveQueryDataX(list, heap.Get(), type, 0u, 1u, projected, offset);
    VTableSetPredicationX(list, projected, offset, D3D12_PREDICATION_OP_EQUAL_ZERO);
    VTableResolveQueryDataX(list, heap.Get(), type, 1u, 1u, projected, offset);
    VTableDiscardResourceX(list, aliasTarget.Get(), nullptr);
    list->desktop->CopyBufferRegion(predicateResult.Get(), 4u * sizeof(UINT64), upload.Get(), sizeof(UINT64), sizeof(UINT64));

    VTableSetPredicationX(list, projected, offset, D3D12_PREDICATION_OP_EQUAL_ZERO);
    list->desktop->CopyBufferRegion(predicateResult.Get(), 5u * sizeof(UINT64), upload.Get(), sizeof(UINT64), sizeof(UINT64));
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
    CHECK(CheckReadback(*predicateResult.Get(), std::as_bytes(std::span(expectedMarkers))) &&
          std::memcmp(fixture.physical.Data(kRight) + offset, &visible, sizeof(visible)) == 0 &&
          std::memcmp(fixture.physical.Data(kRight) + offset + sizeof(UINT64), cpuNeighbor.data(), cpuNeighbor.size()) == 0);

    Recording verify;
    CHECK(verify.Open(fixture, D3D12_COMMAND_LIST_TYPE_COPY));
    verify.Copy(familyResult.Get(), 0ull, fixture.Parent(), 0ull, kFamilyBytes);
    UINT64 fence = 0ull;
    const std::array layouts{GetWritableBufferBackingLayout(*fixture.Parent())};
    std::memcpy(fixture.expected.data() + origin + offset, &visible, sizeof(visible));
    CHECK(verify.Close() && SUCCEEDED(verify.Submit(reader, layouts, fence)) && fence &&
          SUCCEEDED(reader.submission->Wait(fence)) && CheckReadback(*familyResult.Get(), fixture.expected));
    std::puts("PASS: projected query readback and aliased texture Discard preserve the latched predicate and adjacent bytes");
    return true;
}

bool RunBusyAdmissionOracle(FamilyFixture& fixture, Queue& consumer)
{
    if (!fixture.physical.Data(kSink)) {
        CHECK(fixture.physical.OpenWindow(kSink));
    }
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
    CHECK(keptOrder && couldRetire && publicationWaited && SUCCEEDED(observedStatus));
    CHECK(mappingOk && pause.waitResult == WAIT_OBJECT_0 && SUCCEEDED(firstStatus) && firstFence && executed &&
          publicationFence->GetCompletedValue() == 1ull && SUCCEEDED(publicationStatus->load()) &&
          completionRuns->load(std::memory_order_relaxed) == 1u &&
          SUCCEEDED(followingStatus) && SUCCEEDED(followingFence->SetEventOnCompletion(1ull, gpuDone.get())) &&
          WaitForSingleObject(gpuDone.get(), 5000u) == WAIT_OBJECT_0 &&
          CheckReadback(*readback.Get(), std::span(fixture.expected).subspan(offset, bytes)));
    std::puts("PASS: busy XMem admission preserves the GPU copy, native signal order and one CPU publication");
    return true;
}

// Exercise admission itself without a writable-buffer registration. The
// lifetime tags observe exact destruction without querying driver refcounts.
bool CheckDirectTextureAdmission(ID3D12Device& device)
{
    auto bridge = std::make_shared<ScarlettDescriptorBridge>(&device, ScarlettResourceAddressRegistry::Create());
    std::unique_ptr<ScarlettDescriptorBridge::Heap> heap;
    constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{type, 256u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    CHECK(SUCCEEDED(bridge->CreateHeap(heapDesc, {}, heap)) && heap->DirectVisibleCount() > 64u &&
          heap->DirectVisibleCount() < heapDesc.NumDescriptors);
    const auto handle = [&](UINT slot) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{heap->CpuStart() + SIZE_T(slot) * device.GetDescriptorHandleIncrementSize(type)};
    };
    using Token = pool_core::ResourcePoolLeaseToken;
    const auto publish = [&](UINT slot, bool write, ComPtr<Token>& lifetime) {
        constexpr GUID key{0xeef38087, 0x7087, 0x4022, {0x89, 0xcb, 0x90, 0xfb, 0x22, 0x26, 0x49, 0xa2}};
        const auto props = Heap(D3D12_HEAP_TYPE_DEFAULT);
        const auto desc = test_fixtures::Texture2DDesc(1u, 1u, DXGI_FORMAT_R32_UINT,
            1u, 1u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ComPtr<ID3D12Resource> texture;
        lifetime.Attach(new Token());
        CHECK(SUCCEEDED(device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(texture.GetAddressOf()))) &&
            SUCCEEDED(texture->SetPrivateDataInterface(key, lifetime.Get())));
        if (write) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.Format = desc.Format;
            view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            CHECK(SUCCEEDED(bridge->CreateUnorderedAccessView(texture.Get(), nullptr, &view, handle(slot))));
        } else {
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = desc.Format;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture2D.MipLevels = 1u;
            CHECK(SUCCEEDED(bridge->CreateShaderResourceView(texture.Get(), &view, handle(slot))));
        }
        return true;
    };
    const queue_state_detail::DirectDescriptorHeapBinding bindings[]{{bridge.get(), heap->NativeVisibleHeap()}};
    queue_state_detail::DirectHeapAdmission admission(bindings);
    const auto callbacks = admission.Callbacks();
    using Pins = std::vector<ComPtr<IUnknown>>;
    const auto capture = [&](Pins& pins) {
        std::vector<PhysicalLayoutLease> layouts;
        const HRESULT hr = callbacks.capture(callbacks.context, pins, layouts);
        callbacks.release(callbacks.context);
        return SUCCEEDED(hr) && layouts.empty();
    };
    ComPtr<Token> oldSrv, uav, newSrv, stagedOnly;
    Pins first, replay, changed, cleared;
    CHECK(publish(63u, false, oldSrv) && publish(64u, true, uav));
    CHECK(capture(first) && first.size() == 1u);
    CHECK(publish(heap->DirectVisibleCount(), false, stagedOnly) &&
          capture(replay) && replay.size() == 1u && replay[0].Get() == first[0].Get());
    CHECK(publish(63u, false, newSrv) && capture(changed) && changed.size() == 1u &&
          changed[0].Get() != first[0].Get());
    {
        // The same format and mip on a different resource still invalidate
        // recorded UAV transitions. Ordinary direct reads stay late-bound.
        std::vector<ScarlettDescriptorBridge::DirectTextureUav> views;
        UINT64 epoch = 0;
        CHECK(SUCCEEDED(bridge->SnapshotDirectTextureUavs(heap->NativeVisibleHeap(), views, epoch)) &&
              epoch && views.size() == 1u);
        const queue_state_detail::DirectDescriptorHeapBinding stores[]{{bridge.get(), heap->NativeVisibleHeap(), epoch}};
        queue_state_detail::DirectHeapAdmission storeAdmission(stores);
        const auto guards = storeAdmission.Callbacks();
        const auto admitStore = [&]() {
            Pins pins;
            std::vector<PhysicalLayoutLease> layouts;
            const HRESULT hr = guards.capture(guards.context, pins, layouts);
            guards.release(guards.context);
            return hr;
        };
        CHECK(admitStore() == S_OK);
        ComPtr<Token> replacement;
        Pins live;
        CHECK(publish(64u, true, replacement) && admitStore() == DXGI_ERROR_INVALID_CALL &&
              capture(live) && live.size() == 1u && live[0].Get() != changed[0].Get());
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC nullView{};
    nullView.Format = DXGI_FORMAT_R32_UINT;
    nullView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nullView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nullView.Texture2D.MipLevels = 1u;
    CHECK(SUCCEEDED(bridge->CreateShaderResourceView(nullptr, &nullView, handle(63u))) &&
          SUCCEEDED(bridge->CreateShaderResourceView(nullptr, &nullView, handle(64u))) &&
          capture(cleared) && cleared.empty());
    heap.reset();
    bridge.reset();
    first.clear();
    CHECK(stagedOnly->IsIdle() && !oldSrv->IsIdle() && !newSrv->IsIdle() && !uav->IsIdle());
    // A later submission can retire first on a different queue.
    changed.clear();
    CHECK(!oldSrv->IsIdle() && newSrv->IsIdle() && !uav->IsIdle());
    replay.clear();
    CHECK(oldSrv->IsIdle() && uav->IsIdle());
    return true;
}

bool RunDirectHeapQueueOracle(FamilyFixture& fixture, const char* compilerPath, bool standalone = false)
{
    static constexpr char shader[] =
        "cbuffer Params : register(b0) { uint offset; };\n"
        "RWByteAddressBuffer result : register(u0);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "    ByteAddressBuffer input = ResourceDescriptorHeap[0];\n"
        "    Texture2D<uint> tex = ResourceDescriptorHeap[1u + (offset & 1u)];\n"
        "    result.Store(0, input.Load(offset) ^ tex.Load(int3(0,0,0)) ^ 0x7642bc1au);\n"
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
    CHECK(SUCCEEDED(bridge->CreateHeap(heapDesc, {}, translated)) && translated->DirectVisibleCount() >= 2u);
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
    {
        // Like the buffer, the texture is published after Close. Drop the
        // caller's reference before submission and verify its word on GPU.
        const auto props = Heap(D3D12_HEAP_TYPE_DEFAULT);
        const auto desc = test_fixtures::Texture2DDesc(1u, 1u, DXGI_FORMAT_R32_UINT);
        ComPtr<ID3D12Resource> texture;
        test_fixtures::CommandQueueFixture upload;
        CHECK(SUCCEEDED(fixture.device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(texture.GetAddressOf()))) &&
            SUCCEEDED(upload.Initialize(&fixture.device)) &&
            test_fixtures::SeedTextureSubresourceU32(upload, texture.Get(), 0u, 0x7642bc1au));
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = desc.Format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1u;
        CHECK(SUCCEEDED(bridge->CreateShaderResourceView(texture.Get(), &view,
            {slot.ptr + fixture.device.GetDescriptorHandleIncrementSize(heapDesc.Type)})));
    }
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
    void* const staleLists[]{stale.list.get()};
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, staleLists, 0ull, 0u);
    DrainOrderedAsyncSubmitLaneForGlobalSync();
    CHECK(SUCCEEDED(native->Signal(fence.Get(), 2ull)) && wait(2ull) && CheckReadback(*readback.Get(), expected));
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
    TestTrackerRetireTag::Attach(buffer.Get());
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
    return SUCCEEDED(test_fixtures::CreateNativeD3D12Device(out)) && out;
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
        auto& waitReg = pc_compat::uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
        initialGate = initialUploadGate.fence.Get();
        const auto gateFn = +[](ID3D12CommandQueue* queue) noexcept -> HRESULT {
            return initialGate ? queue->Wait(initialGate, 1ull) : S_OK;
        };
        CHECK(waitReg.RegisterAuxiliaryQueueWait(gateFn));
        oldBacking = ScarlettResource::Unwrap(source.Get());
        waitReg.UnregisterAuxiliaryQueueWait(gateFn);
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
    reservation.Release();
    submit.join();
    CHECK(SUCCEEDED(liveHr) && liveExecuted && liveFence && SUCCEEDED(queue.submission->Wait(liveFence)));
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

bool RunPhysicalBudgetCpuOracle() noexcept {
    // 1. Verify unified P1-M5 physical budget 4-class policy.
    static_assert(!pc_compat::ShouldReleaseEmptySubHeap(1u));
    static_assert(pc_compat::ShouldReleaseEmptySubHeap(2u));

    auto budget = std::make_shared<PhysicalMemoryAccount>();
    PhysicalMemoryAccount::AdapterMemoryConfig cfg{};
    cfg.isUma = false;
    cfg.dedicatedVideoMemoryBytes = 8188ull * 1024ull * 1024ull;
    cfg.sharedSystemMemoryBytes = 8192ull * 1024ull * 1024ull;
    budget->Initialize(cfg);

    // 2. Verify the real pool classification.
    using pc_compat::PhysicalMemoryPool;

    // 3. Verify staging symmetric alloc/free accounting.
    budget->RecordStagingAlloc(130ull * 1024ull * 1024ull);
    budget->RecordStagingFree(130ull * 1024ull * 1024ull);

    // 3a. Verify LiveSubBreakdown symmetric alloc/free accounting + RootPool 4-bucket histogram.
    budget->RecordInternalL1SubAlloc(PhysicalMemoryAccount::InternalL1Sub::ShadowHeap, 16ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubAlloc(PhysicalMemoryAccount::InternalL1Sub::AliasMgr, 8ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubAlloc(PhysicalMemoryAccount::InternalL1Sub::RootPool, 512ull * 1024ull);
    budget->RecordInternalL1SubAlloc(PhysicalMemoryAccount::InternalL1Sub::RootPool, 2ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubAlloc(PhysicalMemoryAccount::InternalL1Sub::RootPool, 12ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubAlloc(PhysicalMemoryAccount::InternalL1Sub::RootPool, 24ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubAlloc(PhysicalMemoryAccount::InternalL1Sub::DetileUav, 4ull * 1024ull * 1024ull);
    budget->RecordStagingSubAlloc(PhysicalMemoryAccount::StagingSub::SlabPool, 24ull * 1024ull * 1024ull);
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
    budget->RecordInternalL1SubFree(PhysicalMemoryAccount::InternalL1Sub::ShadowHeap, 16ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubFree(PhysicalMemoryAccount::InternalL1Sub::AliasMgr, 8ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubFree(PhysicalMemoryAccount::InternalL1Sub::RootPool, 512ull * 1024ull);
    budget->RecordInternalL1SubFree(PhysicalMemoryAccount::InternalL1Sub::RootPool, 2ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubFree(PhysicalMemoryAccount::InternalL1Sub::RootPool, 12ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubFree(PhysicalMemoryAccount::InternalL1Sub::RootPool, 24ull * 1024ull * 1024ull);
    budget->RecordInternalL1SubFree(PhysicalMemoryAccount::InternalL1Sub::DetileUav, 4ull * 1024ull * 1024ull);
    budget->RecordStagingSubFree(PhysicalMemoryAccount::StagingSub::SlabPool, 24ull * 1024ull * 1024ull);
    const auto subZero = budget->SnapshotLiveSubBreakdown();
    if (subZero.intL1ShadowHeapBytes != 0ull || subZero.intL1AliasMgrBytes != 0ull ||
        subZero.intL1RootPoolBytes != 0ull || subZero.rootPoolSmallBytes != 0ull ||
        subZero.rootPoolMedBytes != 0ull || subZero.rootPoolLargeBytes != 0ull ||
        subZero.rootPoolXLargeBytes != 0ull || subZero.rootPoolLiveCount != 0ull ||
        subZero.intL1DetileUavBytes != 0ull || subZero.stgSlabPoolBytes != 0ull) {
        std::fputs("FAIL: LiveSubBreakdown free tracking did not return to zero\n", stderr);
        return false;
    }

    // 3b. H03: Verify canonical Geometry@Card piece accounting without double-charging InternalL1.
    {
        const auto preGeo = budget->SnapshotStats();
        const UINT64 geoBytes = 384ull * 1024ull * 1024ull;
        budget->RecordSubHeapPieceAlloc(
            pc_compat::PhysicalMemoryPool::Geometry, pc_compat::PhysicalMemoryPlace::Card, geoBytes);
        const auto midGeo = budget->SnapshotStats();
        if (budget->LiveGeometryCardBytes() != geoBytes ||
            midGeo.liveGeometryCardBytes != geoBytes ||
            midGeo.liveInternalL1Bytes != preGeo.liveInternalL1Bytes) {
            std::fputs("FAIL: Geometry@Card piece accounting mismatch\n", stderr);
            return false;
        }
        budget->RecordSubHeapPieceFree(
            pc_compat::PhysicalMemoryPool::Geometry, pc_compat::PhysicalMemoryPlace::Card, geoBytes);
        const auto postGeo = budget->SnapshotStats();
        if (budget->LiveGeometryCardBytes() != 0ull ||
            postGeo.liveGeometryCardBytes != 0ull ||
            postGeo.liveInternalL1Bytes != preGeo.liveInternalL1Bytes) {
            std::fputs("FAIL: Geometry@Card piece free did not restore baseline\n", stderr);
            return false;
        }
    }

    std::puts("PASS: P1-M5 unified physical account, H03 Geometry@Card, and LiveSubBreakdown verified");
    return true;
}

bool RunHwRtMeshletDecodeCpuOracle() noexcept {
    // T11: Verify production DecodeMeshletIndexBuffer winding swap when (vertexStride & 0x8000) != 0
    // and exact tail bound against a PAGE_NOACCESS guard page.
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
    const bool normOk = guardOk && pc_compat::hwrt::DecodeMeshletIndexBuffer(
        ibVa, 6u, 100u, 12ull, normIdx, 6u, normCnt);
    const bool swapOk = guardOk && pc_compat::hwrt::DecodeMeshletIndexBuffer(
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
    std::puts("PASS: HWRT-1 production DecodeMeshletIndexBuffer winding & guard-page bounds verified");
    return true;
}

bool RunSparseGeometryGpuOracle(ID3D12Device& device) noexcept {
    // T02: Deterministic monotonic clock verifying the four retirement gates
    // (copy fence, consumer fence, descriptor purge ack, uploadUse) and the
    // 2000 ms idle-chunk unmap policy without IsTestProcess shortcuts.
    test_fixtures::ScopedTestClockOverride<&pc_compat::srv_backing::SetUmaBufferSlabPoolClock> clockGuard{100000ull};

    // 1. Verify UmaSparseGeometryPool sparse & disjoint non-promotion, overlap-only 64 KiB promotion
    //    with congruence-preserving 12 B stride alignment, and range invalidation non-dynamic reset.
    {
        constexpr SIZE_T kTestRegionBytes = 256u * 1024u;
        auto* const rawMem = static_cast<std::byte*>(
            VirtualAlloc(nullptr, kTestRegionBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!rawMem) {
            std::fputs("FAIL: VirtualAlloc for UmaSparseGeometryPool test failed\n", stderr);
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
        auto resolver = ScarlettSrvBackingResolver::Create(&device, registry);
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
                outSrv, nullptr, nullptr);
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

        // (4) InvalidateUmaBufferSlabPoolRanges resets stale metadata ONLY (never retires live
        //     GPU offsets) so rewritten memory after a remap stays in static tier instead of
        //     misclassifying as dynamic.
        if (slabOk) {
            const auto preInv = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
            std::byte* const overlapPtr = reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(overlapPage));
            for (SIZE_T i = 0u; i < 65536u; ++i) {
                overlapPtr[i] = static_cast<std::byte>((i * 73u + 99u) & 0xFFu);
            }
            const std::pair<UINT64, UINT64> invRange{overlapPage, overlapPage + 65536ull};
            pc_compat::srv_backing::InvalidateUmaBufferSlabPoolRanges(&invRange, 1u);
            const auto afterInvOnly = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
            if (afterInvOnly.sparseRestingPieces != preInv.sparseRestingPieces ||
                afterInvOnly.sparseXmemReclaimed != preInv.sparseXmemReclaimed) {
                std::fprintf(stderr,
                    "FAIL: G3 metadata-only InvalidateUmaBufferSlabPoolRanges retired live GPU pieces (rest=%llu->%llu recl=%llu->%llu)\n",
                    static_cast<unsigned long long>(preInv.sparseRestingPieces),
                    static_cast<unsigned long long>(afterInvOnly.sparseRestingPieces),
                    static_cast<unsigned long long>(preInv.sparseXmemReclaimed),
                    static_cast<unsigned long long>(afterInvOnly.sparseXmemReclaimed));
                slabOk = false;
            }
            ScarlettDescriptorBridge::NativeSrv freshSrv{};
            if (slabOk &&
                (FAILED(decodeSlice(overlapPage + 49152ull, 1024u, 0u,
                                    DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, freshSrv)) ||
                 !freshSrv.resource)) {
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

        // (5) P0-M3 Sparse Geometry Buffer + R36 CRIT-4 G1-G4 Safety & T02 Idle-Unmap Policy:
        //     - Packs static slices into 1 Reserved arena with zero eviction callbacks & zero spills.
        //     - Real-GPU Direct-queue readback after UmaAuxiliaryQueueWaitRegistry::QueueGpuWaitLatest
        //       returns bit-for-bit exact DWORDs copied asynchronously through the 32 MiB upload ring.
        //     - InvalidateUmaBufferSlabPoolRanges is strictly metadata-only (zero GPU offset retire).
        //     - RetireUnmappedUmaBufferSlabRanges enforces ALL 4 gates independently:
        //       copy fence, consumer-fence snapshot, descriptor VA purge ack, and the
        //       staged-copy uploadUse, then normal Present unmaps idle chunks only
        //       after the 2000 ms idle cooldown.
        if (slabOk) {
            // Each piece crosses more than the former 17-page removal bound.
            constexpr SIZE_T kGeoBufPages = 20u;
            constexpr SIZE_T kGeoBufBytes = kGeoBufPages * 65536u;
            auto* const geoMem = static_cast<std::byte*>(
                VirtualAlloc(nullptr, kGeoBufBytes * 6u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (!geoMem) {
                std::fputs("FAIL: VirtualAlloc for P0-M3 sparse geometry test failed\n", stderr);
                slabOk = false;
            } else {
                resolver->Clear();
                auto* const words = reinterpret_cast<uint32_t*>(geoMem);
                for (size_t w = 0u; w < (kGeoBufBytes * 6u) / sizeof(uint32_t); ++w) {
                    words[w] = static_cast<uint32_t>(0x5A000000u ^ (w * 2654435761u));
                }
                const UINT64 geoVa0 = static_cast<UINT64>(reinterpret_cast<std::uintptr_t>(geoMem));
                std::atomic<uint32_t> staticEvictCalls{0u};
                resolver->SetTextureEvictionCallback(
                    [](void* raw, ID3D12Resource*) {
                        if (raw) static_cast<std::atomic<uint32_t>*>(raw)->fetch_add(1u, std::memory_order_relaxed);
                    },
                    &staticEvictCalls);

                const size_t baselineRefs = pc_compat::srv_backing::CountSparsePiecePageReferencesForTest();
                const auto beforeRegistrationFailure = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                using SparseRegistrationFailure = pc_compat::srv_backing::SparsePieceRegistrationFailureForTest;
                UINT64 failureVa = geoVa0 + kGeoBufBytes * 4ull;
                for (auto failure : {SparseRegistrationFailure::RetirementStorage,
                                     SparseRegistrationFailure::MiddlePageIndex}) {
                    static_cast<void>(pc_compat::srv_backing::SetSparsePieceRegistrationFailureForTest(failure));
                    ScarlettDescriptorBridge::NativeSrv fallback{};
                    static_cast<void>(decodeSlice(failureVa, static_cast<UINT>(kGeoBufBytes / 4u), 0u,
                                                  DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, fallback));
                    failureVa += kGeoBufBytes;
                    const auto pendingFailure = pc_compat::srv_backing::SetSparsePieceRegistrationFailureForTest(
                        SparseRegistrationFailure::None);
                    const auto afterFailure = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                    if (pendingFailure != SparseRegistrationFailure::None ||
                        beforeRegistrationFailure.sparseUsedBytes != afterFailure.sparseUsedBytes ||
                        beforeRegistrationFailure.sparseLivePieces != afterFailure.sparseLivePieces ||
                        beforeRegistrationFailure.sparseRestingPieces != afterFailure.sparseRestingPieces ||
                        pc_compat::srv_backing::CountSparsePiecePageReferencesForTest() != baselineRefs) {
                        std::fprintf(stderr, "FAIL: RES-02/05 piece registration rollback at failure %u\n",
                                     static_cast<unsigned>(failure));
                        slabOk = false;
                    }
                }

                ScarlettDescriptorBridge::NativeSrv srv0{};
                ScarlettDescriptorBridge::NativeSrv srv1{};
                if (FAILED(decodeSlice(geoVa0, static_cast<UINT>(kGeoBufBytes / 4u), 0u,
                                       DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, srv0)) ||
                    !srv0.resource ||
                    FAILED(decodeSlice(geoVa0 + kGeoBufBytes, static_cast<UINT>(kGeoBufBytes / 4u), 0u,
                                       DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, srv1)) ||
                    !srv1.resource ||
                    srv0.resource.Get() != srv1.resource.Get()) {
                    std::fputs("FAIL: P0-M3 static geometry slices did not pack into same 256 MiB sparse arena\n", stderr);
                    slabOk = false;
                }

                const auto stPacked = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                if (slabOk && (stPacked.sparseArenas != 1ull ||
                               stPacked.sparseMappedChunks < 1ull || stPacked.sparseLivePieces < 2ull ||
                               pc_compat::srv_backing::CountSparsePiecePageReferencesForTest() !=
                                   baselineRefs + kGeoBufPages * 2u ||
                               staticEvictCalls.load(std::memory_order_relaxed) != 0u)) {
                    std::fprintf(stderr,
                        "FAIL: P0-M3 sparse arena stats mismatch arenas=%llu chunks=%llu pcs=%llu evict=%u\n",
                        static_cast<unsigned long long>(stPacked.sparseArenas),
                        static_cast<unsigned long long>(stPacked.sparseMappedChunks),
                        static_cast<unsigned long long>(stPacked.sparseLivePieces),
                        staticEvictCalls.load(std::memory_order_relaxed));
                    slabOk = false;
                }

                // Real-GPU readback oracle: wait via UmaAuxiliaryQueueWaitRegistry on Direct queue,
                // copy srv0's slice out of the SparseBuffer into a READBACK buffer, and verify DWORDs.
                if (slabOk) {
                    Queue directQ;
                    ComPtr<ID3D12CommandAllocator> rbAlloc;
                    ComPtr<ID3D12GraphicsCommandList> rbList;
                    ComPtr<ID3D12Fence> rbFence;
                    ComPtr<ID3D12Resource> rbBuf;
                    const D3D12_HEAP_PROPERTIES rbHeap{
                        D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                    const D3D12_RESOURCE_DESC rbDesc{
                        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
                        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                        D3D12_RESOURCE_FLAG_NONE};
                    HANDLE rbEvent = nullptr;
                    if (!directQ.Initialize(device, D3D12_COMMAND_LIST_TYPE_DIRECT) ||
                        FAILED(device.CreateCommandAllocator(
                            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(rbAlloc.GetAddressOf()))) ||
                        FAILED(device.CreateCommandList(
                            0u, D3D12_COMMAND_LIST_TYPE_DIRECT, rbAlloc.Get(), nullptr,
                            IID_PPV_ARGS(rbList.GetAddressOf()))) ||
                        FAILED(device.CreateFence(
                            0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(rbFence.GetAddressOf()))) ||
                        FAILED(device.CreateCommittedResource(
                            &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST,
                            nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf()))) || !rbBuf ||
                        (rbEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr)) == nullptr) {
                        std::fputs("FAIL: P0-M3 GPU readback setup failed\n", stderr);
                        slabOk = false;
                    } else {
                        const UINT64 srcByteOff = srv0.desc.Buffer.FirstElement * 4ull;
                        if (FAILED(pc_compat::uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance()
                                       .QueueGpuWaitLatest(directQ.native.Get()))) {
                            slabOk = false;
                        } else {
                            rbList->CopyBufferRegion(rbBuf.Get(), 0ull, srv0.resource.Get(), srcByteOff, 4096ull);
                            if (FAILED(rbList->Close())) {
                                slabOk = false;
                            } else {
                                ID3D12CommandList* lists[1]{rbList.Get()};
                                directQ.native->ExecuteCommandLists(1u, lists);
                                if (FAILED(directQ.native->Signal(rbFence.Get(), 1ull)) ||
                                    (rbFence->GetCompletedValue() < 1ull &&
                                     (FAILED(rbFence->SetEventOnCompletion(1ull, rbEvent)) ||
                                      WaitForSingleObject(rbEvent, 10000u) != WAIT_OBJECT_0))) {
                                    slabOk = false;
                                } else {
                                    void* mapped = nullptr;
                                    const D3D12_RANGE rr{0u, 4096u};
                                    if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) {
                                        slabOk = false;
                                    } else {
                                        const auto* got = static_cast<const uint32_t*>(mapped);
                                        for (size_t k = 0u; k < 1024u; ++k) {
                                            if (got[k] != words[k]) {
                                                std::fprintf(stderr,
                                                    "FAIL: P0-M3 GPU readback mismatch at word %zu (got=0x%08X exp=0x%08X)\n",
                                                    k, got[k], words[k]);
                                                slabOk = false;
                                                break;
                                            }
                                        }
                                        const D3D12_RANGE nw{0u, 0u};
                                        rbBuf->Unmap(0u, &nw);
                                    }
                                }
                            }
                        }
                    }
                    if (rbEvent) {
                        CloseHandle(rbEvent);
                    }
                }

                // R36 CRIT-4 G1-G3: Verify metadata-only InvalidateUmaBufferSlabPoolRanges does NOT
                // retire live pieces, then RetireUnmappedUmaBufferSlabRanges enforces the four
                // retirement gates independently (see the R152 oracle below).
                if (slabOk) {
                    const ULONGLONG tRetire = clockGuard.Now();
                    const std::pair<UINT64, UINT64> invAll{geoVa0, geoVa0 + kGeoBufBytes * 2ull};
                    pc_compat::srv_backing::InvalidateUmaBufferSlabPoolRanges(&invAll, 1u);
                    const auto stAfterMetaInv = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                    if (stAfterMetaInv.sparseRestingPieces != 0ull || stAfterMetaInv.sparseXmemReclaimed != 0ull) {
                        std::fputs("FAIL: G3 InvalidateUmaBufferSlabPoolRanges retired live static pieces\n", stderr);
                        slabOk = false;
                    }
                    // Register descriptor purge consumer (mirrors production uma_budget_trim.cpp)
                    // and retire via confirmed XMem unmap API.
                    std::vector<std::pair<UINT64, UINT64>> purgeRanges;
                    std::vector<std::pair<UINT64, UINT64>> mutRebindRanges;
                    static_cast<void>(pc_compat::srv_backing::DrainUmaBufferSlabDescriptorPurgeRanges(
                        purgeRanges, &mutRebindRanges));
                    const std::pair<UINT64, UINT64> middleA{
                        geoVa0 + 65536ull, geoVa0 + 2ull * 65536ull};
                    pc_compat::srv_backing::RetireUnmappedUmaBufferSlabRanges(&middleA, 1u);
                    if (pc_compat::srv_backing::CountSparsePiecePageReferencesForTest() !=
                        baselineRefs + kGeoBufPages) {
                        std::fputs("FAIL: RES-02 middle-page retirement left other page indices\n", stderr);
                        slabOk = false;
                    }
                    const std::pair<UINT64, UINT64> wholeB{
                        geoVa0 + kGeoBufBytes, geoVa0 + kGeoBufBytes * 2ull};
                    pc_compat::srv_backing::RetireUnmappedUmaBufferSlabRanges(&wholeB, 1u);
                    const auto stResting = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                    if (slabOk && (stResting.sparseRestingPieces < 2ull || stResting.sparseXmemReclaimed < 2ull ||
                                   pc_compat::srv_backing::CountSparsePiecePageReferencesForTest() != baselineRefs)) {
                        std::fputs("FAIL: RetireUnmappedUmaBufferSlabRanges did not queue pieces into restingPieces_\n", stderr);
                        slabOk = false;
                    }
                    const UINT64 purgeSeq =
                        pc_compat::srv_backing::DrainUmaBufferSlabDescriptorPurgeRanges(
                            purgeRanges, &mutRebindRanges);
                    if (slabOk && (purgeSeq == 0ull || purgeRanges.empty() || !mutRebindRanges.empty())) {
                        std::fputs("FAIL: G2 DrainUmaBufferSlabDescriptorPurgeRanges unmap/mutation split mismatch\n", stderr);
                        slabOk = false;
                    }
                    static_cast<void>(pc_compat::srv_backing::FlushSparseGeometryUploadsCpuWait(&device));
                    // R152 four-gate retirement oracle: the retired 3D-frame/clock
                    // grace no longer exists, so each gate in
                    // DrainMaturedRestingPiecesLocked must block independently and
                    // releasing it must recycle the slice at once.
                    // Gate 1 (descriptor purge ack): both pieces' copies are flushed
                    // above and no consumer snapshot was captured at retire time, so
                    // only the unacknowledged purge sequence keeps them resting.
                    // The tri-state snapshot treats a missing provider as not
                    // ready, so register a complete-empty provider for the
                    // drain-time recollection; it is removed after this gate.
                    const auto purgeCompleteProvider = +[](ID3D12Device*, std::vector<pc_compat::uma_upload::ConsumerQueueFencePoint>&) noexcept -> bool {
                        return true;
                    };
                    auto& purgeWaitRegistry = pc_compat::uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
                    static_cast<void>(purgeWaitRegistry.RegisterConsumerQueueFenceProvider(purgeCompleteProvider));
                    pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                    const auto stPurgeBlocked = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                    if (slabOk && stPurgeBlocked.sparseRestingPieces < 2ull) {
                        std::fputs("FAIL: R152 descriptor-purge gate released pieces before Acknowledge\n", stderr);
                        slabOk = false;
                    }
                    pc_compat::srv_backing::AcknowledgeUmaBufferSlabDescriptorPurge(purgeSeq);
                    pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                    const auto stDrained = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                    if (slabOk && (stDrained.sparseRestingPieces != 0ull || stDrained.sparseUsedBytes != 0ull)) {
                        std::fprintf(stderr,
                            "FAIL: R152 purge-acked resting pieces did not recycle immediately (rest=%llu used=%llu)\n",
                            static_cast<unsigned long long>(stDrained.sparseRestingPieces),
                            static_cast<unsigned long long>(stDrained.sparseUsedBytes));
                        slabOk = false;
                    }
                    purgeWaitRegistry.UnregisterConsumerQueueFenceProvider(purgeCompleteProvider);
                    // The arena chunk becomes idle at the current fake time; the
                    // idle-cooldown checks below measure from this drain.
                    const ULONGLONG tUnpin = tRetire;
                    static ID3D12Device* s_gateDevice = nullptr;
                    static ID3D12Fence* s_gateFence = nullptr;
                    static bool s_gateComplete = false;
                    const auto gateProvider = +[](ID3D12Device* d,
                        std::vector<pc_compat::uma_upload::ConsumerQueueFencePoint>& out) noexcept -> bool {
                        if (d == s_gateDevice && s_gateFence) {
                            try {
                                out.push_back(pc_compat::uma_upload::ConsumerQueueFencePoint{s_gateFence, 1ull});
                            } catch (...) { return false; }
                            return s_gateComplete;
                        }
                        return true;
                    };
                    auto& waitRegistry = pc_compat::uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
                    // Gate 2 (consumer fences): an incomplete snapshot contributes
                    // an unsignaled fence. A later complete snapshot omits that fence.
                    // The piece must wait for both known points after purge and upload.
                    if (slabOk && stDrained.sparseHwFallback == 0ull) {
                        const UINT64 gateVa = geoVa0 + kGeoBufBytes * 4ull;
                        const std::pair<UINT64, UINT64> gateRange{gateVa, gateVa + 4096ull};
                        const UINT64 usedBeforeGate = stDrained.sparseUsedBytes;
                        ScarlettDescriptorBridge::NativeSrv gateSrv{};
                        ComPtr<ID3D12Fence> consumerGateFence;
                        ComPtr<ID3D12Fence> refreshedFence;
                        HANDLE consumerEvent = nullptr;
                        resolver->Clear();
                        if (FAILED(device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE,
                                                      IID_PPV_ARGS(consumerGateFence.GetAddressOf()))) ||
                            FAILED(device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE,
                                                      IID_PPV_ARGS(refreshedFence.GetAddressOf()))) ||
                            !consumerGateFence || !refreshedFence ||
                            FAILED(decodeSlice(gateVa, 1024u, 0u, DXGI_FORMAT_R32_TYPELESS,
                                               D3D12_BUFFER_SRV_FLAG_RAW, gateSrv)) || !gateSrv.resource ||
                            FAILED(pc_compat::srv_backing::FlushSparseGeometryUploadsCpuWait(&device))) {
                            slabOk = false;
                        }
                        const UINT64 usedAtGate =
                            pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats().sparseUsedBytes;
                        bool registeredGate = false;
                        if (slabOk) {
                            s_gateDevice = &device;
                            s_gateFence = consumerGateFence.Get();
                            s_gateComplete = false;
                            registeredGate = waitRegistry.RegisterConsumerQueueFenceProvider(gateProvider);
                            if (!registeredGate) {
                                slabOk = false;
                            } else {
                                pc_compat::srv_backing::RetireUnmappedUmaBufferSlabRanges(&gateRange, 1u);
                                s_gateFence = refreshedFence.Get();
                                s_gateComplete = true;
                            }
                        }
                        if (slabOk) {
                            std::vector<std::pair<UINT64, UINT64>> gatePurge;
                            const UINT64 gatePurgeSeq =
                                pc_compat::srv_backing::DrainUmaBufferSlabDescriptorPurgeRanges(gatePurge);
                            pc_compat::srv_backing::AcknowledgeUmaBufferSlabDescriptorPurge(gatePurgeSeq);
                            // First allow recollection while the new fence is
                            // still outstanding, then complete only that fence.
                            pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                            slabOk = SUCCEEDED(refreshedFence->Signal(1ull));
                            pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                            const auto stConsumerBlocked =
                                pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                            if (!slabOk || gatePurgeSeq == 0ull || stConsumerBlocked.sparseRestingPieces != 1ull ||
                                stConsumerBlocked.sparseUsedBytes != usedAtGate) {
                                std::fputs("FAIL: R152 refresh lost the earlier consumer fence point\n", stderr);
                                slabOk = false;
                            }
                        }
                        // Release the gate even on failure so later flushes cannot stall.
                        if (consumerGateFence) {
                            static_cast<void>(consumerGateFence->Signal(1ull));
                        }
                        if (slabOk) {
                            consumerEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                            const HRESULT evHr = consumerEvent
                                ? consumerGateFence->SetEventOnCompletion(1ull, consumerEvent) : E_FAIL;
                            if (!consumerEvent || FAILED(evHr) ||
                                WaitForSingleObject(consumerEvent, 5000u) != WAIT_OBJECT_0) {
                                slabOk = false;
                            } else {
                                pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                                const auto stConsumerDrained =
                                    pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                                if (stConsumerDrained.sparseRestingPieces != 0ull ||
                                    stConsumerDrained.sparseUsedBytes != usedBeforeGate) {
                                    std::fputs("FAIL: R152 consumer-acked piece did not recycle immediately\n", stderr);
                                    slabOk = false;
                                }
                            }
                        }
                        if (consumerEvent) CloseHandle(consumerEvent);
                        if (registeredGate) waitRegistry.UnregisterConsumerQueueFenceProvider(gateProvider);
                        s_gateDevice = nullptr;
                        s_gateFence = nullptr;
                        gateSrv.resource.Reset();
                    }
                    // Gate 3 (copy fence): the gate piece's own copy is flushed and its
                    // uploadUse released, then a carrier batch advances the emitted
                    // copy fence behind a GPU Wait on an unsignaled fence inserted by
                    // the immediate-remap tile path. Retiring the gate piece then
                    // captures the carrier fence, so only the incomplete copy fence
                    // keeps it resting until the gate signals.
                    if (slabOk && stDrained.sparseHwFallback == 0ull) {
                        const UINT64 gateVa = geoVa0 + kGeoBufBytes * 4ull;
                        const std::pair<UINT64, UINT64> gateRange{gateVa, gateVa + 4096ull};
                        const UINT64 usedBeforeGate =
                            pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats().sparseUsedBytes;
                        ScarlettDescriptorBridge::NativeSrv gateSrv{};
                        ComPtr<ID3D12Fence> copyGateFence;
                        ComPtr<ID3D12Resource> carrierBuf;
                        std::shared_ptr<pc_compat::memory::CardBufferHeapPool::TileLease> leaseOld;
                        std::shared_ptr<pc_compat::memory::CardBufferHeapPool::TileLease> leaseNew;
                        std::shared_ptr<pc_compat::memory::SparseCopyQueue> copyQueue;
                        std::shared_ptr<pc_compat::memory::SparseCopyQueue::StagedRangeUse> carrierUse;
                        bool carrierReady = false;
                        resolver->Clear();
                        if (FAILED(device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE,
                                                      IID_PPV_ARGS(copyGateFence.GetAddressOf()))) ||
                            !copyGateFence ||
                            FAILED(decodeSlice(gateVa, 1024u, 0u, DXGI_FORMAT_R32_TYPELESS,
                                               D3D12_BUFFER_SRV_FLAG_RAW, gateSrv)) || !gateSrv.resource ||
                            FAILED(pc_compat::srv_backing::FlushSparseGeometryUploadsCpuWait(&device))) {
                            slabOk = false;
                        }
                        const UINT64 usedAtGate =
                            pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats().sparseUsedBytes;
                        if (slabOk) {
                            copyQueue = pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(&device);
                            D3D12_RESOURCE_DESC carrierDesc{};
                            carrierDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                            carrierDesc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
                            carrierDesc.Width = 2ull * 65536ull;
                            carrierDesc.Height = 1u;
                            carrierDesc.DepthOrArraySize = 1u;
                            carrierDesc.MipLevels = 1u;
                            carrierDesc.SampleDesc = {1u, 0u};
                            carrierDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                            leaseOld = pc_compat::memory::CardBufferHeapPool::Instance().AcquireTiles(
                                &device, 65536ull, pc_compat::memory::CardBufferBudgetPool::Geometry);
                            leaseNew = pc_compat::memory::CardBufferHeapPool::Instance().AcquireTiles(
                                &device, 65536ull, pc_compat::memory::CardBufferBudgetPool::Geometry);
                            carrierReady = copyQueue && leaseOld && leaseNew &&
                                SUCCEEDED(device.CreateReservedResource(
                                    &carrierDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                    IID_PPV_ARGS(carrierBuf.GetAddressOf()))) &&
                                carrierBuf != nullptr;
                            if (!carrierReady) slabOk = false;
                        }
                        if (slabOk) {
                            s_gateDevice = &device;
                            s_gateFence = copyGateFence.Get();
                            carrierUse = std::make_shared<
                                pc_compat::memory::SparseCopyQueue::StagedRangeUse>();
                            pc_compat::memory::SparseCopyQueue::StagingWriteGuard carrierGuard;
                            carrierReady = waitRegistry.RegisterConsumerQueueFenceProvider(gateProvider) &&
                                copyQueue->QueueTileMap(carrierBuf, 0u, leaseOld) &&
                                copyQueue->QueueTileUnmap(carrierBuf, 0u, 1u, leaseOld) &&
                                pc_compat::memory::SparseCopyQueueRegistry::Instance().SnapshotStats(&device).deferredUnmapsPending == 1ull &&
                                copyQueue->QueueTileMap(carrierBuf, 0u, leaseNew) &&
                                pc_compat::memory::SparseCopyQueueRegistry::Instance().SnapshotStats(&device).deferredUnmapsPending == 0ull &&
                                copyQueue->BeginStagedCopy(carrierBuf, 0ull, 4096ull, carrierGuard, carrierUse) &&
                                carrierGuard.mappedPtr != nullptr;
                            if (carrierReady) {
                                std::memset(carrierGuard.mappedPtr, 0xA5, 4096u);
                                carrierGuard.Release();
                                copyQueue->PollAndFlushPending();
                            }
                            waitRegistry.UnregisterConsumerQueueFenceProvider(gateProvider);
                            s_gateDevice = nullptr;
                            s_gateFence = nullptr;
                            if (!carrierReady) slabOk = false;
                        }
                        const UINT64 emittedCarrier =
                            copyQueue ? copyQueue->EmittedFenceForRetirement() : 0ull;
                        if (slabOk && (emittedCarrier == 0ull ||
                                       copyQueue->CompletedFence() >= emittedCarrier)) {
                            std::fputs("FAIL: R152 carrier copy fence completed before gate Signal\n", stderr);
                            slabOk = false;
                        }
                        if (slabOk) {
                            pc_compat::srv_backing::RetireUnmappedUmaBufferSlabRanges(&gateRange, 1u);
                            std::vector<std::pair<UINT64, UINT64>> gatePurge;
                            const UINT64 gatePurgeSeq =
                                pc_compat::srv_backing::DrainUmaBufferSlabDescriptorPurgeRanges(gatePurge);
                            pc_compat::srv_backing::AcknowledgeUmaBufferSlabDescriptorPurge(gatePurgeSeq);
                            pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                            const auto stCopyBlocked =
                                pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                            if (gatePurgeSeq == 0ull || stCopyBlocked.sparseRestingPieces != 1ull ||
                                stCopyBlocked.sparseUsedBytes != usedAtGate) {
                                std::fputs("FAIL: R152 copy-fence gate released piece before Signal\n", stderr);
                                slabOk = false;
                            }
                        }
                        // Release the gate even on failure so later flushes cannot stall.
                        if (copyGateFence) {
                            static_cast<void>(copyGateFence->Signal(1ull));
                        }
                        if (slabOk) {
                            if (FAILED(pc_compat::srv_backing::FlushSparseGeometryUploadsCpuWait(&device))) {
                                slabOk = false;
                            } else {
                                pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                                const auto stCopyDrained =
                                    pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                                if (stCopyDrained.sparseRestingPieces != 0ull ||
                                    stCopyDrained.sparseUsedBytes != usedBeforeGate) {
                                    std::fputs("FAIL: R152 copy-acked piece did not recycle immediately\n", stderr);
                                    slabOk = false;
                                }
                            }
                        }
                        // Remove the carrier tile mapping regardless of the gate outcome.
                        if (copyQueue && carrierBuf && leaseNew) {
                            static_cast<void>(copyQueue->QueueTileUnmap(carrierBuf, 0u, 1u, leaseNew));
                            static_cast<void>(pc_compat::srv_backing::FlushSparseGeometryUploadsCpuWait(&device));
                        }
                        carrierUse.reset();
                        leaseOld.reset();
                        leaseNew.reset();
                        carrierBuf.Reset();
                        gateSrv.resource.Reset();
                    }
                    // Normal Present at +1000 ms (< 2000 ms idle cooldown): chunk MUST stay mapped.
                    clockGuard.Set(tUnpin + 1000ull);
                    pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                    static_cast<void>(pc_compat::srv_backing::FlushSparseGeometryUploadsCpuWait(&device));
                    const auto stBeforeIdleCooldown = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                    if (slabOk && stBeforeIdleCooldown.sparseHwFallback == 0ull &&
                        stBeforeIdleCooldown.sparseMappedChunks == 0ull) {
                        std::fputs("FAIL: T02 idle sparse chunk unmapped before 2000 ms production cooldown\n", stderr);
                        slabOk = false;
                    }
                    // Normal Present at +2100 ms (>= 2000 ms): production Present unmaps idle chunk cleanly.
                    clockGuard.Set(tUnpin + 2100ull);
                    pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                    static_cast<void>(pc_compat::srv_backing::FlushSparseGeometryUploadsCpuWait(&device));
                    const auto stUnmapped = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                    if (slabOk && stUnmapped.sparseHwFallback == 0ull &&
                        (stUnmapped.sparseMappedChunks != 0ull || stUnmapped.sparseChunksUnmapped < 1ull)) {
                        std::fprintf(stderr,
                            "FAIL: P0-M3 production idle unmap of sparse chunks failed (mapped=%llu unmapped=%llu)\n",
                            static_cast<unsigned long long>(stUnmapped.sparseMappedChunks),
                            static_cast<unsigned long long>(stUnmapped.sparseChunksUnmapped));
                        slabOk = false;
                    }
                }

                // (6) R36 CRIT-4 G4 & FIFO reuse checks:
                //     - In-place CPU mutation (mutRet) keeps old static GPU offset pinned/immutable
                //       until XMem unmap while routing new decodes to dynamic tier.
                //     - Partial-span MEM_DECOMMIT (page 0 decommitted, page 1 committed) is NOT
                //       falsely retired by xmemProbeBatch; full-span MEM_DECOMMIT IS retired.
                //     - CoalescingFreeList::AllocateCongruentOldestFirst reuses oldest-freed hole FIFO.
                if (slabOk) {
                    // 6a) FIFO oldest-freed-first unit check.
                    pc_compat::memory::CoalescingFreeList fifoFl;
                    fifoFl.Reset(1024ull * 1024ull);
                    UINT64 a0 = 0ull, a1 = 0ull, a2 = 0ull, reused = 0ull;
                    if (!fifoFl.AllocateCongruentOldestFirst(65536ull, 256ull, 0ull, a0) ||
                        !fifoFl.AllocateCongruentOldestFirst(65536ull, 256ull, 0ull, a1) ||
                        !fifoFl.AllocateCongruentOldestFirst(65536ull, 256ull, 0ull, a2)) {
                        std::fputs("FAIL: G2 CoalescingFreeList FIFO initial allocations failed\n", stderr);
                        slabOk = false;
                    } else {
                        // Free higher offset a2 FIRST (older), then lower offset a0 SECOND (newer).
                        fifoFl.Free(a2, 65536ull);
                        fifoFl.Free(a0, 65536ull);
                        if (!fifoFl.AllocateCongruentOldestFirst(65536ull, 256ull, 0ull, reused) ||
                            reused != a2) {
                            std::fprintf(stderr,
                                "FAIL: G2 CoalescingFreeList::AllocateCongruentOldestFirst did not reuse oldest-freed hole (got=%llu exp=%llu a0=%llu)\n",
                                static_cast<unsigned long long>(reused),
                                static_cast<unsigned long long>(a2),
                                static_cast<unsigned long long>(a0));
                            slabOk = false;
                        }
                    }

                    // 6b) mutRet live-offset immutability check.
                    if (slabOk) {
                        resolver->Clear();
                        const UINT64 mutVa = geoVa0 + kGeoBufBytes * 2ull;
                        ScarlettDescriptorBridge::NativeSrv mutSrv0{};
                        ScarlettDescriptorBridge::NativeSrv mutSrv1{};
                        if (FAILED(decodeSlice(mutVa, 1024u, 0u,
                                               DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, mutSrv0)) ||
                            !mutSrv0.resource) {
                            slabOk = false;
                        } else {
                            const auto preMut = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                            auto* mutPtr = reinterpret_cast<uint32_t*>(static_cast<std::uintptr_t>(mutVa));
                            mutPtr[0] ^= 0xDEADBEEFu;
                            if (FAILED(decodeSlice(mutVa, 1024u, 0u,
                                                   DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, mutSrv1)) ||
                                !mutSrv1.resource) {
                                slabOk = false;
                            } else {
                                const auto postMut = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                                if (postMut.sparseMutatedRetired != preMut.sparseMutatedRetired + 1ull ||
                                    postMut.missDynamic != preMut.missDynamic + 1ull ||
                                    postMut.sparseRestingPieces != preMut.sparseRestingPieces) {
                                    std::fprintf(stderr,
                                        "FAIL: G4 mutRet did not preserve old static GPU offset immutably (mutRet=%llu->%llu mDyn=%llu->%llu rest=%llu->%llu)\n",
                                        static_cast<unsigned long long>(preMut.sparseMutatedRetired),
                                        static_cast<unsigned long long>(postMut.sparseMutatedRetired),
                                        static_cast<unsigned long long>(preMut.missDynamic),
                                        static_cast<unsigned long long>(postMut.missDynamic),
                                        static_cast<unsigned long long>(preMut.sparseRestingPieces),
                                        static_cast<unsigned long long>(postMut.sparseRestingPieces));
                                    slabOk = false;
                                }
                            }
                        }
                        mutSrv0.resource.Reset();
                        mutSrv1.resource.Reset();
                    }

                    // 6c) Full-span xmemProbeBatch check (partial decommit MUST stay live; full decommit retires).
                    if (slabOk) {
                        constexpr SIZE_T kTwoPageBytes = 128u * 1024u;
                        auto* const spanMem = static_cast<std::byte*>(
                            VirtualAlloc(nullptr, kTwoPageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                        if (!spanMem) {
                            slabOk = false;
                        } else {
                            resolver->Clear();
                            std::memset(spanMem, 0x3C, kTwoPageBytes);
                            const UINT64 spanVa = static_cast<UINT64>(reinterpret_cast<std::uintptr_t>(spanMem));
                            ScarlettDescriptorBridge::NativeSrv spanSrv{};
                            if (FAILED(decodeSlice(spanVa, static_cast<UINT>(kTwoPageBytes / 4u), 0u,
                                                   DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, spanSrv)) ||
                                !spanSrv.resource) {
                                slabOk = false;
                            } else {
                                spanSrv.resource.Reset();
                                const ULONGLONG tSpan0 = clockGuard.Now();
                                // Decommit ONLY the first 64 KiB page while the second 64 KiB page stays committed.
                                if (!VirtualFree(spanMem, 65536u, MEM_DECOMMIT)) {
                                    slabOk = false;
                                } else {
                                    clockGuard.Set(tSpan0 + 700ull);
                                    pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 1ull);
                                    const auto stPartial = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                                    if (stPartial.sparseRestingPieces != 0ull || stPartial.sparseXmemReclaimed != 0ull) {
                                        std::fprintf(stderr,
                                            "FAIL: G4 xmemProbeBatch falsely retired partially-committed 128 KiB span (rest=%llu recl=%llu)\n",
                                            static_cast<unsigned long long>(stPartial.sparseRestingPieces),
                                            static_cast<unsigned long long>(stPartial.sparseXmemReclaimed));
                                        slabOk = false;
                                    }
                                }
                                // Now decommit the second 64 KiB page too -> full span dead -> MUST retire,
                                // AND retiring via xmemProbeBatch MUST NOT bump global localInvalidateEpoch_
                                // so another live buffer's in-place CPU mutation still triggers mutRet + mDyn!
                                if (slabOk) {
                                    const UINT64 siblingMutVa = geoVa0 + kGeoBufBytes * 3ull;
                                    ScarlettDescriptorBridge::NativeSrv sibSrv0{};
                                    ScarlettDescriptorBridge::NativeSrv sibSrv1{};
                                    if (FAILED(decodeSlice(siblingMutVa, 1024u, 0u,
                                                           DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, sibSrv0)) ||
                                        !sibSrv0.resource ||
                                        !VirtualFree(spanMem + 65536u, 65536u, MEM_DECOMMIT)) {
                                        slabOk = false;
                                    } else {
                                        clockGuard.Set(tSpan0 + 1400ull);
                                        pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 2ull);
                                        const auto stFullDead = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                                        if (stFullDead.sparseRestingPieces < 1ull || stFullDead.sparseXmemReclaimed < 1ull) {
                                            std::fprintf(stderr,
                                                "FAIL: G4 xmemProbeBatch did not retire fully-decommitted 128 KiB span (rest=%llu recl=%llu)\n",
                                                static_cast<unsigned long long>(stFullDead.sparseRestingPieces),
                                                static_cast<unsigned long long>(stFullDead.sparseXmemReclaimed));
                                            slabOk = false;
                                        }
                                        // Mutate unrelated live sibling buffer AFTER xmemProbeBatch ran:
                                        // MUST still detect mutRet+1, mDyn+1, and queue mutation-rebind range!
                                        if (slabOk) {
                                            auto* sibPtr = reinterpret_cast<uint32_t*>(static_cast<std::uintptr_t>(siblingMutVa));
                                            sibPtr[0] ^= 0xCAFEBABEu;
                                            if (FAILED(decodeSlice(siblingMutVa, 1024u, 0u,
                                                                   DXGI_FORMAT_R32_TYPELESS, D3D12_BUFFER_SRV_FLAG_RAW, sibSrv1)) ||
                                                !sibSrv1.resource) {
                                                slabOk = false;
                                            } else {
                                                const auto stAfterSibMut = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                                                std::vector<std::pair<UINT64, UINT64>> uRanges;
                                                std::vector<std::pair<UINT64, UINT64>> mRanges;
                                                static_cast<void>(pc_compat::srv_backing::DrainUmaBufferSlabDescriptorPurgeRanges(
                                                    uRanges, &mRanges));
                                                if (stAfterSibMut.sparseMutatedRetired != stFullDead.sparseMutatedRetired + 1ull ||
                                                    stAfterSibMut.missDynamic != stFullDead.missDynamic + 1ull ||
                                                    mRanges.empty()) {
                                                    std::fprintf(stderr,
                                                        "FAIL: G4 xmemProbeBatch masked live sibling mutation (mutRet=%llu->%llu mDyn=%llu->%llu mRanges=%zu)\n",
                                                        static_cast<unsigned long long>(stFullDead.sparseMutatedRetired),
                                                        static_cast<unsigned long long>(stAfterSibMut.sparseMutatedRetired),
                                                        static_cast<unsigned long long>(stFullDead.missDynamic),
                                                        static_cast<unsigned long long>(stAfterSibMut.missDynamic),
                                                        mRanges.size());
                                                    slabOk = false;
                                                }
                                            }
                                        }
                                    }
                                    sibSrv0.resource.Reset();
                                    sibSrv1.resource.Reset();
                                }
                            }
                            VirtualFree(spanMem, 0u, MEM_RELEASE);
                        }
                    }
                }

                srv0.resource.Reset();
                srv1.resource.Reset();
                if (slabOk) {
                    // Leave the new piece's CopyBufferRegion staged. Withdrawal
                    // happens before a native submission can assign it a fence.
                    resolver->Clear();
                    const auto copyQueue = pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(&device);
                    // Settle earlier batches so the copy-fence gate is already
                    // satisfied at withdrawal; only uploadUse can then block.
                    if (FAILED(pc_compat::srv_backing::FlushSparseGeometryUploadsCpuWait(&device))) {
                        slabOk = false;
                    }
                    const UINT64 emittedBefore = copyQueue ? copyQueue->EmittedFenceForRetirement() : 0ull;
                    const UINT64 pendingVa = geoVa0 + kGeoBufBytes * 2ull;
                    ScarlettDescriptorBridge::NativeSrv pendingSrv{};
                    if (FAILED(decodeSlice(pendingVa, 1024u, 0u, DXGI_FORMAT_R32_TYPELESS,
                                           D3D12_BUFFER_SRV_FLAG_RAW, pendingSrv)) || !pendingSrv.resource) {
                        slabOk = false;
                    }
                    const auto stagedQueue = pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(&device);
                    const auto staged = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                    if (!stagedQueue || stagedQueue->EmittedFenceForRetirement() != emittedBefore ||
                        staged.sparseLivePieces != 1ull || staged.sparseUsedBytes == 0ull) {
                        std::fputs("FAIL: C04 oracle did not leave one sparse Copy pending\n", stderr);
                        slabOk = false;
                    }
                    if (slabOk) {
                        const std::pair<UINT64, UINT64> pendingRange{pendingVa, pendingVa + 4096ull};
                        pc_compat::srv_backing::RetireUnmappedUmaBufferSlabRanges(&pendingRange, 1u);
                        std::vector<std::pair<UINT64, UINT64>> purgeRanges;
                        const UINT64 purgeSeq = pc_compat::srv_backing::DrainUmaBufferSlabDescriptorPurgeRanges(purgeRanges);
                        pc_compat::srv_backing::AcknowledgeUmaBufferSlabDescriptorPurge(purgeSeq);
                        // Gate 4 (uploadUse): the copy fence was settled before
                        // withdrawal, no consumer snapshot is active and the purge
                        // is acked above, so the pending staged Copy's range use
                        // alone keeps the slice pinned. No frame/clock grace remains.
                        // Present drains matured ranges before it flushes pending Copy work.
                        pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                        const auto protectedSlice = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                        if (purgeSeq == 0ull || protectedSlice.sparseRestingPieces != 1ull ||
                            protectedSlice.sparseUsedBytes != staged.sparseUsedBytes) {
                            std::fputs("FAIL: C04 arena reused a slice before its staged Copy could complete\n", stderr);
                            slabOk = false;
                        }
                        if (FAILED(pc_compat::srv_backing::FlushSparseGeometryUploadsCpuWait(&device))) {
                            slabOk = false;
                        }
                        pc_compat::srv_backing::FlushUmaBufferSlabPoolDetachedForOwner(resolver.get(), 0ull);
                        const auto drained = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
                        if (drained.sparseRestingPieces != 0ull || drained.sparseUsedBytes != 0ull) {
                            std::fputs("FAIL: C04 staged Copy slice stayed pinned after its native fence\n", stderr);
                            slabOk = false;
                        }
                    }
                }
                resolver->SetTextureEvictionCallback(nullptr, nullptr);
                resolver->Clear();
                VirtualFree(geoMem, 0u, MEM_RELEASE);
            }
        }

        resolver->Clear();
        resolver.reset();
        VirtualFree(rawMem, 0u, MEM_RELEASE);
        if (!slabOk) {
            return false;
        }
    }

    // 2. Verify ScarlettSrvBackingResolver LiveNativeViewCountsCallback + UmaBufferSlabPool
    //    allocation, range invalidation, and clean full-reset teardown.
    {
        auto reg = ScarlettResourceAddressRegistry::Create();
        if (!reg) {
            std::fputs("FAIL: ScarlettResourceAddressRegistry::Create failed\n", stderr);
            return false;
        }
        auto resolver = ScarlettSrvBackingResolver::Create(&device, reg);
        if (!resolver) {
            std::fputs("FAIL: ScarlettSrvBackingResolver::Create failed\n", stderr);
            return false;
        }
        resolver->SetTextureEvictionCallback(
            [](void*, ID3D12Resource*) {},
            nullptr);
        resolver->SetLiveNativeViewCountsCallback(
            [](void*, const ID3D12Resource*, uint32_t& outDirect, uint32_t& outTotal) noexcept -> bool {
                outDirect = 0u;
                outTotal = 0u;
                return true;
            },
            nullptr);

        std::vector<uint8_t> cpuBuf(65536u, 0x5Au);
        const UINT64 bufVa = static_cast<UINT64>(reinterpret_cast<uintptr_t>(cpuBuf.data()));
        D3D12_RESOURCE_DESC rDesc{};
        rDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rDesc.Width = cpuBuf.size();
        rDesc.Height = 1u;
        rDesc.DepthOrArraySize = 1u;
        rDesc.MipLevels = 1u;
        rDesc.Format = DXGI_FORMAT_UNKNOWN;
        rDesc.SampleDesc = {1u, 0u};
        rDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        std::array<std::byte, 64u> viewBytes{};
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Buffer.FirstElement = 0ull;
        srvDesc.Buffer.NumElements = static_cast<UINT>(cpuBuf.size() / 4u);
        srvDesc.Buffer.StructureByteStride = 0u;
        srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        std::memcpy(viewBytes.data(), &srvDesc, sizeof(srvDesc));
        std::memcpy(viewBytes.data() + 0x28u, &bufVa, sizeof(bufVa));

        ScarlettDescriptorBridge::NativeSrv decoded{};
        const HRESULT decHr = pc_compat::srv_backing::DecodeWithTrustedOption(
            *resolver, &rDesc, sizeof(rDesc), viewBytes.data(), viewBytes.size(),
            decoded, nullptr, nullptr);
        const auto slabMid = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
        const std::pair<UINT64, UINT64> invRange{bufVa, bufVa + cpuBuf.size()};
        pc_compat::srv_backing::InvalidateUmaBufferSlabPoolRanges(&invRange, 1u);
        decoded.resource.Reset();
        resolver->SetLiveNativeViewCountsCallback(nullptr, nullptr);
        resolver->SetTextureEvictionCallback(nullptr, nullptr);
        static_cast<void>(pc_compat::srv_backing::TrimUmaBufferSlabPoolForOwner(
            resolver.get(), /*fullReset=*/true));
        const auto slabEnd = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
        const UINT64 slabUnitBytes = pc_compat::srv_backing::GetUmaBufferSlabBytes();
        if (FAILED(decHr) || slabUnitBytes != 4ull * 1024ull * 1024ull ||
            slabMid.sparseMappedChunks < 1ull || slabEnd.sparseMappedChunks != 0ull) {
            std::fprintf(stderr,
                "FAIL: UmaBufferSlabPool lifecycle check failed hr=0x%08lX unit=%llu midSlabs=%llu endSlabs=%llu\n",
                static_cast<unsigned long>(decHr),
                static_cast<unsigned long long>(slabUnitBytes),
                static_cast<unsigned long long>(slabMid.sparseMappedChunks),
                static_cast<unsigned long long>(slabEnd.sparseMappedChunks));
            return false;
        }
    }

    std::puts("PASS: P0-M3 sparse geometry GPU readback, T02 production grace/idle-unmap clock, and full-reset teardown verified");
    return true;
}

bool RunHwRtRemapInstancesShaderGpuOracle(ID3D12Device& device) noexcept {
    // T12: Real-GPU RemapInstancesMain shader oracle (moved out of production hwrt/scarlett_hwrt.cpp).
    try {
        const auto& serializer = translated_detail::GetSystemD3D12Serialize();
        if (FAILED(serializer.status) || !serializer.serializeV1) {
            return false;
        }
        const std::string_view hlsl = pc_compat::hwrt::RemapInstancesShaderHlsl();
        if (hlsl.empty()) return false;
        constexpr UINT kFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
        std::vector<uint8_t> remapBytes;
        std::string errText;
        if (!translated_detail::CompileOrLoadCachedDxbc(
                "hwrt_remap_instances_v3", hlsl.data(), hlsl.size(),
                "RemapInstancesMain", "cs_5_1", kFlags, nullptr, remapBytes, &errText) ||
            remapBytes.empty()) {
            return false;
        }
        D3D12_ROOT_PARAMETER remapParams[4]{};
        remapParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        remapParams[0].Constants = {0u, 0u, 4u};
        remapParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        remapParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        remapParams[1].Descriptor = {0u, 0u};
        remapParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        remapParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        remapParams[2].Descriptor = {1u, 0u};
        remapParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        remapParams[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        remapParams[3].Descriptor = {0u, 0u};
        remapParams[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC remapDesc{4u, remapParams, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> remapBlob;
        if (FAILED(serializer.serializeV1(&remapDesc, D3D_ROOT_SIGNATURE_VERSION_1, remapBlob.GetAddressOf(), nullptr)) ||
            !remapBlob) {
            return false;
        }
        ComPtr<ID3D12RootSignature> rootSig;
        if (FAILED(device.CreateRootSignature(
                0u, remapBlob->GetBufferPointer(), remapBlob->GetBufferSize(),
                IID_PPV_ARGS(rootSig.GetAddressOf())))) {
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = rootSig.Get();
        psoDesc.CS = {remapBytes.data(), remapBytes.size()};
        ComPtr<ID3D12PipelineState> pso;
        if (FAILED(device.CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(pso.GetAddressOf())))) {
            return false;
        }

        const auto makeBuf = [&](D3D12_HEAP_TYPE heapType, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                                 D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& outBuf) -> bool {
            const D3D12_HEAP_PROPERTIES hp{heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            const D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bytes, 1u, 1u, 1u,
                                         DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
            return SUCCEEDED(device.CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(outBuf.GetAddressOf())));
        };

        constexpr uint32_t kNumInstances = 2u;
        constexpr uint32_t kTableCap = 64u;
        constexpr uint32_t kTableMask = kTableCap - 1u;
        constexpr uint64_t kConsoleBlasVa = 0x0000000123456000ull;
        constexpr uint64_t kHostBlasVa = 0x00000007ABCD0000ull;
        constexpr uint64_t kMissingBlasVa = 0x0000000999999000ull;

        ComPtr<ID3D12Resource> srcBuf, tableBuf, dstBuf, rbBuf;
        if (!makeBuf(D3D12_HEAP_TYPE_UPLOAD, 128ull, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_GENERIC_READ, srcBuf) ||
            !makeBuf(D3D12_HEAP_TYPE_UPLOAD, static_cast<UINT64>(kTableCap) * 16ull, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_GENERIC_READ, tableBuf) ||
            !makeBuf(D3D12_HEAP_TYPE_DEFAULT, 128ull, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dstBuf) ||
            !makeBuf(D3D12_HEAP_TYPE_READBACK, 128ull, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_COPY_DEST, rbBuf)) {
            return false;
        }

        // Populate 2 console instance descriptors with Xbox-only upper flag bits (0xC0 / 0xF0) in d3.y.
        uint32_t srcWords[32]{};
        srcWords[12] = 0xFF000001u;
        srcWords[13] = 0xC5123456u; // Xbox 0xC0 + valid D3D12 flags 0x05 + hit-group contrib 0x123456
        srcWords[14] = static_cast<uint32_t>(kConsoleBlasVa & 0xFFFFFFFFull);
        srcWords[15] = static_cast<uint32_t>(kConsoleBlasVa >> 32u);
        srcWords[28] = 0xFF000002u;
        srcWords[29] = 0xF3ABCDEFu; // Upper 0xF0 + valid D3D12 flags 0x03 + hit-group contrib 0xABCDEF
        srcWords[30] = static_cast<uint32_t>(kMissingBlasVa & 0xFFFFFFFFull);
        srcWords[31] = static_cast<uint32_t>(kMissingBlasVa >> 32u);
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0u, 0u};
        if (FAILED(srcBuf->Map(0u, &noRead, &mapped)) || !mapped) return false;
        std::memcpy(mapped, srcWords, sizeof(srcWords));
        srcBuf->Unmap(0u, nullptr);

        std::vector<uint64_t> tableData(static_cast<size_t>(kTableCap) * 2u, 0ull);
        const uint32_t slot = pc_compat::hwrt::HashConsoleAsVa(kConsoleBlasVa) & kTableMask;
        tableData[static_cast<size_t>(slot) * 2u + 0u] = kConsoleBlasVa;
        tableData[static_cast<size_t>(slot) * 2u + 1u] = kHostBlasVa;
        mapped = nullptr;
        if (FAILED(tableBuf->Map(0u, &noRead, &mapped)) || !mapped) return false;
        std::memcpy(mapped, tableData.data(), tableData.size() * sizeof(uint64_t));
        tableBuf->Unmap(0u, nullptr);

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmdList;
        ComPtr<ID3D12Fence> fence;
        if (FAILED(device.CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
            FAILED(device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(device.CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(cmdList.GetAddressOf()))) ||
            FAILED(device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
            return false;
        }

        const uint32_t params[4]{kNumInstances, kTableMask, 0u, 0u};
        cmdList->SetPipelineState(pso.Get());
        cmdList->SetComputeRootSignature(rootSig.Get());
        cmdList->SetComputeRoot32BitConstants(0u, 4u, params, 0u);
        cmdList->SetComputeRootShaderResourceView(1u, srcBuf->GetGPUVirtualAddress());
        cmdList->SetComputeRootShaderResourceView(2u, tableBuf->GetGPUVirtualAddress());
        cmdList->SetComputeRootUnorderedAccessView(3u, dstBuf->GetGPUVirtualAddress());
        cmdList->Dispatch(1u, 1u, 1u);
        const D3D12_RESOURCE_BARRIER toCopy = translated_detail::MakeTransitionBarrier(
            dstBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmdList->ResourceBarrier(1u, &toCopy);
        cmdList->CopyResource(rbBuf.Get(), dstBuf.Get());
        if (FAILED(cmdList->Close())) return false;

        ID3D12CommandList* lists[1]{cmdList.Get()};
        queue->ExecuteCommandLists(1u, lists);
        if (FAILED(queue->Signal(fence.Get(), 1ull))) return false;
        if (fence->GetCompletedValue() < 1ull) {
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!ev) return false;
            const HRESULT evHr = fence->SetEventOnCompletion(1ull, ev);
            if (SUCCEEDED(evHr)) {
                WaitForSingleObject(ev, 5000u);
            }
            CloseHandle(ev);
            if (FAILED(evHr) || fence->GetCompletedValue() < 1ull) return false;
        }

        uint32_t outWords[32]{};
        mapped = nullptr;
        const D3D12_RANGE fullRead{0u, sizeof(outWords)};
        if (FAILED(rbBuf->Map(0u, &fullRead, &mapped)) || !mapped) return false;
        std::memcpy(outWords, mapped, sizeof(outWords));
        rbBuf->Unmap(0u, &noRead);

        const uint64_t outBlas0 = static_cast<uint64_t>(outWords[14]) | (static_cast<uint64_t>(outWords[15]) << 32u);
        const uint64_t outBlas1 = static_cast<uint64_t>(outWords[30]) | (static_cast<uint64_t>(outWords[31]) << 32u);
        return outWords[12] == 0xFF000001u &&
               outWords[13] == 0x05123456u &&
               outBlas0 == kHostBlasVa &&
               outWords[28] == 0x00000002u &&
               outWords[29] == 0x03ABCDEFu &&
               outBlas1 == 0ull;
    } catch (...) {
        return false;
    }
}

bool RunHwRtProjectedSlabResolveAndPostbuildGpuOracle(ID3D12Device& device) noexcept {
    // T12: Real-GPU projected slab ResolveConsoleBuffer + EmitPostbuildInfos oracle
    // (moved out of production hwrt/scarlett_hwrt.cpp).
    try {
        struct VirtualFreeGuard {
            void* ptr = nullptr;
            ~VirtualFreeGuard() noexcept {
                if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE);
            }
        };
        constexpr uint64_t kSlabBytes = 65536ull;
        constexpr uint64_t kDirectLogicalBytes = 4096ull;
        constexpr uint64_t kDirectNativeOrigin = 16384ull;
        constexpr uint64_t kLazyLogicalBytes = 2048ull;
        constexpr uint64_t kLazyNativeOrigin = 32768ull;
        constexpr uint32_t kSentinelWord = 0xDEADBEEFu;
        constexpr uint64_t kRawPostbuildSize = 0x12345ull;
        constexpr uint64_t expectedPostbuildSize = (kRawPostbuildSize + 255ull) & ~255ull;

        void* rawTitleMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kSlabBytes),
                                         MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        if (!rawTitleMem) return false;
        VirtualFreeGuard titleMemGuard{rawTitleMem};
        const uint64_t directTitleVa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rawTitleMem));
        const uint64_t lazyTitleVa = directTitleVa + 8192ull;

        const auto makeBuf = [&](D3D12_HEAP_TYPE heapType, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                                 D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& outBuf) -> bool {
            const D3D12_HEAP_PROPERTIES hp{heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                           D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            const D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bytes, 1u, 1u, 1u,
                                         DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
            return SUCCEEDED(device.CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(outBuf.GetAddressOf())));
        };

        ComPtr<ID3D12Resource> slabBuf, seedBuf, rbBuf;
        if (!makeBuf(D3D12_HEAP_TYPE_DEFAULT, kSlabBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_COMMON, slabBuf) ||
            !makeBuf(D3D12_HEAP_TYPE_UPLOAD, kSlabBytes, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_GENERIC_READ, seedBuf) ||
            !makeBuf(D3D12_HEAP_TYPE_READBACK, kSlabBytes, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_COPY_DEST, rbBuf)) {
            return false;
        }
        const D3D12_GPU_VIRTUAL_ADDRESS slabBaseVa = slabBuf->GetGPUVirtualAddress();
        if (slabBaseVa == 0ull) return false;
        TestTrackerRetireTag::Attach(slabBuf.Get());

        const D3D12_RANGE noRead{0u, 0u};
        void* mapped = nullptr;
        if (FAILED(seedBuf->Map(0u, &noRead, &mapped)) || !mapped) return false;
        auto* seedWords = static_cast<uint32_t*>(mapped);
        for (size_t i = 0u; i < static_cast<size_t>(kSlabBytes / sizeof(uint32_t)); ++i) {
            seedWords[i] = kSentinelWord;
        }
        seedBuf->Unmap(0u, nullptr);

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList4> list4;
        ComPtr<ID3D12Fence> fence;
        if (FAILED(device.CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
            FAILED(device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(device.CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                            IID_PPV_ARGS(list4.GetAddressOf()))) ||
            FAILED(device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
            return false;
        }

        const auto submitAndWait = [&](uint64_t fenceVal) -> bool {
            if (FAILED(list4->Close())) return false;
            ID3D12CommandList* lists[1]{list4.Get()};
            queue->ExecuteCommandLists(1u, lists);
            if (FAILED(queue->Signal(fence.Get(), fenceVal))) return false;
            if (fence->GetCompletedValue() < fenceVal) {
                HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (!ev) return false;
                const HRESULT evHr = fence->SetEventOnCompletion(fenceVal, ev);
                if (SUCCEEDED(evHr)) {
                    WaitForSingleObject(ev, 5000u);
                }
                CloseHandle(ev);
                if (FAILED(evHr) || fence->GetCompletedValue() < fenceVal) return false;
            }
            return true;
        };

        // Pass 1: seed entire 64 KiB slab with sentinel 0xDEADBEEF so pass 2 begins in decayed COMMON.
        const D3D12_RESOURCE_BARRIER toSeedDst = translated_detail::MakeTransitionBarrier(
            slabBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list4->ResourceBarrier(1u, &toSeedDst);
        list4->CopyResource(slabBuf.Get(), seedBuf.Get());
        if (!submitAndWait(1ull)) return false;
        if (FAILED(alloc->Reset()) || FAILED(list4->Reset(alloc.Get(), nullptr))) return false;

        auto reg = pc_compat::ScarlettResourceAddressRegistry::Create();
        if (!reg) return false;
        ComPtr<ID3D12GraphicsCommandList> baseList(list4.Get());
        auto scList = std::make_unique<ScarlettCommandList>(
            std::move(baseList), alloc.Get(), false,
            std::shared_ptr<pc_compat::ScarlettDescriptorBridge>{});
        scList->resourceRegistry = reg;
        scList->recordingGeneration = 1ull;

        struct RefreshCleanupGuard {
            ID3D12Resource* res = nullptr;
            const void* listKey = nullptr;
            ~RefreshCleanupGuard() noexcept {
                if (listKey) pc_compat::d3d12_internal::ForgetUmaListRefs(listKey);
                if (res) pc_compat::d3d12_internal::ForgetUmaRefreshedBuffer(res);
            }
        } refreshCleanup{slabBuf.Get(), scList.get()};

        auto projReg = reg->RegisterProjectedBuffer(
            directTitleVa, kDirectLogicalBytes, slabBuf.Get(), kDirectNativeOrigin);
        if (!projReg.Valid()) return false;

        struct LazySlabCtx {
            ComPtr<ID3D12Resource> slab;
            UINT64 origin = 0ull;
        };
        auto lazyCtx = std::make_shared<LazySlabCtx>();
        lazyCtx->slab = slabBuf;
        lazyCtx->origin = kLazyNativeOrigin;

        D3D12_RESOURCE_DESC lazyLogicalDesc{};
        lazyLogicalDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        lazyLogicalDesc.Width = kLazyLogicalBytes;
        lazyLogicalDesc.Height = 1u;
        lazyLogicalDesc.DepthOrArraySize = 1u;
        lazyLogicalDesc.MipLevels = 1u;
        lazyLogicalDesc.Format = DXGI_FORMAT_UNKNOWN;
        lazyLogicalDesc.SampleDesc = {1u, 0u};
        lazyLogicalDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        lazyLogicalDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        pc_compat::ScarlettResourceLazySpec lazySpec{};
        lazySpec.fn = [](void* raw, pc_compat::ScarlettResource&,
                         pc_compat::ScarlettResourceMaterialization& result) noexcept -> HRESULT {
            auto* c = static_cast<LazySlabCtx*>(raw);
            if (!c || !c->slab) return E_FAIL;
            result.native = c->slab;
            result.nativeBufferOrigin = c->origin;
            return S_OK;
        };
        lazySpec.owner = lazyCtx;
        lazySpec.ctx = lazyCtx.get();
        lazySpec.desktopDevice = &device;
        lazySpec.nativeDesc = lazyLogicalDesc;
        lazySpec.plannedHeap = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        lazySpec.estBytes = kLazyLogicalBytes;
        lazySpec.initialState = D3D12_RESOURCE_STATE_COMMON;
        lazySpec.mayMaterializeProjectedBuffer = true;
        lazySpec.registry = reg;

        ComPtr<ID3D12Resource> lazyProxy;
        if (FAILED(pc_compat::ScarlettResource::CreateLazy(
                lazySpec, lazyTitleVa, kLazyLogicalBytes, /*isDefaultHeap=*/true,
                &lazyLogicalDesc, nullptr, lazyProxy.GetAddressOf(), reg)) ||
            !lazyProxy) {
            return false;
        }

        // (1) Direct projected slab buffer: offset and GPU VA must include nativeBaseOffset.
        pc_compat::hwrt::ResolvedHostBuffer directBuf{};
        if (!pc_compat::hwrt::ResolveConsoleBuffer(&device, scList.get(), directTitleVa + 256ull, 128ull, directBuf) ||
            directBuf.resource.Get() != slabBuf.Get() ||
            directBuf.offsetBytes != (kDirectNativeOrigin + 256ull) ||
            directBuf.gpuVa != (slabBaseVa + kDirectNativeOrigin + 256ull) ||
            directBuf.remainingBytes != (kDirectLogicalBytes - 256ull)) {
            return false;
        }

        // (2) Logical window bounds: must reject requests past logicalBytes even though slab is 64 KiB.
        pc_compat::hwrt::ResolvedHostBuffer oobBuf{};
        if (pc_compat::hwrt::ResolveConsoleBuffer(&device, scList.get(), directTitleVa + 256ull,
                                                  (kDirectLogicalBytes - 256ull) + 1ull, oobBuf)) {
            return false;
        }
        pc_compat::hwrt::ResolvedHostBuffer exactBuf{};
        if (!pc_compat::hwrt::ResolveConsoleBuffer(&device, scList.get(), directTitleVa + 256ull,
                                                   kDirectLogicalBytes - 256ull, exactBuf) ||
            exactBuf.remainingBytes != (kDirectLogicalBytes - 256ull)) {
            return false;
        }

        // (3) Lazy proxy projected slab buffer: must materialize and preserve nativeBaseOffset + logical bounds.
        pc_compat::hwrt::ResolvedHostBuffer lazyBuf{};
        if (!pc_compat::hwrt::ResolveConsoleBuffer(&device, scList.get(), lazyTitleVa + 128ull, 64ull, lazyBuf) ||
            lazyBuf.resource.Get() != slabBuf.Get() ||
            lazyBuf.offsetBytes != (kLazyNativeOrigin + 128ull) ||
            lazyBuf.gpuVa != (slabBaseVa + kLazyNativeOrigin + 128ull) ||
            lazyBuf.remainingBytes != (kLazyLogicalBytes - 128ull)) {
            return false;
        }
        pc_compat::hwrt::ResolvedHostBuffer lazyOob{};
        if (pc_compat::hwrt::ResolveConsoleBuffer(&device, scList.get(), lazyTitleVa + 128ull,
                                                  (kLazyLogicalBytes - 128ull) + 1ull, lazyOob)) {
            return false;
        }

        // (4) UMA CPU refresh with expectedBindingToken on a multi-binding slab.
        constexpr uint32_t kRefreshMagic = 0xCAFEBABEu;
        std::memcpy(static_cast<uint8_t*>(rawTitleMem) + 256u, &kRefreshMagic, sizeof(kRefreshMagic));
        ++scList->recordingGeneration;
        pc_compat::hwrt::ResolvedHostBuffer refreshBuf{};
        if (!pc_compat::hwrt::ResolveConsoleBuffer(&device, scList.get(), directTitleVa + 256ull, 128ull, refreshBuf) ||
            refreshBuf.offsetBytes != (kDirectNativeOrigin + 256ull)) {
            return false;
        }

        // (5) A queued title barrier must run before Postbuild changes UAV to
        // COPY_DEST. The pass restores UAV and owns only the 8 written bytes.
        using namespace pc_compat::d3d12_internal;
        auto* side = cmdlist_core_detail::GetOrCreateSideState(scList.get());
        if (!side) return false;
        const auto toUav = translated_detail::MakeTransitionBarrier(
            slabBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmdlist_barrier_state::NoteStatefulResourceTransition(*scList, slabBuf.Get(),
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_BARRIER_FLAG_NONE);
        cmdlist_core_detail::EnqueueNativeBarrier(scList.get(), *side, toUav);
        CHECK(side->pendingBarrierCount != 0u);
        auto& written = GpuWrittenResourceTracker::Instance();
        const auto epochBefore = written.QueryWriteEpoch(slabBuf.Get());
        constexpr uint64_t kCpuPostbuildSentinel = 0xcebacebacebacebaull;
        std::memcpy(static_cast<uint8_t*>(rawTitleMem) + 512u, &kCpuPostbuildSentinel, sizeof(uint64_t));
        const pc_compat::hwrt::XboxPostbuildDesc pbDesc{directTitleVa + 512ull, 0u, 0u};
        pc_compat::hwrt::EmitPostbuildInfos(&device, scList.get(), 0ull, kRawPostbuildSize, &pbDesc, 1u);
        const auto restored = cmdlist_barrier_state::QueryResourceHostState(*scList, slabBuf.Get());
        CHECK(side->pendingBarrierCount == 0u && restored.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        CHECK(written.QueryWriteEpoch(slabBuf.Get()) > epochBefore &&
              written.IsRangeWritten(slabBuf.Get(), kDirectNativeOrigin + 512ull, sizeof(uint64_t)) &&
              !written.IsRangeWritten(slabBuf.Get(), 0ull, sizeof(uint64_t)));
        uint64_t cpuPostbuild = 0ull;
        std::memcpy(&cpuPostbuild, static_cast<const uint8_t*>(rawTitleMem) + 512u, sizeof(cpuPostbuild));
        CHECK(cpuPostbuild == kCpuPostbuildSentinel);

        const D3D12_RESOURCE_BARRIER toCopySrc = translated_detail::MakeTransitionBarrier(
            slabBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list4->ResourceBarrier(1u, &toCopySrc);
        list4->CopyResource(rbBuf.Get(), slabBuf.Get());
        if (!submitAndWait(2ull)) return false;

        mapped = nullptr;
        const D3D12_RANGE fullRead{0u, static_cast<SIZE_T>(kSlabBytes)};
        if (FAILED(rbBuf->Map(0u, &fullRead, &mapped)) || !mapped) return false;
        const auto* rbWords = static_cast<const uint32_t*>(mapped);
        const uint32_t offset0Lo = rbWords[0u];
        const uint32_t offset0Hi = rbWords[1u];
        const uint32_t gpuRefreshed = rbWords[static_cast<size_t>((kDirectNativeOrigin + 256ull) / sizeof(uint32_t))];
        const size_t pbWordIdx = static_cast<size_t>((kDirectNativeOrigin + 512ull) / sizeof(uint32_t));
        const uint64_t gpuPostbuild =
            static_cast<uint64_t>(rbWords[pbWordIdx]) |
            (static_cast<uint64_t>(rbWords[pbWordIdx + 1u]) << 32u);
        rbBuf->Unmap(0u, &noRead);

        lazyProxy.Reset();
        projReg.Reset();
        scList.reset();

        return offset0Lo == kSentinelWord &&
               offset0Hi == kSentinelWord &&
               gpuRefreshed == kRefreshMagic &&
               gpuPostbuild == expectedPostbuildSize;
    } catch (...) {
        return false;
    }
}

bool CreateScarlettSiblingDevices(ID3D12Device& device, ComPtr<IUnknown>& first, ComPtr<IUnknown>& second)
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    const auto createFactory = Runtime().createDxgiFactory1;
    CHECK(createFactory && SUCCEEDED(createFactory(IID_PPV_ARGS(&factory))) &&
          SUCCEEDED(factory->EnumAdapterByLuid(device.GetAdapterLuid(), IID_PPV_ARGS(&adapter))));
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
    params.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    auto create = [&](ComPtr<IUnknown>& wrapper) {
        return D3D12XboxCreateDevice(adapter.Get(), &params, __uuidof(ID3D12Device11),
            reinterpret_cast<void**>(wrapper.GetAddressOf()));
    };
    CHECK(SUCCEEDED(create(first)) && SUCCEEDED(create(second)) &&
          first && second && first.Get() != second.Get());
    auto* const firstScarlett = reinterpret_cast<ScarlettDevice*>(first.Get());
    auto* const secondScarlett = reinterpret_cast<ScarlettDevice*>(second.Get());
    ComPtr<IUnknown> fixtureIdentity, firstIdentity, secondIdentity;
    CHECK(SUCCEEDED(device.QueryInterface(IID_PPV_ARGS(&fixtureIdentity))) &&
          SUCCEEDED(firstScarlett->desktop.As(&firstIdentity)) &&
          SUCCEEDED(secondScarlett->desktop.As(&secondIdentity)) &&
          fixtureIdentity.Get() == firstIdentity.Get() && firstIdentity.Get() == secondIdentity.Get() &&
          firstScarlett->desktop.Get() == secondScarlett->desktop.Get());
    return true;
}

bool RunSharedPsoCompilerGpuOracle(ID3D12Device& device)
{
    using namespace translated_shader_cache;
    ComPtr<IUnknown> first, second;
    CHECK(CreateScarlettSiblingDevices(device, first, second));
    auto ensure = [](IUnknown* wrapper, std::shared_ptr<TranslatedPipelineLibrary>& library) {
        auto* const scarlett = reinterpret_cast<ScarlettDevice*>(wrapper);
        auto* const fastState = device_detail::GetOrCreateDeviceFastState(scarlett);
        return fastState ? fastState->psoState->EnsureTranslatedCompiler(scarlett->desktop.Get(), &library) : nullptr;
    };
    std::shared_ptr<TranslatedPipelineLibrary> firstLibrary, secondLibrary;
    const auto firstCompiler = ensure(first.Get(), firstLibrary);
    const auto secondCompiler = ensure(second.Get(), secondLibrary);
    CHECK(firstCompiler && firstCompiler == secondCompiler && firstLibrary && firstLibrary == secondLibrary);
    CHECK(first.Reset() == 0u);

    // Use the live compiler's native driver lane after its original wrapper
    // retires. Retain the result in case the bounded submission wait expires.
    auto built = std::make_shared<ComPtr<ID3D12PipelineState>>();
    PsoBuildPhaseCallbacks phases{};
    phases.compileAndStore = [native = ComPtr<ID3D12Device>(&device)](
        TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& out) {
        ComPtr<ID3D12RootSignature> root;
        return CreateOcclusionPipeline(*native.Get(), root, out) ? S_OK : E_FAIL;
    };
    phases.publish = [built](HRESULT hr, ComPtr<ID3D12PipelineState> pso, bool, bool) {
        if (SUCCEEDED(hr)) {
            *built = std::move(pso);
        }
    };
    PsoBuildExecutionOptions opts{};
    opts.waitTimeoutMs = 5000u;
    CHECK(secondCompiler->SubmitPhased(L"shared_device_post_release_oracle", phases, opts) == S_OK && *built);
    CHECK(second.Reset() == 0u &&
          secondCompiler->SubmitPhased(L"shared_device_final_release_oracle", std::move(phases), opts) ==
              HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS));
    std::puts("PASS: shared native PSO compiler published a native PSO after sibling release and shut down on final release");
    return true;
}

bool RunHwRtGpuOracle(ID3D12Device& device) noexcept {
    // 1. HWRT-2 RemapInstancesMain shader GPU check (T12).
    if (!RunHwRtRemapInstancesShaderGpuOracle(device)) {
        std::fputs("FAIL: HWRT-2 RemapInstancesMain GPU d3.y &= 0x0FFFFFFFu mask check failed\n", stderr);
        return false;
    }

    // 2. HWRT-3 ResolveConsoleBuffer projected slab + EmitPostbuildInfos GPU check (T12).
    if (!RunHwRtProjectedSlabResolveAndPostbuildGpuOracle(device)) {
        std::fputs("FAIL: HWRT-3 ResolveConsoleBuffer projected slab nativeBaseOffset / EmitPostbuildInfos GPU check failed\n", stderr);
        return false;
    }

    // 3. P1-M4 CardBufferHeapPool, AsSlabPool (256 B packing + standalone + reclaim),
    //    and SparseBuffer (Class::Positions 1 MiB demand paging + unmap).
    {
        auto& cardPool = pc_compat::memory::CardBufferHeapPool::Instance();
        static_cast<void>(cardPool.TrimEmptyHeaps(&device, 0u));

        std::vector<ComPtr<ID3D12Resource>> placed32m;
        for (int i = 0; i < 3; ++i) {
            ComPtr<ID3D12Resource> b;
            bool usedPlaced = false;
            if (FAILED(cardPool.CreatePlacedBuffer(
                    &device, 32ull * 1024ull * 1024ull,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COMMON,
                    pc_compat::memory::CardBufferBudgetPool::RayTracing,
                    b, &usedPlaced)) || !b || !usedPlaced) {
                std::fputs("FAIL: CardBufferHeapPool CreatePlacedBuffer(32 MiB) failed\n", stderr);
                return false;
            }
            placed32m.push_back(std::move(b));
        }
        const auto hpMid = cardPool.SnapshotStats(&device);
        if (hpMid.liveHeapCount < 2ull || hpMid.liveAllocatedBytes < 96ull * 1024ull * 1024ull) {
            std::fputs("FAIL: CardBufferHeapPool did not pack 3x32 MiB across 2x64 MiB heaps\n", stderr);
            return false;
        }
        placed32m.clear();
        const auto hpAfterDrop = cardPool.SnapshotStats(&device);
        if (hpAfterDrop.liveAllocatedBytes != 0ull || hpAfterDrop.liveHeapCount != 1ull ||
            hpAfterDrop.emptyHeapCount != 1ull) {
            std::fprintf(stderr,
                "FAIL: CardBufferHeapPool auto-release/1-spare mismatch alloc=%llu heaps=%llu empty=%llu\n",
                static_cast<unsigned long long>(hpAfterDrop.liveAllocatedBytes),
                static_cast<unsigned long long>(hpAfterDrop.liveHeapCount),
                static_cast<unsigned long long>(hpAfterDrop.emptyHeapCount));
            return false;
        }

        D3D12_FEATURE_DATA_TIGHT_ALIGNMENT tightAlignment{};
        if (SUCCEEDED(device.CheckFeatureSupport(D3D12_FEATURE_D3D12_TIGHT_ALIGNMENT,
                &tightAlignment, sizeof(tightAlignment))) &&
            tightAlignment.SupportTier >= D3D12_TIGHT_ALIGNMENT_TIER_1) {
            constexpr D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                D3D12_RESOURCE_FLAG_USE_TIGHT_ALIGNMENT;
            constexpr std::array<UINT64, 3> sizes{256ull, 1032ull, 16392ull};
            std::array<ComPtr<ID3D12Resource>, sizes.size()> buffers;
            UINT64 reportedBytes = 0ull;
            for (size_t i = 0u; i < sizes.size(); ++i) {
                bool placed = false;
                CHECK(SUCCEEDED(cardPool.CreatePlacedBuffer(&device, sizes[i], flags,
                    D3D12_RESOURCE_STATE_COMMON, memory::CardBufferBudgetPool::RayTracing,
                    buffers[i], &placed)) && placed && buffers[i]);
                auto desc = BufferDesc(sizes[i], flags);
                desc.Alignment = D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
                const auto info = device.GetResourceAllocationInfo(0u, 1u, &desc);
                CHECK(info.SizeInBytes != UINT64_MAX && info.Alignment &&
                    buffers[i]->GetGPUVirtualAddress() % info.Alignment == 0ull);
                reportedBytes += info.SizeInBytes;
            }
            constexpr UINT64 tileBytes = memory::CardBufferHeapPool::kStepBytes;
            auto tile = cardPool.AcquireTiles(&device, tileBytes, memory::CardBufferBudgetPool::Geometry);
            CHECK(tile && tile->OffsetBytes() % tileBytes == 0ull &&
                cardPool.SnapshotStats(&device).liveAllocatedBytes == reportedBytes + tileBytes);
            for (auto& buffer : buffers) buffer.Reset();
            CHECK(cardPool.SnapshotStats(&device).liveAllocatedBytes == tileBytes);
            tile.reset();
            CHECK(cardPool.SnapshotStats(&device).liveAllocatedBytes == 0ull);
            std::printf("PASS: CardBufferHeapPool tight buffers consumed %llu native bytes beside a 64 KiB tile\n",
                static_cast<unsigned long long>(reportedBytes));
        }

        pc_compat::memory::AsSlabPool asPool;
        std::vector<std::shared_ptr<pc_compat::memory::AsSlabPool::Lease>> blasLeases;
        for (int i = 0; i < 32; ++i) {
            auto lease = asPool.Allocate(&device, 16ull * 1024ull);
            if (!lease || !lease->Resource() || lease->IsStandalone() ||
                (lease->OffsetBytes() % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT) != 0ull ||
                (lease->GpuVa() % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT) != 0ull) {
                std::fputs("FAIL: AsSlabPool packed BLAS lease alignment/placement failed\n", stderr);
                return false;
            }
            blasLeases.push_back(std::move(lease));
        }
        auto standaloneLease = asPool.Allocate(&device, 3ull * 1024ull * 1024ull);
        const auto asMid = asPool.SnapshotStats();
        if (!standaloneLease || !standaloneLease->IsStandalone() ||
            asMid.liveSlabs != 1ull || asMid.packedLeaseCount != 32ull ||
            asMid.packedUsedBytes != 32ull * 16ull * 1024ull || asMid.standaloneCount != 1ull) {
            std::fprintf(stderr,
                "FAIL: AsSlabPool packing stats mismatch slabs=%llu packed=%llu bytes=%llu own=%llu\n",
                static_cast<unsigned long long>(asMid.liveSlabs),
                static_cast<unsigned long long>(asMid.packedLeaseCount),
                static_cast<unsigned long long>(asMid.packedUsedBytes),
                static_cast<unsigned long long>(asMid.standaloneCount));
            return false;
        }
        blasLeases.clear();
        standaloneLease.reset();
        asPool.TrimEmptySlabs(0u);
        const auto asEnd = asPool.SnapshotStats();
        if (asEnd.liveSlabs != 0ull || asEnd.packedLeaseCount != 0ull || asEnd.standaloneCount != 0ull) {
            std::fputs("FAIL: AsSlabPool did not release empty slabs cleanly\n", stderr);
            return false;
        }

        auto posBuf = pc_compat::memory::SparseBuffer::Create(
            &device, 16ull * 1024ull * 1024ull,
            pc_compat::memory::SparseBufferClass::Positions,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COMMON);
        if (!posBuf || !posBuf->Resource() || !posBuf->PinRange(0ull, 2ull * 1024ull * 1024ull)) {
            std::fputs("FAIL: SparseBuffer(Positions) creation/PinRange failed\n", stderr);
            return false;
        }
        if (!posBuf->IsHardwareFallback() && posBuf->MappedChunkCount() != 2ull) {
            std::fputs("FAIL: SparseBuffer(Positions) did not map exact 2 x 1 MiB chunks\n", stderr);
            return false;
        }
        posBuf->UnpinRange(0ull, 2ull * 1024ull * 1024ull);
        static_cast<void>(posBuf->UnmapIdleChunks(::GetTickCount64(), /*forceAllUnpinned=*/true));
        if (auto cq = pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(&device)) {
            static_cast<void>(cq->FlushAndWaitCpu());
        }
        if (!posBuf->IsHardwareFallback() && posBuf->MappedChunkCount() != 0ull) {
            std::fputs("FAIL: SparseBuffer(Positions) failed to unmap idle chunks\n", stderr);
            return false;
        }
        posBuf.reset();
        static_cast<void>(cardPool.TrimEmptyHeaps(&device, 0u));
        if (cardPool.SnapshotStats(&device).liveHeapCount != 0ull) {
            std::fputs("FAIL: CardBufferHeapPool TrimEmptyHeaps(0) left live heaps\n", stderr);
            return false;
        }
    }

    // Delayed consumer of a real one-instance TLAS: replace the same title AS
    // addresses, then prove that its specific BLAS slice survives recording and
    // queue execution, and becomes reusable only after the consumer fence.
    if (hwrt::IsHwRtActiveForDevice(&device)) {
        using Info = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION_DESC;
        using Header = D3D12_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER;
        constexpr UINT64 prefixBytes = sizeof(Header) + sizeof(UINT64);
        ComPtr<IUnknown> first, surviving;
        CHECK(CreateScarlettSiblingDevices(device, first, surviving));
        auto* const survivingScarlett = reinterpret_cast<ScarlettDevice*>(surviving.Get());
        ID3D12Device& hwrtDevice = *survivingScarlett->desktop.Get();
        hwrt::ReleaseHwRtResourcesForDevice(&hwrtDevice);
        PhysicalFixture physical; // only the command recording and empty registry are used.
        FamilyFixture fixture{hwrtDevice, physical};
        Queue writer, reader;
        CHECK(writer.Initialize(hwrtDevice, D3D12_COMMAND_LIST_TYPE_DIRECT) &&
              reader.Initialize(hwrtDevice, D3D12_COMMAND_LIST_TYPE_DIRECT));
        const auto* const api = BoxPcXsHwRtQueryApiV1();
        CHECK(api && api->buildBatched2);
        alignas(256) std::array<std::byte, 512u> titleKeys{};
        const UINT64 blasTitle = reinterpret_cast<UINT64>(titleKeys.data());
        const UINT64 tlasTitle = blasTitle + 256u;
        // Register the title key through the normal non-XMem path. The
        // existing build and readback still use the manager's real host TLAS.
        const auto ownerDesc = BufferDesc(256ull, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ComPtr<ID3D12Resource> titleOwner;
        CHECK(SUCCEEDED(CreateBuffer(hwrtDevice, D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, ownerDesc, titleOwner)));
        auto scarlettOwnerDesc = ownerDesc;
        scarlettOwnerDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(ownerDesc.Flags) | pc_compat::kScarlettResourceFlagRaytracingAccelerationStructure);
        auto titleRegistration = fixture.registry->Register(
            tlasTitle, ownerDesc.Width, titleOwner.Get(), &scarlettOwnerDesc);
        CHECK(titleRegistration.Valid());

        // A buffer alias has the same registered VA as the acceleration
        // structure. Only the latter may select this exact TLAS version.
        auto tlasBridge = std::make_shared<ScarlettDescriptorBridge>(&hwrtDevice, fixture.registry);
        tlasBridge->SetCpuCopyMirrorEnabled(true);
        std::array<ScarlettDescriptorBridge::CpuMirrorToken, 3> tlasTable{};
        const auto tableHandle = reinterpret_cast<UINT64>(tlasTable.data());
        D3D12_SHADER_RESOURCE_VIEW_DESC tableView{};
        tableView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        tableView.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
        tableView.RaytracingAccelerationStructure.Location = tlasTitle;
        CHECK(DescriptorBridgeTestAccess::InternTitleSrvToken(
            *tlasBridge, nullptr, &tableView, 0u, tlasTable[1]));
        tableView.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        tableView.Format = DXGI_FORMAT_R32_UINT;
        tableView.Buffer = {};
        tableView.Buffer.NumElements = 64u;
        CHECK(DescriptorBridgeTestAccess::InternTitleSrvToken(
            *tlasBridge, titleOwner.Get(), &tableView, 4u, tlasTable[2]));

        auto submit = [](Recording& r, Queue& q, UINT64& value) {
            bool executed = false;
            ID3D12CommandList* const native[]{r.list->desktop.Get()};
            std::vector<IUnknown*> refs{r.allocator.Get(), r.list->desktop.Get()};
            r.list->computeRecording.AppendSubmissionObjects(refs);
            for (const auto& res : r.list->transferResources) refs.push_back(res.Get());
            CHECK(SUCCEEDED(q.submission->ExecuteWithCompletion(1u, native, {}, &value, refs,
                      false, false, nullptr, &executed)) && executed && value);
            // Drop the wrapper entirely: only the submitted references, not
            // an accidentally live recording, can keep the old version alive.
            r.list.reset();
            r.allocator.Reset();
            return true;
        };
        auto wait = [&](Queue& q, UINT64 value) {
            const auto fence = q.submission->ReferenceCompletionFence();
            CHECK(fence && S_OK == WaitForFenceProgress(fence.Get(), value, 5000u, &hwrtDevice) &&
                  SUCCEEDED(q.submission->Wait(value)) && SUCCEEDED(q.submission->Collect()));
            return true;
        };
        auto recordProbe = [&](Recording& r, bool measure, UINT64 bytes, ComPtr<ID3D12Resource>& rb) {
            ComPtr<ID3D12GraphicsCommandList4> native;
            ComPtr<ID3D12Resource> output;
            D3D12_GPU_VIRTUAL_ADDRESS host = 0ull;
            const UINT64 copy = measure ? sizeof(Info) : prefixBytes;
            r.list->descriptors = tlasBridge;
            UINT64 resolved = UINT64_MAX;
            using binding_detail::ResolveTableTlasTitleVaFromHandle;
            CHECK(ResolveTableTlasTitleVaFromHandle(r.list.get(), tableHandle, 0u, resolved) && !resolved &&
                  !ResolveTableTlasTitleVaFromHandle(r.list.get(), tableHandle, 1u, resolved) &&
                  !ResolveTableTlasTitleVaFromHandle(r.list.get(), UINT64_MAX - 16u, 8u, resolved) &&
                  !ResolveTableTlasTitleVaFromHandle(r.list.get(), tableHandle, 16u, resolved) && !resolved &&
                  ResolveTableTlasTitleVaFromHandle(r.list.get(), tableHandle, 8u, resolved) && resolved == tlasTitle);
            CHECK(bytes >= copy && SUCCEEDED(r.list->desktop.As(&native)) &&
                  hwrt::ResolveTlasForShaderBind(&hwrtDevice, resolved, r.list->computeRecording, host) && host &&
                  SUCCEEDED(CreateBuffer(hwrtDevice, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        BufferDesc(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), output)) &&
                  SUCCEEDED(CreateBuffer(hwrtDevice, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                        BufferDesc(copy), rb)) &&
                  r.list->computeRecording.RetainExternalObject(output.Get()) &&
                  r.list->computeRecording.RetainExternalObject(rb.Get()));
            if (measure) {
                const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC post{
                    output->GetGPUVirtualAddress(), D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION};
                native->EmitRaytracingAccelerationStructurePostbuildInfo(&post, 1u, &host);
            } else {
                native->CopyRaytracingAccelerationStructure(output->GetGPUVirtualAddress(), host,
                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE);
            }
            const auto b = translated_detail::MakeTransitionBarrier(output.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            native->ResourceBarrier(1u, &b);
            native->CopyBufferRegion(rb.Get(), 0ull, output.Get(), 0ull, copy);
            return true;
        };
        auto readBytes = [](ID3D12Resource* rb, void* dst, size_t n) {
            void* p = nullptr;
            const D3D12_RANGE range{0u, n}, noWrite{};
            CHECK(rb && SUCCEEDED(rb->Map(0u, &range, &p)) && p);
            std::memcpy(dst, p, n);
            rb->Unmap(0u, &noWrite);
            return true;
        };
        auto build = [&](UINT id, UINT64& bytes) {
            Recording r;
            CHECK(r.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
            const D3D12_RAYTRACING_AABB aabb{float(id), 0.f, 0.f, float(id + 1u), 1.f, 1.f};
            hwrt::XboxGeometryDesc g{};
            g.kind = 1u;
            g.data[0] = 1u;
            g.data[1] = reinterpret_cast<UINT64>(&aabb);
            g.data[2] = sizeof(aabb);
            D3D12_RAYTRACING_INSTANCE_DESC inst{};
            inst.Transform[0][0] = inst.Transform[1][1] = inst.Transform[2][2] = 1.f;
            inst.InstanceID = id;
            inst.InstanceMask = 0xff;
            inst.AccelerationStructure = blasTitle;
            hwrt::XboxBatchedBuildDesc2 b[2]{};
            b[0].desc = {blasTitle, {1u, 0u, 1u, 0u, reinterpret_cast<UINT64>(&g)}, 0u, 0u};
            b[1].desc = {tlasTitle, {0u, 0u, 1u, 0u, reinterpret_cast<UINT64>(&inst)}, 0u, 0u};
            api->buildBatched2(r.list.get(), 2u, b);
            ComPtr<ID3D12Resource> rb;
            UINT64 point = 0ull;
            Info info{};
            CHECK(recordProbe(r, true, sizeof(info), rb) && r.Close() &&
                  submit(r, writer, point) && wait(writer, point) && readBytes(rb.Get(), &info, sizeof(info)));
            CHECK(info.NumBottomLevelAccelerationStructurePointers >= 1ull &&
                  info.SerializedSizeInBytes >= prefixBytes && info.SerializedSizeInBytes <= 16ull * 1024ull * 1024ull);
            bytes = info.SerializedSizeInBytes;
            return true;
        };
        auto firstBlasPointer = [&](ID3D12Resource* rb, UINT64& pointer) {
            struct Prefix { Header header; UINT64 first; } data{};
            static_assert(sizeof(data) == prefixBytes);
            CHECK(readBytes(rb, &data, sizeof(data)) &&
                  data.header.NumBottomLevelAccelerationStructurePointersAfterHeader >= 1ull && data.first);
            pointer = data.first;
            return true;
        };
        auto serializeNow = [&](UINT64 bytes, UINT64& pointer) {
            Recording r;
            ComPtr<ID3D12Resource> rb;
            UINT64 point = 0ull;
            CHECK(r.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT) && recordProbe(r, false, bytes, rb) &&
                  r.Close() && submit(r, writer, point) && wait(writer, point) && firstBlasPointer(rb.Get(), pointer));
            return true;
        };

        UINT64 bytesA = 0ull, bytesB = 0ull, bytesC = 0ull, pA = 0ull, pB = 0ull, pC = 0ull;
        CHECK(build(1u, bytesA) && serializeNow(bytesA, pA));

        auto bindForSurvivor = [&](UINT64& host) {
            scarlett_compute::ComputeCommandRecording recording;
            return hwrt::ResolveTlasForShaderBind(survivingScarlett->desktop.Get(), tlasTitle, recording, host);
        };
        UINT64 beforeRelease = 0ull, afterRelease = 0ull, retainedBlas = 0ull;
        CHECK(bindForSurvivor(beforeRelease) && beforeRelease && first.Reset() == 0u &&
              bindForSurvivor(afterRelease) && afterRelease == beforeRelease &&
              serializeNow(bytesA, retainedBlas) && retainedBlas == pA);

        const auto oneSlice = hwrt::SnapshotHwRtTelemetry().asSlabLiveBytes;
        CHECK(oneSlice != 0ull);
        Recording delayed;
        ComPtr<ID3D12Resource> rb;
        CHECK(delayed.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT) && recordProbe(delayed, false, bytesA, rb) &&
              delayed.Close() && build(2u, bytesB) && serializeNow(bytesB, pB) && pB != pA);
        for (UINT64 frame = 101; frame <= 110; ++frame) hwrt::NotifyHwRtFramePresented(frame);
        CHECK(hwrt::SnapshotHwRtTelemetry().asSlabLiveBytes == 2ull * oneSlice);

        GpuGate gate;
        UINT64 delayedPoint = 0ull, observed = 0ull;
        CHECK(SUCCEEDED(hwrtDevice.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.fence))) &&
              SUCCEEDED(reader.native->Wait(gate.fence.Get(), 1ull)) && submit(delayed, reader, delayedPoint));
        hwrt::NotifyHwRtFramePresented(120ull);
        CHECK(reader.submission->ReferenceCompletionFence()->GetCompletedValue() < delayedPoint &&
              hwrt::SnapshotHwRtTelemetry().asSlabLiveBytes == 2ull * oneSlice);
        CHECK(SUCCEEDED(gate.fence->Signal(1ull)) && wait(reader, delayedPoint) &&
              firstBlasPointer(rb.Get(), observed) && observed == pA &&
              hwrt::SnapshotHwRtTelemetry().asSlabLiveBytes == oneSlice);

        // At the same title VA, recreating a registration must not extend
        // the old TLAS lookup's lifetime. Only inspect host owner metadata.
        const auto beforeOwnerSwap = hwrt::SnapshotHwRtTelemetry().memory;
        CHECK(beforeOwnerSwap.ownersSampled && beforeOwnerSwap.activeAsEntries >= 2ull);
        hwrt::NotifyHwRtFramePresented(128ull);
        CHECK(hwrt::SnapshotHwRtTelemetry().memory.activeAsEntries == beforeOwnerSwap.activeAsEntries);
        const auto oldToken = titleRegistration.Token();
        static_cast<void>(titleRegistration.Reset());
        titleRegistration = fixture.registry->Register(
            tlasTitle, ownerDesc.Width, titleOwner.Get(), &scarlettOwnerDesc);
        CHECK(titleRegistration.Valid() && titleRegistration.Token() != oldToken);
        hwrt::NotifyHwRtFramePresented(192ull);
        const auto afterOwnerSwap = hwrt::SnapshotHwRtTelemetry().memory;
        CHECK(afterOwnerSwap.ownersSampled &&
              afterOwnerSwap.activeAsEntries + 1ull == beforeOwnerSwap.activeAsEntries);
        CHECK(build(3u, bytesC) && serializeNow(bytesC, pC) && pC == pA);
        std::puts("PASS: HWRT registered TLAS survived live ownership and retired on a new owner generation");
        std::puts("PASS: delayed TLAS retained its original serialized BLAS VA and slab bytes through the fence; exact slice reused afterward");

        // The preceding valid work created one BLAS and TLAS and has completed.
        // Exercise only the host metadata revoke, not a mapping or device fault.
        const auto beforeRevoke = hwrt::SnapshotHwRtTelemetry().memory;
        CHECK(beforeRevoke.ownersSampled && beforeRevoke.activeAsEntries >= 2ull);
        hwrt::NotifyHwRtRangeUnmapped(0ull, 65536ull);
        const auto afterEmptyRange = hwrt::SnapshotHwRtTelemetry().memory;
        CHECK(afterEmptyRange.ownersSampled &&
              afterEmptyRange.activeAsEntries == beforeRevoke.activeAsEntries);
        hwrt::NotifyHwRtRangeUnmapped(0ull, UINT64_MAX);
        const auto afterRevoke = hwrt::SnapshotHwRtTelemetry();
        CHECK(afterRevoke.memory.ownersSampled && afterRevoke.memory.activeAsEntries == 0ull);
        std::puts("PASS: HWRT full metadata invalidation revoked every title AS binding");
        CHECK(afterRevoke.initOk && surviving.Reset() == 0u && !hwrt::SnapshotHwRtTelemetry().initOk);
        std::puts("PASS: TLAS and serialized BLAS survived a sibling Scarlett device release; final release retired HWRT");
    } else {
        std::puts("SKIP: delayed TLAS slice test requires enabled DXR tier 1.1");
    }

    std::puts("PASS: HWRT GPU oracles (RemapInstances, ProjectedSlabResolve/Postbuild, CardBufferHeapPool/AsSlabPool/SparsePositions) verified");
    return true;
}

bool RunUmaUploadReplacementAccountingOracle(ID3D12Device& device)
{
    constexpr UINT64 kAccountedBytes = 64ull * 1024ull;
    std::array<std::byte, 256> source{};
    const auto budget = std::make_shared<PhysicalMemoryAccount>();
    const auto resolver = ScarlettSrvBackingResolver::Create(&device, nullptr);
    CHECK(resolver && budget);
    resolver->SetPhysicalAccount(budget);
    const auto matchesSource = [&](ID3D12Resource* resource) {
        if (!resource) return false;
        const D3D12_RANGE read{0u, source.size()};
        void* mapped = nullptr;
        if (FAILED(resource->Map(0u, &read, &mapped))) return false;
        const bool matches = mapped && std::memcmp(mapped, source.data(), source.size()) == 0;
        const D3D12_RANGE noWrite{0u, 0u};
        resource->Unmap(0u, &noWrite);
        return matches;
    };

    source.fill(std::byte{0x3A});
    ComPtr<ID3D12Resource> first;
    CHECK(SUCCEEDED(UploadBufferCacheTestAccess::GetUpload(*resolver, source.data(), source.size(), first)));
    CHECK(matchesSource(first.Get()) && resolver->LiveUmaBufferBytes() == kAccountedBytes &&
          budget->StagingBytes() == kAccountedBytes);

    source.fill(std::byte{0xB4});
    ComPtr<ID3D12Resource> replacement;
    CHECK(SUCCEEDED(UploadBufferCacheTestAccess::GetUpload(*resolver, source.data(), source.size(), replacement)));
    CHECK(matchesSource(replacement.Get()) && replacement.Get() != first.Get() &&
          resolver->LiveUmaBufferBytes() == kAccountedBytes && budget->StagingBytes() == 2ull * kAccountedBytes);
    first.Reset();
    (void)resolver->TrimUmaBuffersTo(kAccountedBytes);
    CHECK(budget->StagingBytes() == kAccountedBytes);
    replacement.Reset();

    source.fill(std::byte{0x7C});
    ComPtr<ID3D12Resource> uncached;
    CHECK(SUCCEEDED(UploadBufferCacheTestAccess::GetUpload(*resolver, source.data(), source.size(), uncached, true)));
    CHECK(matchesSource(uncached.Get()) && UploadBufferCacheTestAccess::CacheEmpty(*resolver) &&
          resolver->LiveUmaBufferBytes() == 0ull && budget->StagingBytes() == 0ull);

    ComPtr<ID3D12Resource> retry;
    CHECK(SUCCEEDED(UploadBufferCacheTestAccess::GetUpload(*resolver, source.data(), source.size(), retry)));
    CHECK(matchesSource(retry.Get()) && retry.Get() != uncached.Get() &&
          resolver->LiveUmaBufferBytes() == kAccountedBytes && budget->StagingBytes() == kAccountedBytes);
    retry.Reset();
    (void)resolver->TrimUmaBuffersTo(0ull);
    CHECK(UploadBufferCacheTestAccess::CacheEmpty(*resolver) &&
          resolver->LiveUmaBufferBytes() == 0ull && budget->StagingBytes() == 0ull);
    return true;
}

bool RunHwRtBatchInputValidationGpuOracle(ID3D12Device& device)
{
    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    constexpr HRESULT unreadable = HRESULT_FROM_WIN32(ERROR_NOACCESS);
    const auto* api = BoxPcXsHwRtQueryApiV1();
    CHECK(api && api->getPrebuildInfo && api->buildSingle && api->buildBatched2 && api->rehydrateBatched2);
    CHECK(api->rehydrateBatched2(nullptr, 0u, nullptr, nullptr) == S_OK);
    hwrt::ReleaseHwRtResourcesForDevice(&device);
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept { hwrt::ReleaseHwRtResourcesForDevice(&device); });

    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const size_t pageBytes = info.dwPageSize;
    auto* guard = static_cast<std::byte*>(
        VirtualAlloc(nullptr, 2u * pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(guard);
    const auto freeGuard = test_fixtures::MakeScopeExit([&]() noexcept { VirtualFree(guard, 0u, MEM_RELEASE); });
    std::byte* const inaccessible = guard + pageBytes;
    DWORD previous = 0;
    CHECK(VirtualProtect(inaccessible, pageBytes, PAGE_NOACCESS, &previous));

    PhysicalFixture physical;
    FamilyFixture fixture{device, physical};
    alignas(256) std::array<std::byte, 1024> asKeys{};
    const UINT64 blas = reinterpret_cast<UINT64>(asKeys.data());
    const UINT64 secondBlas = blas + 256ull;
    const UINT64 thirdBlas = secondBlas + 256ull;
    const UINT64 packedBlas = thirdBlas + 256ull;
    const UINT64 guestAabbs = reinterpret_cast<UINT64>(inaccessible);
    constexpr size_t offset = 64u;
    constexpr size_t stride = 32u;
    constexpr size_t aabbSpan = stride + sizeof(D3D12_RAYTRACING_AABB);
    std::array<std::byte, offset + aabbSpan> arena{};
    constexpr D3D12_RAYTRACING_AABB boxes[]{{0.f, 0.f, 0.f, 1.f, 1.f, 1.f}, {2.f, 2.f, 2.f, 4.f, 4.f, 4.f}};
    std::memcpy(arena.data() + offset, &boxes[0], sizeof(boxes[0]));
    std::memcpy(arena.data() + offset + stride, &boxes[1], sizeof(boxes[1]));
    ComPtr<ID3D12Resource> upload;
    CHECK(MakeUpload(device, arena, upload));
    const auto projected = fixture.registry->RegisterProjectedBuffer(guestAabbs, aabbSpan, upload.Get(), offset);
    CHECK(projected.Valid());
    // DXR ignores alpha in the four-channel vertex format. The guest view
    // has three 6-byte XYZ positions and no trailing alpha component.
    const std::array<uint16_t, 10> packedPositions{
        0u, 0u, 0u, 0x3C00u, 0u, 0u, 0u, 0x3C00u, 0u, 0xFFFFu};
    ComPtr<ID3D12Resource> packedUpload;
    CHECK(MakeUpload(device, std::as_bytes(std::span(packedPositions)), packedUpload));
    const UINT64 guestPackedVertices = guestAabbs + 128ull;
    const auto packedRegistration = fixture.registry->RegisterProjectedBuffer(
        guestPackedVertices, 18u, packedUpload.Get(), 0ull);
    CHECK(packedRegistration.Valid());

    hwrt::XboxGeometryDesc aabbs{1u, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE, {2ull, guestAabbs, stride}};
    const hwrt::XboxGeometryDesc* geometryPointers[]{&aabbs};
    const hwrt::XboxBuildDesc valid{blas, {1u, 0u, 1u, 1u, reinterpret_cast<UINT64>(geometryPointers)}, 0ull, 0ull};
    auto* shortBatch = reinterpret_cast<hwrt::XboxBuildDesc*>(inaccessible - sizeof(valid));
    std::memcpy(shortBatch, &valid, sizeof(valid));
    auto malformed = valid;
    malformed.inputs.descs = reinterpret_cast<UINT64>(inaccessible);
    std::array requests{valid, malformed};

    Recording replay;
    CHECK(replay.Open(fixture, type));
    CHECK(api->rehydrateBatched2(replay.list->desktop.Get(), 1u, &valid, nullptr) == E_INVALIDARG);
    const auto* const wrappedBatch = reinterpret_cast<const hwrt::XboxBuildDesc*>(UINTPTR_MAX - sizeof(valid) + 1u);
    CHECK(api->rehydrateBatched2(replay.list.get(), 1u, wrappedBatch, nullptr) == E_INVALIDARG);
    CHECK(api->rehydrateBatched2(replay.list.get(), UINT32_MAX, shortBatch, nullptr) == unreadable);
    CHECK(api->rehydrateBatched2(replay.list.get(), 2u, shortBatch, nullptr) == unreadable);
    CHECK(api->rehydrateBatched2(replay.list.get(), 2u, requests.data(), nullptr) == unreadable);
    malformed.inputs.descsLayout = 0u;
    CHECK(api->rehydrateBatched2(replay.list.get(), 1u, &malformed, nullptr) == unreadable);
    const auto* unreadableGeometry = reinterpret_cast<const hwrt::XboxGeometryDesc*>(inaccessible);
    malformed.inputs = {1u, 0u, 1u, 1u, reinterpret_cast<UINT64>(&unreadableGeometry)};
    CHECK(api->rehydrateBatched2(replay.list.get(), 1u, &malformed, nullptr) == unreadable);

    const auto rejectAabb = [&](UINT64 count, UINT64 step) {
        auto invalid = aabbs;
        invalid.data[0] = count;
        invalid.data[2] = step;
        malformed.inputs = {1u, 0u, 1u, 0u, reinterpret_cast<UINT64>(&invalid)};
        hwrt::XboxPrebuildInfo prebuild{};
        api->getPrebuildInfo(&malformed.inputs, nullptr, &prebuild);
        return prebuild.resultDataMaxSize == 256ull &&
            api->rehydrateBatched2(replay.list.get(), 1u, &malformed, nullptr) == E_INVALIDARG;
    };
    CHECK(rejectAabb(3ull, UINT64_MAX - 7ull)); // Last element span cannot be represented.
    CHECK(rejectAabb(D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE + 1ull, stride));
    CHECK(rejectAabb(2ull, stride + 1ull));
    const auto rejectBuild = [&](auto call, HRESULT expected = HRESULT_FROM_WIN32(ERROR_NOACCESS)) {
        Recording invalid;
        CHECK(invalid.Open(fixture, type));
        call(invalid.list.get());
        CHECK(ScarlettCommandList::Close(invalid.list.get()) == expected);
        return true;
    };
    const hwrt::XboxBatchedBuildDesc2 legalEntry{valid, 0u, 0u, nullptr, {}};
    auto* const shortBuild = reinterpret_cast<hwrt::XboxBatchedBuildDesc2*>(inaccessible - sizeof(legalEntry));
    std::memcpy(shortBuild, &legalEntry, sizeof(legalEntry));
    CHECK(rejectBuild([&](ScarlettCommandList* list) { api->buildBatched2(list, 2u, shortBuild); }));
    CHECK(rejectBuild([&](ScarlettCommandList* list) {
        api->buildSingle(list, reinterpret_cast<const hwrt::XboxBuildDesc*>(inaccessible), 0u, nullptr);
    }));
    // A malformed nonempty slot may not turn into a degenerate hitless
    // triangle or let the remaining valid geometry publish a partial BLAS.
    const hwrt::XboxGeometryDesc invalidTriangle{0u, 0u, {
        0ull, 0ull, 3ull << 32u, 0ull, guestPackedVertices, 6ull}};
    const hwrt::XboxGeometryDesc validTriangle{0u, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE, {
        0ull, static_cast<UINT64>(DXGI_FORMAT_R16G16B16A16_FLOAT) << 32u,
        3ull << 32u, 0ull, guestPackedVertices, 6ull}};
    const std::array mixed{invalidTriangle, validTriangle};
    auto invalidBlas = legalEntry;
    invalidBlas.desc.inputs = {1u, 0u, 2u, 0u, reinterpret_cast<UINT64>(mixed.data())};
    const auto builtBefore = hwrt::SnapshotHwRtTelemetry().blasBuilds;
    CHECK(rejectBuild([&](ScarlettCommandList* list) { api->buildBatched2(list, 1u, &invalidBlas); },
                      DXGI_ERROR_NOT_CURRENTLY_AVAILABLE));
    CHECK(hwrt::SnapshotHwRtTelemetry().blasBuilds == builtBefore);
    auto badPostbuild = legalEntry;
    badPostbuild.numPostbuildInfoDescs = 1u;
    badPostbuild.postbuildInfoDescs = reinterpret_cast<const hwrt::XboxPostbuildDesc*>(inaccessible);
    std::array buildRequests{legalEntry, badPostbuild};
    CHECK(rejectBuild([&](ScarlettCommandList* list) { api->buildBatched2(list, 2u, buildRequests.data()); }));
    auto* const shortPostbuild = reinterpret_cast<hwrt::XboxPostbuildDesc*>(
        inaccessible - 16u * sizeof(hwrt::XboxPostbuildDesc));
    std::memset(shortPostbuild, 0, 16u * sizeof(hwrt::XboxPostbuildDesc));
    badPostbuild.numPostbuildInfoDescs = 17u;
    badPostbuild.postbuildInfoDescs = shortPostbuild;
    CHECK(rejectBuild([&](ScarlettCommandList* list) { api->buildBatched2(list, 1u, &badPostbuild); }));
    hwrt::XboxPrebuildInfo prebuild{};
    api->getPrebuildInfo(&valid.inputs, nullptr, &prebuild);
    CHECK(prebuild.resultDataMaxSize > 256ull);
    hwrt::XboxBuildDesc emptyBlas{};
    emptyBlas.inputs.kind = 1u;
    std::vector<hwrt::XboxBuildDesc> largeBatch(4097u, emptyBlas);
    largeBatch.back() = valid;
    const auto beforeRehydrate = hwrt::SnapshotHwRtTelemetry().rehydrates;
    CHECK(api->rehydrateBatched2(replay.list.get(), static_cast<UINT>(largeBatch.size()),
        largeBatch.data(), nullptr) == S_OK);
    CHECK(hwrt::SnapshotHwRtTelemetry().rehydrates == beforeRehydrate + 1ull);

    // A 4-byte-aligned projection needs the GPU repacker before DXR can read
    // it. Leave the guest VA unreadable and put the final AABB in dispatch row 2.
    constexpr size_t wideStride = sizeof(D3D12_RAYTRACING_AABB);
    constexpr size_t wideCount = (16u * 1024u * 1024u) / wideStride + 1u;
    constexpr size_t wideBytes = wideCount * wideStride;
    constexpr size_t wideOffset = sizeof(uint32_t);
    auto* const wideKey = VirtualAlloc(nullptr, wideBytes, MEM_RESERVE, PAGE_NOACCESS);
    CHECK(wideKey);
    const auto freeWide = test_fixtures::MakeScopeExit([&]() noexcept { VirtualFree(wideKey, 0u, MEM_RELEASE); });
    std::vector<std::byte> wideArena(wideOffset + wideBytes);
    const float inactive = std::numeric_limits<float>::quiet_NaN();
    for (size_t i = 1u; i + 1u < wideCount; ++i) {
        std::memcpy(wideArena.data() + wideOffset + i * wideStride, &inactive, sizeof(inactive));
    }
    std::memcpy(wideArena.data() + wideOffset, &boxes[0], sizeof(boxes[0]));
    std::memcpy(wideArena.data() + wideOffset + wideBytes - wideStride, &boxes[1], sizeof(boxes[1]));
    ComPtr<ID3D12Resource> wideUpload;
    CHECK(MakeUpload(device, wideArena, wideUpload));
    const auto wideVa = reinterpret_cast<UINT64>(wideKey);
    const auto wideRegistration = fixture.registry->RegisterProjectedBuffer(
        wideVa, wideBytes, wideUpload.Get(), wideOffset);
    CHECK(wideRegistration.Valid());
    const hwrt::XboxGeometryDesc wideAabbs{1u, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE, {wideCount, wideVa, wideStride}};
    const auto* const wideGeometry = &wideAabbs;
    const hwrt::XboxBuildDesc wideBuild{blas, {1u, 0u, 1u, 1u, reinterpret_cast<UINT64>(&wideGeometry)}, 0ull, 0ull};
    const HRESULT wideHr = api->rehydrateBatched2(replay.list.get(), 1u, &wideBuild, nullptr);
    if (FAILED(wideHr)) std::printf("Wide projected AABB rehydrate failed hr=0x%08lX\n", wideHr);
    CHECK(wideHr == S_OK);
    CHECK(hwrt::SnapshotHwRtTelemetry().rehydrates == beforeRehydrate + 2ull);

    auto repeatedAabb = aabbs;
    repeatedAabb.data[2] = 0ull;
    auto repeatedBuild = valid;
    const auto* const repeatedGeometry = &repeatedAabb;
    repeatedBuild.inputs.descs = reinterpret_cast<UINT64>(&repeatedGeometry);
    // The same native AABB serves both primitive indices without stepping
    // into a second guest element.
    CHECK(api->rehydrateBatched2(replay.list.get(), 1u, &repeatedBuild, nullptr) == S_OK);
    CHECK(hwrt::SnapshotHwRtTelemetry().rehydrates == beforeRehydrate + 3ull);

    using Serialization = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION_DESC;
    constexpr UINT64 postBytes = sizeof(Serialization);
    // The UMA refresh may protect the title destination's physical page.
    // Give this GPU buffer its own address range, away from the test's stack.
    void* const postKey = VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(postKey);
    const auto freePost = test_fixtures::MakeScopeExit([&]() noexcept { VirtualFree(postKey, 0u, MEM_RELEASE); });
    ComPtr<ID3D12Resource> postOutput, readback;
    CHECK(SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
              BufferDesc(postBytes), postOutput)) &&
          SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(postBytes), readback)));
    const UINT64 postVa = reinterpret_cast<UINT64>(postKey);
    const auto postRegistration = fixture.registry->Register(postVa, postBytes, postOutput.Get());
    CHECK(postRegistration.Valid());
    const hwrt::XboxPostbuildDesc post{postVa, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION, 0u};
    // Only the final descriptor publishes. A truncated postbuild tail cannot
    // turn an apparently successful build into an untouched readback.
    std::array<hwrt::XboxPostbuildDesc, 17> postbuild{};
    postbuild.back() = post;
    auto cpuAabbs = aabbs;
    cpuAabbs.data[1] = reinterpret_cast<UINT64>(arena.data() + offset);
    const hwrt::XboxGeometryDesc* cpuGeometryPointers[]{&cpuAabbs};
    auto build = legalEntry;
    build.desc.destVa = secondBlas;
    build.desc.inputs.descs = reinterpret_cast<UINT64>(cpuGeometryPointers);
    build.desc.inputs.flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
    auto independent = legalEntry;
    independent.desc.destVa = thirdBlas;
    const auto& packedTriangles = validTriangle;
    auto packedBuild = legalEntry;
    packedBuild.desc.destVa = packedBlas;
    packedBuild.desc.inputs = {1u, 0u, 1u, 0u, reinterpret_cast<UINT64>(&packedTriangles)};
    auto refit = build;
    refit.desc.sourceVa = secondBlas;
    refit.desc.inputs.flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
    refit.numPostbuildInfoDescs = static_cast<UINT>(postbuild.size());
    refit.postbuildInfoDescs = postbuild.data();
    // Independent slab slices can build together. The in-place update and
    // its serialization query depend on the first writer. Both builds of the
    // updated BLAS also snapshot their CPU inputs into the batch upload page.
    const std::array slabBuilds{build, independent, packedBuild, refit};
    const auto beforeBuilds = hwrt::SnapshotHwRtTelemetry();
    api->buildBatched2(replay.list.get(), static_cast<UINT>(slabBuilds.size()), slabBuilds.data());
    const auto afterBuilds = hwrt::SnapshotHwRtTelemetry();
    const UINT64 expectedRefits = hwrt::IsHwRtRefitEnabledByEnv() ? 1u : 0u;
    CHECK(afterBuilds.blasBuilds - beforeBuilds.blasBuilds == slabBuilds.size() - expectedRefits &&
          afterBuilds.blasRefits - beforeBuilds.blasRefits == expectedRefits);

    const auto toSource = translated_detail::MakeTransitionBarrier(postOutput.Get(),
        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    replay.list->desktop->ResourceBarrier(1u, &toSource);
    replay.list->desktop->CopyBufferRegion(readback.Get(), 0ull, postOutput.Get(), 0ull, postBytes);
    CHECK(replay.list->computeRecording.RetainExternalObject(readback.Get()));
    Queue producer;
    UINT64 fence = 0ull;
    CHECK(producer.Initialize(device, type) && replay.Close() && SUCCEEDED(replay.Submit(producer, {}, fence)) &&
          fence != 0ull && SUCCEEDED(producer.submission->Wait(fence)));
    void* value = nullptr;
    const D3D12_RANGE readRange{0u, postBytes}, noWrite{};
    CHECK(SUCCEEDED(readback->Map(0u, &readRange, &value)) && value);
    Serialization result{};
    std::memcpy(&result, value, sizeof(result));
    readback->Unmap(0u, &noWrite);
    CHECK(result.SerializedSizeInBytes > 0u && result.NumBottomLevelAccelerationStructurePointers == 0u);

    // The aligned AABB projection needs no sanitize buffer. Count only the
    // retained native scratch pages for these two otherwise identical builds.
    ComPtr<ID3D12Device5> rayDevice;
    CHECK(SUCCEEDED(device.QueryInterface(IID_PPV_ARGS(&rayDevice))));
    D3D12_RAYTRACING_GEOMETRY_DESC hostAabbs{};
    hostAabbs.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
    hostAabbs.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    hostAabbs.AABBs.AABBCount = 2ull;
    hostAabbs.AABBs.AABBs = {upload->GetGPUVirtualAddress() + offset, stride};
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS hostInputs{};
    hostInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    hostInputs.NumDescs = 1u;
    hostInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    hostInputs.pGeometryDescs = &hostAabbs;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO hostPrebuild{};
    rayDevice->GetRaytracingAccelerationStructurePrebuildInfo(&hostInputs, &hostPrebuild);
    CHECK(hostPrebuild.ResultDataMaxSizeInBytes != 0ull);
    const UINT64 sliceBytes = ((std::max)(hostPrebuild.ScratchDataSizeInBytes, 256ull) + 255ull) & ~255ull;
    const UINT64 scratchPageBytes = std::bit_ceil((std::max)(sliceBytes, 65536ull));
    Recording scratchBatch;
    CHECK(scratchBatch.Open(fixture, type));
    std::array scratchBuilds{legalEntry, legalEntry};
    scratchBuilds[0].desc.destVa = secondBlas;
    scratchBuilds[1].desc.destVa = thirdBlas;
    api->buildBatched2(scratchBatch.list.get(), static_cast<UINT>(scratchBuilds.size()), scratchBuilds.data());
    std::vector<IUnknown*> retained;
    scratchBatch.list->computeRecording.AppendSubmissionObjects(retained);
    const auto scratchPages = std::count_if(retained.begin(), retained.end(), [](IUnknown* object) {
        ComPtr<ID3D12Resource> resource;
        return SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&resource))) &&
            (resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u;
    });
    CHECK(scratchPages == (sliceBytes <= scratchPageBytes / 2ull ? 1 : 2));
    CHECK(scratchBatch.Close() && SUCCEEDED(scratchBatch.Submit(producer, {}, fence)) &&
          SUCCEEDED(producer.submission->Wait(fence)));
    CHECK(SUCCEEDED(scratchBatch.Submit(producer, {}, fence)) && SUCCEEDED(producer.submission->Wait(fence)) &&
          SUCCEEDED(device.GetDeviceRemovedReason()));
    std::puts("PASS: HWRT rejects malformed batches and completes projected AABB builds, refit, and serialization");
    return true;
}

bool RunHwRtCompactionGpuOracle(ID3D12Device& device)
{
    hwrt::ReleaseHwRtResourcesForDevice(&device);
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept { hwrt::ReleaseHwRtResourcesForDevice(&device); });
    PhysicalFixture physical;
    FamilyFixture fixture{device, physical};
    Queue direct;
    CHECK(direct.Initialize(device, D3D12_COMMAND_LIST_TYPE_DIRECT));
    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u,
            D3D12_COMMAND_LIST_TYPE_DIRECT, direct.native, {}}, ScarlettCommandQueue::Release);
    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(device.CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    UINT64 value = 0u;
    const auto submit = [&](Recording& recording) {
        void* const lists[]{recording.list.get()};
        ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
        ++value;
        const HRESULT signal = ScarlettCommandQueue::Signal(queue.get(), fence.Get(), value);
        const HRESULT wait = SUCCEEDED(signal) ? WaitForFenceProgress(fence.Get(), value, 5000u, &device) : signal;
        const UINT64 submitted = recording.list->translatedSubmitValue;
        if (FAILED(signal) || wait != S_OK || submitted == 0u) {
            const auto telemetry = hwrt::SnapshotHwRtTelemetry();
            std::printf("HWRT submit signal=0x%08lX wait=0x%08lX device=0x%08lX marker=%llu ready=%u initFails=%llu\n",
                static_cast<unsigned long>(signal), static_cast<unsigned long>(wait),
                static_cast<unsigned long>(device.GetDeviceRemovedReason()),
                static_cast<unsigned long long>(submitted), telemetry.initOk ? 1u : 0u,
                static_cast<unsigned long long>(telemetry.initFails));
        }
        CHECK(SUCCEEDED(signal) && wait == S_OK && submitted != 0u);
        return true;
    };

    constexpr UINT flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    constexpr UINT triangles = 2048u;
    std::vector<std::array<float, 3u>> vertices;
    vertices.reserve(triangles * 3u);
    for (UINT i = 0; i < triangles; ++i) {
        const float x = static_cast<float>(i % 64u) * 2.f;
        const float y = static_cast<float>(i / 64u) * 2.f;
        vertices.insert(vertices.end(), {{x, y, 0.f}, {x + 1.f, y, 0.f}, {x, y + 1.f, 0.f}});
    }
    hwrt::XboxGeometryDesc geometry{};
    geometry.flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geometry.data[1] = UINT64(DXGI_FORMAT_R32G32B32_FLOAT) << 32u;
    geometry.data[2] = UINT64(vertices.size()) << 32u;
    geometry.data[4] = reinterpret_cast<UINT64>(vertices.data());
    geometry.data[5] = sizeof(vertices.front());
    wchar_t triangleMode[2]{};
    const bool captureTriangles = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_HWRT_TRIANGLES",
        triangleMode, _countof(triangleMode)) == 1u && triangleMode[0] == L'1';
    // The first geometry reads a GPU-written matrix through a projected
    // window. The title mirror deliberately holds a different nonzero matrix.
    constexpr UINT64 matrixOrigin = 64ull;
    constexpr UINT64 matrixOffset = 16ull;
    constexpr UINT64 matrixNativeOffset = matrixOrigin + matrixOffset;
    const std::array gpuMatrix{2.f, 0.f, 1.f, 100.f,
        0.f, 3.f, 0.f, 200.f, 1.f, 0.f, 1.f, 300.f};
    void* matrixPage = nullptr;
    const auto freeMatrixPage = test_fixtures::MakeScopeExit([&]() noexcept {
        if (matrixPage) VirtualFree(matrixPage, 0u, MEM_RELEASE);
    });
    ComPtr<ID3D12Resource> matrixBuffer, matrixUpload;
    ScarlettResourceAddressRegistry::Registration matrixBinding;
    if (captureTriangles) {
        matrixPage = VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        const std::array staleMatrix{1.f, 0.f, 0.f, -10.f,
            0.f, 1.f, 0.f, -20.f, 0.f, 0.f, 1.f, -30.f};
        CHECK(matrixPage && SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_COMMON, BufferDesc(matrixNativeOffset + sizeof(gpuMatrix)), matrixBuffer)) &&
            MakeUpload(device, std::as_bytes(std::span(gpuMatrix)), matrixUpload));
        std::memcpy(static_cast<std::byte*>(matrixPage) + matrixOffset, staleMatrix.data(), sizeof(staleMatrix));
        const auto matrixVa = reinterpret_cast<UINT64>(matrixPage);
        matrixBinding = fixture.registry->RegisterProjectedBuffer(
            matrixVa, matrixOffset + sizeof(gpuMatrix), matrixBuffer.Get(), matrixOrigin);
        CHECK(matrixBinding.Valid());
        geometry.data[0] = matrixVa + matrixOffset;
    }
    // The second geometry uses tightly packed half3 positions and the geometry
    // transform, independently of the TLAS instance transform and InstanceID.
    alignas(4) const std::array<uint16_t, 9> packedVertices{
        0x3c00, 0x4000, 0x4200, 0x4000, 0x4000, 0x4500, 0x3c00, 0x4200, 0x4500};
    alignas(16) const float geometryTransform[12]{1.f, 0.f, 0.f, 10.f,
        0.f, 1.f, 0.f, 20.f, 0.f, 0.f, 1.f, 30.f};
    auto packedGeometry = geometry;
    packedGeometry.data[0] = reinterpret_cast<UINT64>(geometryTransform);
    packedGeometry.data[1] = UINT64(DXGI_FORMAT_R16G16B16A16_FLOAT) << 32u;
    packedGeometry.data[2] = 3ull << 32u;
    packedGeometry.data[4] = reinterpret_cast<UINT64>(packedVertices.data());
    packedGeometry.data[5] = 6ull;
    const std::array geometries{geometry, packedGeometry};
    alignas(256) std::array<std::byte, 1792u> title{};
    const UINT64 blas = reinterpret_cast<UINT64>(title.data());
    const UINT64 tlas = blas + 256u, fullCopy = blas + 512u, compactBlas = blas + 768u;
    const UINT64 compactTlas = blas + 1024u, fromCompactBlas = blas + 1280u;
    D3D12_RAYTRACING_INSTANCE_DESC instance{};
    instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1.f;
    instance.Transform[2][3] = 9.f;
    instance.InstanceMask = 0xffu;
    instance.InstanceID = 41u;
    instance.AccelerationStructure = blas;
    hwrt::XboxBatchedBuildDesc2 builds[2]{};
    builds[0].desc = {blas, {1u, flags, captureTriangles ? 2u : 1u, 0u,
        reinterpret_cast<UINT64>(geometries.data())}, 0u, 0u};
    builds[1].desc = {tlas, {0u, flags, 1u, 0u, reinterpret_cast<UINT64>(&instance)}, 0u, 0u};
    const auto* api = BoxPcXsHwRtQueryApiV1();
    CHECK(api && api->buildBatched2 && api->copyAs);
    Recording source;
    CHECK(source.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    if (captureTriangles) {
        // Model an earlier GPU writer that is visible to this recording, but
        // has not yet published native ownership at submission.
        auto* const list = source.list.get();
        auto toDest = translated_detail::MakeTransitionBarrier(matrixBuffer.Get(),
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->desktop->ResourceBarrier(1u, &toDest);
        list->desktop->CopyBufferRegion(matrixBuffer.Get(), matrixNativeOffset, matrixUpload.Get(), 0ull,
            sizeof(gpuMatrix));
        std::swap(toDest.Transition.StateBefore, toDest.Transition.StateAfter);
        list->desktop->ResourceBarrier(1u, &toDest);
        RecordListDeferredGpuWriteRange(&device, list, list->bindingIdentity, list->recordingGeneration,
            matrixBuffer.Get(), matrixNativeOffset, matrixNativeOffset + sizeof(gpuMatrix));
        CHECK(HasListDeferredGpuWriteOverlap(list, list->bindingIdentity, list->recordingGeneration,
                  matrixBuffer.Get(), matrixNativeOffset, sizeof(gpuMatrix)) &&
              !GpuWrittenResourceTracker::Instance().IsRangeWritten(
                  matrixBuffer.Get(), matrixNativeOffset, sizeof(gpuMatrix)));
    }
    api->buildBatched2(source.list.get(), 2u, builds);
    CHECK(source.Close() && submit(source));
    const auto bytesBefore = hwrt::SnapshotHwRtTelemetry().asSlabLiveBytes;
    CHECK(bytesBefore != 0u);

    // A signaled fence alone still permits a replay of the producer.
    Recording early;
    CHECK(early.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    api->copyAs(early.list.get(), fullCopy, blas, 1u);
    CHECK(hwrt::SnapshotHwRtTelemetry().asSlabLiveBytes == 2u * bytesBefore);
    CHECK(early.Close() && submit(early));
    // Replay through the normal title queue, then destroy the source recording.
    CHECK(submit(source));
    source.list.reset();
    CHECK(SUCCEEDED(queue->submission.Collect()));

    Recording copy;
    CHECK(copy.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    api->copyAs(copy.list.get(), compactBlas, blas, 1u);
    api->copyAs(copy.list.get(), compactTlas, tlas, 1u);
    const auto compactBytes = hwrt::SnapshotHwRtTelemetry().asSlabLiveBytes - 2u * bytesBefore;
    CHECK(compactBytes > 0u && compactBytes <= bytesBefore);
    instance.AccelerationStructure = compactBlas;
    builds[1].desc.destVa = fromCompactBlas;
    builds[1].desc.inputs.flags = 0u;
    api->buildBatched2(copy.list.get(), 1u, &builds[1]);

    struct DecodedTlas {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_TOOLS_VISUALIZATION_HEADER header;
        D3D12_RAYTRACING_INSTANCE_DESC instance;
    };
    static_assert(sizeof(DecodedTlas) == 72u);
    constexpr UINT64 decodeStride = 256u;
    ComPtr<ID3D12GraphicsCommandList4> native;
    ComPtr<ID3D12Resource> decoded, readback;
    CHECK(SUCCEEDED(copy.list->desktop.As(&native)) &&
        SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            BufferDesc(3u * decodeStride, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), decoded)) &&
        SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
            BufferDesc(3u * decodeStride), readback)));
    const std::array keys{tlas, compactTlas, fromCompactBlas};
    std::array<UINT64, keys.size()> addresses{};
    for (size_t i = 0u; i < keys.size(); ++i) {
        CHECK(hwrt::ResolveTlasForShaderBind(&device, keys[i], copy.list->computeRecording, addresses[i]));
        native->CopyRaytracingAccelerationStructure(decoded->GetGPUVirtualAddress() + i * decodeStride,
            addresses[i], D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_VISUALIZATION_DECODE_FOR_TOOLS);
    }
    const auto toCopy = translated_detail::MakeTransitionBarrier(decoded.Get(),
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    native->ResourceBarrier(1u, &toCopy);
    native->CopyBufferRegion(readback.Get(), 0u, decoded.Get(), 0u, 3u * decodeStride);
    const auto toCommon = translated_detail::MakeTransitionBarrier(decoded.Get(),
        D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    native->ResourceBarrier(1u, &toCommon);
    CHECK(copy.Close() && submit(copy) && addresses[0] != addresses[1]);
    void* mapped = nullptr;
    const D3D12_RANGE read{0u, 3u * decodeStride}, noWrite{};
    CHECK(SUCCEEDED(readback->Map(0u, &read, &mapped)) && mapped);
    std::array<DecodedTlas, keys.size()> results{};
    for (size_t i = 0u; i < keys.size(); ++i) {
        std::memcpy(&results[i], static_cast<const std::byte*>(mapped) + i * decodeStride, sizeof(DecodedTlas));
    }
    readback->Unmap(0u, &noWrite);
    for (const auto& result : results) {
        CHECK(result.header.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL &&
            result.header.NumDescs == 1u && result.instance.InstanceID == instance.InstanceID &&
            result.instance.InstanceMask == instance.InstanceMask && result.instance.Transform[2][3] == 9.f &&
            result.instance.AccelerationStructure);
    }
    CHECK(results[0].instance.AccelerationStructure == results[1].instance.AccelerationStructure &&
        results[0].instance.AccelerationStructure != results[2].instance.AccelerationStructure);

    // Independently measure the native source. A driver may report a compact
    // size equal to its full one, so compare the actual lease to the query.
    Recording measure;
    CHECK(measure.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    D3D12_GPU_VIRTUAL_ADDRESS sourceTlas = 0ull;
    // The DXR probe records directly on the native list. Register its GPU
    // dependencies so the wrapper retains them and recognizes the work at submit.
    CHECK(SUCCEEDED(measure.list->desktop.As(&native)) &&
        measure.list->computeRecording.RetainExternalObject(decoded.Get()) &&
        measure.list->computeRecording.RetainExternalObject(readback.Get()) &&
        hwrt::ResolveTlasForShaderBind(&device, tlas, measure.list->computeRecording, sourceTlas) &&
        sourceTlas == addresses[0]);
    const D3D12_GPU_VIRTUAL_ADDRESS sources[]{results[0].instance.AccelerationStructure, sourceTlas};
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC post{
        decoded->GetGPUVirtualAddress(), D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE};
    const auto toUav = translated_detail::MakeTransitionBarrier(decoded.Get(),
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    native->ResourceBarrier(1u, &toUav);
    native->EmitRaytracingAccelerationStructurePostbuildInfo(&post, 2u, sources);
    native->ResourceBarrier(1u, &toCopy);
    UINT64 measured[2]{};
    native->CopyBufferRegion(readback.Get(), 0u, decoded.Get(), 0u, sizeof(measured));
    CHECK(measure.Close() && submit(measure));
    const D3D12_RANGE readSizes{0u, sizeof(measured)};
    CHECK(SUCCEEDED(readback->Map(0u, &readSizes, &mapped)) && mapped);
    std::memcpy(measured, mapped, sizeof(measured));
    readback->Unmap(0u, &noWrite);
    constexpr UINT64 alignment = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
    CHECK(measured[0] && measured[1] && compactBytes == ((measured[0] + alignment - 1u) & ~(alignment - 1u)));
    if (captureTriangles) {
        Recording snapshots;
        CHECK(snapshots.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
        constexpr UINT64 packedBytes = 2ull * sizeof(uint32_t) + (triangles + 1ull) * 9ull * sizeof(float);
        constexpr UINT64 instanceBytes = sizeof(uint32_t);
        ComPtr<ID3D12Resource> triangleReadback;
        CHECK(SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
            BufferDesc(packedBytes + keys.size() * instanceBytes), triangleReadback)));
        CHECK(snapshots.list->computeRecording.RetainExternalObject(triangleReadback.Get()));
        ID3D12Resource* triangleResource = nullptr;
        std::array<hwrt::NativeTlasBinding, keys.size()> triangleBindings{};
        const auto readRange = [&](const hwrt::NativeBlasGeometryView& view, UINT64 to) {
            const auto barrier = translated_detail::MakeTransitionBarrier(view.resource,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            snapshots.list->desktop->ResourceBarrier(1u, &barrier);
            snapshots.list->desktop->CopyBufferRegion(triangleReadback.Get(), to,
                view.resource, view.firstByte, view.byteSize);
            const auto restore = translated_detail::MakeTransitionBarrier(view.resource,
                D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            snapshots.list->desktop->ResourceBarrier(1u, &restore);
        };
        for (size_t i = 0; i < keys.size(); ++i) {
            auto& binding = triangleBindings[i];
            CHECK(hwrt::ResolveTlasForShaderBind(
                &device, keys[i], snapshots.list->computeRecording, binding));
            CHECK(binding.gpuVa == addresses[i] && binding.triangleInstancesGpuVa &&
                binding.triangleInstances.resource && binding.triangleInstances.byteSize == instanceBytes);
            readRange(binding.triangleInstances, packedBytes + i * instanceBytes);
            for (const auto& view : binding.triangleBlases) {
                CHECK(view.resource && view.byteSize == packedBytes);
                if (!triangleResource) {
                    triangleResource = view.resource;
                    readRange(view, 0ull);
                }
                CHECK(view.resource == triangleResource);
            }
        }
        CHECK(triangleResource && snapshots.Close() && submit(snapshots));
        const D3D12_RANGE bytesRead{0u, packedBytes + keys.size() * instanceBytes};
        CHECK(SUCCEEDED(triangleReadback->Map(0u, &bytesRead, &mapped)) && mapped);
        const auto* bytes = static_cast<const std::byte*>(mapped);
        std::array<uint32_t, 2> offsets{};
        std::array<uint32_t, keys.size()> ordinals{};
        std::array<float, 9> first{}, last{};
        std::memcpy(offsets.data(), bytes, sizeof(offsets));
        std::memcpy(first.data(), bytes + sizeof(offsets), sizeof(first));
        std::memcpy(last.data(), bytes + packedBytes - sizeof(last), sizeof(last));
        std::memcpy(ordinals.data(), bytes + packedBytes, sizeof(ordinals));
        triangleReadback->Unmap(0u, &noWrite);
        CHECK(offsets[0] == sizeof(offsets) && offsets[1] == packedBytes - sizeof(last));
        CHECK((first == std::array{100.f, 200.f, 300.f, 102.f, 200.f, 301.f, 100.f, 203.f, 300.f}));
        CHECK((last == std::array{11.f, 22.f, 33.f, 12.f, 22.f, 35.f, 11.f, 23.f, 35.f}));
        for (size_t i = 0; i < keys.size(); ++i) {
            CHECK(ordinals[i] < triangleBindings[i].triangleBlases.size() &&
                triangleBindings[i].triangleBlases[ordinals[i]].resource == triangleResource);
        }
        std::puts("PASS: real FP32 and tightly packed half3 HWRT positions, CPU and GPU transforms, and compact remap");
    }

    // Unrelated active TLAS builds cannot invalidate this address-only TLAS.
    // Advance farther than the old 64-frame rule while honoring its old
    // 8 ms spacing, then prove explicit XMem invalidation still takes effect.
    Recording lifetime;
    CHECK(lifetime.Open(fixture, D3D12_COMMAND_LIST_TYPE_DIRECT));
    constexpr UINT64 liveFrames = 87ull;
    hwrt::XboxBatchedBuildDesc2 unrelated{};
    unrelated.desc = {blas + 1536u, {0u, 0u, 0u, 0u, 0u}, 0u, 0u};
    // Only an explicit null SRV selects the empty sentinel. The same nonzero
    // key must start resolving once its real zero-instance TLAS is built.
    auto& recording = lifetime.list->computeRecording;
    const auto beforeUnrelated = hwrt::SnapshotHwRtTelemetry();
    D3D12_GPU_VIRTUAL_ADDRESS sentinel = 0ull, resolved = UINT64_MAX;
    CHECK(hwrt::ResolveTlasForShaderBind(&device, 0ull, recording, sentinel) && sentinel);
    CHECK(!hwrt::ResolveTlasForShaderBind(&device, unrelated.desc.destVa, recording, resolved) && !resolved);
    resolved = sentinel;
    CHECK(!hwrt::ResolveTlasForShaderBind(&device, blas, recording, resolved) && !resolved);
    ULONGLONG previousTick = GetTickCount64();
    for (UINT64 frame = 1ull; frame <= liveFrames; ++frame) {
        api->buildBatched2(lifetime.list.get(), 1u, &unrelated);
        while (GetTickCount64() - previousTick < 8ull) Sleep(1u);
        hwrt::NotifyHwRtFramePresented(frame);
        previousTick = GetTickCount64();
    }
    CHECK(hwrt::ResolveTlasForShaderBind(&device, unrelated.desc.destVa, recording, resolved) &&
        resolved && resolved != sentinel);
    CHECK(hwrt::ResolveTlasForShaderBind(&device, tlas, recording, resolved) && resolved == addresses[0]);
    hwrt::NotifyHwRtRangeUnmapped(tlas, 256ull);
    CHECK(!hwrt::ResolveTlasForShaderBind(&device, tlas, recording, resolved) && !resolved);
    const auto afterUnrelated = hwrt::SnapshotHwRtTelemetry();
    CHECK(afterUnrelated.tlasBuilds - beforeUnrelated.tlasBuilds == liveFrames &&
        afterUnrelated.bindHits - beforeUnrelated.bindHits == 2u &&
        afterUnrelated.bindDummyFallback - beforeUnrelated.bindDummyFallback == 1u &&
        afterUnrelated.bindFails - beforeUnrelated.bindFails == 3u);
    CHECK(lifetime.Close() && submit(lifetime));
    std::puts("PASS: address-only TLAS survived unrelated active builds and retired on explicit unmap");
    std::printf("PASS: HWRT replay gate used %llu B before retirement and compact BLAS used %llu B afterward; TLAS decode and BLAS remap verified\n",
        static_cast<unsigned long long>(bytesBefore), static_cast<unsigned long long>(compactBytes));
    return true;
}

bool RunHwRtIndexedRefitGpuOracle(ID3D12Device& device, const char* compilerPath)
{
    hwrt::ReleaseHwRtResourcesForDevice(&device);
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept { hwrt::ReleaseHwRtResourcesForDevice(&device); });
    const HMODULE compiler = LoadLibraryExA(compilerPath, nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    CHECK(compiler);
    const auto releaseCompiler = test_fixtures::MakeScopeExit([&]() noexcept { FreeLibrary(compiler); });
    const auto createCompiler = std::bit_cast<DxcCreateInstanceProc>(GetProcAddress(compiler, "DxcCreateInstance"));
    ComPtr<IDxcCompiler3> dxc;
    CHECK(createCompiler && SUCCEEDED(createCompiler(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc))));
    static constexpr char shader[] = R"(
        RaytracingAccelerationStructure scene : register(t0);
        RWByteAddressBuffer result : register(u0);
        [numthreads(2,1,1)] void main(uint3 id : SV_DispatchThreadID) {
            RayDesc ray;
            ray.Origin = float3(0.25 + 4 * id.x, 0.25, 0);
            ray.Direction = float3(0, 0, 1);
            ray.TMin = 0;
            ray.TMax = 20;
            RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
            query.TraceRayInline(scene, RAY_FLAG_NONE, 255, ray);
            while (query.Proceed()) {}
            result.Store(id.x * 4, query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ?
                asuint(query.CommittedRayT()) : 0);
        })";
    const DxcBuffer source{shader, sizeof(shader) - 1u, DXC_CP_UTF8};
    LPCWSTR args[]{L"-E", L"main", L"-T", L"cs_6_5"};
    ComPtr<IDxcResult> compiled;
    ComPtr<IDxcBlob> bytecode;
    HRESULT compileStatus = E_FAIL;
    CHECK(SUCCEEDED(dxc->Compile(&source, args, _countof(args), nullptr, IID_PPV_ARGS(&compiled))) &&
        SUCCEEDED(compiled->GetStatus(&compileStatus)) && SUCCEEDED(compileStatus) &&
        SUCCEEDED(compiled->GetResult(bytecode.GetAddressOf())));

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{_countof(params), params, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const auto serialize = std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature"));
    ComPtr<ID3DBlob> encoded;
    ComPtr<ID3D12RootSignature> root;
    CHECK(serialize && SUCCEEDED(serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &encoded, nullptr)) &&
        SUCCEEDED(device.CreateRootSignature(0u, encoded->GetBufferPointer(), encoded->GetBufferSize(), IID_PPV_ARGS(&root))));
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode->GetBufferPointer(), bytecode->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pipeline;
    CHECK(SUCCEEDED(device.CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pipeline))));

    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    using Distances = std::array<float, 2u>;
    ComPtr<ID3D12Resource> output, readback;
    CHECK(SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
              BufferDesc(sizeof(Distances), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), output)) &&
          SUCCEEDED(CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
              BufferDesc(sizeof(Distances)), readback)));
    PhysicalFixture physical;
    FamilyFixture fixture{device, physical};
    Queue queue;
    CHECK(queue.Initialize(device, type));
    const auto* api = BoxPcXsHwRtQueryApiV1();
    CHECK(api && api->buildBatched2);

    alignas(256) std::array<std::byte, 512u> titleAs{};
    const auto blas = reinterpret_cast<UINT64>(titleAs.data());
    const auto tlas = blas + 256u;
    std::array<std::array<float, 3u>, 6u> vertices{{
        {0.f, 0.f, 5.f}, {1.f, 0.f, 5.f}, {0.f, 1.f, 5.f},
        {4.f, 0.f, 5.f}, {5.f, 0.f, 5.f}, {4.f, 1.f, 5.f}}};
    const std::array<uint16_t, 3u> original{0u, 1u, 2u}, equal{0u, 1u, 2u}, changed{3u, 4u, 5u};
    hwrt::XboxGeometryDesc geometry{};
    geometry.flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geometry.data[1] = (UINT64{DXGI_FORMAT_R32G32B32_FLOAT} << 32u) | DXGI_FORMAT_R16_UINT;
    geometry.data[2] = (UINT64{vertices.size()} << 32u) | original.size();
    geometry.data[4] = reinterpret_cast<UINT64>(vertices.data());
    geometry.data[5] = sizeof(vertices.front());
    D3D12_RAYTRACING_INSTANCE_DESC instance{};
    instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1.f;
    instance.InstanceMask = 255u;
    instance.AccelerationStructure = blas;

    const auto buildAndTrace = [&](const auto& indices, bool update, bool refit, Distances expected) {
        geometry.data[3] = reinterpret_cast<UINT64>(indices.data());
        hwrt::XboxBatchedBuildDesc2 builds[2]{};
        UINT flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
        if (update) flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        builds[0].desc = {blas, {1u, flags, 1u, 0u, reinterpret_cast<UINT64>(&geometry)},
            update ? blas : 0ull, 0ull};
        builds[1].desc = {tlas, {0u, 0u, 1u, 0u, reinterpret_cast<UINT64>(&instance)}, 0ull, 0ull};
        Recording recording;
        CHECK(recording.Open(fixture, type));
        const auto before = hwrt::SnapshotHwRtTelemetry();
        api->buildBatched2(recording.list.get(), _countof(builds), builds);
        const auto after = hwrt::SnapshotHwRtTelemetry();

        // Count the real native operation as well as its ray results. Some
        // drivers happen to tolerate an illegal topology change on update.
        CHECK(after.blasRefits == before.blasRefits + (refit ? 1u : 0u) &&
            after.blasBuilds == before.blasBuilds + (refit ? 0u : 1u));
        D3D12_GPU_VIRTUAL_ADDRESS address = 0ull;
        CHECK(hwrt::ResolveTlasForShaderBind(&device, tlas, recording.list->computeRecording, address) && address);
        auto* const list = recording.list->desktop.Get();
        list->SetComputeRootSignature(root.Get());
        list->SetPipelineState(pipeline.Get());
        list->SetComputeRootShaderResourceView(0u, address);
        list->SetComputeRootUnorderedAccessView(1u, output->GetGPUVirtualAddress());
        list->Dispatch(1u, 1u, 1u);
        auto transition = translated_detail::MakeTransitionBarrier(output.Get(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1u, &transition);
        list->CopyBufferRegion(readback.Get(), 0u, output.Get(), 0u, sizeof(Distances));
        std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
        list->ResourceBarrier(1u, &transition);
        UINT64 fence = 0ull;
        CHECK(recording.Close() && SUCCEEDED(recording.Submit(queue, {}, fence)) &&
            fence && SUCCEEDED(queue.submission->Wait(fence)) &&
            CheckReadback(*readback.Get(), std::as_bytes(std::span(expected))));
        return true;
    };
    CHECK(buildAndTrace(original, false, false, {5.f, 0.f}));
    for (auto& vertex : vertices) vertex[2] = 7.f;
    CHECK(buildAndTrace(equal, true, hwrt::IsHwRtRefitEnabledByEnv(), {7.f, 0.f}));
    CHECK(buildAndTrace(changed, true, false, {0.f, 7.f}));
    std::puts("PASS: DXR hits after unchanged-index vertex refit and same-shape topology rebuild");
    return true;
}

bool RunResourceProxyAndShadowPoolGpuOracle(ID3D12Device& device) noexcept {
    // 1. Verify ScarlettResource::EnsureNative() atomic isDefaultHeap_ flip + preserveTitleAddressIdentity
    //    (invariant GetGPUVirtualAddress + balanced Map/Unmap + extraDestroyOwner lifetime).
    D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = 65536ull;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.SampleDesc = {1u, 0u};
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    {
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
        if (FAILED(device.CreateCommittedResource(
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
        spec.desktopDevice = &device;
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
    }

    // 2. Verify UnalignedRawShadowCache detach-recycle lifecycle.
    {
        ComPtr<ID3D12Resource> srcBuf;
        if (FAILED(device.CreateCommittedResource(
                &uploadHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(srcBuf.GetAddressOf()))) || !srcBuf) {
            std::fputs("FAIL: CreateCommittedResource for UnalignedRawShadowCache probe failed\n", stderr);
            return false;
        }
        pc_compat::memory::UnalignedRawShadowCache shadowCache;
        ComPtr<ID3D12Resource> shA, shB;
        if (!shadowCache.GetOrCreate(&device, srcBuf.Get(), 4ull, 4096ull, false, shA, false) || !shA) {
            std::fputs("FAIL: UnalignedRawShadowCache initial GetOrCreate failed\n", stderr);
            return false;
        }
        ID3D12Resource* const firstShadowPtr = shA.Get();
        if (!shadowCache.ForgetResource(srcBuf.Get())) {
            std::fputs("FAIL: UnalignedRawShadowCache ForgetResource failed\n", stderr);
            return false;
        }
        shA.Reset();
        if (!shadowCache.GetOrCreate(&device, srcBuf.Get(), 20ull, 4096ull, false, shB, false) || !shB) {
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

    std::puts("PASS: atomic EnsureNative proxy ownership & UnalignedRawShadowCache detach-recycle verified");
    return true;
}

constexpr MappedTextureReadbackHub::SourceStateResolver kReadbackCommonSource{
    nullptr,
    [](const void*, ID3D12Resource*, D3D12_RESOURCE_STATES& state) noexcept {
        state = D3D12_RESOURCE_STATE_COMMON;
        return true;
    }};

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

    // Test A: 5x1 RGBA32F GPU render/UAV target (mirrors the workload exposure readback texture).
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

    D3D12_RESOURCE_DESC scarlettTexDesc = texDesc;
    scarlettTexDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ComPtr<ID3D12Resource> proxy;
    CHECK(SUCCEEDED(ScarlettResource::Wrap(
        tex.Get(), reinterpret_cast<UINT64>(titleMem), kPage, true,
        IID_PPV_ARGS(proxy.GetAddressOf()), nullptr, &scarlettTexDesc)));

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

    CHECK(hub.HasPendingWorkForSubmit(&device, {}, true, kReadbackCommonSource));
    ComPtr<IUnknown> keepAlive1;
    UINT recCount1 = 0u;
    CHECK(hub.RecordPendingCopies(
        *list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, {}, true,
        kReadbackCommonSource, keepAlive1, &recCount1) == S_OK);
    CHECK(recCount1 == 1u && keepAlive1 != nullptr);
    CHECK(SUCCEEDED(list->Close()));
    CHECK(execAndWait());
    hub.NoteSubmittedCopies(&device, {}, keepAlive1.Get());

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
    CHECK(!hub.HasPendingWorkForSubmit(&device, {}, true, kReadbackCommonSource));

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
    CHECK(hub.HasPendingWorkForSubmit(&device, batchWrites, false, kReadbackCommonSource));

    ComPtr<IUnknown> keepAlive2;
    UINT recCount2 = 0u;
    CHECK(hub.RecordPendingCopies(
        *list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, batchWrites, false,
        kReadbackCommonSource, keepAlive2, &recCount2) == S_OK);
    CHECK(recCount2 == 1u && keepAlive2 != nullptr);
    CHECK(SUCCEEDED(list->Close()));
    CHECK(execAndWait());
    hub.NoteSubmittedCopies(&device, batchWrites, keepAlive2.Get());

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
        *list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, {}, true,
        kReadbackCommonSource, tlKeepAlive, &tlRecCount) == S_OK);
    CHECK(tlRecCount == 1u && tlKeepAlive != nullptr);
    CHECK(SUCCEEDED(list->Close()));
    CHECK(execAndWait());
    hub.NoteSubmittedCopies(&device, {}, tlKeepAlive.Get());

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

    // Test D: a non-simultaneous TEXTURE3D stays in explicit UAV state across submissions.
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
    D3D12_RESOURCE_DESC scarlettTex3dDesc = tex3dDesc;
    scarlettTex3dDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> tex3dProxy;
    CHECK(SUCCEEDED(ScarlettResource::Wrap(
        tex3d.Get(), reinterpret_cast<UINT64>(titleMem) + 12288ull, kPage - 12288ull, true,
        IID_PPV_ARGS(tex3dProxy.GetAddressOf()), nullptr, &scarlettTex3dDesc)));
    void* ptr3d = nullptr;
    CHECK(SUCCEEDED(tex3dProxy->Map(0u, nullptr, &ptr3d)));
    CHECK(ptr3d != nullptr && ptr3d != static_cast<char*>(titleMem) + 12288u);
    CHECK(hub.IsEnrolledFast(tex3d.Get()));
    tex3dProxy->Unmap(0u, nullptr);

    D3D12_DESCRIPTOR_HEAP_DESC uavHeapDesc{};
    uavHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    uavHeapDesc.NumDescriptors = 1u;
    ComPtr<ID3D12DescriptorHeap> cpuUavHeap, gpuUavHeap;
    CHECK(SUCCEEDED(device.CreateDescriptorHeap(&uavHeapDesc, IID_PPV_ARGS(cpuUavHeap.GetAddressOf()))));
    uavHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CHECK(SUCCEEDED(device.CreateDescriptorHeap(&uavHeapDesc, IID_PPV_ARGS(gpuUavHeap.GetAddressOf()))));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = tex3dDesc.Format;
    uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
    uavDesc.Texture3D.WSize = tex3dDesc.DepthOrArraySize;
    const auto cpuUav = cpuUavHeap->GetCPUDescriptorHandleForHeapStart();
    device.CreateUnorderedAccessView(tex3d.Get(), nullptr, &uavDesc, cpuUav);
    device.CopyDescriptorsSimple(1u, gpuUavHeap->GetCPUDescriptorHandleForHeapStart(), cpuUav, uavHeapDesc.Type);
    const auto clear3d = [&](UINT value) {
        ID3D12DescriptorHeap* const heaps[]{gpuUavHeap.Get()};
        const UINT color[]{value, 0u, 0u, 0u};
        list->SetDescriptorHeaps(1u, heaps);
        list->ClearUnorderedAccessViewUint(gpuUavHeap->GetGPUDescriptorHandleForHeapStart(),
            cpuUav, tex3d.Get(), color, 0u, nullptr);
    };

    CHECK(SUCCEEDED(alloc->Reset()));
    CHECK(SUCCEEDED(list->Reset(alloc.Get(), nullptr)));
    D3D12_RESOURCE_BARRIER toUav{};
    toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toUav.Transition = {tex3d.Get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    list->ResourceBarrier(1u, &toUav);
    clear3d(0x12345678u);
    CHECK(SUCCEEDED(list->Close()));
    CHECK(execAndWait());

    const MappedTextureReadbackHub::SourceStateResolver source3d{
        tex3d.Get(),
        [](const void* expected, ID3D12Resource* resource, D3D12_RESOURCE_STATES& state) noexcept {
            state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            return resource == expected;
        }};
    constexpr MappedTextureReadbackHub::SourceStateResolver unprovenSource{
        nullptr, [](const void*, ID3D12Resource*, D3D12_RESOURCE_STATES&) noexcept { return false; }};
    CHECK(SUCCEEDED(alloc->Reset()));
    CHECK(SUCCEEDED(list->Reset(alloc.Get(), nullptr)));
    ComPtr<IUnknown> keepAlive3d;
    UINT recCount3d = 0u;
    CHECK(!hub.HasPendingWorkForSubmit(&device, {}, true, unprovenSource));
    CHECK(hub.RecordPendingCopies(
        *list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, {}, true,
        unprovenSource, keepAlive3d, &recCount3d) == S_FALSE);
    CHECK(recCount3d == 0u && keepAlive3d == nullptr);
    CHECK(hub.HasPendingWorkForSubmit(&device, {}, true, source3d));
    CHECK(hub.RecordPendingCopies(
        *list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, {}, true,
        source3d, keepAlive3d, &recCount3d) == S_OK);
    CHECK(recCount3d == 1u && keepAlive3d != nullptr);
    // The snapshot must restore UAV so the subsequent clear needs no transition.
    clear3d(0x9ABCDEF0u);
    CHECK(SUCCEEDED(list->Close()));
    CHECK(execAndWait());
    const auto* texels3d = static_cast<const UINT*>(ptr3d);
    CHECK(texels3d[0] == 0x12345678u);
    hub.NoteSubmittedCopies(&device, {}, keepAlive3d.Get());

    // A batch-only write whose snapshot was deferred remains pending for a later submit.
    CHECK(!hub.HasPendingWorkForSubmit(&device, {}, true, source3d));
    ID3D12Resource* const writes3d[]{tex3d.Get()};
    CHECK(!hub.HasPendingWorkForSubmit(&device, writes3d, true, unprovenSource));
    hub.NoteSubmittedCopies(&device, writes3d, nullptr);
    CHECK(hub.HasPendingWorkForSubmit(&device, {}, true, source3d));
    CHECK(SUCCEEDED(alloc->Reset()));
    CHECK(SUCCEEDED(list->Reset(alloc.Get(), nullptr)));
    CHECK(hub.RecordPendingCopies(
        *list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, {}, true,
        source3d, keepAlive3d, &recCount3d) == S_OK);
    CHECK(recCount3d == 1u && keepAlive3d != nullptr);
    CHECK(SUCCEEDED(list->Close()));
    CHECK(execAndWait());
    hub.NoteSubmittedCopies(&device, {}, keepAlive3d.Get());
    CHECK(texels3d[0] == 0x9ABCDEF0u && SUCCEEDED(device.GetDeviceRemovedReason()));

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

// Shared end-to-end GPU fixture for mapped UMA texture Map/Unmap & readback oracles
// (covers historical R23 UMA texture coherency regressions).
struct UmaMappedTextureFixture final {
    ID3D12Device* device = nullptr;
    ScarlettDevice titleDevice{};
    test_fixtures::CommandQueueFixture qf;
    D3D12_RESOURCE_DESC nativeTexDesc{};
    D3D12_RESOURCE_DESC scarlettTexDesc{};
    ScarlettTextureLayout layout4{};
    SIZE_T backing4Bytes = 0u;

    bool Initialize(ID3D12Device& dev)
    {
        device = &dev;
        titleDevice.vtable = GetScarlettDeviceVTable();
        titleDevice.desktop = &dev;
        titleDevice.umaUploader = ScarlettUmaUploader::Create(&dev);
        titleDevice.srvBacking = ScarlettSrvBackingResolver::Create(&dev, nullptr);
        CHECK(titleDevice.umaUploader != nullptr && titleDevice.srvBacking != nullptr);
        CHECK(SUCCEEDED(qf.Initialize(&dev, D3D12_COMMAND_LIST_TYPE_DIRECT, true)));

        // 64x64 2-Mip x 2-Slice RGBA8 texture (4 subresources: (s0,m0)=0, (s0,m1)=1, (s1,m0)=2, (s1,m1)=3).
        nativeTexDesc = test_fixtures::Texture2DDesc(
            64ull, 64u, DXGI_FORMAT_R8G8B8A8_UNORM, 2u, 2u,
            D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
        scarlettTexDesc = nativeTexDesc;
        scarlettTexDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        CHECK(ComputeScarlettTextureLayout(scarlettTexDesc, layout4) == S_OK);
        CHECK(layout4.mipLevels == 2u && layout4.slices == 2u && layout4.totalSizeBytes > 0u);
        backing4Bytes = ((layout4.totalSizeBytes + kPage - 1u) / kPage) * kPage;
        return true;
    }

    bool CreateWrapped(
        const D3D12_RESOURCE_DESC& nativeDesc,
        const D3D12_RESOURCE_DESC& scarlettDesc,
        void* cpuMem,
        SIZE_T backingBytes,
        ComPtr<ID3D12Resource>& outNative,
        ComPtr<ID3D12Resource>& outProxy)
    {
        const D3D12_HEAP_PROPERTIES defHeap = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &defHeap, D3D12_HEAP_FLAG_NONE, &nativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(outNative.GetAddressOf()))));
        CHECK(SUCCEEDED(ScarlettDevice::WrapScarlettResource(
            &titleDevice, outNative.Get(), cpuMem, backingBytes,
            IID_PPV_ARGS(outProxy.GetAddressOf()), &scarlettDesc, true)));
        return true;
    }

    bool SeedSub(ID3D12Resource* tex, UINT sub, uint32_t word)
    {
        return test_fixtures::SeedTextureSubresourceU32(qf, tex, sub, word);
    }

    bool VerifySub(ID3D12Resource* tex, UINT sub, uint32_t expectedWord)
    {
        CHECK(SUCCEEDED(titleDevice.umaUploader->SyncPendingImmediateUploadsOnQueue(qf.Queue())));
        return test_fixtures::VerifyTextureSubresourceU32(qf, tex, sub, expectedWord, "uma_mapped_tex");
    }

    static void FillCpuSubLinear(
        std::byte* base, const ScarlettTextureLayout& layout, UINT sub, uint32_t word) noexcept
    {
        const UINT slice = sub / layout.mipLevels;
        const UINT mip = sub % layout.mipLevels;
        const auto& ml = layout.mips[mip];
        const size_t subOff = static_cast<size_t>(slice) * layout.arrayStrideBytes + ml.offsetBytes;
        for (UINT y = 0u; y < ml.heightElements; ++y) {
            auto* row = reinterpret_cast<uint32_t*>(base + subOff + static_cast<size_t>(y) * ml.rowPitchBytes);
            for (UINT x = 0u; x < ml.widthElements; ++x) {
                row[x] = word;
            }
        }
    }

    static void SubByteRange(
        const ScarlettTextureLayout& layout, UINT sub, UINT64& outOff, UINT64& outSpan) noexcept
    {
        const UINT slice = sub / layout.mipLevels;
        const UINT mip = sub % layout.mipLevels;
        const auto& ml = layout.mips[mip];
        outOff = static_cast<UINT64>(slice) * static_cast<UINT64>(layout.arrayStrideBytes) +
                 static_cast<UINT64>(ml.offsetBytes);
        outSpan = static_cast<UINT64>(layout.SubresourceBytes(ml));
    }
};

// Historical R23 Subtest 0 + (i): RO-guard DisarmRangeForReadback non-escalation and
// multi-Mip/Slice partial Map/Unmap isolation preserving untouched subresources.
bool RunUmaTexturePartialMapUnmapOracle(ID3D12Device& device)
{
    if (ScarlettReadOnlyPageGuard::IsEnabled()) {
        auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
        test_fixtures::ScopedVirtualAlloc rbPage;
        CHECK(rbPage.Allocate(kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        const uint64_t rbVa = rbPage.Address();
        auto disarmOnExit = test_fixtures::MakeScopeExit([&]() noexcept {
            roGuard.DisarmRange(rbVa, kPage);
        });
        for (int pass = 0; pass < 3; ++pass) {
            uint64_t armedEp = 0ull;
            CHECK(roGuard.TryArmPage(rbVa, 0ull, ScarlettReadOnlyPageGuard::kUnknownPfnSlot, armedEp));
            CHECK(roGuard.QueryPageState(rbVa).armed);
            roGuard.DisarmRangeForReadback(rbVa, kPage);
            const auto st = roGuard.QueryPageState(rbVa);
            CHECK(!st.armed && !st.backedOff && !st.faultCooldownActive && st.lastVehFaultEpoch <= armedEp);
        }
    }

    UmaMappedTextureFixture env;
    CHECK(env.Initialize(device));

    test_fixtures::ScopedVirtualAlloc mem1;
    CHECK(mem1.Allocate(env.backing4Bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* const bytes1 = mem1.StdBytes();

    ComPtr<ID3D12Resource> natTex1, proxy1;
    CHECK(env.CreateWrapped(env.nativeTexDesc, env.scarlettTexDesc, mem1.Get(), env.backing4Bytes, natTex1, proxy1));

    CHECK(env.SeedSub(natTex1.Get(), 0u, 0xAA000001u));
    CHECK(env.SeedSub(natTex1.Get(), 1u, 0xAA000002u));
    CHECK(env.SeedSub(natTex1.Get(), 2u, 0xAA000003u));
    CHECK(env.SeedSub(natTex1.Get(), 3u, 0xAA000004u));

    // Pre-populate ALL 4 CPU subresources with conflicting values BEFORE Map.
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 0u, 0xBB000001u);
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 1u, 0xBB000002u);
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 2u, 0xBB000003u);
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 3u, 0xBB000004u);

    UINT64 sub2Off = 0ull, sub2Span = 0ull;
    UmaMappedTextureFixture::SubByteRange(env.layout4, 2u, sub2Off, sub2Span);

    auto& xcrdapi = srv_backing::XcrdapiDirtyRangeTracker::Instance();
    const uint64_t epBeforeSub2 = xcrdapi.CurrentEpoch();

    // (a) Map/Unmap ONLY Slice 1 Mip 0 (sub 2) -> ONLY sub 2 updates on GPU; subs 0,1,3 preserved!
    void* mappedPtr = nullptr;
    const D3D12_RANGE wrSub2{0u, static_cast<SIZE_T>(sub2Span)};
    CHECK(SUCCEEDED(proxy1->Map(2u, nullptr, &mappedPtr)) && mappedPtr == mem1.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 2u, 0xCC222222u);
    proxy1->Unmap(2u, &wrSub2);
    CHECK(env.VerifySub(natTex1.Get(), 0u, 0xAA000001u));
    CHECK(env.VerifySub(natTex1.Get(), 1u, 0xAA000002u));
    CHECK(env.VerifySub(natTex1.Get(), 2u, 0xCC222222u));
    CHECK(env.VerifySub(natTex1.Get(), 3u, 0xAA000004u));
    const UINT64 mem1Va = mem1.Address();
    CHECK(xcrdapi.CurrentEpoch() > epBeforeSub2);
    CHECK(xcrdapi.WasRangeWrittenSince(mem1Va + sub2Off, sub2Span, epBeforeSub2));

    // (b) Explicit sub-0 byte range [0, 64) updates ONLY sub 0; subs 1,2,3 preserved!
    const D3D12_RANGE wrSub0Small{0u, 64u};
    CHECK(SUCCEEDED(proxy1->Map(0u, nullptr, &mappedPtr)) && mappedPtr == mem1.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 0u, 0xCC000000u);
    proxy1->Unmap(0u, &wrSub0Small);
    CHECK(env.VerifySub(natTex1.Get(), 0u, 0xCC000000u));
    CHECK(env.VerifySub(natTex1.Get(), 1u, 0xAA000002u));
    CHECK(env.VerifySub(natTex1.Get(), 2u, 0xCC222222u));
    CHECK(env.VerifySub(natTex1.Get(), 3u, 0xAA000004u));

    // (c) Explicit empty read-only range {0,0} on sub 1 MUST NOT upload!
    const D3D12_RANGE emptyRange{0u, 0u};
    CHECK(SUCCEEDED(proxy1->Map(1u, nullptr, &mappedPtr)) && mappedPtr == mem1.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 1u, 0xDEADBEEFu);
    proxy1->Unmap(1u, &emptyRange);
    CHECK(env.VerifySub(natTex1.Get(), 1u, 0xAA000002u));

    // (d) Unbounded Unmap(0, nullptr) after editing ONLY sub 0 MUST NOT upload untouched sub 1 (0xDEADBEEF)!
    CHECK(SUCCEEDED(proxy1->Map(0u, nullptr, &mappedPtr)) && mappedPtr == mem1.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 0u, 0xDD000000u);
    proxy1->Unmap(0u, nullptr);
    CHECK(env.VerifySub(natTex1.Get(), 0u, 0xDD000000u));
    CHECK(env.VerifySub(natTex1.Get(), 1u, 0xAA000002u));
    CHECK(env.VerifySub(natTex1.Get(), 2u, 0xCC222222u));
    CHECK(env.VerifySub(natTex1.Get(), 3u, 0xAA000004u));

    std::puts("PASS: UMA texture partial multi-Mip/Slice Map/Unmap & RO-guard DisarmRangeForReadback verified");
    return true;
}

// Historical R23 Subtest (ii): Explicit CPU zero-fill overwrites stale non-zero GPU data
// while untouched zero subresources and unbacked MEM_RESERVE streaming pages skip upload safely.
bool RunUmaTextureExplicitZeroAndReserveSkipOracle(ID3D12Device& device)
{
    UmaMappedTextureFixture env;
    CHECK(env.Initialize(device));

    test_fixtures::ScopedVirtualAlloc mem1;
    CHECK(mem1.Allocate(env.backing4Bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* const bytes1 = mem1.StdBytes();

    ComPtr<ID3D12Resource> natTex1, proxy1;
    CHECK(env.CreateWrapped(env.nativeTexDesc, env.scarlettTexDesc, mem1.Get(), env.backing4Bytes, natTex1, proxy1));

    CHECK(env.SeedSub(natTex1.Get(), 0u, 0xAA000001u));
    CHECK(env.SeedSub(natTex1.Get(), 1u, 0xAA000002u));
    CHECK(env.SeedSub(natTex1.Get(), 2u, 0xAA000003u));
    CHECK(env.SeedSub(natTex1.Get(), 3u, 0xAA000004u));

    UINT64 sub2Off = 0ull, sub2Span = 0ull, sub3Off = 0ull, sub3Span = 0ull;
    UmaMappedTextureFixture::SubByteRange(env.layout4, 2u, sub2Off, sub2Span);
    UmaMappedTextureFixture::SubByteRange(env.layout4, 3u, sub3Off, sub3Span);
    (void)sub2Off;
    (void)sub3Off;

    // Seed CPU-uploaded non-zero state on sub 0 and sub 2 before testing zero transitions.
    void* mappedPtr = nullptr;
    const D3D12_RANGE wrSub2{0u, static_cast<SIZE_T>(sub2Span)};
    CHECK(SUCCEEDED(proxy1->Map(2u, nullptr, &mappedPtr)) && mappedPtr == mem1.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 2u, 0xCC222222u);
    proxy1->Unmap(2u, &wrSub2);
    CHECK(SUCCEEDED(proxy1->Map(0u, nullptr, &mappedPtr)) && mappedPtr == mem1.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 0u, 0xDD000000u);
    proxy1->Unmap(0u, nullptr);

    // (a) Untouched zero sub 3 with Unmap(3, nullptr) MUST skip upload and preserve GPU 0xAA000004!
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 3u, 0x00000000u);
    CHECK(SUCCEEDED(proxy1->Map(3u, nullptr, &mappedPtr)) && mappedPtr == mem1.Get());
    proxy1->Unmap(3u, nullptr);
    CHECK(env.VerifySub(natTex1.Get(), 3u, 0xAA000004u));

    // (b) Explicit written range on zero-filled sub 3 MUST overwrite stale GPU 0xAA000004 with 0x00000000!
    const D3D12_RANGE wrSub3{0u, static_cast<SIZE_T>(sub3Span)};
    CHECK(SUCCEEDED(proxy1->Map(3u, nullptr, &mappedPtr)) && mappedPtr == mem1.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 3u, 0x00000000u);
    proxy1->Unmap(3u, &wrSub3);
    CHECK(env.VerifySub(natTex1.Get(), 0u, 0xDD000000u));
    CHECK(env.VerifySub(natTex1.Get(), 1u, 0xAA000002u));
    CHECK(env.VerifySub(natTex1.Get(), 2u, 0xCC222222u));
    CHECK(env.VerifySub(natTex1.Get(), 3u, 0x00000000u));

    // (c) Transitioning previously CPU-uploaded non-zero sub 2 -> all-zero via Unmap(2, nullptr) MUST upload zeros!
    CHECK(SUCCEEDED(proxy1->Map(2u, nullptr, &mappedPtr)) && mappedPtr == mem1.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(bytes1, env.layout4, 2u, 0x00000000u);
    proxy1->Unmap(2u, nullptr);
    CHECK(env.VerifySub(natTex1.Get(), 2u, 0x00000000u));

    // (d) Unbacked MEM_RESERVE streaming page skip: Slice 0 is MEM_RESERVE (unbacked), Slice 1 is MEM_COMMIT.
    D3D12_RESOURCE_DESC streamNativeDesc = env.nativeTexDesc;
    streamNativeDesc.Width = 128ull;
    streamNativeDesc.Height = 128u;
    streamNativeDesc.DepthOrArraySize = 2u;
    streamNativeDesc.MipLevels = 1u;
    D3D12_RESOURCE_DESC streamScarlettDesc = streamNativeDesc;
    streamScarlettDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ScarlettTextureLayout streamLayout{};
    CHECK(ComputeScarlettTextureLayout(streamScarlettDesc, streamLayout) == S_OK);
    CHECK(streamLayout.arrayStrideBytes == kPage && streamLayout.totalSizeBytes == 2u * kPage);

    test_fixtures::ScopedVirtualAlloc sparseMem;
    CHECK(sparseMem.Allocate(2u * kPage, MEM_RESERVE, PAGE_NOACCESS));
    // Commit ONLY Slice 1 [kPage .. 2*kPage), leaving Slice 0 [0 .. kPage) as MEM_RESERVE unbacked!
    CHECK(::VirtualAlloc(sparseMem.StdBytes() + kPage, kPage, MEM_COMMIT, PAGE_READWRITE) != nullptr);

    ComPtr<ID3D12Resource> natStreamTex, streamProxy;
    CHECK(env.CreateWrapped(streamNativeDesc, streamScarlettDesc, sparseMem.Get(), 2u * kPage, natStreamTex, streamProxy));
    CHECK(env.SeedSub(natStreamTex.Get(), 0u, 0x55550001u));
    CHECK(env.SeedSub(natStreamTex.Get(), 1u, 0x55550002u));

    // Unmap on unbacked MEM_RESERVE Slice 0 must NOT crash and must preserve GPU 0x55550001!
    const D3D12_RANGE wrPage{0u, static_cast<SIZE_T>(kPage)};
    CHECK(SUCCEEDED(streamProxy->Map(0u, nullptr, &mappedPtr)) && mappedPtr == sparseMem.Get());
    streamProxy->Unmap(0u, &wrPage);
    CHECK(env.VerifySub(natStreamTex.Get(), 0u, 0x55550001u));

    // Map/Unmap on committed Slice 1 MUST upload 0x66660002 while unbacked Slice 0 stays 0x55550001!
    CHECK(SUCCEEDED(streamProxy->Map(1u, nullptr, &mappedPtr)) && mappedPtr == sparseMem.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(sparseMem.StdBytes(), streamLayout, 1u, 0x66660002u);
    streamProxy->Unmap(1u, &wrPage);
    CHECK(env.VerifySub(natStreamTex.Get(), 0u, 0x55550001u));
    CHECK(env.VerifySub(natStreamTex.Get(), 1u, 0x66660002u));

    std::puts("PASS: UMA texture explicit zero-fill vs untouched-zero and MEM_RESERVE streaming skip verified");
    return true;
}

// Historical R23 Subtest (iii): Concurrent Map/Unmap across subresources and threads + nested Map/Unmap ranges.
bool RunUmaTextureConcurrentMapUnmapOracle(ID3D12Device& device)
{
    UmaMappedTextureFixture env;
    CHECK(env.Initialize(device));

    test_fixtures::ScopedVirtualAlloc memConc;
    CHECK(memConc.Allocate(env.backing4Bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* const bytesConc = memConc.StdBytes();

    ComPtr<ID3D12Resource> natConcTex, concProxy;
    CHECK(env.CreateWrapped(env.nativeTexDesc, env.scarlettTexDesc, memConc.Get(), env.backing4Bytes, natConcTex, concProxy));
    CHECK(env.SeedSub(natConcTex.Get(), 0u, 0x11110000u));
    CHECK(env.SeedSub(natConcTex.Get(), 1u, 0x11110001u));
    CHECK(env.SeedSub(natConcTex.Get(), 2u, 0x11110002u));
    CHECK(env.SeedSub(natConcTex.Get(), 3u, 0x11110003u));

    UINT64 sub0Off = 0ull, sub0Span = 0ull, sub1Off = 0ull, sub1Span = 0ull;
    UINT64 sub2Off = 0ull, sub2Span = 0ull, sub3Off = 0ull, sub3Span = 0ull;
    UmaMappedTextureFixture::SubByteRange(env.layout4, 0u, sub0Off, sub0Span);
    UmaMappedTextureFixture::SubByteRange(env.layout4, 1u, sub1Off, sub1Span);
    UmaMappedTextureFixture::SubByteRange(env.layout4, 2u, sub2Off, sub2Span);
    UmaMappedTextureFixture::SubByteRange(env.layout4, 3u, sub3Off, sub3Span);
    (void)sub0Off;
    (void)sub1Off;
    (void)sub2Off;
    (void)sub3Off;

    const D3D12_RANGE emptyRange{0u, 0u};
    std::atomic<int> startGate{0};
    std::atomic<bool> t2Opened{false};
    std::atomic<bool> t0DoneUnbounded{false};
    std::atomic<bool> concOk{true};
    std::thread threads[4];

    // Thread 2 holds sub 2 mapped while Thread 0 runs Unmap(0, nullptr) (must NOT upload partial sub 2).
    threads[2] = std::thread([&]() {
        while (startGate.load(std::memory_order_acquire) == 0) {}
        void* p = nullptr;
        if (FAILED(concProxy->Map(2u, nullptr, &p)) || p != memConc.Get()) {
            concOk.store(false, std::memory_order_relaxed);
            t2Opened.store(true, std::memory_order_release);
            return;
        }
        UmaMappedTextureFixture::FillCpuSubLinear(bytesConc, env.layout4, 2u, 0xBAD22222u);
        t2Opened.store(true, std::memory_order_release);
        while (!t0DoneUnbounded.load(std::memory_order_acquire)) {}
        UmaMappedTextureFixture::FillCpuSubLinear(bytesConc, env.layout4, 2u, 0x72000002u);
        const D3D12_RANGE wr{0u, static_cast<SIZE_T>(sub2Span)};
        concProxy->Unmap(2u, &wr);
    });
    threads[0] = std::thread([&]() {
        while (startGate.load(std::memory_order_acquire) == 0) {}
        while (!t2Opened.load(std::memory_order_acquire)) {}
        void* p = nullptr;
        if (FAILED(concProxy->Map(0u, nullptr, &p)) || p != memConc.Get()) {
            concOk.store(false, std::memory_order_relaxed);
            t0DoneUnbounded.store(true, std::memory_order_release);
            return;
        }
        UmaMappedTextureFixture::FillCpuSubLinear(bytesConc, env.layout4, 0u, 0x70000000u);
        concProxy->Unmap(0u, nullptr);
        t0DoneUnbounded.store(true, std::memory_order_release);
        for (uint32_t iter = 1u; iter <= 3u; ++iter) {
            if (FAILED(concProxy->Map(0u, nullptr, &p)) || p != memConc.Get()) {
                concOk.store(false, std::memory_order_relaxed);
                return;
            }
            UmaMappedTextureFixture::FillCpuSubLinear(bytesConc, env.layout4, 0u, 0x70000000u | iter);
            const D3D12_RANGE wr{0u, static_cast<SIZE_T>(sub0Span)};
            concProxy->Unmap(0u, &wr);
        }
    });
    // Thread 1 tests nested Map(1)/Map(1) -> Unmap(1, &wr) -> Unmap(1, &emptyRange).
    threads[1] = std::thread([&]() {
        while (startGate.load(std::memory_order_acquire) == 0) {}
        void* pA = nullptr;
        void* pB = nullptr;
        if (FAILED(concProxy->Map(1u, nullptr, &pA)) || FAILED(concProxy->Map(1u, nullptr, &pB)) ||
            pA != memConc.Get() || pB != memConc.Get()) {
            concOk.store(false, std::memory_order_relaxed);
            return;
        }
        UmaMappedTextureFixture::FillCpuSubLinear(bytesConc, env.layout4, 1u, 0x71000001u);
        const D3D12_RANGE wr{0u, static_cast<SIZE_T>(sub1Span)};
        concProxy->Unmap(1u, &wr);
        concProxy->Unmap(1u, &emptyRange);
    });
    threads[3] = std::thread([&]() {
        while (startGate.load(std::memory_order_acquire) == 0) {}
        void* p = nullptr;
        for (uint32_t iter = 0u; iter <= 3u; ++iter) {
            if (FAILED(concProxy->Map(3u, nullptr, &p)) || p != memConc.Get()) {
                concOk.store(false, std::memory_order_relaxed);
                return;
            }
            UmaMappedTextureFixture::FillCpuSubLinear(bytesConc, env.layout4, 3u, 0x73000000u | iter);
            const D3D12_RANGE wr{0u, static_cast<SIZE_T>(sub3Span)};
            concProxy->Unmap(3u, &wr);
        }
    });
    startGate.store(1, std::memory_order_release);
    for (auto& th : threads) th.join();
    CHECK(concOk.load(std::memory_order_acquire));
    CHECK(env.VerifySub(natConcTex.Get(), 0u, 0x70000003u));
    CHECK(env.VerifySub(natConcTex.Get(), 1u, 0x71000001u));
    CHECK(env.VerifySub(natConcTex.Get(), 2u, 0x72000002u));
    CHECK(env.VerifySub(natConcTex.Get(), 3u, 0x73000003u));

    std::puts("PASS: UMA texture concurrent multi-thread and nested Map/Unmap GPU readback verified");
    return true;
}

// Historical R23 Subtest (iv): GPU-owned subresource protection (no clobber from unbounded Unmap OR
// from explicitWriteRange on an unrelated subresource; surgical ClearWrittenRange on whole-resource mark;
// ALLOW_RENDER_TARGET Map/Unmap upload suppression).
bool RunUmaTextureGpuOwnedProtectionOracle(ID3D12Device& device)
{
    UmaMappedTextureFixture env;
    CHECK(env.Initialize(device));

    test_fixtures::ScopedVirtualAlloc memGpu;
    CHECK(memGpu.Allocate(env.backing4Bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* const bytesGpu = memGpu.StdBytes();

    ComPtr<ID3D12Resource> natGpuTex, gpuProxy;
    CHECK(env.CreateWrapped(env.nativeTexDesc, env.scarlettTexDesc, memGpu.Get(), env.backing4Bytes, natGpuTex, gpuProxy));
    CHECK(env.SeedSub(natGpuTex.Get(), 0u, 0x90000000u));
    CHECK(env.SeedSub(natGpuTex.Get(), 1u, 0x90000001u));
    CHECK(env.SeedSub(natGpuTex.Get(), 2u, 0x90000002u));
    CHECK(env.SeedSub(natGpuTex.Get(), 3u, 0x90000003u));

    UINT64 sub0Off = 0ull, sub0Span = 0ull, sub1Off = 0ull, sub1Span = 0ull;
    UINT64 sub2Off = 0ull, sub2Span = 0ull, sub3Off = 0ull, sub3Span = 0ull;
    UmaMappedTextureFixture::SubByteRange(env.layout4, 0u, sub0Off, sub0Span);
    UmaMappedTextureFixture::SubByteRange(env.layout4, 1u, sub1Off, sub1Span);
    UmaMappedTextureFixture::SubByteRange(env.layout4, 2u, sub2Off, sub2Span);
    UmaMappedTextureFixture::SubByteRange(env.layout4, 3u, sub3Off, sub3Span);

    auto& gpuTracker = GpuWrittenResourceTracker::Instance();
    gpuTracker.RetireNativeResource(natGpuTex.Get());
    auto gpuTexRetire = test_fixtures::MakeScopeExit([&]() noexcept {
        gpuTracker.RetireNativeResource(natGpuTex.Get());
    });
    gpuTracker.MarkWritten(natGpuTex.Get(), sub1Off, sub1Off + sub1Span);

    // (a) Unbounded Unmap(1, nullptr) on GPU-owned sub 1 MUST NOT overwrite GPU 0x90000001!
    void* mappedPtr = nullptr;
    CHECK(SUCCEEDED(gpuProxy->Map(1u, nullptr, &mappedPtr)) && mappedPtr == memGpu.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(bytesGpu, env.layout4, 1u, 0xBAD00001u);
    gpuProxy->Unmap(1u, nullptr);
    CHECK(env.VerifySub(natGpuTex.Get(), 1u, 0x90000001u));
    CHECK(gpuTracker.IsRangeWritten(natGpuTex.Get(), sub1Off, sub1Span));

    // (b) Explicit written range on sub 0 spanning the WHOLE texture MUST upload CPU-owned subs 0,2,3
    //     while NEVER bypassing GPU ownership on unrelated GPU-owned sub 1!
    const D3D12_RANGE wrAll{0u, static_cast<SIZE_T>(env.layout4.totalSizeBytes)};
    CHECK(SUCCEEDED(gpuProxy->Map(0u, nullptr, &mappedPtr)) && mappedPtr == memGpu.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(bytesGpu, env.layout4, 0u, 0x44440000u);
    UmaMappedTextureFixture::FillCpuSubLinear(bytesGpu, env.layout4, 1u, 0xBAD00001u);
    UmaMappedTextureFixture::FillCpuSubLinear(bytesGpu, env.layout4, 2u, 0x44440002u);
    UmaMappedTextureFixture::FillCpuSubLinear(bytesGpu, env.layout4, 3u, 0x44440003u);
    gpuProxy->Unmap(0u, &wrAll);
    CHECK(env.VerifySub(natGpuTex.Get(), 0u, 0x44440000u));
    CHECK(env.VerifySub(natGpuTex.Get(), 1u, 0x90000001u));
    CHECK(env.VerifySub(natGpuTex.Get(), 2u, 0x44440002u));
    CHECK(env.VerifySub(natGpuTex.Get(), 3u, 0x44440003u));
    CHECK(gpuTracker.IsRangeWritten(natGpuTex.Get(), sub1Off, sub1Span));

    // (c) Whole-resource GPU-written mark: explicit write directly on sub 0 reclaims ONLY sub 0,
    //     leaving subs 1,2,3 GPU-owned and untouched!
    CHECK(env.SeedSub(natGpuTex.Get(), 0u, 0x88000000u));
    CHECK(env.SeedSub(natGpuTex.Get(), 1u, 0x88000001u));
    CHECK(env.SeedSub(natGpuTex.Get(), 2u, 0x88000002u));
    CHECK(env.SeedSub(natGpuTex.Get(), 3u, 0x88000003u));
    gpuTracker.MarkWritten(natGpuTex.Get(), 0ull, UINT64_MAX);
    const D3D12_RANGE wrSub0{0u, static_cast<SIZE_T>(sub0Span)};
    CHECK(SUCCEEDED(gpuProxy->Map(0u, nullptr, &mappedPtr)) && mappedPtr == memGpu.Get());
    UmaMappedTextureFixture::FillCpuSubLinear(bytesGpu, env.layout4, 0u, 0x55550000u);
    gpuProxy->Unmap(0u, &wrSub0);
    CHECK(env.VerifySub(natGpuTex.Get(), 0u, 0x55550000u));
    CHECK(env.VerifySub(natGpuTex.Get(), 1u, 0x88000001u));
    CHECK(env.VerifySub(natGpuTex.Get(), 2u, 0x88000002u));
    CHECK(env.VerifySub(natGpuTex.Get(), 3u, 0x88000003u));
    CHECK(!gpuTracker.IsRangeWritten(natGpuTex.Get(), sub0Off, sub0Span));
    CHECK(gpuTracker.IsRangeWritten(natGpuTex.Get(), sub1Off, sub1Span));
    CHECK(gpuTracker.IsRangeWritten(natGpuTex.Get(), sub2Off, sub2Span));
    CHECK(gpuTracker.IsRangeWritten(natGpuTex.Get(), sub3Off, sub3Span));

    // (d) GPU render target (ALLOW_RENDER_TARGET) Map/Unmap MUST NEVER upload CPU bytes over GPU data!
    D3D12_RESOURCE_DESC rtNativeDesc = env.nativeTexDesc;
    rtNativeDesc.DepthOrArraySize = 1u;
    rtNativeDesc.MipLevels = 1u;
    rtNativeDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_RESOURCE_DESC rtScarlettDesc = rtNativeDesc;
    rtScarlettDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> natRtTex, rtProxy;
    CHECK(env.CreateWrapped(rtNativeDesc, rtScarlettDesc, memGpu.Get(), kPage, natRtTex, rtProxy));
    gpuTracker.RetireNativeResource(natRtTex.Get());
    auto rtTexRetire = test_fixtures::MakeScopeExit([&]() noexcept {
        gpuTracker.RetireNativeResource(natRtTex.Get());
    });
    CHECK(env.SeedSub(natRtTex.Get(), 0u, 0x77777777u));
    std::memset(memGpu.Get(), 0x33, kPage);
    const D3D12_RANGE emptyRange{0u, 0u};
    const D3D12_RANGE wrPage{0u, static_cast<SIZE_T>(kPage)};
    CHECK(SUCCEEDED(rtProxy->Map(0u, &emptyRange, &mappedPtr)) && mappedPtr == memGpu.Get());
    rtProxy->Unmap(0u, &wrPage);
    CHECK(env.VerifySub(natRtTex.Get(), 0u, 0x77777777u));

    std::puts("PASS: UMA texture GPU-owned subresource protection, surgical reclaim & RT suppression verified");
    return true;
}

// H04a: ordinary native 64 KiB placement and committed storage have independent
// lifetimes. No commands or OS pressure.
bool RunPlacedHeapFreeCreditOracle(ID3D12Device& device) {
    using physical_budget::PhysicalMemoryPlace;
    using physical_budget::PhysicalMemoryPool;
    auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
    const auto prior = PhysicalMemoryAccount::GetPrimaryAccount();
    const auto budget = std::make_shared<PhysicalMemoryAccount>();
    const auto changedPrimary = std::make_shared<PhysicalMemoryAccount>();
    CHECK(budget && changedPrimary);
    PhysicalMemoryAccount::AdapterMemoryConfig config{};
    config.dedicatedVideoMemoryBytes = 8ull * PhysicalMemoryAccount::kGiB;
    config.sharedSystemMemoryBytes = 8ull * PhysicalMemoryAccount::kGiB;
    budget->Initialize(config);
    PhysicalMemoryAccount::SetPrimaryAccount(budget);
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        pool.ReleaseForDevice(&device);
        PhysicalMemoryAccount::SetPrimaryAccount(prior);
    });

    auto desc = test_fixtures::Texture2DDesc(16ull, 16u, DXGI_FORMAT_R8G8B8A8_UNORM);
    desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    const auto allocation = device.GetResourceAllocationInfo(0u, 1u, &desc);
    CHECK(allocation.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
    CHECK(allocation.SizeInBytes != 0ull && allocation.SizeInBytes != UINT64_MAX);
    ComPtr<ID3D12Resource> placed;
    UINT64 span = 0ull;
    CHECK(pool.TryCreatePlacedTexture(&device, desc, placed, &allocation, nullptr, &span) == S_OK);
    CHECK(placed && span == allocation.SizeInBytes);
    const auto placedAccount = budget->Snapshot();
    CHECK(placedAccount.streamedHeapTotalBytes == srv_backing::kPlacedUmaPoolHeapBytes);
    CHECK(placedAccount.streamedHeapTakenBytes == span);
    CHECK(placedAccount.streamedHeapFreeBytes == pool.LiveHeapFreeBytesFor(&device, budget));
    CHECK(pool.LiveHeapFreeBytesFor(&device, budget) == placedAccount.streamedHeapFreeBytes);
    CHECK(pool.LiveHeapFreeBytesFor(nullptr, nullptr) == placedAccount.streamedHeapFreeBytes);
    CHECK(pool.LiveHeapFreeBytesFor(&device, changedPrimary) == 0ull);

    const D3D12_HEAP_PROPERTIES heap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    ComPtr<ID3D12Resource> committed;
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(committed.GetAddressOf()))));
    CHECK(committed);
    CHECK(SUCCEEDED(PhysicalAllocationLeaseTag::TagCommittedResource(
        budget, &device, committed.Get(), heap,
        PhysicalMemoryPool::Streamed, 0ull, PhysicalBackingConsumer::StreamedTexture)));
    const auto committedDesc = committed->GetDesc();
    const UINT64 committedBytes = device.GetResourceAllocationInfo(0u, 1u, &committedDesc).SizeInBytes;
    CHECK(committedBytes == allocation.SizeInBytes);
    budget->RecordSrvTextureAlloc(span);
    budget->RecordSrvTextureAlloc(committedBytes);
    const auto mixed = budget->Snapshot();
    CHECK(mixed.PoolBytes(PhysicalMemoryPool::Streamed, PhysicalMemoryPlace::Card) == span + committedBytes);
    CHECK(mixed.TotalBytes(PhysicalMemoryPlace::Card) == placedAccount.streamedHeapTotalBytes + committedBytes);
    CHECK(budget->LiveSrvTextureBytes() == span + committedBytes);
    CHECK(mixed.streamedHeapTakenBytes == span &&
          mixed.streamedHeapFreeBytes == placedAccount.streamedHeapFreeBytes);

    budget->SetKeptCacheBytes(committedBytes);
    budget->SetKeptCacheBytes(0ull);

    auto retainedPlaced = placed;
    auto retainedCommitted = committed;
    budget->RecordSrvTextureFree(span);
    budget->RecordSrvTextureFree(committedBytes);
    PhysicalMemoryAccount::SetPrimaryAccount(changedPrimary);
    placed.Reset();
    committed.Reset();
    const auto pinned = budget->Snapshot();
    CHECK(budget->LiveSrvTextureBytes() == 0ull);
    CHECK(pinned.TotalBytes(PhysicalMemoryPlace::Card) == mixed.TotalBytes(PhysicalMemoryPlace::Card));
    CHECK(pinned.streamedHeapTakenBytes == span && pinned.streamedHeapFreeBytes == mixed.streamedHeapFreeBytes);
    CHECK(changedPrimary->Snapshot().TotalBytes(PhysicalMemoryPlace::Card) == 0ull);
    retainedPlaced.Reset();
    const auto spare = budget->Snapshot();
    CHECK(spare.streamedHeapTakenBytes == 0ull && spare.streamedHeapFreeBytes == spare.streamedHeapTotalBytes);
    CHECK(spare.streamedHeapFreeBytes == placedAccount.streamedHeapTotalBytes);
    CHECK(spare.PoolBytes(PhysicalMemoryPool::Streamed, PhysicalMemoryPlace::Card) == committedBytes);
    retainedCommitted.Reset();
    CHECK(budget->Snapshot().TotalBytes(PhysicalMemoryPlace::Card) == spare.streamedHeapTotalBytes);
    pool.TrimEmptySpares(&device);
    CHECK(budget->Snapshot().TotalBytes(PhysicalMemoryPlace::Card) == 0ull);
    CHECK(pool.LiveHeapCapacityBytes() == 0ull);
    std::printf("[H04a] placed=%llu, independent committed=%llu, free=%llu; "
                "final native releases recovered span and committed bytes\n",
                span, committedBytes, mixed.streamedHeapFreeBytes);

    // The process pool can lose its active entry while this native resource
    // still owns the heap. Only its budget's COM tag can report that capacity.
    PhysicalMemoryAccount::SetPrimaryAccount(budget);
    ComPtr<ID3D12Resource> reportPin;
    CHECK(pool.TryCreatePlacedTexture(&device, desc, reportPin, &allocation) == S_OK && reportPin);
    const UINT64 nativeCapacity = budget->StreamedHeapTotalBytes();
    CHECK(nativeCapacity == srv_backing::kPlacedUmaPoolHeapBytes);
    CHECK(changedPrimary->StreamedHeapTotalBytes() == 0ull);
    CHECK(pool.LiveHeapCapacityBytes() == nativeCapacity);
    pool.ReleaseForDevice(&device);
    CHECK(pool.LiveHeapCapacityBytes() == 0ull);
    CHECK(budget->StreamedHeapTotalBytes() == nativeCapacity);
    reportPin.Reset();
    CHECK(budget->StreamedHeapTotalBytes() == 0ull);
    std::printf("[placed-budget-telemetry] active registry 0 while owner retained %llu bytes; final COM release 0\n",
                nativeCapacity);
    return true;
}

// R40: creating a new placed parent heap allocates one streamed heap and
// reuse does not allocate another. An independent committed texture must not
// consume streamed heap slack.
bool RunPlacedHeapGrowthRefreshOracle(ID3D12Device& device) {
    auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
    pool.ReleaseForDevice(&device);
    CHECK(pool.LiveHeapCapacityBytes() == 0ull);
    const auto prior = PhysicalMemoryAccount::GetPrimaryAccount();
    const auto budget = std::make_shared<PhysicalMemoryAccount>();
    CHECK(budget);
    PhysicalMemoryAccount::AdapterMemoryConfig config{};
    config.dedicatedVideoMemoryBytes = 8ull * PhysicalMemoryAccount::kGiB;
    config.sharedSystemMemoryBytes = 8ull * PhysicalMemoryAccount::kGiB;
    budget->Initialize(config);
    PhysicalMemoryAccount::SetPrimaryAccount(budget);
    std::vector<ComPtr<ID3D12Resource>> placed;
    ComPtr<ID3D12Resource> committed;
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        placed.clear();
        committed.Reset();
        pool.ReleaseForDevice(&device);
        PhysicalMemoryAccount::SetPrimaryAccount(prior);
    });

    auto desc = test_fixtures::Texture2DDesc(16ull, 16u, DXGI_FORMAT_R8G8B8A8_UNORM);
    desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    const auto allocation = device.GetResourceAllocationInfo(0u, 1u, &desc);
    CHECK(allocation.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
          allocation.SizeInBytes != 0ull && allocation.SizeInBytes != UINT64_MAX);
    const auto createPlaced = [&]() -> bool {
        ComPtr<ID3D12Resource> tex;
        UINT64 span = 0ull;
        CHECK(pool.TryCreatePlacedTexture(&device, desc, tex, &allocation, nullptr, &span) == S_OK && tex);
        placed.push_back(std::move(tex));
        return true;
    };

    const auto placedCountersBeforeCreate = pool.SnapshotPlacementCounters();
    CHECK(createPlaced());
    CHECK(budget->Snapshot().streamedHeapTotalBytes ==
          srv_backing::kPlacedUmaPoolHeapBytes);
    const auto placedCountersAfterCreate = pool.SnapshotPlacementCounters();
    CHECK(placedCountersAfterCreate.placements == placedCountersBeforeCreate.placements + 1ull &&
          placedCountersAfterCreate.newHeaps == placedCountersBeforeCreate.newHeaps + 1ull);

    // Reuse of the existing heap allocates no additional streamed heap.
    CHECK(createPlaced());
    CHECK(createPlaced());
    const auto placedCountersAfterReuse = pool.SnapshotPlacementCounters();
    CHECK(placedCountersAfterReuse.placements == placedCountersBeforeCreate.placements + 3ull &&
          placedCountersAfterReuse.newHeaps == placedCountersBeforeCreate.newHeaps + 1ull);

    // Independent committed control: creation charges no streamed heap pool,
    // and its logical SRV registration does not consume heap slack.
    using physical_budget::PhysicalMemoryPlace;
    using physical_budget::PhysicalMemoryPool;
    const auto beforeCommitted = budget->Snapshot();
    const D3D12_HEAP_PROPERTIES heap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(committed.GetAddressOf()))));
    CHECK(committed);
    const UINT64 committedBytes = device.GetResourceAllocationInfo(0u, 1u, &desc).SizeInBytes;
    const auto afterCommitted = budget->Snapshot();
    CHECK(afterCommitted.streamedHeapTotalBytes == beforeCommitted.streamedHeapTotalBytes &&
          afterCommitted.streamedHeapTakenBytes == beforeCommitted.streamedHeapTakenBytes &&
          afterCommitted.streamedHeapFreeBytes == beforeCommitted.streamedHeapFreeBytes);
    budget->RecordSrvTextureAlloc(committedBytes);
    const auto logicalOnly = budget->Snapshot();
    CHECK(logicalOnly.logicalSrvTextureBytes == beforeCommitted.logicalSrvTextureBytes + committedBytes);
    CHECK(logicalOnly.PoolBytes(PhysicalMemoryPool::Streamed, PhysicalMemoryPlace::Card) ==
              beforeCommitted.PoolBytes(PhysicalMemoryPool::Streamed, PhysicalMemoryPlace::Card) &&
          logicalOnly.streamedHeapTakenBytes == beforeCommitted.streamedHeapTakenBytes &&
          logicalOnly.streamedHeapFreeBytes == beforeCommitted.streamedHeapFreeBytes);

    placed.clear();
    committed.Reset();
    budget->RecordSrvTextureFree(committedBytes);
    pool.ReleaseForDevice(&device);
    CHECK(budget->Snapshot().streamedHeapTotalBytes == 0ull);
    std::puts("PASS: R40 placed heap creation and reuse verified, committed stays out of streamed heap accounting");
    return true;
}

// Historical R24: Unified PlacedUmaTextureHeapPool 4K/64K placement & empty-spare trim.
bool RunPlacedTextureHeapPoolOracle(ID3D12Device& device) {
    auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
    pool.ReleaseForDevice(&device);
    CHECK(pool.LiveHeapCapacityBytes() == 0ull);

    // NEW-LARP2-14: direct CoalescingFreeList contract backing PlacedPoolHeap
    // (best-fit recycled-first front-split allocation, exact max-contiguous
    // query, and failure-safe TryFree rejecting a repeated free unchanged).
    {
        pc_compat::memory::CoalescingFreeList fl;
        fl.Reset(4096ull);
        UINT64 off = 0ull;
        bool rec = false;
        CHECK(fl.AllocateBestFit(256ull, 1ull, 0ull, off, rec) && off == 0ull && !rec);
        CHECK(fl.AllocateBestFit(512ull, 1ull, 0ull, off, rec) && off == 256ull && !rec);
        CHECK(fl.AllocateBestFit(256ull, 1ull, 0ull, off, rec) && off == 768ull && !rec);
        CHECK(fl.TryFree(256ull, 512ull));
        CHECK(fl.MaxContiguousFreeBytes() == 3072ull);
        CHECK(fl.AllocateBestFit(256ull, 1ull, 0ull, off, rec) && off == 256ull && rec);
        CHECK(fl.AllocateBestFit(128ull, 1ull, 0ull, off, rec) && off == 512ull && rec);
        CHECK(fl.AllocateBestFit(200ull, 1ull, 0ull, off, rec) && off == 1024ull && !rec);
        CHECK(fl.TryFree(512ull, 128ull));
        const UINT64 freeBeforeDouble = fl.FreeBytes();
        CHECK(!fl.TryFree(512ull, 128ull));
        CHECK(fl.FreeBytes() == freeBeforeDouble);
    }
    {
        pc_compat::memory::CoalescingFreeList fl;
        fl.Reset(2048ull);
        UINT64 off = 0ull;
        bool rec = false;
        CHECK(fl.AllocateBestFit(128ull, 1ull, 0ull, off, rec) && off == 0ull);
        CHECK(fl.AllocateBestFit(256ull, 1ull, 0ull, off, rec) && off == 128ull);
        CHECK(fl.AllocateBestFit(128ull, 1ull, 0ull, off, rec) && off == 384ull);
        CHECK(fl.AllocateBestFit(512ull, 1ull, 0ull, off, rec) && off == 512ull);
        CHECK(fl.TryFree(512ull, 512ull));
        CHECK(fl.TryFree(128ull, 256ull));
        CHECK(fl.AllocateBestFit(200ull, 1ull, 0ull, off, rec) && off == 128ull && rec);
    }
    CHECK(RunPlacedHeapFreeCreditOracle(device));
    CHECK(RunPlacedHeapGrowthRefreshOracle(device));

    // 1. Small 16x16 RGBA8 textures: verify 4 KiB small placement into unified 16 MiB Small4K heap.
    const D3D12_RESOURCE_DESC smallDesc = test_fixtures::Texture2DDesc(
        16ull, 16u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, 1u,
        D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);

    D3D12_RESOURCE_DESC probeSmallDesc = smallDesc;
    probeSmallDesc.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    const auto defInfo = device.GetResourceAllocationInfo(0u, 1u, &smallDesc);
    const auto smallInfo = device.GetResourceAllocationInfo(0u, 1u, &probeSmallDesc);
    const bool hwSupports4k =
        smallInfo.SizeInBytes > 0ull &&
        smallInfo.SizeInBytes != UINT64_MAX &&
        smallInfo.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT &&
        smallInfo.SizeInBytes < defInfo.SizeInBytes;

    std::vector<ComPtr<ID3D12Resource>> smallTexes;
    smallTexes.reserve(16u);
    for (size_t i = 0u; i < 16u; ++i) {
        ComPtr<ID3D12Resource> tex;
        bool needsZero = false;
        UINT64 placedBytes = 0ull;
        CHECK(pool.TryCreatePlacedTexture(
            &device, smallDesc, tex, &defInfo, &needsZero, &placedBytes) == S_OK);
        CHECK(tex != nullptr);
        if (hwSupports4k) {
            CHECK(placedBytes < D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
            CHECK((placedBytes & (D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT - 1ull)) == 0ull);
            CHECK(tex->GetDesc().Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT);
        } else {
            CHECK(placedBytes == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
        }
        smallTexes.push_back(std::move(tex));
    }
    const UINT64 expectedSmallHeapBytes = hwSupports4k
        ? srv_backing::kPlacedUmaSmallPoolHeapBytes
        : srv_backing::kPlacedUmaPoolHeapBytes;
    const auto initialCapacity = pool.SnapshotActiveHeapCapacity();
    CHECK(initialCapacity.small4kBytes == (hwSupports4k ? expectedSmallHeapBytes : 0ull));
    CHECK(initialCapacity.standard64kBytes == (hwSupports4k ? 0ull : expectedSmallHeapBytes));
    CHECK(pool.LiveHeapCapacityBytes() == expectedSmallHeapBytes);

    // 2. Standard 64 KiB pool (64 MiB heaps) for >= 256 KiB BC7 textures.
    const D3D12_RESOURCE_DESC largeDesc = test_fixtures::Texture2DDesc(
        512ull, 512u, DXGI_FORMAT_BC7_UNORM, 1u, 1u,
        D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    const auto largeInfo = device.GetResourceAllocationInfo(0u, 1u, &largeDesc);

    std::vector<ComPtr<ID3D12Resource>> largeTexes;
    largeTexes.reserve(4u);
    for (size_t i = 0u; i < 4u; ++i) {
        ComPtr<ID3D12Resource> tex;
        UINT64 placedBytes = 0ull;
        CHECK(pool.TryCreatePlacedTexture(
            &device, largeDesc, tex, &largeInfo, nullptr, &placedBytes) == S_OK);
        CHECK(tex != nullptr && placedBytes >= 256ull * 1024ull);
        largeTexes.push_back(std::move(tex));
    }
    const UINT64 expectedCombinedBytes =
        expectedSmallHeapBytes + (hwSupports4k ? srv_backing::kPlacedUmaPoolHeapBytes : 0ull);
    const auto combinedCapacity = pool.SnapshotActiveHeapCapacity();
    CHECK(combinedCapacity.small4kBytes == (hwSupports4k ? expectedSmallHeapBytes : 0ull));
    CHECK(combinedCapacity.standard64kBytes == srv_backing::kPlacedUmaPoolHeapBytes);
    CHECK(combinedCapacity.TotalBytes() == expectedCombinedBytes);
    CHECK(pool.LiveHeapCapacityBytes() == expectedCombinedBytes);
    std::string registryTelemetry;
    cmdlist3d::AppendUmaMaterialTelemetryFields(registryTelemetry);
    char expectedPair[64]{};
    constexpr double kBytesPerMiB = 1024.0 * 1024.0;
    std::snprintf(expectedPair, sizeof(expectedPair), " p4k=%.1f p64k=%.1f)",
                static_cast<double>(combinedCapacity.small4kBytes) / kBytesPerMiB,
                static_cast<double>(combinedCapacity.standard64kBytes) / kBytesPerMiB);
    CHECK(registryTelemetry.find(expectedPair) != std::string::npos);

    // Drop all textures, prune + release empty spares -> 0 live heap capacity.
    smallTexes.clear();
    largeTexes.clear();
    pool.PruneExpired(&device);
    pool.TrimEmptySpares(&device);
    const auto emptyCapacity = pool.SnapshotActiveHeapCapacity();
    CHECK(emptyCapacity.small4kBytes == 0ull && emptyCapacity.standard64kBytes == 0ull);
    CHECK(pool.LiveHeapCapacityBytes() == 0ull);
    std::printf("[placed-registry-capacity] 4K=%llu 64K=%llu; after trim both zero\n",
                combinedCapacity.small4kBytes, combinedCapacity.standard64kBytes);

    std::printf("PASS: unified PlacedUmaTextureHeapPool oracle (hwSupports4k=%d, 4K/64K placement & spare trim) verified\n",
                hwSupports4k ? 1 : 0);
    return true;
}

// R71: lossless kept cache has no size cap. Dead-VA detach parks textures
// in kept, and neither the trim decision nor a total-budget trim at the
// unlimited bound releases them because of size.
bool RunKeptCacheNativePressureOracle(ID3D12Device& device) {
    constexpr UINT64 kTexBytes = 1024ull * 1024ull;
    constexpr UINT kCount = 4u;
    std::array<test_fixtures::ScopedVirtualAlloc, kCount> allocs;
    for (UINT i = 0u; i < kCount; ++i) {
        CHECK(allocs[i].Allocate(static_cast<SIZE_T>(kTexBytes), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        std::memset(allocs[i].Get(), static_cast<int>(0x40u + i), static_cast<SIZE_T>(kTexBytes));
    }
    const auto prior = PhysicalMemoryAccount::GetPrimaryAccount();
    const auto budget = std::make_shared<PhysicalMemoryAccount>();
    CHECK(budget);
    PhysicalMemoryAccount::AdapterMemoryConfig config{};
    config.dedicatedVideoMemoryBytes = 8ull * PhysicalMemoryAccount::kGiB;
    config.sharedSystemMemoryBytes = 8ull * PhysicalMemoryAccount::kGiB;
    budget->Initialize(config);
    PhysicalMemoryAccount::SetPrimaryAccount(budget);

    auto reg = ScarlettResourceAddressRegistry::Create();
    CHECK(reg != nullptr);
    auto resolver = ScarlettSrvBackingResolver::Create(&device, reg);
    CHECK(resolver != nullptr);
    auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
    // Detach any heap registered by the enclosing case so capacity and free
    // byte observations below describe only this phase's placed heap. The
    // enclosing bindings keep their native resources through heap leases.
    pool.ReleaseForDevice(&device);
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        if (resolver) resolver->Clear();
        pool.ReleaseForDevice(&device);
        PhysicalMemoryAccount::SetPrimaryAccount(prior);
    });
    resolver->SetPhysicalAccount(budget);
    resolver->SetTextureUploader(
        [](void*, ID3D12Device&, ID3D12Resource&, const D3D12_RESOURCE_DESC&, const void*) noexcept -> HRESULT {
            return S_OK;
        },
        nullptr);

    auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
    const UINT64 touchedFrame = recency.CurrentFrame() + 4ull;
    recency.UpdateCurrentFrame(touchedFrame);
    std::array<ID3D12Resource*, kCount> natives{};
    for (UINT i = 0u; i < kCount; ++i) {
        ScarlettSrvBackingResolver::DeferredUmaTextureDesc d{};
        d.isDeferred = true;
        d.titleAddr = allocs[i].Address();
        d.backingBytes = kTexBytes;
        d.scarlettDesc = test_fixtures::Texture2DDesc(
            512ull, 512u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, 1u,
            D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
        d.createFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.width = 512u;
        d.height = 512u;
        d.depthOrArray = 1u;
        d.mipLevels = 1u;
        d.srvMipLevels = 1u;
        ComPtr<ID3D12Resource> tex;
        CHECK(SUCCEEDED(resolver->MaterializeDeferredUmaTextureAndUpload(d, tex)) && tex != nullptr);
        natives[i] = tex.Get();
    }
    // The resolver owns the native resources now; dropping the test handles
    // lets a later kept drop destroy them and free their placed spans.
    const auto hasBinding = [&](UINT i) {
        ScarlettSrvBackingResolver::UmaTextureMeta entry{};
        return resolver->ResolveUmaTextureByNative(natives[i], entry) &&
            entry.titleAddress == allocs[i].Address();
    };
    for (UINT i = 0u; i < kCount; ++i) CHECK(hasBinding(i));

    for (UINT i = 0u; i < kCount; ++i) {
        CHECK(VirtualFree(allocs[i].Get(), static_cast<SIZE_T>(kTexBytes), MEM_DECOMMIT));
    }
    recency.UpdateCurrentFrame(touchedFrame + 8ull);
    const UINT64 liveBeforeDetach = resolver->LiveUmaTextureBytes();
    CHECK(liveBeforeDetach >= kCount * kTexBytes);
    (void)resolver->TrimKeptTexturesToBudget(UINT64_MAX);
    const UINT64 keptBefore = resolver->KeptTextureBytes();
    CHECK(keptBefore > 0ull && resolver->LiveUmaTextureBytes() < liveBeforeDetach);
    for (UINT i = 0u; i < kCount; ++i) CHECK(!hasBinding(i));
    CHECK(pool.LiveHeapCapacityBytes() > 0ull);
    CHECK(budget->Snapshot().keptCacheBytes == keptBefore);

    recency.UpdateCurrentFrame(touchedFrame + 16ull);
    const UINT64 trimmed = resolver->TrimKeptTexturesToBudget(UINT64_MAX);
    CHECK(trimmed == 0ull && resolver->KeptTextureBytes() == keptBefore);
    CHECK(budget->Snapshot().keptCacheBytes == keptBefore);
    std::printf("[R71] kept=%llu unlimited trim=%llu, heap capacity retained=%llu\n",
        keptBefore, trimmed,
        static_cast<unsigned long long>(pool.LiveHeapCapacityBytes()));
    std::puts("PASS: R71 kept-cache has no size cap; unlimited trim releases nothing");
    return true;
}

bool RunAliasTwinCopySourceMipOracle(ID3D12Device& device, bool bc)
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 adapterDesc{};
    const auto createFactory = Runtime().createDxgiFactory1;
    const auto luid = device.GetAdapterLuid();
    CHECK(createFactory && SUCCEEDED(createFactory(IID_PPV_ARGS(&factory))) &&
          SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) &&
          SUCCEEDED(adapter->GetDesc1(&adapterDesc)) &&
          (adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0);
    std::printf("copy-source-mip adapter=%ls LUID=%08lX:%08lX\n", adapterDesc.Description,
                static_cast<unsigned long>(luid.HighPart), static_cast<unsigned long>(luid.LowPart));

    constexpr unsigned char kPrimary = 0x11, kTwin = 0x22, kNew = 0x33;
    const UINT block = bc ? 4u : 1u;
    const UINT bytesPerBlock = bc ? 8u : 4u;
    const UINT extent = 2u * block;
    const auto dstDesc = test_fixtures::Texture2DDesc(extent, extent, bc ? DXGI_FORMAT_BC1_UNORM : DXGI_FORMAT_R32_UINT);
    auto srcDesc = dstDesc;
    srcDesc.MipLevels = 2u; // mip 1 is one block/texel, unlike the base mip and both aliases.
    const auto heap = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto makeTexture = [&](const auto& desc, ComPtr<ID3D12Resource>& out) {
        return SUCCEEDED(device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out.GetAddressOf())));
    };
    ComPtr<ID3D12Resource> primary, twin, source, primaryProxy, twinProxy, readback, upload;
    test_fixtures::CommandQueueFixture queue;
    test_fixtures::ScopedVirtualAlloc title;
    auto registry = ScarlettResourceAddressRegistry::Create();
    CHECK(registry && SUCCEEDED(queue.Initialize(&device)) &&
          title.Allocate(kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) &&
          makeTexture(dstDesc, primary) && makeTexture(dstDesc, twin) && makeTexture(srcDesc, source));
    // CopyTextureRegionX tracks these raw destinations until their native owners release them.
    TestTrackerRetireTag::Attach(primary.Get());
    TestTrackerRetireTag::Attach(twin.Get());
    CHECK(SUCCEEDED(ScarlettResource::Wrap(primary.Get(), title.Address(), kPage, true,
              IID_PPV_ARGS(primaryProxy.GetAddressOf()), registry, &dstDesc)) &&
          SUCCEEDED(ScarlettResource::Wrap(twin.Get(), title.Address(), kPage, true,
              IID_PPV_ARGS(twinProxy.GetAddressOf()), registry, &dstDesc)));
    D3D12_TEXTURE_COPY_LOCATION read{nullptr, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    UINT64 readBytes = 0u;
    device.GetCopyableFootprints(&dstDesc, 0u, 1u, 0u, &read.PlacedFootprint, nullptr, nullptr, &readBytes);
    CHECK(SUCCEEDED(test_fixtures::CreateCommittedBuffer(
        &device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readBytes, readback)));
    CHECK(SUCCEEDED(test_fixtures::CreateCommittedBuffer(
        &device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, readBytes, upload)));
    read.pResource = readback.Get();
    // Fill by footprint, not by texel count: a BC1 row is one or two 8-byte blocks here.
    const auto seed = [&](ID3D12Resource* texture, UINT sub, unsigned char sentinel) {
        D3D12_TEXTURE_COPY_LOCATION from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        const auto desc = texture->GetDesc();
        UINT64 bytes = 0u;
        device.GetCopyableFootprints(&desc, sub, 1u, 0u, &from.PlacedFootprint, nullptr, nullptr, &bytes);
        CHECK(bytes > 0u && bytes <= readBytes);
        void* mapped = nullptr;
        constexpr D3D12_RANGE noRead{0u, 0u};
        CHECK(SUCCEEDED(upload->Map(0u, &noRead, &mapped)) && mapped);
        std::memset(mapped, sentinel, static_cast<size_t>(bytes));
        upload->Unmap(0u, nullptr);

        CHECK(SUCCEEDED(queue.BeginRecording()));
        auto barrier = test_fixtures::TransitionBarrier(
            texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST, sub);
        queue.List()->ResourceBarrier(1u, &barrier);
        D3D12_TEXTURE_COPY_LOCATION to{texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.SubresourceIndex = sub;
        queue.List()->CopyTextureRegion(&to, 0u, 0u, 0u, &from, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        queue.List()->ResourceBarrier(1u, &barrier);
        return SUCCEEDED(queue.SubmitAndWait(10000u));
    };
    CHECK(seed(source.Get(), 1u, kNew));
    const auto verify = [&](ID3D12Resource* texture, UINT x, unsigned char sentinel, const char* label) {
        CHECK(SUCCEEDED(queue.BeginRecording()));
        auto barrier = test_fixtures::TransitionBarrier(texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const D3D12_TEXTURE_COPY_LOCATION loc{texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        queue.List()->ResourceBarrier(1u, &barrier);
        queue.List()->CopyTextureRegion(&read, 0u, 0u, 0u, &loc, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        queue.List()->ResourceBarrier(1u, &barrier);
        CHECK(SUCCEEDED(queue.SubmitAndWait(10000u)));
        void* mapped = nullptr;
        CHECK(SUCCEEDED(readback->Map(0u, nullptr, &mapped)) && mapped);
        constexpr D3D12_RANGE noWrite{0u, 0u};
        const auto unmap = test_fixtures::MakeScopeExit([&] { readback->Unmap(0u, &noWrite); });
        for (UINT y = 0u; y < 2u; ++y) {
            const auto* row = static_cast<const unsigned char*>(mapped) +
                read.PlacedFootprint.Offset + UINT64(y) * read.PlacedFootprint.Footprint.RowPitch;
            for (UINT col = 0u; col < 2u; ++col) {
                const unsigned want = y == 0u && col == x / block ? kNew : sentinel;
                for (UINT i = 0u; i < bytesPerBlock; ++i) {
                    const unsigned got = row[col * bytesPerBlock + i];
                    if (got == want) continue;
                    std::fprintf(stderr, "%s dstX=%u block(%u,%u) byte=%u got=%02X expected=%02X\n",
                                 label, x, col, y, i, got, want);
                    return false;
                }
            }
        }
        return true;
    };

    const D3D12_BOX full{0u, 0u, 0u, block, block, 1u};
    bool twinOk = true;
    for (const D3D12_BOX* box : {&full, static_cast<const D3D12_BOX*>(nullptr)}) {
        for (UINT x : {0u, block}) {
            CHECK(seed(primary.Get(), 0u, kPrimary) && seed(twin.Get(), 0u, kTwin) &&
                  SUCCEEDED(queue.BeginRecording()));
            std::unique_ptr<ScarlettCommandList, ReleaseRecording> list(
                new ScarlettCommandList(ComPtr<ID3D12GraphicsCommandList>(queue.List()), queue.Allocator(), false, nullptr));
            list->resourceRegistry = registry;
            const CommandListTextureStates::StateRequest states[]{
                {primary.Get(), 0u, D3D12_RESOURCE_STATE_COPY_DEST},
                {twin.Get(), 0u, D3D12_RESOURCE_STATE_COPY_DEST},
                {source.Get(), 1u, D3D12_RESOURCE_STATE_COPY_SOURCE}};
            CHECK(SUCCEEDED(list->textureStates.EnsureBatch(*queue.List(), device, states)));
            D3D12_TEXTURE_COPY_LOCATION src{source.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            src.SubresourceIndex = 1u;
            const D3D12_TEXTURE_COPY_LOCATION dst{primaryProxy.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            ScarlettCommandList::CopyTextureRegionX(list.get(), &dst, x, 0u, 0u, &src, box);
            list->textureStates.Restore(*queue.List());
            CHECK(SUCCEEDED(list->recordingStatus) && SUCCEEDED(queue.SubmitAndWait(10000u)));
            CHECK(verify(primary.Get(), x, kPrimary, "primary"));
            const bool ok = verify(twin.Get(), x, kTwin, box ? "explicit box twin" : "null box twin");
            if (box) CHECK(ok);
            twinOk &= ok;
        }
    }
    return twinOk;
}

bool RunTextureViewPfnRemapOracle(ID3D12Device& device, const char* xmemPath)
{
    PhysicalFixture physical;
    constexpr std::array<size_t, 1u> aPages{0u}, bPages{1u};
    CHECK(physical.Load(xmemPath) && physical.AllocatePages(3u) &&
          physical.OpenWindow(kLeft, aPages) && physical.OpenWindow(kBridge, bPages));
    std::memset(physical.Data(kLeft), 0x27, kPage);
    std::memset(physical.Data(kBridge), 0x4D, kPage);

    const auto guestDesc = test_fixtures::Texture2DDesc(128u, 128u, DXGI_FORMAT_R8G8B8A8_UNORM,
        1u, 1u, D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    const auto nativeDesc = test_fixtures::Texture2DDesc(128u, 128u, DXGI_FORMAT_R8G8B8A8_UNORM);
    const auto heapProps = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> native, a, b;
    auto registry = ScarlettResourceAddressRegistry::Create();
    CHECK(registry && SUCCEEDED(device.CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE,
        &nativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(native.GetAddressOf()))));
    // A is the newest native registration, but the SRV was authored for B.
    CHECK(SUCCEEDED(ScarlettResource::Wrap(native.Get(), physical.Va(kBridge), kPage, true,
              IID_PPV_ARGS(b.GetAddressOf()), registry, &guestDesc)) &&
          SUCCEEDED(ScarlettResource::Wrap(native.Get(), physical.Va(kLeft), kPage, true,
              IID_PPV_ARGS(a.GetAddressOf()), registry, &guestDesc)));
    ScarlettResourceAddressRegistry::ResolvedEntry primary{};
    CHECK(registry->ResolveByNative(native.Get(), primary) && primary.baseAddress == physical.Va(kLeft));

    using Bridge = ScarlettDescriptorBridge;
    auto bridge = std::make_shared<Bridge>(&device, registry);
    bridge->SetCpuCopyMirrorEnabled(true);
    bridge->SetTranslatedHeapLayout(63u, 0u);
    std::array<Bridge::CpuMirrorToken, 128u> tokens{};
    const UINT64 base = reinterpret_cast<UINT64>(tokens.data());
    const UINT increment = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    Bridge::HeapOptions opts{};
    opts.xboxCpu = {base, increment};
    opts.xboxGpu = opts.xboxCpu;
    opts.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        static_cast<UINT>(tokens.size()), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    constexpr UINT viewSlot = 80u;
    CHECK(increment == sizeof(tokens[0]) && SUCCEEDED(bridge->CreateHeap(desc, opts, heap)) &&
          heap && viewSlot >= heap->DirectVisibleCount());
    const UINT64 viewTitle = base + UINT64{viewSlot} * increment;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = nativeDesc.Format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1u;
    CHECK(SUCCEEDED(bridge->CreateShaderResourceView(b.Get(), &srv, {viewTitle})));
    const auto initialToken = tokens[viewSlot];

    auto uploader = ScarlettUmaUploader::Create(&device);
    test_fixtures::CommandQueueFixture queue;
    CHECK(uploader && SUCCEEDED(queue.Initialize(&device)));
    const auto sync = [&](bool useSummary, uint32_t word) {
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        ComPtr<Bridge::DynamicTableLease> lease;
        if (FAILED(bridge->ResolveGpuTableForTranslated(viewTitle, 1u, gpu, nullptr, nullptr, nullptr, &lease, true)) ||
            !lease || FAILED(queue.BeginRecording())) return false;
        ComPtr<ID3D12GraphicsCommandList> desktop{queue.List()};
        std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
            new ScarlettCommandList(std::move(desktop), queue.Allocator(), false, nullptr), &ScarlettCommandList::Release);
        if (!list->stream.Initialize(GetScarlettCommandListVTable(true, true, false), 64u)) return false;
        list->descriptors = bridge;
        list->resourceRegistry = registry;
        list->umaUploader = uploader;
        const auto summary = lease->ResourceAccessSummary();
        if (!summary || summary->textureEntries.size() != 1u ||
            summary->textureEntries.front().titleAddr != physical.Va(kBridge)) return false;
        bool recordedUpload = false;
        translated_gfx_detail::SyncTranslatedTableUmaTextures(*list, viewTitle, 1u, recordedUpload, nullptr,
            std::span{&tokens[viewSlot], 1u}, useSummary ? summary.get() : nullptr, useSummary ? lease.Get() : nullptr);
        return SUCCEEDED(queue.SubmitAndWait(10000u)) && test_fixtures::VerifyTextureSubresourceU32(
            queue, native.Get(), 0u, word, "SRV follows the authored VA across PFN remap");
    };
    CHECK(sync(true, 0x4D4D4D4Du));
    CHECK(physical.RemapPage(kBridge, 0u, 2u));
    std::memset(physical.Data(kBridge), 0x63, kPage);
    CHECK(std::memcmp(&initialToken, &tokens[viewSlot], sizeof(initialToken)) == 0 &&
          sync(false, 0x63636363u) && physical.Data(kLeft)[0] == std::byte{0x27});
    return true;
}

bool RunPostUploadWatchPfnRemapOracle(ID3D12Device& device, const char* xmemPath)
{
    PhysicalFixture physical;
    constexpr std::array<size_t, 2u> sourcePages{0u, 1u};
    constexpr std::array<size_t, 1u> replacementPage{2u};
    CHECK(physical.Load(xmemPath) && physical.AllocatePages(3u) &&
          physical.OpenWindow(kLeft, sourcePages) && physical.OpenWindow(kBridge, sourcePages) &&
          physical.OpenWindow(kRight, replacementPage));
    std::memset(physical.Data(kLeft), 0x27, 2u * kPage);

    auto uploader = ScarlettUmaUploader::Create(&device);
    auto resolver = ScarlettSrvBackingResolver::Create(&device, nullptr);
    test_fixtures::CommandQueueFixture queue;
    CHECK(uploader && resolver && SUCCEEDED(queue.Initialize(&device)));
    resolver->SetTextureUploader(&ScarlettUmaUploader::UploadTextureCallback, uploader.get());
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        resolver->Clear();
        srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(&device);
    });

    ScarlettSrvBackingResolver::DeferredUmaTextureDesc view{};
    view.isDeferred = true;
    view.titleAddr = physical.Va(kBridge);
    view.width = view.height = 128u;
    view.depthOrArray = 1u;
    constexpr UINT16 mipLevels = 2u;
    view.mipLevels = mipLevels;
    view.srvMipLevels = mipLevels;
    view.expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    view.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.createFmt = view.viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    view.scarlettDesc = test_fixtures::Texture2DDesc(view.width, view.height, view.createFmt, mipLevels, 1u);
    ScarlettTextureLayout layout{};
    CHECK(ComputeScarlettTextureLayout(view.scarlettDesc, layout) == S_OK && layout.pattern2d &&
          layout.totalSizeBytes <= 2u * kPage &&
          layout.totalSizeBytes >= srv_backing::kMipOnDemandMinTotalBytes);
    const size_t mip1Offset = layout.mips[1].offsetBytes;
    const size_t mip1Bytes = layout.SubresourceBytes(layout.mips[1]);
    CHECK(!layout.mips[1].inMipTail && mip1Bytes > 0u &&
          mip1Offset + mip1Bytes <= kPage && mip1Offset + mip1Bytes <= layout.mips[0].offsetBytes);
    // The 4 KiB tiled chain puts mip 1 first. Preserve every other byte of the remapped PFN.
    std::memcpy(physical.Data(kRight), physical.Data(kLeft), kPage);
    std::memset(physical.Data(kRight) + mip1Offset, 0x63, mip1Bytes);
    view.backingBytes = layout.totalSizeBytes;
    auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
    const UINT64 initialFrame = recency.CurrentFrame() + 8ull;
    recency.UpdateCurrentFrame(initialFrame);
    ComPtr<ID3D12Resource> native;
    CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(view, native) == S_OK && native);
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, native.Get(), 1u, 0x27272727u, "initial watched mip"));

    auto& rechecks = srv_backing::UmaStreamingRecheckRegistry::Instance();
    std::vector<srv_backing::StreamingRecheckEntry> entries;
    rechecks.CollectBatch(resolver.get(), 1u, entries);
    CHECK(entries.size() == 1u && entries[0].resource == native.Get() && entries[0].postUploadWatch &&
          entries[0].nextRecheckFrame > initialFrame + 1ull && entries[0].lastProbedXmemGen != 0ull);
    const auto initial = entries[0];
    const auto before = mapped_identity::QueryDirectPhysicalSpan(view.titleAddr, kPage);
    CHECK(physical.RemapPage(kBridge, 0u, 2u));
    const auto after = mapped_identity::QueryDirectPhysicalSpan(view.titleAddr, kPage);
    CHECK(before.Valid() && after.Valid() && before.firstPfn != after.firstPfn &&
          after.mappingGeneration != initial.lastProbedXmemGen);
    // This is a real remap of the same title VA, with no storage-write notification.
    CHECK(srv_backing::XcrdapiDirtyRangeTracker::Instance().CurrentEpoch() == initial.lastProbedXcrdapiEpoch);
    auto& maintenance = srv_backing::StreamingRecheckResolverRegistry::Instance();
    srv_backing::StreamingRecheckTelemetry telemetry{};
    std::vector<UINT64> rebind;
    maintenance.RunForOwner(resolver.get(), initialFrame + 1ull, after.mappingGeneration,
        ::GetTickCount64(), rebind, telemetry);
    entries.clear();
    rechecks.CollectBatch(resolver.get(), 1u, entries);
    CHECK(telemetry.checks == 0u && entries.size() == 1u &&
          entries[0].lastProbedXmemGen == initial.lastProbedXmemGen);
    maintenance.RunForOwner(resolver.get(), initial.nextRecheckFrame, after.mappingGeneration,
        ::GetTickCount64(), rebind, telemetry);
    entries.clear();
    rechecks.CollectBatch(resolver.get(), 1u, entries);
    CHECK(telemetry.checks == 1u && entries.size() == 1u &&
          entries[0].lastProbedXmemGen == after.mappingGeneration);
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, native.Get(), 1u, 0x63636363u, "watch refreshes remapped mip"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, native.Get(), 0u, 0x27272727u, "watch preserves unchanged mip"));
    CHECK(physical.Data(kLeft)[mip1Offset] == std::byte{0x27} && rebind.empty());
    return true;
}

bool RunMixedUmaTextureAliasOracle(ID3D12Device& device, const char* xmemPath)
{
    PhysicalFixture physical;
    constexpr std::array<size_t, 2u> ownerPages{0u, 1u}, mixedPages{0u, 2u};
    CHECK(physical.Load(xmemPath) && physical.AllocatePages(3u) &&
          physical.OpenWindow(kLeft, ownerPages) && physical.OpenWindow(kBridge, mixedPages) &&
          physical.OpenWindow(kRight, ownerPages));
    std::memset(physical.Data(kLeft), 0x27, kPage);
    std::memset(physical.Data(kLeft) + kPage, 0x4D, kPage);
    std::memset(physical.Data(kBridge) + kPage, 0x63, kPage);
    CHECK(physical.UnmapPage(kBridge, 0u) && physical.UnmapPage(kRight, 0u) && physical.UnmapPage(kRight, 1u));

    UINT64 cpu = 0ull;
    CHECK(mapped_identity::QueryUmaRange(physical.Va(kBridge), kPage, &cpu) == MEM_COMMIT && cpu == physical.Va(kLeft));
    CHECK(mapped_identity::QueryUmaRange(physical.Va(kBridge), 2u * kPage, &cpu) == MEM_RESERVE);
    CHECK(mapped_identity::QueryUmaRange(physical.Va(kRight), 2u * kPage, &cpu) == MEM_COMMIT && cpu == physical.Va(kLeft));

    auto uploader = ScarlettUmaUploader::Create(&device);
    auto resolver = ScarlettSrvBackingResolver::Create(&device, nullptr);
    test_fixtures::CommandQueueFixture queue;
    CHECK(uploader && resolver && SUCCEEDED(queue.Initialize(&device)));
    resolver->SetTextureUploader(&ScarlettUmaUploader::UploadTextureCallback, uploader.get());
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        resolver->Clear();
        srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(&device);
    });

    ScarlettSrvBackingResolver::DeferredUmaTextureDesc view{};
    view.isDeferred = true;
    view.backingBytes = 2u * kPage;
    view.width = view.height = 128u;
    view.depthOrArray = 2u;
    view.mipLevels = 1u;
    view.srvMipLevels = 1u;
    view.expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    view.viewDim = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    view.createFmt = view.viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    view.scarlettDesc = test_fixtures::Texture2DDesc(view.width, view.height, view.createFmt,
        view.mipLevels, view.depthOrArray, D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    ScarlettTextureLayout layout{};
    CHECK(ComputeScarlettTextureLayout(view.scarlettDesc, layout) == S_OK &&
          layout.arrayStrideBytes == kPage && layout.totalSizeBytes == view.backingBytes);
    const auto materialize = [&](size_t window, ComPtr<ID3D12Resource>& out) {
        view.titleAddr = physical.Va(window);
        return resolver->MaterializeDeferredUmaTextureAndUpload(view, out) == S_OK && out;
    };
    ComPtr<ID3D12Resource> owner, mixed, alias;
    CHECK(materialize(kLeft, owner) && materialize(kBridge, mixed) && materialize(kRight, alias));
    CHECK(mixed.Get() != owner.Get() && alias.Get() == owner.Get());
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, owner.Get(), 1u, 0x4D4D4D4Du, "peer second slice"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, mixed.Get(), 0u, 0x27272727u, "mixed aliased first slice"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, mixed.Get(), 1u, 0x63636363u, "mixed direct second slice"));
    return true;
}

enum class SharedTextureRebindMode { Initial, Upgrade, UpgradeKept, UpgradeThenShare };

bool RunSharedTextureDescriptorRebindOracle(ID3D12Device& device, bool remap = false,
    const char* xmemPath = nullptr, SharedTextureRebindMode mode = SharedTextureRebindMode::Initial)
{
    const bool upgrade = mode != SharedTextureRebindMode::Initial;
    const bool keptUpgrade = mode == SharedTextureRebindMode::UpgradeKept;
    const bool upgradeThenShare = mode == SharedTextureRebindMode::UpgradeThenShare;
    CHECK(!keptUpgrade || !remap);
    CHECK(!upgradeThenShare || remap);
    using Bridge = ScarlettDescriptorBridge;
    auto registry = ScarlettResourceAddressRegistry::Create();
    auto resolver = ScarlettSrvBackingResolver::Create(&device, registry);
    auto uploader = ScarlettUmaUploader::Create(&device);
    test_fixtures::CommandQueueFixture queue;
    CHECK(registry && resolver && uploader && SUCCEEDED(queue.Initialize(&device)));
    resolver->SetTextureUploader(&ScarlettUmaUploader::UploadTextureCallback, uploader.get());
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        resolver->Clear();
        srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(&device);
    });
    // Kept reuse does not need the live sharing write-notification channel.
    const bool prevConnected =
        srv_backing::XcrdapiDirtyRangeTrackerTestAccess::SetSingletonConnected(!keptUpgrade);
    const auto connectedRestore = test_fixtures::MakeScopeExit([&]() noexcept {
        (void)srv_backing::XcrdapiDirtyRangeTrackerTestAccess::SetSingletonConnected(prevConnected);
    });

    const auto packed = test_fixtures::Texture2DDesc(128u, 128u, DXGI_FORMAT_R8G8B8A8_UNORM, 2u, 1u);
    ScarlettTextureLayout layout{};
    CHECK(ComputeScarlettTextureLayout(packed, layout) == S_OK);
    PhysicalFixture physical;
    test_fixtures::ScopedVirtualAlloc a, b;
    void* aBytes = nullptr;
    void* bBytes = nullptr;
    if (remap) {
        constexpr std::array<size_t, 2u> aPages{0u, 1u}, bPages{2u, 3u}, replacement{4u, 5u};
        CHECK(layout.totalSizeBytes <= 2u * kPage && physical.Load(xmemPath) && physical.AllocatePages(7u) &&
              physical.OpenWindow(kLeft, aPages) && physical.OpenWindow(kBridge, bPages) &&
              physical.OpenWindow(kRight, replacement));
        aBytes = physical.Data(kLeft);
        bBytes = physical.Data(kBridge);
        std::memset(physical.Data(kRight), 0x63, 2u * kPage);
    } else {
        CHECK(a.Allocate(layout.totalSizeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) &&
              b.Allocate(layout.totalSizeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        aBytes = a.Get();
        bBytes = b.Get();
    }
    const UINT64 aVa = reinterpret_cast<UINT64>(aBytes), bVa = reinterpret_cast<UINT64>(bBytes);
    std::memset(aBytes, 0x27, layout.totalSizeBytes);
    std::memset(bBytes, 0x27, layout.totalSizeBytes);

    if (upgrade) {
        // The clamped B texture is not the full-range candidate; only the
        // upgraded texture is (A first in existing modes, B first here).
        ScarlettSrvBackingResolver::DeferredUmaTextureDesc view{};
        view.isDeferred = true;
        view.backingBytes = layout.totalSizeBytes;
        view.scarlettDesc = packed;
        view.expectedDim = packed.Dimension;
        view.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.createFmt = view.viewFmt = packed.Format;
        view.width = static_cast<UINT>(packed.Width);
        view.height = packed.Height;
        view.depthOrArray = packed.DepthOrArraySize;
        view.mipLevels = packed.MipLevels;
        view.srvMipLevels = packed.MipLevels;
        if (keptUpgrade) {
            const auto& tail = layout.mips[1];
            for (void* bytes : {aBytes, bBytes}) {
                std::memset(static_cast<std::byte*>(bytes) + tail.offsetBytes, 0x4D, layout.SubresourceBytes(tail));
            }
        }
        ComPtr<ID3D12Resource> full, coarse, upgraded;
        auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
        recency.UpdateCurrentFrame(recency.CurrentFrame() + 8ull);
        if (!upgradeThenShare) {
            view.titleAddr = aVa;
            CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(view, full) == S_OK && full);
        }
        view.titleAddr = bVa;
        const auto& fine = layout.mips[0];
        std::memset(static_cast<std::byte*>(bBytes) + fine.offsetBytes, 0, layout.SubresourceBytes(fine));
        CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(view, coarse) == S_OK && coarse &&
              coarse->GetDesc().MipLevels == 1u);
        auto& store = srv_backing::TextureContentStore::Instance();
        UINT64 keptHits = 0ull;
        if (keptUpgrade) {
            // Age out the binding without evicting its indexed native texture.
            CHECK(VirtualFree(aBytes, layout.totalSizeBytes, MEM_DECOMMIT));
            recency.UpdateCurrentFrame(recency.CurrentFrame() + 4ull);
            (void)resolver->TrimKeptTexturesToBudget(UINT64_MAX);
            const auto parked = store.SnapshotStats(resolver.get());
            ScarlettSrvBackingResolver::UmaTextureMeta binding{};
            CHECK(parked.keptCount == 1ull && !resolver->ResolveUmaTextureByTitleVa(full.Get(), aVa, binding));
            keptHits = parked.dedupHitsKept;
        }
        std::memset(static_cast<std::byte*>(bBytes) + fine.offsetBytes, 0x27, layout.SubresourceBytes(fine));
        recency.UpdateCurrentFrame(recency.CurrentFrame() + 1ull);
        CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(view, upgraded) == S_OK && upgraded &&
              upgraded->GetDesc().MipLevels == packed.MipLevels);
        std::vector<UINT64> pending;
        srv_backing::UmaStreamingRecheckRegistry::Instance().DrainPendingRebindVas(resolver.get(), pending);
        CHECK(std::find(pending.begin(), pending.end(), bVa) != pending.end());
        if (keptUpgrade) {
            ScarlettSrvBackingResolver::UmaTextureMeta binding{};
            CHECK(upgraded.Get() == full.Get() && store.SnapshotStats(resolver.get()).dedupHitsKept == keptHits + 1ull &&
                  resolver->ResolveUmaTextureByTitleVa(upgraded.Get(), bVa, binding));
            return test_fixtures::VerifyTextureSubresourceU32(queue, upgraded.Get(), 0u, 0x27272727u, "kept fine mip") &&
                   test_fixtures::VerifyTextureSubresourceU32(queue, upgraded.Get(), 1u, 0x4D4D4D4Du, "kept tail mip");
        }
        if (upgradeThenShare) {
            // B upgraded first; A now joins the same indexed full texture by content.
            view.titleAddr = aVa;
            CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(view, full) == S_OK && full &&
                  full.Get() == upgraded.Get());
        }
    }

    Bridge bridge(&device, registry);
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(63u, 0u);
    bridge.SetDeferredUmaTexMaterializeCallback(
        [](void* ctx, const Bridge::DeferredUmaTexMirrorDesc& mirror, bool allowCreate,
           ComPtr<ID3D12Resource>& native, D3D12_SHADER_RESOURCE_VIEW_DESC& srv) noexcept -> HRESULT {
            auto* cache = static_cast<ScarlettSrvBackingResolver*>(ctx);
            ScarlettSrvBackingResolver::DeferredUmaTextureDesc request{};
            request.isDeferred = true;
            request.titleAddr = mirror.titleAddr;
            request.backingBytes = mirror.backingBytes;
            request.scarlettDesc = mirror.scarlettDesc;
            request.expectedDim = mirror.expectedDim;
            request.viewDim = mirror.viewDim;
            request.createFmt = mirror.createFmt;
            request.viewFmt = mirror.viewFmt;
            request.width = mirror.width;
            request.height = mirror.height;
            request.depthOrArray = mirror.depthOrArray;
            request.mipLevels = mirror.mipLevels;
            request.srvMipLevels = mirror.srvMipLevels;
            const HRESULT hr = allowCreate ? cache->MaterializeDeferredUmaTextureAndUpload(request, native)
                                           : cache->LookupDeferredUmaTexture(request, native);
            if (hr != S_OK) return hr;
            return cache->BuildSrvDescForDeferredUmaTexture(request, native.Get(), srv) ? S_OK : E_FAIL;
        }, resolver.get());
    bridge.SetPendingRawMaterializeCallback(
        [](void* ctx, const Bridge::PendingRawWriteRequest& request, bool /*commitToDestination*/,
           Bridge::PendingRawMaterializeResult& out) noexcept {
            if (request.isUav || request.resLen < sizeof(D3D12_RESOURCE_DESC) || request.viewLen < 0x30u) return false;
            auto& mirror = out.deferredUmaTex;
            std::memcpy(&mirror.scarlettDesc, request.resBytes, sizeof(mirror.scarlettDesc));
            std::memcpy(&mirror.titleAddr, request.viewBytes + 0x28u, sizeof(mirror.titleAddr));
            mirror.backingBytes = static_cast<const ScarlettTextureLayout*>(ctx)->totalSizeBytes;
            mirror.expectedDim = mirror.scarlettDesc.Dimension;
            mirror.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
            mirror.createFmt = mirror.viewFmt = mirror.scarlettDesc.Format;
            mirror.width = static_cast<UINT>(mirror.scarlettDesc.Width);
            mirror.height = mirror.scarlettDesc.Height;
            mirror.depthOrArray = mirror.scarlettDesc.DepthOrArraySize;
            mirror.mipLevels = mirror.scarlettDesc.MipLevels;
            mirror.srvMipLevels = mirror.scarlettDesc.MipLevels;
            out.ok = true;
            out.isDeferredUmaTex = true;
            return true;
        }, &layout);

    std::array<Bridge::CpuMirrorToken, 128u> tokens{};
    const UINT64 base = reinterpret_cast<UINT64>(tokens.data());
    const UINT increment = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    Bridge::HeapOptions opts{};
    opts.xboxCpu = {base, increment};
    opts.xboxGpu = opts.xboxCpu;
    opts.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        static_cast<UINT>(tokens.size()), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    constexpr UINT firstSlot = 80u;
    CHECK(increment == sizeof(tokens[0]) && SUCCEEDED(bridge.CreateHeap(desc, opts, heap)) &&
          heap && firstSlot >= heap->DirectVisibleCount());
    const UINT64 tableTitle = base + UINT64{firstSlot} * increment;
    const auto writeView = [&](UINT slot, UINT64 va) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = packed.Format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = packed.MipLevels;
        std::array<uint8_t, 0x30u> bytes{};
        static_assert(sizeof(srv) == 0x28u);
        std::memcpy(bytes.data(), &srv, sizeof(srv));
        std::memcpy(bytes.data() + sizeof(srv), &va, sizeof(va));
        return SUCCEEDED(bridge.StagePendingRawWrite(tableTitle + UINT64{slot} * increment, false,
            &packed, static_cast<uint8_t>(sizeof(packed)), bytes.data(), static_cast<uint8_t>(bytes.size())));
    };
    CHECK(writeView(0u, aVa) && writeView(1u, bVa));
    const auto resolve = [&](ComPtr<Bridge::DynamicTableLease>& lease) {
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        return SUCCEEDED(bridge.ResolveGpuTableForTranslated(tableTitle, 2u, gpu, nullptr, nullptr, nullptr, &lease, true)) && lease;
    };
    ComPtr<Bridge::DynamicTableLease> oldLease, newLease;
    CHECK(resolve(oldLease));
    const auto oldSummary = oldLease->ResourceAccessSummary();
    CHECK(oldSummary && oldSummary->textureEntries.size() == 2u);
    ID3D12Resource* const oldResource = oldSummary->textureEntries[0].resource;
    ID3D12Resource* const oldB = oldSummary->textureEntries[1].resource;
    const bool shared = oldResource == oldB;
    CHECK(oldResource && oldB && (shared || upgrade));
    if (upgrade) {
        CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, oldB, 1u, 0x27272727u, "B before mutation"));
    }
    // Capture B's shared watch before the remap below: the due recheck erases
    // this binding when it detaches B, and the remap advances the mapping
    // generation, so neither the entry nor its sampled generation survives
    // for a later collection. The snapshot is asserted at the end, after the
    // rebind result, so a missing sampled mapping fails there first.
    srv_backing::StreamingRecheckEntry bWatchBeforeRemap{};
    bool haveBWatchBeforeRemap = false;
    UINT64 bGenerationBeforeRemap = 0ull;
    if (upgradeThenShare) {
        auto& watches = srv_backing::UmaStreamingRecheckRegistry::Instance();
        using Watch = srv_backing::StreamingRecheckEntry;
        std::vector<Watch> entries;
        constexpr size_t fullRing = (std::numeric_limits<size_t>::max)();
        watches.CollectBatch(resolver.get(), fullRing, entries);
        const auto bWatch = std::find_if(entries.begin(), entries.end(), [&](const Watch& e) {
            return e.resource == oldB && e.titleAddr == bVa;
        });
        if (bWatch != entries.end()) {
            bWatchBeforeRemap = *bWatch;
            haveBWatchBeforeRemap = true;
            bGenerationBeforeRemap =
                mapped_identity::QueryDirectPhysicalSpan(bVa, layout.totalSizeBytes).mappingGeneration;
        }
    }

    ComPtr<ID3D12Fence> readGate, readDone;
    ComPtr<ID3D12Resource> oldPixels;
    bool readPending = false;
    const auto completeRead = [&]() noexcept {
        return SUCCEEDED(readGate->Signal(1ull)) &&
            SUCCEEDED(test_fixtures::WaitForNativeFence(
                readDone.Get(), 1ull, 10000u, queue.FenceEvent(), &device));
    };
    const auto drainPendingRead = test_fixtures::MakeScopeExit([&]() noexcept {
        if (readPending) (void)completeRead();
    });
    if (remap) {
        auto copyDesc = oldResource->GetDesc();
        copyDesc.Alignment = 0ull;
        const auto heapProps = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
        CHECK(SUCCEEDED(device.CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE,
            &copyDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(oldPixels.GetAddressOf()))));
        CHECK(SUCCEEDED(device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(readGate.GetAddressOf()))) &&
              SUCCEEDED(device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(readDone.GetAddressOf()))) &&
              SUCCEEDED(queue.BeginRecording()));
        auto source = test_fixtures::TransitionBarrier(
            oldResource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        queue.List()->ResourceBarrier(1u, &source);
        queue.List()->CopyResource(oldPixels.Get(), oldResource);
        std::swap(source.Transition.StateBefore, source.Transition.StateAfter);
        const D3D12_RESOURCE_BARRIER restore[]{source, test_fixtures::TransitionBarrier(
            oldPixels.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON)};
        queue.List()->ResourceBarrier(static_cast<UINT>(std::size(restore)), restore);
        CHECK(SUCCEEDED(queue.CloseIfOpen()) && SUCCEEDED(uploader->SyncPendingImmediateUploadsOnQueue(queue.Queue())) &&
              SUCCEEDED(queue.Queue()->Wait(readGate.Get(), 1ull)));
        ID3D12CommandList* const list = queue.List();
        queue.Queue()->ExecuteCommandLists(1u, &list);
        readPending = true;
        CHECK(SUCCEEDED(queue.Queue()->Signal(readDone.Get(), 1ull)));
    }

    // Only production maintenance and descriptor resolution observe the
    // change, while the recorded descriptor lease retains the old pixels.
    auto& maintenance = srv_backing::StreamingRecheckResolverRegistry::Instance();
    auto& dirty = srv_backing::XcrdapiDirtyRangeTracker::Instance();
    srv_backing::StreamingRecheckTelemetry telemetry{};
    std::vector<UINT64> rebind;
    UINT64 generation = 0ull;
    const UINT64 frame = srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
    if (remap) {
        const auto before = mapped_identity::QueryDirectPhysicalSpan(bVa, layout.totalSizeBytes);
        const auto aSpan = mapped_identity::QueryDirectPhysicalSpan(aVa, layout.totalSizeBytes);
        CHECK(aSpan.Valid() && before.Valid() && !aSpan.SamePhysicalBytes(before));
        // A global generation bump outside the sampled source retains both bindings.
        CHECK(physical.RemapPage(kRight, 0u, 6u) &&
              mapped_identity::TryGetStableMappingGeneration(generation) && generation != before.mappingGeneration);
        maintenance.RunForOwner(resolver.get(), frame + 1u, generation, ::GetTickCount64(), rebind, telemetry);
        CHECK(rebind.empty() && telemetry.checks == 0u);
        const UINT64 writeEpoch = dirty.CurrentEpoch();
        CHECK(physical.RemapPage(kBridge, 0u, 4u) && physical.RemapPage(kBridge, 1u, 5u));
        const auto after = mapped_identity::QueryDirectPhysicalSpan(bVa, layout.totalSizeBytes);
        CHECK(after.Valid() && !after.SamePhysicalBytes(before) &&
              after.mappingGeneration != generation && dirty.CurrentEpoch() == writeEpoch);
        generation = after.mappingGeneration;
    } else if (upgrade) {
        const auto& mip = layout.mips[1];
        std::memset(static_cast<std::byte*>(bBytes) + mip.offsetBytes, 0x63, layout.SubresourceBytes(mip));
        dirty.RecordCpuWriteRange(bVa + mip.offsetBytes, layout.SubresourceBytes(mip));
    } else {
        std::memset(bBytes, 0x63, layout.totalSizeBytes);
        dirty.RecordCpuWriteRange(bVa, layout.totalSizeBytes);
    }
    // Let the ordinary post-upload watch reach its first scheduled probe as well.
    const auto runDueWatch = [&] {
        maintenance.RunForOwner(resolver.get(), frame + 4u, generation, ::GetTickCount64(), rebind, telemetry);
    };
    if (upgrade && remap && !shared) {
        auto& watches = srv_backing::UmaStreamingRecheckRegistry::Instance();
        using Watch = srv_backing::StreamingRecheckEntry;
        std::vector<Watch> entries;
        // No maintenance ticket is in flight for this fixture's resolver. A full
        // ring scan preserves the next position and returns its candidate first.
        constexpr size_t fullRing = (std::numeric_limits<size_t>::max)();
        watches.CollectBatch(resolver.get(), fullRing, entries);
        const auto isB = [&](const Watch& e) { return e.resource == oldB && e.titleAddr == bVa; };
        const auto bWatch = std::find_if(entries.begin(), entries.end(), isB);
        const Watch before = bWatch != entries.end() && std::none_of(bWatch + 1, entries.end(), isB) ? *bWatch : Watch{};
        const UINT64 resumeBefore = watches.SnapshotStats().resumeRepositions;
        const auto probeEpoch = dirty.CurrentEpoch();
        runDueWatch();
        if (before.postUploadWatch && before.nextRecheckFrame <= frame + 4u && before.noProgressProbes == 0u &&
            before.lastProbedXmemGen != 0ull && before.lastProbedXmemGen != generation && rebind.empty() &&
            watches.SnapshotStats().resumeRepositions == resumeBefore + 1u &&
            watches.CollectBatch(resolver.get(), fullRing, entries) != 0ull && !entries.empty()) {
            const auto& next = entries.front();
            UINT64 stableGeneration = 0ull;
            if (isB(next) && next.lookupKey == before.lookupKey && next.bindingToken == before.bindingToken &&
                next.postUploadWatch && next.sharedWriteWatch == before.sharedWriteWatch &&
                next.lastProbedXmemGen == before.lastProbedXmemGen &&
                next.lastProbedXcrdapiEpoch == before.lastProbedXcrdapiEpoch &&
                next.lastProbedTickMs == before.lastProbedTickMs && next.noProgressProbes == before.noProgressProbes &&
                next.nextRecheckFrame == before.nextRecheckFrame && next.recheckLooks == before.recheckLooks &&
                mapped_identity::TryGetStableMappingGeneration(stableGeneration) && stableGeneration == generation &&
                dirty.CurrentEpoch() == probeEpoch) {
                runDueWatch(); // Only B's unvisited resume point gets one fresh maintenance slice.
            }
        }
    } else {
        runDueWatch();
    }
    if (upgrade) {
        std::printf("mip upgrade: shared=%d checks=%llu uploads=%llu rebinds=%zu\n", shared,
            static_cast<UINT64>(telemetry.checks), static_cast<UINT64>(telemetry.upgrades), rebind.size());
    }
    ID3D12Resource* updated = oldB;
    if (shared) {
        CHECK(rebind.size() == 1u && rebind.front() == bVa);
        if (upgrade) bridge.NotifyTitleVaResourcesCreated(rebind);
        else bridge.NotifyTitleVaResourceCreated(rebind.front(), 0ull);
        CHECK(resolve(newLease) && newLease.Get() != oldLease.Get());
        const auto newSummary = newLease->ResourceAccessSummary();
        CHECK(newSummary && newSummary->textureEntries.size() == 2u);
        updated = newSummary->textureEntries[1].resource;
        CHECK(newSummary->textureEntries[0].resource == oldResource && updated && updated != oldResource);
    } else {
        // No replacement descriptor: read B from the original lease without re-resolving.
        CHECK(rebind.empty() && telemetry.upgrades != 0u);
    }
    if (remap) {
        CHECK(readDone->GetCompletedValue() == 0ull && completeRead());
        readPending = false;
        CHECK(test_fixtures::VerifyTextureSubresourceU32(
            queue, oldPixels.Get(), 0u, 0x27272727u, "GPU read queued before same-VA remap"));
    }
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, oldResource, 0u, 0x27272727u, "old table lease and unchanged A pixels"));
    if (upgrade) {
        CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, oldResource, 1u, 0x27272727u, "A keeps mip 1"));
        CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, updated, 1u, 0x63636363u, "B replaces mip 1"));
    }
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, updated, 0u,
        upgrade && !remap ? 0x27272727u : 0x63636363u, "B mip 0 follows its own written range"));
    if (upgradeThenShare) {
        CHECK(shared && haveBWatchBeforeRemap && bWatchBeforeRemap.sharedWriteWatch &&
              bWatchBeforeRemap.lastProbedXmemGen != 0ull &&
              bWatchBeforeRemap.lastProbedXmemGen == bGenerationBeforeRemap);
    }
    return true;
}

bool RunSharedTextureSourceRetargetOracle(ID3D12Device& device)
{
    const auto desc = test_fixtures::Texture2DDesc(128u, 128u, DXGI_FORMAT_R8G8B8A8_UNORM, 2u, 1u);
    ScarlettTextureLayout layout{};
    CHECK(ComputeScarlettTextureLayout(desc, layout) == S_OK && layout.pattern2d &&
          layout.totalSizeBytes >= srv_backing::kMipOnDemandMinTotalBytes);
    test_fixtures::ScopedVirtualAlloc a, b;
    CHECK(a.Allocate(layout.totalSizeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) &&
          b.Allocate(layout.totalSizeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    constexpr int original = 0x27, changed = 0x4D;
    std::memset(a.Get(), original, layout.totalSizeBytes);
    std::memset(b.Get(), original, layout.totalSizeBytes);
    auto uploader = ScarlettUmaUploader::Create(&device);
    auto resolver = ScarlettSrvBackingResolver::Create(&device, nullptr);
    test_fixtures::CommandQueueFixture queue;
    CHECK(uploader && resolver && SUCCEEDED(queue.Initialize(&device)));
    resolver->SetTextureUploader(&ScarlettUmaUploader::UploadTextureCallback, uploader.get());
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        resolver->Clear();
        srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(&device);
    });
    // Cross-VA content sharing requires the write-notification proof.
    const bool prevConnected =
        srv_backing::XcrdapiDirtyRangeTrackerTestAccess::SetSingletonConnected(true);
    const auto connectedRestore = test_fixtures::MakeScopeExit([&]() noexcept {
        (void)srv_backing::XcrdapiDirtyRangeTrackerTestAccess::SetSingletonConnected(prevConnected);
    });

    ScarlettSrvBackingResolver::DeferredUmaTextureDesc aView{};
    aView.isDeferred = true;
    aView.titleAddr = a.Address();
    aView.backingBytes = layout.totalSizeBytes;
    aView.scarlettDesc = desc;
    aView.createFmt = aView.viewFmt = desc.Format;
    aView.expectedDim = desc.Dimension;
    aView.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
    aView.width = static_cast<UINT>(desc.Width);
    aView.height = desc.Height;
    aView.depthOrArray = desc.DepthOrArraySize;
    aView.mipLevels = desc.MipLevels;
    aView.srvMipLevels = desc.MipLevels;
    auto bView = aView;
    bView.titleAddr = b.Address();
    ComPtr<ID3D12Resource> aInitial, bInitial, aChanged, bAfter;
    CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(aView, aInitial) == S_OK && aInitial &&
          resolver->MaterializeDeferredUmaTextureAndUpload(bView, bInitial) == S_OK &&
          aInitial.Get() == bInitial.Get());
    ScarlettSrvBackingResolver::UmaTextureMeta source{};
    CHECK(resolver->ResolveUmaTextureByTitleVa(aInitial.Get(), a.Address(), source) && source.titleAddress == a.Address());
    CHECK(resolver->ResolveUmaTextureByTitleVa(bInitial.Get(), b.Address(), source) && source.titleAddress == b.Address());
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, bInitial.Get(), 0u, 0x27272727u, "shared initial mip"));

    std::memset(a.Get(), changed, layout.totalSizeBytes);
    srv_backing::XcrdapiDirtyRangeTracker::Instance().RecordCpuWriteRange(a.Address(), layout.totalSizeBytes);
    CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(aView, aChanged) == S_OK &&
          aChanged && aChanged.Get() != aInitial.Get());
    CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(bView, bAfter) == S_OK &&
          bAfter.Get() == bInitial.Get());
    CHECK(!resolver->ResolveUmaTextureByTitleVa(bAfter.Get(), a.Address(), source));
    CHECK(resolver->ResolveUmaTextureByTitleVa(bAfter.Get(), b.Address(), source) && source.titleAddress == b.Address());
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, aChanged.Get(), 0u, 0x4D4D4D4Du, "detached A uses new bytes"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, bAfter.Get(), 0u, 0x27272727u, "surviving B retains original bytes"));

    srv_backing::UmaTextureCoherencyEntry coherency{};
    CHECK(srv_backing::UmaTextureCoherencyCache::Instance().Lookup(bAfter.Get(), coherency) &&
          coherency.titleAddr == b.Address());
    auto& rechecks = srv_backing::UmaStreamingRecheckRegistry::Instance();
    std::vector<srv_backing::StreamingRecheckEntry> collected;
    rechecks.CollectBatch(resolver.get(), 8u, collected);
    CHECK(std::any_of(collected.begin(), collected.end(), [&](const auto& entry) noexcept {
        return entry.resource == bAfter.Get() && entry.titleAddr == b.Address() &&
            entry.lookupKey.address == b.Address();
    }));
    std::vector<UINT64> rebind;
    rechecks.DrainPendingRebindVas(resolver.get(), rebind);
    CHECK(std::find(rebind.begin(), rebind.end(), a.Address()) != rebind.end());
    return true;
}

bool RunSharedTextureUnconnectedIndependentOracle(ID3D12Device& device)
{
    const auto desc = test_fixtures::Texture2DDesc(128u, 128u, DXGI_FORMAT_R8G8B8A8_UNORM, 2u, 1u);
    ScarlettTextureLayout layout{};
    CHECK(ComputeScarlettTextureLayout(desc, layout) == S_OK && layout.pattern2d &&
          layout.totalSizeBytes >= srv_backing::kMipOnDemandMinTotalBytes);
    test_fixtures::ScopedVirtualAlloc a, b;
    CHECK(a.Allocate(layout.totalSizeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) &&
          b.Allocate(layout.totalSizeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    constexpr int original = 0x27, changed = 0x4D;
    std::memset(a.Get(), original, layout.totalSizeBytes);
    std::memset(b.Get(), original, layout.totalSizeBytes);
    auto uploader = ScarlettUmaUploader::Create(&device);
    auto resolver = ScarlettSrvBackingResolver::Create(&device, nullptr);
    test_fixtures::CommandQueueFixture queue;
    CHECK(uploader && resolver && SUCCEEDED(queue.Initialize(&device)));
    resolver->SetTextureUploader(&ScarlettUmaUploader::UploadTextureCallback, uploader.get());
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        resolver->Clear();
        srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(&device);
    });
    // Without write-notification proof, identical content at two VAs must
    // not share a backing: a silent write to one VA stays invisible to the
    // other resource.
    const bool prevConnected =
        srv_backing::XcrdapiDirtyRangeTrackerTestAccess::SetSingletonConnected(false);
    const auto connectedRestore = test_fixtures::MakeScopeExit([&]() noexcept {
        (void)srv_backing::XcrdapiDirtyRangeTrackerTestAccess::SetSingletonConnected(prevConnected);
    });

    ScarlettSrvBackingResolver::DeferredUmaTextureDesc aView{};
    aView.isDeferred = true;
    aView.titleAddr = a.Address();
    aView.backingBytes = layout.totalSizeBytes;
    aView.scarlettDesc = desc;
    aView.createFmt = aView.viewFmt = desc.Format;
    aView.expectedDim = desc.Dimension;
    aView.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
    aView.width = static_cast<UINT>(desc.Width);
    aView.height = desc.Height;
    aView.depthOrArray = desc.DepthOrArraySize;
    aView.mipLevels = desc.MipLevels;
    aView.srvMipLevels = desc.MipLevels;
    auto bView = aView;
    bView.titleAddr = b.Address();
    ComPtr<ID3D12Resource> aInitial, bInitial, aChanged;
    CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(aView, aInitial) == S_OK && aInitial &&
          resolver->MaterializeDeferredUmaTextureAndUpload(bView, bInitial) == S_OK && bInitial &&
          aInitial.Get() != bInitial.Get());
    std::memset(a.Get(), changed, layout.totalSizeBytes);
    // The silent write is observed by the digest recheck, which only runs
    // after the recency frame advances (same pattern as mip-overlap-copy).
    srv_backing::UmaTextureRecencyTracker::Instance().UpdateCurrentFrame(
        srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame() + 1ull);
    CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(aView, aChanged) == S_OK && aChanged);
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, aChanged.Get(), 0u, 0x4D4D4D4Du,
        "unconnected A uses new bytes"));
    CHECK(test_fixtures::VerifyTextureSubresourceU32(queue, bInitial.Get(), 0u, 0x27272727u,
        "unconnected B retains original bytes"));
    return true;
}

// Historical R25: Lossless kept-only texture cache & dead-VA detach (P0-M2, zero forced live evictions).
bool RunLosslessKeptTextureCacheOracle(ID3D12Device& device) {
    constexpr UINT64 kTexBytes = 1024ull * 1024ull; // 512x512 RGBA8 = 1 MiB
    constexpr UINT kCount = 4u;
    std::array<test_fixtures::ScopedVirtualAlloc, kCount> allocs;
    for (UINT i = 0u; i < kCount; ++i) {
        CHECK(allocs[i].Allocate(static_cast<SIZE_T>(kTexBytes), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        std::memset(allocs[i].Get(), static_cast<int>(0x30u + i), static_cast<SIZE_T>(kTexBytes));
    }

    auto reg = ScarlettResourceAddressRegistry::Create();
    CHECK(reg != nullptr);
    auto resolver = ScarlettSrvBackingResolver::Create(&device, reg);
    CHECK(resolver != nullptr);
    auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        if (resolver) resolver->Clear();
        srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(&device);
    });
    resolver->SetTextureUploader(
        [](void*, ID3D12Device&, ID3D12Resource&, const D3D12_RESOURCE_DESC&, const void*) noexcept -> HRESULT {
            return S_OK;
        },
        nullptr);

    auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
    const UINT64 touchedFrame = recency.CurrentFrame() + 4ull;
    recency.UpdateCurrentFrame(touchedFrame);
    std::array<ComPtr<ID3D12Resource>, kCount> textures;
    for (UINT i = 0u; i < kCount; ++i) {
        ScarlettSrvBackingResolver::DeferredUmaTextureDesc d{};
        d.isDeferred = true;
        d.titleAddr = allocs[i].Address();
        d.backingBytes = kTexBytes;
        d.scarlettDesc = test_fixtures::Texture2DDesc(
            512ull, 512u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, 1u,
            D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
        d.createFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.width = 512u;
        d.height = 512u;
        d.depthOrArray = 1u;
        d.mipLevels = 1u;
        d.srvMipLevels = 1u;
        auto& tex = textures[i];
        CHECK(SUCCEEDED(resolver->MaterializeDeferredUmaTextureAndUpload(d, tex)) && tex != nullptr);
        CHECK(recency.IsRecentlyTouched(tex.Get(), touchedFrame, 2ull));
    }
    const auto hasBinding = [&](UINT i) {
        ScarlettSrvBackingResolver::UmaTextureMeta entry{};
        return resolver->ResolveUmaTextureByNative(textures[i].Get(), entry) &&
            entry.titleAddress == allocs[i].Address();
    };

    // Neither mode drops a texture whose title pages remain committed.
    const UINT64 liveBefore = resolver->LiveUmaTextureBytes();
    CHECK(liveBefore >= kCount * kTexBytes);
    CHECK(resolver->PurgeKeptTextures(touchedFrame) == 0ull);
    CHECK(resolver->LiveUmaTextureBytes() == liveBefore);

    // Keep the reservations stable, but make two recently used title textures dead.
    CHECK(VirtualFree(allocs[0].Get(), static_cast<SIZE_T>(kTexBytes), MEM_DECOMMIT));
    CHECK(VirtualFree(allocs[1].Get(), static_cast<SIZE_T>(kTexBytes), MEM_DECOMMIT));
    // Unlimited maintenance must not bypass recency.
    CHECK(resolver->TrimKeptTexturesToBudget(UINT64_MAX) == 0ull);
    CHECK(resolver->LiveUmaTextureBytes() == liveBefore && hasBinding(0u) && hasBinding(1u));
    const UINT64 trimmedDead = resolver->PurgeKeptTextures(touchedFrame);
    CHECK(trimmedDead >= 2ull * kTexBytes);
    CHECK(resolver->LiveUmaTextureBytes() < liveBefore);
    CHECK(!hasBinding(0u) && !hasBinding(1u) && hasBinding(2u) && hasBinding(3u));
    std::puts("[H07] normal zero kept target respects recency; explicit purge detaches dead VAs, preserves live VAs");

    CHECK(RunKeptCacheNativePressureOracle(device));
    std::puts("PASS: lossless kept-only texture cache & dead-VA detach oracle verified (0 forced live evictions)");
    return true;
}

// Historical R26: Partial-overlap transient ring routing & zero-TTL non-XMem probe soundness.
bool RunTransientRingAndNonXmemProbeOracle(ID3D12Device& device) {
    using namespace pc_compat;
    auto registry = ScarlettResourceAddressRegistry::Create();
    auto resolver = ScarlettSrvBackingResolver::Create(&device, registry);
    CHECK(resolver != nullptr);

    constexpr SIZE_T kTotalRegionBytes = 2u * 1024u * 1024u;
    test_fixtures::ScopedVirtualAlloc memAlloc;
    CHECK(memAlloc.Allocate(kTotalRegionBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* const mem = memAlloc.StdBytes();
    auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        if (resolver) {
            resolver->SetLiveNativeViewCountsCallback(nullptr, nullptr);
            resolver->SetTextureEvictionCallback(nullptr, nullptr);
            resolver->Clear();
        }
    });
    for (SIZE_T i = 0u; i < kTotalRegionBytes; i += 64u) {
        mem[i] = static_cast<std::byte>(((i >> 6u) * 37u + 11u) & 0xFFu);
    }

    const UINT64 baseVa = memAlloc.Address();
    const UINT64 vaSlidePage = baseVa;
    const UINT64 vaGrowPage = vaSlidePage + 65536ull;
    const UINT64 vaLargeRing = vaSlidePage + 256ull * 1024ull;

    const auto decodeRaw = [&](UINT64 addr, UINT numDwords, ComPtr<ID3D12Resource>& outRes) -> bool {
        const D3D12_RESOURCE_DESC resDesc = test_fixtures::BufferDesc(static_cast<UINT64>(numDwords) * 4ull);
        std::array<std::byte, 64u> viewBuf{};
        const auto writeU32 = [&](size_t off, UINT v) { std::memcpy(viewBuf.data() + off, &v, sizeof(v)); };
        const auto writeU64 = [&](size_t off, UINT64 v) { std::memcpy(viewBuf.data() + off, &v, sizeof(v)); };
        writeU32(0x00u, static_cast<UINT>(DXGI_FORMAT_R32_TYPELESS));
        writeU32(0x04u, static_cast<UINT>(D3D12_SRV_DIMENSION_BUFFER));
        writeU32(0x08u, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        writeU64(0x10u, 0ull);
        writeU32(0x18u, numDwords);
        writeU32(0x1Cu, 0u);
        writeU32(0x20u, static_cast<UINT>(D3D12_BUFFER_SRV_FLAG_RAW));
        writeU64(0x28u, addr);

        ScarlettDescriptorBridge::NativeSrv srv{};
        const HRESULT hr = srv_backing::DecodeWithTrustedOption(
            *resolver, &resDesc, sizeof(resDesc), viewBuf.data(), viewBuf.size(),
            srv, nullptr, nullptr);
        outRes = std::move(srv.resource);
        return SUCCEEDED(hr) && outRes != nullptr;
    };

    // 1) Sliding-offset & variable-size partial-overlap transient ring detection:
    //    routes mutated overlapping windows directly to dynamicSlabs_ (mDyn += 1, mStat += 0)
    //    both inside a single 64 KiB page and across > 64 KiB LargeStaticSpan buffers.
    resolver->Clear();
    {
        ComPtr<ID3D12Resource> s0, s1;
        CHECK(decodeRaw(vaSlidePage + 0ull, 4096u / 4u, s0));
        const auto preSlide = srv_backing::SnapshotUmaBufferSlabPoolStats();
        mem[(vaSlidePage - baseVa) + 2048ull] ^= std::byte{0xFFu};
        CHECK(decodeRaw(vaSlidePage + 1024ull, 4096u / 4u, s1));
        const auto postSlide = srv_backing::SnapshotUmaBufferSlabPoolStats();
        CHECK(postSlide.missDynamic == preSlide.missDynamic + 1ull);
        CHECK(postSlide.missStatic == preSlide.missStatic);

        ComPtr<ID3D12Resource> g0, g1;
        CHECK(decodeRaw(vaGrowPage + 0ull, 4096u / 4u, g0));
        const auto preGrow = srv_backing::SnapshotUmaBufferSlabPoolStats();
        mem[(vaGrowPage - baseVa) + 16ull] ^= std::byte{0xAAu};
        CHECK(decodeRaw(vaGrowPage + 0ull, 8192u / 4u, g1));
        const auto postGrow = srv_backing::SnapshotUmaBufferSlabPoolStats();
        CHECK(postGrow.missDynamic == preGrow.missDynamic + 1ull);
        CHECK(postGrow.missStatic == preGrow.missStatic);

        ComPtr<ID3D12Resource> l0, l1;
        CHECK(decodeRaw(vaLargeRing + 0ull, (128u * 1024u) / 4u, l0));
        const auto preLarge = srv_backing::SnapshotUmaBufferSlabPoolStats();
        mem[(vaLargeRing - baseVa) + 16ull] ^= std::byte{0x55u};
        CHECK(decodeRaw(vaLargeRing + 0ull, (192u * 1024u) / 4u, l1));
        const auto postLarge = srv_backing::SnapshotUmaBufferSlabPoolStats();
        CHECK(postLarge.missDynamic == preLarge.missDynamic + 1ull);
        CHECK(postLarge.missStatic == preLarge.missStatic);
    }

    // 2) QueryUmaRangeStateFastCached non-XMem zero-TTL immediate VirtualProtect(PAGE_NOACCESS) soundness.
    {
        constexpr SIZE_T kProbeBytes = 256u * 1024u;
        test_fixtures::ScopedVirtualAlloc probeAlloc;
        CHECK(probeAlloc.Allocate(kProbeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        const UINT64 probeVa = probeAlloc.Address();
        const auto p0 = srv_backing::QueryUmaRangeStateFastCached(probeVa, kProbeBytes);
        CHECK(p0.readable && p0.state == MEM_COMMIT && p0.cpuVa == probeVa);
        const auto p1 = srv_backing::QueryUmaRangeStateFastCached(probeVa + 65536ull, 128u * 1024u);
        CHECK(p1.readable && p1.state == MEM_COMMIT && p1.cpuVa == probeVa + 65536ull);
        test_fixtures::ScopedVirtualProtect noAccGuard;
        CHECK(noAccGuard.Apply(probeAlloc.StdBytes() + 131072u, 4096u, PAGE_NOACCESS));
        const auto pNoAcc = srv_backing::QueryUmaRangeStateFastCached(probeVa + 65536ull, 128u * 1024u);
        CHECK(!pNoAcc.readable);
        CHECK(noAccGuard.Restore());
        const auto pRestored = srv_backing::QueryUmaRangeStateFastCached(probeVa + 65536ull, 128u * 1024u);
        CHECK(pRestored.readable && pRestored.state == MEM_COMMIT);
    }

    std::puts("PASS: partial-overlap transient ring routing & zero-TTL non-XMem probe soundness verified");
    return true;
}

// Historical R28 P0-3A: Tiled TEXTURE1D immediate materialization, height normalization,
// TEXTURE2D(H=1)-as-TEXTURE1D, 64KB_UNDEFINED_SWIZZLE, unconditional eviction pinning,
// and bit-for-bit GPU tint palette readback.
bool RunTiledTexture1dLayoutAndReadbackOracle(ID3D12Device& device)
{
    using namespace pc_compat;

    auto reg = ScarlettResourceAddressRegistry::Create();
    auto resolver = ScarlettSrvBackingResolver::Create(&device, reg);
    auto uploader = ScarlettUmaUploader::Create(&device);
    CHECK(reg != nullptr && resolver != nullptr && uploader != nullptr);
    resolver->SetLazyWorldTextures(true);
    resolver->SetTextureUploader(&ScarlettUmaUploader::UploadTextureCallback, uploader.get());

    struct EvictTracker {
        UINT64 count = 0ull;
        static void OnEvict(void* ctx, ID3D12Resource*) noexcept {
            ++static_cast<EvictTracker*>(ctx)->count;
        }
    } evictTracker{};
    resolver->SetTextureEvictionCallback(&EvictTracker::OnEvict, &evictTracker);

    constexpr UINT kPaletteWidth = 256u;
    constexpr UINT kRowBytes = kPaletteWidth * 4u;
    std::vector<std::byte> linearPalette(kRowBytes);
    for (UINT x = 0u; x < kPaletteWidth; ++x) {
        linearPalette[x * 4u + 0u] = static_cast<std::byte>(x & 0xFFu);
        linearPalette[x * 4u + 1u] = static_cast<std::byte>((255u - x) & 0xFFu);
        linearPalette[x * 4u + 2u] = static_cast<std::byte>(((x * 3u) ^ 0x5Au) & 0xFFu);
        linearPalette[x * 4u + 3u] = std::byte{0xFFu};
    }

    constexpr SIZE_T kUmaArenaBytes = 1024u * 1024u;
    test_fixtures::ScopedVirtualAlloc arena;
    CHECK(arena.Allocate(kUmaArenaBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        if (resolver) {
            resolver->SetTextureEvictionCallback(nullptr, nullptr);
            resolver->Clear();
        }
        srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(&device);
    });
    std::memset(arena.Get(), 0, kUmaArenaBytes);

    const auto decode1dCase = [&](
        SIZE_T arenaOffset, D3D12_RESOURCE_DIMENSION resDim, UINT resHeight,
        D3D12_TEXTURE_LAYOUT layoutEnum, ScarlettDescriptorBridge::NativeSrv& outSrv) -> bool
    {
        D3D12_RESOURCE_DESC layoutDesc{};
        layoutDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        layoutDesc.Width = kPaletteWidth;
        layoutDesc.Height = 1u;
        layoutDesc.DepthOrArraySize = 1u;
        layoutDesc.MipLevels = 1u;
        layoutDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        layoutDesc.SampleDesc = {1u, 0u};
        layoutDesc.Layout = layoutEnum;
        ScarlettTextureLayout lay{};
        CHECK(ComputeScarlettTextureLayout(layoutDesc, lay) == S_OK);
        CHECK(arenaOffset + lay.totalSizeBytes <= kUmaArenaBytes);
        std::byte* const dstBase = arena.StdBytes() + arenaOffset;
        if (lay.pattern2d) {
            const size_t spanBytes = lay.SubresourceBytes(lay.mips[0]);
            CHECK(uma_upload_detail::TileSubresourceFromLinear(
                lay, 0u, dstBase + lay.mips[0].offsetBytes, spanBytes,
                linearPalette.data(), linearPalette.size(), kRowBytes, 1u, 1u, 0u));
        } else {
            std::memcpy(dstBase + lay.mips[0].offsetBytes, linearPalette.data(), linearPalette.size());
        }

        D3D12_RESOURCE_DESC rawResDesc = layoutDesc;
        rawResDesc.Dimension = resDim;
        rawResDesc.Height = resHeight;
        std::array<std::byte, 64u> viewBuf{};
        const auto writeU32 = [&](size_t off, UINT v) { std::memcpy(viewBuf.data() + off, &v, sizeof(v)); };
        const auto writeU64 = [&](size_t off, UINT64 v) { std::memcpy(viewBuf.data() + off, &v, sizeof(v)); };
        writeU32(0x00u, static_cast<UINT>(DXGI_FORMAT_R8G8B8A8_UNORM));
        writeU32(0x04u, static_cast<UINT>(D3D12_SRV_DIMENSION_TEXTURE1D));
        writeU32(0x08u, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        writeU32(0x10u, 0u);  // MostDetailedMip
        writeU32(0x14u, 1u);  // MipLevels
        writeU32(0x18u, 0u);  // ResourceMinLODClamp = 0.0f
        writeU64(0x28u, static_cast<UINT64>(reinterpret_cast<std::uintptr_t>(dstBase)));

        ScarlettSrvBackingResolver::DeferredUmaTextureDesc def{};
        outSrv = {};
        const HRESULT hr = resolver->Decode(&rawResDesc, viewBuf.data(), outSrv, nullptr, &def);
        CHECK(SUCCEEDED(hr));
        CHECK(!def.isDeferred);
        CHECK(outSrv.resource != nullptr);
        const D3D12_RESOURCE_DESC nativeDesc = outSrv.resource->GetDesc();
        CHECK(nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D);
        CHECK(nativeDesc.Width == kPaletteWidth && nativeDesc.Height == 1u);
        return true;
    };

    ScarlettDescriptorBridge::NativeSrv srvSx{}, srvStdPaddedH{}, srv2dAs1d{}, srvUndef{};
    CHECK(decode1dCase(0u, D3D12_RESOURCE_DIMENSION_TEXTURE1D, 1u,
                       static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | XG_SWIZZLE_MODE_64KB_S_X), srvSx));
    CHECK(decode1dCase(128u * 1024u, D3D12_RESOURCE_DIMENSION_TEXTURE1D, 4u,
                       static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | XG_SWIZZLE_MODE_64KB_S), srvStdPaddedH));
    CHECK(decode1dCase(256u * 1024u, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1u,
                       static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | XG_SWIZZLE_MODE_64KB_R_X), srv2dAs1d));
    CHECK(decode1dCase(384u * 1024u, D3D12_RESOURCE_DIMENSION_TEXTURE1D, 1u,
                       D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE, srvUndef));

    // Verify GPU contents of tiled 64KB_S_X TEXTURE1D match linearPalette bit-for-bit!
    {
        const D3D12_RESOURCE_DESC nativeDesc = srvSx.resource->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT numRows = 0u;
        UINT64 rowBytesOut = 0ull, totalBytes = 0ull;
        device.GetCopyableFootprints(&nativeDesc, 0u, 1u, 0ull, &fp, &numRows, &rowBytesOut, &totalBytes);
        CHECK(numRows == 1u && rowBytesOut == kRowBytes && totalBytes >= kRowBytes);

        ComPtr<ID3D12Resource> rbBuf;
        CHECK(SUCCEEDED(test_fixtures::CreateCommittedBuffer(
            &device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, totalBytes, rbBuf)));

        test_fixtures::CommandQueueFixture qf;
        CHECK(SUCCEEDED(qf.Initialize(&device, D3D12_COMMAND_LIST_TYPE_DIRECT, false)));

        D3D12_RESOURCE_BARRIER toSrc = test_fixtures::TransitionBarrier(
            srvSx.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE, 0u);
        qf.List()->ResourceBarrier(1u, &toSrc);
        D3D12_TEXTURE_COPY_LOCATION dstLoc{}, srcLoc{};
        dstLoc.pResource = rbBuf.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = fp;
        srcLoc.pResource = srvSx.resource.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = 0u;
        qf.List()->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        std::swap(toSrc.Transition.StateBefore, toSrc.Transition.StateAfter);
        qf.List()->ResourceBarrier(1u, &toSrc);
        CHECK(SUCCEEDED(qf.CloseIfOpen()));
        CHECK(SUCCEEDED(uploader->SyncPendingImmediateUploadsOnQueue(qf.Queue())));
        CHECK(SUCCEEDED(qf.SubmitAndWait(10000u)));

        std::vector<std::byte> actualRow(kRowBytes);
        CHECK(SUCCEEDED(test_fixtures::ReadbackBufferBytes(rbBuf.Get(), 0ull, actualRow.data(), kRowBytes)));
        CHECK(std::memcmp(actualRow.data(), linearPalette.data(), kRowBytes) == 0);
    }

    // A live TEXTURE1D must survive cache trimming even after a long idle period.
    auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
    recency.UpdateCurrentFrame(recency.CurrentFrame() + 100ull);
    const UINT64 bytesBeforePinTrim = resolver->LiveUmaTextureBytes();
    CHECK(bytesBeforePinTrim > 0ull);
    const UINT64 evictedPinned = resolver->TrimKeptTexturesToBudget(UINT64_MAX);
    CHECK(evictedPinned == 0ull && evictTracker.count == 0ull);
    CHECK(resolver->LiveUmaTextureBytes() == bytesBeforePinTrim);

    std::puts("PASS: tiled TEXTURE1D materialization, GPU palette readback & live eviction pinning verified");
    return true;
}

// Verify the demand-materialization refresh, not another view's cache-only lookup.
bool RunPartialUmaWrittenZeroGpuOracle(ID3D12Device& device, const char* xmemPath)
{
    constexpr UINT kSlices = 3u;
    using Pixel = std::array<UINT8, 4u>;
    using Samples = std::array<Pixel, kSlices>;
    const auto desc = test_fixtures::Texture2DDesc(64ull, 128u, DXGI_FORMAT_R8G8B8A8_UNORM,
        2u, kSlices, D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    ScarlettTextureLayout layout{};
    CHECK(ComputeScarlettTextureLayout(desc, layout) == S_OK);
    CHECK(layout.slices == kSlices && layout.mipLevels == 2u);
    const size_t pageCount = (layout.totalSizeBytes + kPage - 1u) / kPage;
    PhysicalFixture physical;
    CHECK(physical.Load(xmemPath) && physical.AllocatePages(pageCount));
    std::vector<size_t> pages(pageCount);
    std::iota(pages.begin(), pages.end(), size_t{0});
    CHECK(physical.OpenWindow(kLeft, std::span<const size_t>{pages}));
    const auto va = physical.Va(kLeft);
    const auto original = mapped_identity::QueryDirectPhysicalSpan(va, layout.totalSizeBytes);
    CHECK(original.Valid());
    CHECK(layout.arrayStrideBytes % sizeof(uint32_t) == 0u &&
          layout.arrayStrideBytes * kSlices <= pageCount * kPage);
    const auto fillSlice = [&](UINT slice, uint32_t rgba) noexcept {
        auto* first = reinterpret_cast<uint32_t*>(physical.Data(kLeft) + slice * layout.arrayStrideBytes);
        std::fill_n(first, layout.arrayStrideBytes / sizeof(rgba), rgba);
    };
    fillSlice(0u, 0xFF0000FFu);
    fillSlice(1u, 0xFF00FF00u);
    fillSlice(2u, 0u);  // This layer starts neutral and is never published from CPU data.

    auto registry = ScarlettResourceAddressRegistry::Create();
    auto resolver = ScarlettSrvBackingResolver::Create(&device, registry);
    auto uploader = ScarlettUmaUploader::Create(&device);
    CHECK(registry && resolver && uploader);
    const auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        resolver->Clear();
        srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(&device);
    });
    resolver->SetLazyWorldTextures(true);
    resolver->SetTextureUploader(&ScarlettUmaUploader::UploadTextureCallback, uploader.get());
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = desc.Format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray = {0u, 2u, 0u, kSlices, 0u, 0.0f};
    alignas(8) std::byte rawView[64u]{};
    std::memcpy(rawView, &srv, sizeof(srv));
    std::memcpy(rawView + 0x28u, &va, sizeof(va));
    ScarlettDescriptorBridge::NativeSrv decoded{};
    ScarlettSrvBackingResolver::DeferredUmaTextureDesc deferred{};
    CHECK(SUCCEEDED(resolver->Decode(&desc, rawView, decoded, nullptr, &deferred)));
    CHECK(deferred.isDeferred && deferred.titleAddr == va && deferred.minResidentMip == 0u);

    ComPtr<ID3D12Resource> native;
    CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(deferred, native) == S_OK && native);
    srv_backing::UmaTextureCoherencyEntry beforeCoh{};
    auto& coherency = srv_backing::UmaTextureCoherencyCache::Instance();
    CHECK(coherency.Lookup(native.Get(), beforeCoh));
    CHECK(!beforeCoh.uploaded && beforeCoh.hasDigest && beforeCoh.allocatedBaseMip == 0u &&
          beforeCoh.minUploadedMip == 0u && beforeCoh.titleAddr == va);
    const auto nativeDesc = native->GetDesc();
    CHECK(nativeDesc.DepthOrArraySize == kSlices && nativeDesc.MipLevels == layout.mipLevels);
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2u * kSlices> footprints{};
    UINT64 readbackBytes = 0ull;
    device.GetCopyableFootprints(&nativeDesc, 0u, static_cast<UINT>(footprints.size()), 0ull,
        footprints.data(), nullptr, nullptr, &readbackBytes);
    ComPtr<ID3D12Resource> readback;
    CHECK(readbackBytes != 0ull && readbackBytes != UINT64_MAX);
    CHECK(SUCCEEDED(test_fixtures::CreateCommittedBuffer(
        &device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readbackBytes, readback)));
    test_fixtures::CommandQueueFixture queue;
    CHECK(SUCCEEDED(queue.Initialize(&device)));
    const auto sample = [&](Samples& pixels) -> bool {
        CHECK(SUCCEEDED(queue.BeginRecording()));
        for (UINT slice = 0u; slice < kSlices; ++slice) {
            const UINT subresource = slice * nativeDesc.MipLevels;
            auto toSource = test_fixtures::TransitionBarrier(native.Get(), D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_COPY_SOURCE, subresource);
            queue.List()->ResourceBarrier(1u, &toSource);
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = native.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.SubresourceIndex = subresource;
            dst.pResource = readback.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = footprints[subresource];
            constexpr D3D12_BOX firstTexel{0u, 0u, 0u, 1u, 1u, 1u};
            queue.List()->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, &firstTexel);
            std::swap(toSource.Transition.StateBefore, toSource.Transition.StateAfter);
            queue.List()->ResourceBarrier(1u, &toSource);
        }
        CHECK(SUCCEEDED(queue.CloseIfOpen()));
        CHECK(SUCCEEDED(uploader->SyncPendingImmediateUploadsOnQueue(queue.Queue())));
        CHECK(SUCCEEDED(queue.SubmitAndWait(10000u)));
        for (UINT slice = 0u; slice < kSlices; ++slice) {
            CHECK(SUCCEEDED(test_fixtures::ReadbackBufferBytes(readback.Get(),
                footprints[slice * nativeDesc.MipLevels].Offset, pixels[slice].data(), pixels[slice].size())));
        }
        return true;
    };

    constexpr Samples expectedBefore{{{255u, 0u, 0u, 255u}, {0u, 255u, 0u, 255u}, {128u, 128u, 128u, 0u}}};
    Samples before{}, after{};
    CHECK(sample(before) && before == expectedBefore);
    fillSlice(0u, 0u);
    CHECK(mapped_identity::QueryDirectPhysicalSpan(va, layout.totalSizeBytes).SameObservation(original));

    auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
    recency.UpdateCurrentFrame(recency.CurrentFrame() + 1ull);
    ComPtr<ID3D12Resource> refreshed;
    CHECK(resolver->MaterializeDeferredUmaTextureAndUpload(deferred, refreshed) == S_OK);
    CHECK(refreshed.Get() == native.Get());
    srv_backing::UmaTextureCoherencyEntry afterCoh{};
    CHECK(coherency.Lookup(native.Get(), afterCoh) && afterCoh.hasDigest && !afterCoh.uploaded);
    CHECK(afterCoh.digestLo != beforeCoh.digestLo || afterCoh.digestHi != beforeCoh.digestHi);
    std::puts("R8 witness: demand refresh updated the digest on the same native partial texture");

    auto expectedAfter = expectedBefore;
    expectedAfter[0] = {};
    CHECK(sample(after));
    if (after != expectedAfter) {
        for (size_t slice = 0u; slice < after.size(); ++slice) {
            const auto& p = after[slice];
            std::fprintf(stderr, "partial UMA zero layer %zu: (%u,%u,%u,%u)\n", slice,
                static_cast<UINT>(p[0]), static_cast<UINT>(p[1]), static_cast<UINT>(p[2]), static_cast<UINT>(p[3]));
        }
    }
    CHECK(after == expectedAfter);
    std::puts("PASS: demand refresh changed published red to zero, retained green and never-published neutral");
    return true;
}

// Historical R28 P0-3B: Live bindless 2D textures survive trim under zero-byte OOM cache budgets.
bool RunZeroBudgetLiveTextureRetentionOracle(ID3D12Device& device)
{
    using namespace pc_compat;

    auto budget = std::make_shared<PhysicalMemoryAccount>();
    PhysicalMemoryAccount::AdapterMemoryConfig cfg{};
    cfg.isUma = false;
    cfg.dedicatedVideoMemoryBytes = 8188ull * 1024ull * 1024ull;
    cfg.sharedSystemMemoryBytes = 8192ull * 1024ull * 1024ull;
    budget->Initialize(cfg);

    auto reg = ScarlettResourceAddressRegistry::Create();
    auto resolver = ScarlettSrvBackingResolver::Create(&device, reg);
    CHECK(reg != nullptr && resolver != nullptr);
    resolver->SetPhysicalAccount(budget);
    resolver->SetTextureUploader(
        [](void*, ID3D12Device&, ID3D12Resource&, const D3D12_RESOURCE_DESC&, const void*) noexcept -> HRESULT {
            return S_OK;
        },
        nullptr);

    constexpr SIZE_T kTex2dBytes = 1024u * 1024u; // 512x512 RGBA8
    test_fixtures::ScopedVirtualAlloc texMem;
    CHECK(texMem.Allocate(kTex2dBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto cleanup = test_fixtures::MakeScopeExit([&]() noexcept {
        if (resolver) resolver->Clear();
        srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(&device);
    });
    std::memset(texMem.Get(), 0x3C, kTex2dBytes);

    ScarlettSrvBackingResolver::DeferredUmaTextureDesc d{};
    d.isDeferred = true;
    d.titleAddr = texMem.Address();
    d.backingBytes = kTex2dBytes;
    d.scarlettDesc = test_fixtures::Texture2DDesc(
        512ull, 512u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, 1u,
        D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    d.createFmt = d.viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.width = 512u;
    d.height = 512u;
    d.depthOrArray = 1u;
    d.mipLevels = 1u;
    d.srvMipLevels = 1u;
    ComPtr<ID3D12Resource> live2d;
    CHECK(SUCCEEDED(resolver->MaterializeDeferredUmaTextureAndUpload(d, live2d)) && live2d != nullptr);

    auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
    recency.UpdateCurrentFrame(recency.CurrentFrame() + 100ull);
    const UINT64 liveBeforeTrim = resolver->LiveUmaTextureBytes();
    CHECK(liveBeforeTrim >= kTex2dBytes);
    CHECK(resolver->TrimKeptTexturesToBudget(UINT64_MAX) == 0ull);
    CHECK(resolver->TrimKeptTexturesToBudget(0ull) == 0ull);
    CHECK(resolver->LiveUmaTextureBytes() == liveBeforeTrim);
    ComPtr<ID3D12Resource> retained2d;
    CHECK(SUCCEEDED(resolver->MaterializeDeferredUmaTextureAndUpload(d, retained2d)) &&
          retained2d.Get() == live2d.Get());
    // N11: ShouldPinUmaTextureFromEviction policy matrix lives in test_texture_layout.cpp.

    std::puts("PASS: live bindless texture zero-budget retention & handle preservation verified");
    return true;
}

// Historical R28 P0-3C / R29 Fix C: MappedTextureReadbackHub rejects multi-texel tiled/UNKNOWN
// Scarlett TEXTURE3D while accepting verified LINEAR TEXTURE3D and scheduling bindless UAV re-copy.
bool RunLinearOnly3dUavReadbackOracle(ID3D12Device& device)
{
    using namespace pc_compat;

    InstallMappedTextureReadbackHooks();
    const D3D12_HEAP_PROPERTIES defHeap = test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    D3D12_RESOURCE_DESC desc3d{};
    desc3d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    desc3d.Width = 32ull;
    desc3d.Height = 32u;
    desc3d.DepthOrArraySize = 4u;
    desc3d.MipLevels = 1u;
    desc3d.Format = DXGI_FORMAT_R32_UINT;
    desc3d.SampleDesc = {1u, 0u};
    desc3d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc3d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ComPtr<ID3D12Resource> tex3d;
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &defHeap, D3D12_HEAP_FLAG_NONE, &desc3d, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(tex3d.GetAddressOf()))));
    auto& hub = MappedTextureReadbackHub::Instance();
    hub.Forget(tex3d.Get());
    auto forgetGuard = test_fixtures::MakeScopeExit([&]() noexcept {
        hub.Forget(tex3d.Get());
    });

    // Tiled/UNKNOWN Scarlett 32x32x4 3D UAV MUST be rejected (no linear copy corruption).
    void* rejectedTiled = hub.AcquireMappedPtr(tex3d.Get(), desc3d, 0u, nullptr, false);
    CHECK(rejectedTiled == nullptr && !hub.IsEnrolledFast(tex3d.Get()));
    std::string layoutDiag;
    AppendMappedTextureReadbackLayoutDiag(layoutDiag);
    CHECK(layoutDiag.find("[pc_compat][rbhub_layout_diag]") != std::string::npos);
    CHECK(layoutDiag.find("SKIP") != std::string::npos);

    // Verified Scarlett LINEAR (ROW_MAJOR) 32x32x4 3D UAV MUST enroll and schedule bindless re-copy.
    D3D12_RESOURCE_DESC scarlettLinear3d = desc3d;
    scarlettLinear3d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped3d = hub.AcquireMappedPtr(tex3d.Get(), scarlettLinear3d, 0u, nullptr, false);
    CHECK(mapped3d != nullptr && hub.IsEnrolledFast(tex3d.Get()));

    Queue queue;
    CHECK(queue.Initialize(device, D3D12_COMMAND_LIST_TYPE_DIRECT));
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(SUCCEEDED(device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))));
    CHECK(SUCCEEDED(device.CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))));
    const auto submitCopy = [&](IUnknown* keepAlive) -> bool {
        CHECK(SUCCEEDED(list->Close()));
        ID3D12CommandList* const lists[]{list.Get()};
        IUnknown* const retained[]{keepAlive};
        UINT64 fence = 0ull;
        CHECK(SUCCEEDED(queue.submission->Execute(1u, lists, &fence, retained)));
        hub.NoteSubmittedCopies(&device, {}, keepAlive);
        return SUCCEEDED(queue.submission->Wait(fence));
    };

    // Initial enrollment copy drains needsInitialCopy.
    CHECK(hub.HasPendingWorkForSubmit(&device, {}, true, kReadbackCommonSource));
    ComPtr<IUnknown> ka0;
    UINT rec0 = 0u;
    CHECK(hub.RecordPendingCopies(*list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, {}, true,
        kReadbackCommonSource, ka0, &rec0) == S_OK);
    CHECK(rec0 >= 1u);
    CHECK(hub.HasPendingWorkForSubmit(&device, {}, true, kReadbackCommonSource));
    CHECK(submitCopy(ka0.Get()));
    CHECK(!hub.HasPendingWorkForSubmit(&device, {}, true, kReadbackCommonSource));

    // Bindless texture UAV write notification (no explicit batchWrittenTextures) MUST schedule copy.
    srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkAllActiveSourcesWritten();
    CHECK(hub.HasPendingWorkForSubmit(&device, {}, true, kReadbackCommonSource));
    CHECK(SUCCEEDED(alloc->Reset()));
    CHECK(SUCCEEDED(list->Reset(alloc.Get(), nullptr)));
    ComPtr<IUnknown> ka1;
    UINT rec1 = 0u;
    CHECK(hub.RecordPendingCopies(*list.Get(), &device, D3D12_COMMAND_LIST_TYPE_DIRECT, {}, true,
        kReadbackCommonSource, ka1, &rec1) == S_OK);
    CHECK(rec1 >= 1u);
    CHECK(submitCopy(ka1.Get()));
    CHECK(!hub.HasPendingWorkForSubmit(&device, {}, true, kReadbackCommonSource));

    std::puts("PASS: linear-only 3D UAV readback hub enrollment & bindless re-copy verified");
    return true;
}

using pc_compat::test_runner::CaseContext;
using pc_compat::test_runner::CaseOutcome;
using pc_compat::test_runner::CaseResult;
using pc_compat::test_runner::CaseSpec;
using pc_compat::test_runner::LegacyFlagSpec;
using pc_compat::test_runner::RunnerConfig;
using pc_compat::test_runner::RunOptions;
using pc_compat::test_runner::kDepCpu;
using pc_compat::test_runner::kDepDll;
using pc_compat::test_runner::kDepGpu;
using pc_compat::test_runner::kDepXmem;

struct SuiteFixtureState {
    ComPtr<ID3D12Device> device;
    bool gpuChecked = false;
    bool xmemChecked = false;
    bool xmemReady = false;
    std::string xmemPath;
    std::string compilerPath;
};

CaseResult CheckDepsForCase(const CaseContext& ctx, SuiteFixtureState& state)
{
    if ((ctx.deps & kDepGpu) != 0u && !state.device) {
        return CaseResult::Skip("native D3D12 device unavailable");
    }
    if ((ctx.deps & kDepXmem) != 0u && !state.xmemReady) {
        return CaseResult::Skip("xmem.dll unavailable");
    }
    if ((ctx.deps & kDepDll) != 0u && state.compilerPath.empty()) {
        return CaseResult::Blocked("dxcompiler.dll path not provided (pass --direct-heap/--standalone-heap/--compiler)");
    }
    return CaseResult::Pass();
}

CaseResult WrapBoolResult(bool ok, const char* failReason = "oracle assertion failed")
{
    return ok ? CaseResult::Pass() : CaseResult::Fail(failReason);
}

bool RunSeededAliasCase(
    SuiteFixtureState& state,
    const std::function<bool(FamilyFixture&, Queue&, Queue&)>& body)
{
    PhysicalFixture physical;
    if (!physical.Load(state.xmemPath.empty() ? nullptr : state.xmemPath.c_str())) return false;
    FamilyFixture fixture{*state.device.Get(), physical};
    Queue producer, reader;
    if (!SeedWritableFamilyForOracle(fixture, producer, reader)) return false;
    return body(fixture, producer, reader);
}

bool RunFreshAliasCase(
    SuiteFixtureState& state,
    const std::function<bool(FamilyFixture&)>& body)
{
    PhysicalFixture physical;
    if (!physical.Load(state.xmemPath.empty() ? nullptr : state.xmemPath.c_str())) return false;
    FamilyFixture fixture{*state.device.Get(), physical};
    return body(fixture);
}

std::vector<CaseSpec> BuildCaseRegistry()
{
    std::vector<CaseSpec> cases;
    cases.reserve(40u);

    const auto makeCpu = [](const char* id, const char* desc, std::function<bool()> fn) -> CaseSpec {
        return CaseSpec{
            id, "cpu", nullptr, kDepCpu, true, true, false, desc,
            [fn = std::move(fn)](const CaseContext&) { return WrapBoolResult(fn()); }};
    };
    const auto makeGpu = [](const char* id, const char* desc, std::function<bool(ID3D12Device&)> fn,
                            const char* extraGroups = nullptr) -> CaseSpec {
        return CaseSpec{
            id, "gpu", extraGroups, kDepGpu, true, false, false, desc,
            [fn = std::move(fn)](const CaseContext& ctx) {
                auto& state = *static_cast<SuiteFixtureState*>(ctx.userData);
                if (const auto dep = CheckDepsForCase(ctx, state); dep.outcome != CaseOutcome::Pass) return dep;
                return WrapBoolResult(fn(*state.device.Get()));
            }};
    };
    const auto makeAlias = [](const char* id, const char* desc,
                              std::function<bool(SuiteFixtureState&)> fn) -> CaseSpec {
        return CaseSpec{
            id, "alias", nullptr, kDepGpu | kDepXmem, true, false, false, desc,
            [fn = std::move(fn)](const CaseContext& ctx) {
                auto& state = *static_cast<SuiteFixtureState*>(ctx.userData);
                if (const auto dep = CheckDepsForCase(ctx, state); dep.outcome != CaseOutcome::Pass) return dep;
                return WrapBoolResult(fn(state));
            }};
    };
    const auto makeCompilerAlias = [](const char* id, const char* desc,
                                      std::function<bool(SuiteFixtureState&)> fn) -> CaseSpec {
        return CaseSpec{
            id, "alias", nullptr, kDepGpu | kDepXmem | kDepDll, false, true, true, desc,
            [fn = std::move(fn)](const CaseContext& ctx) {
                auto& state = *static_cast<SuiteFixtureState*>(ctx.userData);
                if (const auto dep = CheckDepsForCase(ctx, state); dep.outcome != CaseOutcome::Pass) return dep;
                return WrapBoolResult(fn(state));
            }};
    };

    // Pure CPU cases (group: cpu).
    cases.push_back(makeCpu("streaming-recheck-resume",
        "Budget-limited streaming and placed texture scans resume at the first unvisited entry",
        []() {
            const auto check = []<typename Entry>() {
                int owner = 0;
                int anotherOwner = 0;
                std::array<int, 5u> identities{};
                std::vector<Entry> entries(identities.size());
                std::unordered_map<ID3D12Resource*, size_t> index;
                for (size_t i = 0; i < entries.size(); ++i) {
                    auto& entry = entries[i];
                    entry.owner = i == 2u ? &anotherOwner : &owner;
                    // The scan uses identity only and never dereferences the resource.
                    entry.resource = reinterpret_cast<ID3D12Resource*>(&identities[i]);
                    entry.titleAddr = (i + 1u) * 0x10000ull;
                    index.emplace(entry.resource, i);
                }
                srv_backing::StreamingRecheckCursor cursor;
                std::vector<Entry> batch;
                std::vector<Entry> otherBatch;
                // A full-size snapshot wraps to the original head. Only one entry
                // fits in each pass, so advancing by snapshot size starves the tail.
                for (size_t expected : {0u, 1u, 3u, 4u, 0u}) {
                    const auto ticket = cursor.Collect(entries, &owner, 5u, batch);
                    CHECK(batch.size() == 4u && batch[0].resource == entries[expected].resource);
                    cursor.Collect(entries, &anotherOwner, 1u, otherBatch);
                    CHECK(otherBatch.size() == 1u && otherBatch[0].resource == entries[2].resource);
                    cursor.Resume(&owner, ticket, std::span<const Entry>(batch).subspan(1u), entries, index);
                }

                const auto ticket = cursor.Collect(entries, &owner, 5u, batch);
                CHECK(batch[0].resource == entries[1].resource);
                // Remove the first unvisited resource and move the next one into its slot.
                const auto surviving = entries.back().resource;
                index.erase(entries[3].resource);
                entries[3] = entries.back();
                entries.pop_back();
                index[surviving] = 3u;
                cursor.Resume(&owner, ticket, std::span<const Entry>(batch).subspan(1u), entries, index);
                const auto nextTicket = cursor.Collect(entries, &owner, 1u, otherBatch);
                CHECK(otherBatch.size() == 1u && otherBatch[0].resource == surviving);
                cursor.Resume(&owner, ticket, std::span<const Entry>(batch).subspan(1u), entries, index);
                CHECK(nextTicket != ticket);
                cursor.Collect(entries, &owner, 1u, otherBatch);
                CHECK(otherBatch.size() == 1u && otherBatch[0].resource == entries[0].resource);
                return true;
            };
            return check.template operator()<srv_backing::StreamingRecheckEntry>() &&
                   check.template operator()<srv_backing::PlacedUmaTextureRecheckEntry>();
        }));
    cases.push_back(makeCpu("physical-budget-cpu", "P1-M5 physical account, H03 Geometry@Card",
        []() { return RunPhysicalBudgetCpuOracle(); }));
    cases.push_back(makeCpu("hwrt-meshlet-cpu", "T11 production DecodeMeshletIndexBuffer winding & guard page",
        []() { return RunHwRtMeshletDecodeCpuOracle(); }));

    // Standalone native GPU cases without XMem dependency (group: gpu).
    cases.push_back(makeGpu("uma-upload-replacement-accounting",
        "Upload replacement retirement and cache insertion failure preserve staging accounting",
        [](ID3D12Device& dev) { return RunUmaUploadReplacementAccountingOracle(dev); }));
    cases.push_back(makeGpu("uma-va-upload-coherency",
        "VA-keyed UMA upload snapshots replace after interior edits and reuse unchanged bytes",
        [](ID3D12Device& dev) {
            const auto resolver = ScarlettSrvBackingResolver::Create(&dev, nullptr);
            CHECK(resolver);
            return test_fixtures::CheckUmaVaUploadCoherency(
                [&](const void* src, UINT64 bytes, ComPtr<ID3D12Resource>& out) {
                    return UploadBufferCacheTestAccess::GetUpload(*resolver, src, bytes, out);
                });
        }));
    cases.push_back(makeGpu("sparse-geometry-gpu", "P0-M3 sparse geometry GPU readback & T02 four-gate retirement/idle clock",
        [](ID3D12Device& dev) { return RunSparseGeometryGpuOracle(dev); }));
    cases.push_back(CaseSpec{
        "c04-sparse-cross-queue-and-p08", "gpu", "c04,p08,sparse,resources",
        kDepGpu, true, true, false,
        "C04 sparse tile Copy->Unmap ordering, deferred consumer-fence unmap, remap wait & P08 chunk/slab sizing",
        [](const CaseContext& ctx) -> CaseResult {
            auto* state = static_cast<SuiteFixtureState*>(ctx.userData);
            const auto dep = CheckDepsForCase(ctx, *state);
            if (dep.outcome != CaseOutcome::Pass) return dep;
            return pc_compat::tests::resources::RunC04SparseCrossQueueAndP08Oracle(state->device.Get());
        }});
    cases.push_back(CaseSpec{
        "p06-aux-queue-overlap", "gpu", "p06,r07,c04,resources",
        kDepGpu, true, true, false,
        "P06/R07 aux queue domain filtering, high-water wait dedup, COM lifetime invalidation & C04 consumer fence wait",
        [](const CaseContext& ctx) -> CaseResult {
            auto* state = static_cast<SuiteFixtureState*>(ctx.userData);
            const auto dep = CheckDepsForCase(ctx, *state);
            if (dep.outcome != CaseOutcome::Pass) return dep;
            return pc_compat::tests::resources::RunP06AuxQueueOverlapOracle(state->device.Get());
        }});
    cases.push_back(makeGpu("hwrt-gpu", "T12 HWRT RemapInstances/ProjectedSlab GPU & P1-M4 AS/Card/SparsePositions",
        [](ID3D12Device& dev) {
            // Tri-state unmap defers while no consumer provider is registered;
            // this oracle owns no consumer queues, so report complete-empty.
            const auto completeProvider = +[](ID3D12Device*, std::vector<pc_compat::uma_upload::ConsumerQueueFencePoint>&) noexcept -> bool {
                return true;
            };
            auto& waitRegistry = pc_compat::uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
            static_cast<void>(waitRegistry.RegisterConsumerQueueFenceProvider(completeProvider));
            const bool ok = RunHwRtGpuOracle(dev);
            waitRegistry.UnregisterConsumerQueueFenceProvider(completeProvider);
            return ok;
        }));
    cases.push_back(CaseSpec{
        "hwrt-batch-input-validation", "gpu", "hwrt,resources",
        kDepGpu | pc_compat::test_runner::kDepHwOpt, false, false, false,
        "HWRT checked AABB spans, guarded batch capture, and replay status",
        [](const CaseContext& ctx) -> CaseResult {
            auto* state = static_cast<SuiteFixtureState*>(ctx.userData);
            const auto dep = CheckDepsForCase(ctx, *state);
            if (dep.outcome != CaseOutcome::Pass) return dep;
            if (!hwrt::IsHwRtActiveForDevice(state->device.Get())) {
                return CaseResult::Skip("enable HWRT on a native DXR tier 1.1 device");
            }
            return WrapBoolResult(RunHwRtBatchInputValidationGpuOracle(*state->device.Get()));
        }});
    cases.push_back(CaseSpec{
        "hwrt-compaction-gpu", "gpu", "p08,hwrt,resources",
        kDepGpu | pc_compat::test_runner::kDepHwOpt, false, false, false,
        "P08 fenced acceleration structure compaction",
        [](const CaseContext& ctx) -> CaseResult {
            auto* state = static_cast<SuiteFixtureState*>(ctx.userData);
            const auto dep = CheckDepsForCase(ctx, *state);
            if (dep.outcome != CaseOutcome::Pass) return dep;
            if (!hwrt::IsHwRtActiveForDevice(state->device.Get())) {
                return CaseResult::Skip("enable HWRT on a native DXR tier 1.1 device");
            }
            return WrapBoolResult(RunHwRtCompactionGpuOracle(*state->device.Get()));
        }});
    cases.push_back(CaseSpec{
        "hwrt-indexed-refit-gpu", "gpu", "hwrt,resources",
        kDepGpu | kDepDll | pc_compat::test_runner::kDepHwOpt, false, false, true,
        "DXR indexed refit and same-shape topology rebuild hit readback",
        [](const CaseContext& ctx) -> CaseResult {
            auto& state = *static_cast<SuiteFixtureState*>(ctx.userData);
            if (const auto dep = CheckDepsForCase(ctx, state); dep.outcome != CaseOutcome::Pass) return dep;
            if (!hwrt::IsHwRtActiveForDevice(state.device.Get())) {
                return CaseResult::Skip("enable HWRT on a native DXR tier 1.1 device");
            }
            return WrapBoolResult(RunHwRtIndexedRefitGpuOracle(*state.device.Get(), state.compilerPath.c_str()));
        }});
    cases.push_back(makeGpu("shared-pso-compiler-gpu", "Native compiler lifetime across sibling Scarlett devices",
        [](ID3D12Device& dev) { return RunSharedPsoCompilerGpuOracle(dev); }));
    cases.push_back(makeGpu("proxy-shadow-pool-gpu", "Atomic EnsureNative proxy ownership & UnalignedRawShadowCache recycle",
        [](ID3D12Device& dev) { return RunResourceProxyAndShadowPoolGpuOracle(dev); }));
    cases.push_back(makeGpu("mapped-tex-readback", "MappedTextureReadbackHub GPU readback & Forget lifecycle",
        [](ID3D12Device& dev) { return RunMappedTextureReadbackOracle(dev); }, "gpu-readback"));
    cases.push_back(makeGpu("uma-tex-map-unmap-partial",
        "UMA texture partial multi-Mip/Slice Map/Unmap & RO-guard DisarmRangeForReadback",
        [](ID3D12Device& dev) { return RunUmaTexturePartialMapUnmapOracle(dev); }, "uma-mem-reclaim,texture-map"));
    cases.push_back(makeGpu("uma-tex-explicit-zero-and-sparse-skip",
        "UMA texture explicit zero-fill overwrite vs untouched-zero and MEM_RESERVE streaming skip",
        [](ID3D12Device& dev) { return RunUmaTextureExplicitZeroAndReserveSkipOracle(dev); }, "uma-mem-reclaim,texture-map"));
    cases.push_back(makeGpu("uma-tex-concurrent-map-unmap",
        "UMA texture concurrent multi-thread and nested Map/Unmap GPU readback",
        [](ID3D12Device& dev) { return RunUmaTextureConcurrentMapUnmapOracle(dev); }, "uma-mem-reclaim,texture-map"));
    cases.push_back(makeGpu("uma-tex-gpu-owned-protection",
        "UMA texture GPU-owned subresource protection, surgical reclaim & RT suppression",
        [](ID3D12Device& dev) { return RunUmaTextureGpuOwnedProtectionOracle(dev); }, "uma-mem-reclaim,gpu-readback"));
    cases.push_back(makeGpu("placed-tex-pool", "Unified PlacedUmaTextureHeapPool 4K/64K placement & empty-spare trim",
        [](ID3D12Device& dev) { return RunPlacedTextureHeapPoolOracle(dev); }, "texture-layout"));
    cases.push_back(makeGpu("lossless-kept-cache", "Lossless kept-only texture cache & dead-VA detach",
        [](ID3D12Device& dev) { return RunLosslessKeptTextureCacheOracle(dev); }, "lossless-reclaim"));
    cases.push_back(makeGpu("shared-texture-source-retarget",
        "Copy-on-write retargets the remaining UMA binding without changing its GPU pixels",
        [](ID3D12Device& dev) { return RunSharedTextureSourceRetargetOracle(dev); }, "texture-alias,streaming-recheck"));
    cases.push_back(makeGpu("shared-texture-descriptor-rebind",
        "A write to a materialized shared binding refreshes that descriptor while the old lease stays valid",
        [](ID3D12Device& dev) { return RunSharedTextureDescriptorRebindOracle(dev); }, "texture-alias,streaming-recheck"));
    cases.push_back(makeGpu("shared-texture-upgrade-write",
        "A mip upgrade matching a live texture preserves per-VA writes and unchanged mips",
        [](ID3D12Device& dev) {
            return RunSharedTextureDescriptorRebindOracle(dev, false, nullptr, SharedTextureRebindMode::Upgrade);
        },
        "texture-alias,streaming-recheck"));
    cases.push_back(makeGpu("texture-kept-mip-upgrade", "A mip upgrade reuses kept backing after its old VA detaches",
        [](ID3D12Device& dev) {
            return RunSharedTextureDescriptorRebindOracle(dev, false, nullptr, SharedTextureRebindMode::UpgradeKept);
        },
        "texture-alias,streaming-recheck"));
    cases.push_back(makeGpu("shared-texture-unconnected-independent-backing",
        "Without write-notification proof identical content at two VAs keeps independent backings",
        [](ID3D12Device& dev) { return RunSharedTextureUnconnectedIndependentOracle(dev); }, "texture-alias,streaming-recheck"));
    cases.push_back(makeGpu("transient-ring-probe", "Partial-overlap transient ring routing & zero-TTL non-XMem probe",
        [](ID3D12Device& dev) { return RunTransientRingAndNonXmemProbeOracle(dev); }, "texture-layout"));
    cases.push_back(makeGpu("tiled-tex1d-layout-and-readback",
        "Tiled TEXTURE1D materialization, GPU palette readback & live eviction pinning",
        [](ID3D12Device& dev) { return RunTiledTexture1dLayoutAndReadbackOracle(dev); }, "tiled-tex1d-visual,texture-layout"));
    cases.push_back(makeAlias("partial_uma_written_zero_gpu",
        "Demand refresh updates an already published CPU-owned UMA layer to zero without changing neutral",
        [](SuiteFixtureState& state) {
            return RunPartialUmaWrittenZeroGpuOracle(*state.device.Get(),
                state.xmemPath.empty() ? nullptr : state.xmemPath.c_str());
        }));
    cases.push_back(makeGpu("zero-budget-live-tex-retention",
        "Live bindless texture retention under zero-byte OOM cache trim budgets",
        [](ID3D12Device& dev) { return RunZeroBudgetLiveTextureRetentionOracle(dev); }, "tiled-tex1d-visual,lossless-reclaim"));
    cases.push_back(makeGpu("linear-only-3d-uav-readback",
        "MappedTextureReadbackHub linear-only 3D UAV enrollment & bindless re-copy",
        [](ID3D12Device& dev) { return RunLinearOnly3dUavReadbackOracle(dev); }, "tiled-tex1d-visual,gpu-readback"));
    cases.push_back(makeGpu("alias-twin-copy-source-mip",
        "A null copy region mirrors only the copied source mip extent onto a placed twin",
        [](ID3D12Device& dev) { return RunAliasTwinCopySourceMipOracle(dev, false); }, "texture-alias,gpu-readback"));
    cases.push_back(makeGpu("alias-twin-copy-source-mip-bc1",
        "BC1 null box mirrors only the written source mip block; explicit box is the control.",
        [](ID3D12Device& dev) { return RunAliasTwinCopySourceMipOracle(dev, true); }, "texture-alias,gpu-readback"));
    cases.push_back(makeGpu("alias-twin-recording-retirement",
        "Close and abandoned title Release discard HDR twin recording metadata; no GPU submission",
        [](ID3D12Device& dev) { return RunAliasTwinRecordingRetirementOracle(dev); }, "texture-alias,lifetime"));
    cases.push_back(makeGpu("alias-twin-last-owner-unlink",
        "HDR twin cache unlinks only when the last title wrapper sharing one native source is released",
        [](ID3D12Device& dev) { return RunAliasTwinLastOwnerUnlinkOracle(dev); }, "texture-alias,lifetime"));
    cases.push_back(makeGpu("mip-overlap-copy",
        "Real-GPU mip overlap copy growth/shrink, array & volume slices, coarse preservation, S_FALSE guards, resolver fallback full upload",
        [](ID3D12Device& dev) { return RunMipOverlapCopyGpuOracle(dev); }, "texture-alias,gpu-readback"));
    cases.push_back(makeGpu("clamped-mip-source-provenance",
        "Clamped UMA source isolation, changed overlap upload and unchanged overlap copy",
        [](ID3D12Device& dev) { return RunClampedMipSourceProvenanceGpuOracle(dev); }, "texture-alias,gpu-readback"));
    cases.push_back(makeGpu("reserved-buffer", "Reserved tiled buffer alias oracle",
        [](ID3D12Device& dev) { return RunReservedBufferAliasOracle(dev); }));
    cases.push_back(CaseSpec{
        "xcrdapi-physical-alias-notify", "alias", "texture-alias,cpu", kDepXmem, true, true, false,
        "DirectStorage write notification reaches every matching physical alias span",
        [](const CaseContext& ctx) {
            auto& state = *static_cast<SuiteFixtureState*>(ctx.userData);
            const auto dep = CheckDepsForCase(ctx, state);
            if (dep.outcome != CaseOutcome::Pass) return dep;
            return WrapBoolResult(RunXcrdapiPhysicalAliasNotifyOracle(
                state.xmemPath.empty() ? nullptr : state.xmemPath.c_str()));
        }});

    // Native GPU + XMem physical-alias cases (group: alias).
    cases.push_back(makeAlias("texture-view-pfn-remap", "Materialized SRV uses its own source before and after a PFN remap",
        [](SuiteFixtureState& state) {
            return RunTextureViewPfnRemapOracle(*state.device.Get(),
                state.xmemPath.empty() ? nullptr : state.xmemPath.c_str());
        }));
    cases.push_back(makeAlias("texture-post-upload-watch-remap", "A backed-off UMA watch observes a same-VA PFN remap",
        [](SuiteFixtureState& state) {
            return RunPostUploadWatchPfnRemapOracle(*state.device.Get(),
                state.xmemPath.empty() ? nullptr : state.xmemPath.c_str());
        }));
    cases.push_back(makeAlias("shared-texture-pfn-remap", "A shared texture rebinds only the remapped title VA",
        [](SuiteFixtureState& state) {
            return RunSharedTextureDescriptorRebindOracle(*state.device.Get(), true,
                state.xmemPath.empty() ? nullptr : state.xmemPath.c_str());
        }));
    cases.push_back(makeAlias("shared-texture-upgrade-remap", "A mip upgrade matching a live texture follows only its own PFN remap",
        [](SuiteFixtureState& state) {
            return RunSharedTextureDescriptorRebindOracle(*state.device.Get(), true,
                state.xmemPath.empty() ? nullptr : state.xmemPath.c_str(), SharedTextureRebindMode::Upgrade);
        }));
    cases.push_back(makeAlias("shared-texture-upgrade-then-share-remap",
        "A texture upgraded from a clamped B source is shared by A, then only B follows its own PFN remap",
        [](SuiteFixtureState& state) {
            return RunSharedTextureDescriptorRebindOracle(*state.device.Get(), true,
                state.xmemPath.empty() ? nullptr : state.xmemPath.c_str(), SharedTextureRebindMode::UpgradeThenShare);
        }));
    cases.push_back(makeAlias("mixed-uma-texture-alias", "A peer window with a different tail keeps its own UMA pixels",
        [](SuiteFixtureState& state) {
            return RunMixedUmaTextureAliasOracle(*state.device.Get(),
                state.xmemPath.empty() ? nullptr : state.xmemPath.c_str());
        }));
    cases.push_back(makeAlias("tiled-family", "Tiled writable buffer family compute alias oracle",
        [](SuiteFixtureState& s) {
            return RunTiledFamilyOracle(*s.device.Get(), false) && RunTiledFamilyOracle(*s.device.Get(), true);
        }));
    cases.push_back(makeAlias("skinning-layout", "4-window skinning layout shared backing oracle",
        [](SuiteFixtureState& s) {
            return RunSkinningLayoutOracle(*s.device.Get(), true) && RunSkinningLayoutOracle(*s.device.Get(), false);
        }));
    cases.push_back(makeAlias("cross-queue", "Standalone cross-queue GPU write & placed sink publication oracle",
        [](SuiteFixtureState& s) {
            return RunFreshAliasCase(s, [](FamilyFixture& fixture) {
                Queue producer, reader;
                return fixture.physical.AllocatePages() &&
                       fixture.InitializeColdFamily() &&
                       producer.Initialize(fixture.device, D3D12_COMMAND_LIST_TYPE_DIRECT) &&
                       reader.Initialize(fixture.device, D3D12_COMMAND_LIST_TYPE_COPY) &&
                       RunCrossQueueOracle(fixture, producer, reader);
            });
        }));
    cases.push_back(makeAlias("remap", "Physical page remap publication oracle",
        [](SuiteFixtureState& s) {
            return RunSeededAliasCase(s, [](FamilyFixture& f, Queue&, Queue& r) { return RunRemapOracle(f, r); });
        }));
    cases.push_back(makeAlias("exact-standalone-join", "Exact same-VA standalone late-join layout preservation",
        [](SuiteFixtureState& s) {
            return RunFreshAliasCase(s, [](FamilyFixture& f) { return RunExactStandaloneJoinOracle(f); });
        }));
    cases.push_back(makeAlias("whole-copy", "Whole-buffer copy projection & ownership migration oracle",
        [](SuiteFixtureState& s) {
            return RunFreshAliasCase(s, [](FamilyFixture& f) { return RunWholeBufferCopyOracle(f, false); });
        }));
    cases.push_back(makeAlias("staged-copy", "CPU-staged whole-buffer copy oracle",
        [](SuiteFixtureState& s) {
            return RunFreshAliasCase(s, [](FamilyFixture& f) { return RunWholeBufferCopyOracle(f, true); });
        }));
    cases.push_back(makeAlias("predicated-copy", "Predicated buffer copy oracle",
        [](SuiteFixtureState& s) {
            return RunFreshAliasCase(s, [](FamilyFixture& f) { return RunPredicatedBufferCopyOracle(f); });
        }));
    cases.push_back(makeAlias("ordered-copy-memory", "Ordered CopyMemory across overlapping UMA projections",
        [](SuiteFixtureState& s) {
            return RunSeededAliasCase(s, [](FamilyFixture& f, Queue& p, Queue&) { return RunOrderedCopyMemoryOracle(f, p); });
        }));
    cases.push_back(CaseSpec{
        "unregistered-copy-memory", "alias", "copy-memory,gpu-readback", kDepGpu | kDepXmem, false, true, true,
        "Ordered XMem-to-private CopyMemory visibility, physical aliases, and replay",
        [](const CaseContext& ctx) -> CaseResult {
            auto& state = *static_cast<SuiteFixtureState*>(ctx.userData);
            if (const auto dep = CheckDepsForCase(ctx, state); dep.outcome != CaseOutcome::Pass) return dep;
            const auto caps = ProbeScarlettInPlaceHeapCapabilities(state.device.Get());
            if (!caps.supportsOpenFromAddress1 || caps.addressHeapIsWriteCombined) {
                return CaseResult::Skip("requires a CPU-readable Address1 heap");
            }
            return WrapBoolResult(RunUnregisteredCopyMemoryOracle(*state.device.Get(),
                state.xmemPath.empty() ? nullptr : state.xmemPath.c_str()));
        }});
    cases.push_back(makeAlias("expand", "Family expansion migration & registry cutover oracle",
        [](SuiteFixtureState& s) {
            return RunFreshAliasCase(s, [](FamilyFixture& f) { return RunExpansionMigrationOracle(f); });
        }));
    cases.push_back(makeAlias("late-join", "Late-joined peer window readback oracle",
        [](SuiteFixtureState& s) {
            return RunSeededAliasCase(s, [](FamilyFixture& f, Queue&, Queue& r) { return RunLateJoinOracle(f, r); });
        }));
    cases.push_back(makeAlias("joined-shader", "Late-joined compute shader UAV write & suppression oracle",
        [](SuiteFixtureState& s) {
            return RunSeededAliasCase(s, [](FamilyFixture& f, Queue& p, Queue&) { return RunJoinedShaderOracle(f, p); });
        }));
    cases.push_back(makeAlias("migration-admission", "Migration reservation & admission conflict oracle",
        [](SuiteFixtureState& s) {
            return RunSeededAliasCase(s, [](FamilyFixture& f, Queue&, Queue&) { return RunMigrationAdmissionOracle(f); });
        }));
    cases.push_back(makeAlias("projected-indirect", "Projected indirect dispatch argument & count buffer oracle",
        [](SuiteFixtureState& s) {
            return RunSeededAliasCase(s, [](FamilyFixture& f, Queue& p, Queue&) { return RunProjectedIndirectOracle(f, p); });
        }));
    cases.push_back(makeAlias("projected-query", "Projected query resolution oracle",
        [](SuiteFixtureState& s) {
            return RunSeededAliasCase(s, [](FamilyFixture& f, Queue& p, Queue& r) { return RunProjectedQueryOracle(f, p, r); });
        }));
    cases.push_back(makeAlias("queue-dependency", "Cross-queue writable buffer dependency admission oracle",
        [](SuiteFixtureState& s) {
            return RunSeededAliasCase(s, [](FamilyFixture& f, Queue&, Queue&) { return RunQueueDependencyOracle(f); });
        }));
    cases.push_back(makeAlias("busy-admission", "Concurrent XMem batch busy-admission retry oracle",
        [](SuiteFixtureState& s) {
            return RunSeededAliasCase(s, [](FamilyFixture& f, Queue&, Queue& r) { return RunBusyAdmissionOracle(f, r); });
        }));

    // Opt-in external dxcompiler.dll cases (excluded from default & --group all).
    cases.push_back(makeCompilerAlias("direct-heap", "Direct descriptor heap queue oracle (requires dxcompiler.dll)",
        [](SuiteFixtureState& s) {
            if (!CheckDirectTextureAdmission(*s.device.Get())) return false;
            return RunSeededAliasCase(s, [path = s.compilerPath.c_str()](FamilyFixture& f, Queue&, Queue&) {
                return RunDirectHeapQueueOracle(f, path, false);
            });
        }));
    cases.push_back(makeCompilerAlias("standalone-heap", "Standalone descriptor heap queue oracle (requires dxcompiler.dll)",
        [](SuiteFixtureState& s) {
            return RunFreshAliasCase(s, [path = s.compilerPath.c_str()](FamilyFixture& f) {
                if (!EnableAsyncInitialUploads(f) || !f.physical.AllocatePages() || !f.physical.OpenWindow(kSink)) {
                    return false;
                }
                std::memset(f.physical.Data(kSink), 0xA7, kPage);
                std::memset(f.physical.Data(kSink) + 0x120u, 0x3B, sizeof(UINT));
                if (!f.CreateDeferred(kSink)) return false;
                return RunDirectHeapQueueOracle(f, path, true);
            });
        }));

    return cases;
}

} // namespace

int main(int argc, char** argv)
try {
    // Lifetime assertions need owner counts. The HWRT setting is cached on first
    // use, including from earlier cases in the full suite.
    const pc_compat::test_fixtures::ScopedEnvVar hwrtOwnerTelemetry(
        L"PC_COMPAT_D3D12_HWRT_MEMORY_TELEMETRY", L"1");
    SuiteFixtureState state{};

    // Extract value-bearing dxcompiler flags (--direct-heap <dll>, --standalone-heap <dll>,
    // --compiler <dll>) before forwarding all remaining args to the shared N02 runner.
    std::vector<std::string> forwardedStorage;
    forwardedStorage.reserve(static_cast<size_t>(argc));
    forwardedStorage.emplace_back(argc > 0 && argv[0] ? argv[0] : "d3d12_xs_writable_alias_gpu_test");
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i] ? argv[i] : "");
        if (arg == "--direct-heap" || arg == "--standalone-heap") {
            if (i + 1 >= argc || !argv[i + 1] || argv[i + 1][0] == '\0') {
                std::fprintf(stderr, "error: %.*s requires <dxcompiler.dll> path\n",
                             static_cast<int>(arg.size()), arg.data());
                return 2;
            }
            state.compilerPath = argv[++i];
            forwardedStorage.emplace_back(arg);
        } else if (arg == "--compiler") {
            if (i + 1 >= argc || !argv[i + 1] || argv[i + 1][0] == '\0') {
                std::fputs("error: --compiler requires <dxcompiler.dll> path\n", stderr);
                return 2;
            }
            state.compilerPath = argv[++i];
        } else if (arg.starts_with("--compiler=")) {
            const std::string_view val = arg.substr(11u);
            if (val.empty()) {
                std::fputs("error: --compiler= requires a non-empty <dxcompiler.dll> path\n", stderr);
                return 2;
            }
            state.compilerPath = std::string(val);
        } else {
            forwardedStorage.emplace_back(arg);
        }
    }
    std::vector<char*> forwardedArgv;
    forwardedArgv.reserve(forwardedStorage.size());
    for (auto& s : forwardedStorage) {
        forwardedArgv.push_back(s.data());
    }

    const auto cases = BuildCaseRegistry();
    RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_writable_alias_gpu_test";
    cfg.acceptXmemFlag = true;
    cfg.userData = &state;
    cfg.legacyFlags = {
        {"--m1-budget",
         "physical-budget-cpu,hwrt-meshlet-cpu,sparse-geometry-gpu,hwrt-gpu,proxy-shadow-pool-gpu,"
         "mapped-tex-readback,uma-tex-map-unmap-partial,uma-tex-explicit-zero-and-sparse-skip,"
         "uma-tex-concurrent-map-unmap,uma-tex-gpu-owned-protection,placed-tex-pool,"
         "lossless-kept-cache,transient-ring-probe,tiled-tex1d-layout-and-readback,"
         "zero-budget-live-tex-retention,linear-only-3d-uav-readback",
         nullptr, true, false, false, false, "Budget, sparse geometry, HWRT & UMA texture GPU suite"},
        {"--mapped-tex-readback", "mapped-tex-readback", nullptr, true, false, false, false, "MappedTextureReadbackHub GPU oracle"},
        {"--reserved-buffer", "reserved-buffer", nullptr, true, false, false, false, "Reserved tiled buffer alias oracle"},
        {"--tiled-family", "tiled-family", nullptr, true, true, false, false, "Tiled family compute alias oracle"},
        {"--skinning-layout", "skinning-layout", nullptr, true, true, false, false, "Skinning layout shared backing oracle"},
        {"--exact-standalone-join", "exact-standalone-join", nullptr, true, true, false, false, "Exact standalone late-join oracle"},
        {"--whole-copy", "whole-copy", nullptr, true, true, false, false, "Whole-buffer copy oracle"},
        {"--staged-copy", "staged-copy", nullptr, true, true, false, false, "CPU-staged whole-buffer copy oracle"},
        {"--predicated-copy", "predicated-copy", nullptr, true, true, false, false, "Predicated buffer copy oracle"},
        {"--expand", "expand", nullptr, true, true, false, false, "Expansion migration oracle"},
        {"--cross-queue", "cross-queue", nullptr, true, true, false, false, "Cross-queue publication oracle"},
        {"--join", "late-join", nullptr, true, true, false, false, "Late-join readback oracle"},
        {"--join-shader", "joined-shader", nullptr, true, true, false, false, "Joined compute shader oracle"},
        {"--reserve", "migration-admission", nullptr, true, true, false, false, "Migration admission oracle"},
        {"--indirect", "projected-indirect", nullptr, true, true, false, false, "Projected indirect dispatch oracle"},
        {"--query", "projected-query", nullptr, true, true, false, false, "Projected query oracle"},
        {"--queue", "queue-dependency", nullptr, true, true, false, false, "Queue dependency oracle"},
        {"--busy-admission", "busy-admission", nullptr, true, true, false, false, "Busy XMem admission oracle"},
        {"--remap", "remap", nullptr, true, true, false, false, "Physical page remap oracle"},
        {"--direct-heap", "direct-heap", nullptr, true, true, false, false, "Direct heap queue oracle (<dxcompiler.dll>)"},
        {"--standalone-heap", "standalone-heap", nullptr, true, true, false, false, "Standalone heap queue oracle (<dxcompiler.dll>)"},
    };
    cfg.beforeRun = [&state](const RunOptions& opts, uint32_t selectedDepsMask, const std::vector<size_t>&) -> CaseResult {
        state.xmemPath = opts.xmemPath;
        if ((selectedDepsMask & kDepGpu) != 0u && !state.gpuChecked) {
            state.gpuChecked = true;
            static_cast<void>(CreateNativeDevice(state.device));
        }
        if ((selectedDepsMask & kDepXmem) != 0u && !state.xmemChecked) {
            state.xmemChecked = true;
            PhysicalFixture probe;
            state.xmemReady = probe.Load(state.xmemPath.empty() ? nullptr : state.xmemPath.c_str());
        }
        return CaseResult::Pass();
    };

    return pc_compat::test_runner::RunSuite(
        cfg, cases, static_cast<int>(forwardedArgv.size()), forwardedArgv.data());
} catch (const std::exception& error) {
    std::fprintf(stderr, "FAIL writable alias GPU oracle: %s\n", error.what());
    return 1;
}
