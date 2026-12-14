#include "../integration/uma_coherency_common.h"
#include "../fixtures/device_fixture.h"
#include "../../../common/scarlett_native_unwrap.h"
#include "../../core/uma/uma_buffer_refresh_internal.h"
#include "../../memory/page_directory_test_access.h"
#include "c01_c06_p03_queue_oracles.h"

#include <latch>
#include <source_location>
#include <thread>

#if defined(BOXPCXS_TEST_FAULT_INJECTION)
namespace pc_compat::d3d12_internal::queue_sync_detail {

struct HeldQueueHubTestAccess {
    static void AddState(HeldQueueHub& hub, ScarlettCommandQueue* queue, HeldQueueOp&& queued,
                         const HeldQueueOp* inFlight = nullptr)
    {
        // The local fixture has no scheduler thread. Populate exactly the
        // state held behind the hub mutex during a device-removal race.
        auto state = std::make_unique<HeldQueueState>();
        state->ops.push_back(std::move(queued));
        state->draining = inFlight != nullptr;
        state->inFlight = inFlight;
        hub.queues_.emplace(queue, std::move(state));
        ScarlettCommandQueue::AddRef(queue);
        hub.queues_.at(queue)->holdsQueueRef = true;
        hub.totalHeldOps_.fetch_add(inFlight ? 2ull : 1ull, std::memory_order_relaxed);
        if (inFlight) hub.activeDrainingCount_.fetch_add(1ull, std::memory_order_relaxed);
    }

    static void Discard(HeldQueueHub& hub) noexcept { hub.DiscardHeldOnDeviceRemoved(); }

    static bool RetainsOnlyDrain(const HeldQueueHub& hub, ScarlettCommandQueue* queue,
                                 const HeldQueueOp& inFlight) noexcept
    {
        const auto it = hub.queues_.find(queue);
        return hub.queues_.size() == 1u && it != hub.queues_.end() && it->second &&
            it->second->draining && it->second->inFlight == &inFlight && it->second->ops.empty() &&
            hub.totalHeldOps_.load(std::memory_order_relaxed) == 1ull;
    }

    static void FinishDrain(HeldQueueHub& hub, ScarlettCommandQueue* queue) noexcept
    {
        hub.totalHeldOps_.fetch_sub(1ull, std::memory_order_relaxed);
        hub.activeDrainingCount_.fetch_sub(1ull, std::memory_order_relaxed);
        hub.DiscardHeldOnDeviceRemoved(queue, /*eraseWhenIdle=*/true, /*finishOwnedDrain=*/true);
    }
};

} // namespace pc_compat::d3d12_internal::queue_sync_detail
#endif

// Behavioral coverage: native backing & slot/arena submission retirement,
// deferred UMA prologue across lists and queues, device teardown COM cache
// cleanup, command-list/allocator retention release on Reset, unified
// submission UMA plan + GPU write journal + two-sided alias fast-skip, and
// submission touched-heap filter + monotonic-clock deferred-texture cadence
// (formerly BugA, Phase 30 Part J, Phase B, and T01).

namespace pc_compat::uma_coherency_test {
namespace {

// Native backing retirement under GPU fence.
int RunNativeBackingRetirement()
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
    auto budget = std::make_shared<PhysicalMemoryAccount>();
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
    if (FAILED(PageDirectoryTestAccess::Initialize(*directory, device.Get(), registry, {}, nullptr, dirConfig))) {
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
    if (!check(!PageDirectoryTestAccess::LookupPageEntry(*directory, a / pageBytes, oldEntry) &&
               PageDirectoryTestAccess::LookupPageEntry(*directory, b / pageBytes, survivorEntry) &&
               directory->IsWritableTitleBufferRange(b, desc.Width, identity, 0),
        "retiring alias removed from page directory, surviving alias remains writable")) return 1;
    ComPtr<ID3D12Resource> rebound;
    if (!check(wrap(a, rebound) && directory->RegisterTitleBuffer(identity, a, desc.Width, true),
        "re-registration after cleanup")) return 1;
    if (!check(PageDirectoryTestAccess::LookupPageEntry(*directory, a / pageBytes, oldEntry) &&
               oldEntry.copyIndexAndFlags == survivorEntry.copyIndexAndFlags &&
               oldEntry.byteOffsetInCopy == survivorEntry.byteOffsetInCopy,
        "rebound VA shares surviving raw UAV slot")) return 1;
    rebound.Reset();
    if (!check(!PageDirectoryTestAccess::LookupPageEntry(*directory, a / pageBytes, oldEntry) &&
               PageDirectoryTestAccess::LookupPageEntry(*directory, b / pageBytes, survivorEntry),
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

// Parameterized native/arena slot submission retirement oracle.
int RunNativeSlotSubmissionRetirement(bool useArena = false)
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
    auto budget = std::make_shared<PhysicalMemoryAccount>();
    struct PrimaryBudgetScope {
        std::shared_ptr<PhysicalMemoryAccount> old = PhysicalMemoryAccount::GetPrimaryAccount();
        ~PrimaryBudgetScope() { PhysicalMemoryAccount::SetPrimaryAccount(old); }
    } primary;
    if (useArena) PhysicalMemoryAccount::SetPrimaryAccount(budget);
    Directory directory;
    Directory::Config config{};
    config.maxCopies = useArena ? 2u : 8u;
    config.arenaBytes = arenaBytes;
    config.maxArenaPages = static_cast<UINT>(2 * arenaBytes / bytes);
    config.useSharedWriteWatchJournal = false;
    if (FAILED(PageDirectoryTestAccess::Initialize(directory, device.Get(), {}, {}, nullptr, config))) return 2;
    const UINT64 initialInternalBytes = budget->SnapshotStats().liveInternalL1Bytes;
    if (useArena) {
        for (UINT64 addr = va[0]; addr < va[0] + 2 * arenaBytes; addr += bytes)
            if (!PageDirectoryTestAccess::MapPage(directory, addr / bytes)) return 2;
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
        if (!PageDirectoryTestAccess::LookupPageEntry(directory, va[i] / bytes, entry)) return 1;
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
        return SUCCEEDED(pc_compat::WaitForFenceProgress(fence.Get(), value, 10000u, device.Get())) &&
               fence->GetCompletedValue() == value;
    };
    if (!useArena)
        for (UINT i = 0; i < 2; ++i) list->CopyBufferRegion(buffers[i].Get(), 0, upload.Get(), i * 4, 4);
    // Compare every byte of the large, multi-chunk upload (not only offset
    // zero of each slab used by the descriptor-retirement shader).
    ComPtr<ID3D12Resource> fullReadback, arenaSources[2];
    ComPtr<ID3D12CommandAllocator> sweepAllocator;
    ComPtr<ID3D12GraphicsCommandList> sweepList;
    if (useArena) {
        if (FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&sweepAllocator))) ||
            FAILED(device->CreateCommandList(
                0, qd.Type, sweepAllocator.Get(), nullptr, IID_PPV_ARGS(&sweepList)))) return 2;
        if (!makeBuffer(D3D12_HEAP_TYPE_READBACK, 2 * arenaBytes, D3D12_RESOURCE_FLAG_NONE,
                        D3D12_RESOURCE_STATE_COPY_DEST, fullReadback)) return 2;
        for (UINT i = 0; i < 2; ++i) {
            arenaSources[i] = pc_compat::PageDirectoryTestAccess::ArenaResource(directory, va[i] / bytes);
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
            unmapped &= PageDirectoryTestAccess::UnmapArenaPage(directory, (end - bytes) / bytes);
        // Run the production frame sweep on an independent recording list.
        // Keep the previous consumer blocked behind its native queue fence.
        Directory::DispatchPrepareRequest sweep{};
        sweep.cmdList = sweepList.Get();
        sweep.visibleHeap = heap.Get();
        sweep.frameIndex = 1;
        const bool firstSweepReady = directory.PrepareForDispatch(sweep).ready;
        sweep.frameIndex = 61;
        const bool secondSweepReady = directory.PrepareForDispatch(sweep).ready;
        const bool sweepClosed = SUCCEEDED(sweepList->Close());
        const auto pending = directory.SnapshotStats();
        const bool retained = pending.arenaGpuBytes == arenaBytes &&
            pending.arenaRetiredGpuBytes == arenaBytes &&
            budget->SnapshotStats().liveInternalL1Bytes == initialInternalBytes + 2 * arenaBytes;
        // Refill the warm slab. The retired copy index must not be reused
        // while the old raw UAV consumer remains blocked.
        bool mappedWarm = true;
        for (UINT64 addr = va[0]; addr < va[0] + arenaBytes; addr += bytes)
            mappedWarm &= PageDirectoryTestAccess::MapPage(directory, addr / bytes);
        const bool blocked = !PageDirectoryTestAccess::MapPage(directory, va[1] / bytes);
        if (FAILED(gate->Signal(1)) || FAILED(signaled) || !wait(2)) return 1;
        if (!check(firstSweepReady && secondSweepReady && sweepClosed,
                   "normal frame sweep completed on the independent command list")) return 1;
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
        if (!PageDirectoryTestAccess::MapPage(directory, va[1] / bytes)) return 1;
        translated_shader_cache::PageDirectoryEntry newEntry{};
        if (!check(PageDirectoryTestAccess::LookupPageEntry(directory, va[1] / bytes, newEntry) &&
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

// Deferred UMA prologue across command lists and queues.
int RunDeferredUmaPrologueCrossListAndQueue()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    const auto fail = [](std::source_location location = std::source_location::current()) {
        std::printf("FAIL: UMA-PROLOGUE-01 prerequisite at %s:%u\n",
            location.file_name(), static_cast<unsigned>(location.line()));
        return 1;
    };
    struct UmaForgetGuard {
        ID3D12Resource* res = nullptr;
        ~UmaForgetGuard() { if (res) ForgetUmaRefreshedBuffer(res); }
    };
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        return ReturnTestSkip("UMA-PROLOGUE-01 D3D12CreateDevice unavailable");
    }
    D3D12_COMMAND_QUEUE_DESC directDesc{};
    directDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> directQueue;
    if (FAILED(device->CreateCommandQueue(&directDesc, IID_PPV_ARGS(directQueue.GetAddressOf())))) {
        return fail();
    }
    D3D12_COMMAND_QUEUE_DESC computeDesc{};
    computeDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> computeQueue;
    if (FAILED(device->CreateCommandQueue(&computeDesc, IID_PPV_ARGS(computeQueue.GetAddressOf())))) {
        return fail();
    }
    ComPtr<ID3D12Fence> directFence;
    ComPtr<ID3D12Fence> computeFence;
    if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(directFence.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(computeFence.GetAddressOf())))) {
        return fail();
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) {
        return fail();
    }
    test_fixtures::ScopedHandle evtGuard{fenceEvt};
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
        return fail();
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
        return fail();
    }
    pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());
    UmaForgetGuard forgetGuard{defBuf.Get()};

    ComPtr<ID3D12CommandAllocator> allocA, allocB;
    ComPtr<ID3D12GraphicsCommandList> listA, listB;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocA.GetAddressOf()))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocB.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocA.Get(), nullptr, IID_PPV_ARGS(listA.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocB.Get(), nullptr, IID_PPV_ARGS(listB.GetAddressOf())))) {
        return fail();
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
        return fail();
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
        return fail();
    }
    prologue1 = {};
    void* mapped = nullptr;
    uint32_t outWords[2] = {};
    D3D12_RANGE rr{0u, 8u};
    if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return fail();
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
    if (FAILED(allocA->Reset()) || FAILED(listA->Reset(allocA.Get(), nullptr))) return fail();
    ctxA.listGeneration = 2ull;
    const auto rA2 = RefreshUmaBufferRange(
        ctxA, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, kBufBytes);
    if (rA2.status != UmaBufferRefreshStatus::SyncedDefaultHeap || !HasPendingUmaBufferPrologueUploads()) {
        std::puts("FAIL: UMA-PROLOGUE-01 second mutation did not stage prologue copy");
        return 1;
    }
    listA->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 8ull);
    if (FAILED(listA->Close())) return fail();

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
    if (FAILED(computeQueue->Signal(computeFence.Get(), 1ull))) return fail();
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
        return fail();
    }
    prologue2 = {};
    if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return fail();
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
            return fail();
        }
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(ephemeralBuf.Get());
        if (FAILED(allocA->Reset()) || FAILED(listA->Reset(allocA.Get(), nullptr))) {
            return fail();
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
            return fail();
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
        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        const UINT64 cpuVa = reinterpret_cast<UINT64>(cpuMem);
        const auto guardBefore = roGuard.QueryPageState(cpuVa);
        const auto seqBefore = roGuard.CurrentFaultLogSeq();
        MEMORY_BASIC_INFORMATION protectionBefore{};
        VirtualQuery(cpuMem, &protectionBefore, sizeof(protectionBefore));
        words[0] = preserved;
        words[secondPage / sizeof(uint32_t)] = 0xAA55AA55u;
        if (FAILED(allocA->Reset()) || FAILED(listA->Reset(allocA.Get(), nullptr))) return fail();
        ++ctxA.listGeneration;
        const auto stage = [&] {
            return RefreshUmaBufferRange(ctxA, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem),
                kBufBytes, 0ull, kBufBytes);
        };
        UmaBufferPrologueUpload rejected;
        const auto statsBefore = SnapshotUmaBufferRefreshStats();
        const auto firstStage = stage();
        const HRESULT firstHr = firstStage.status == UmaBufferRefreshStatus::SyncedDefaultHeap
            ? PrepareUmaBufferPrologueUpload(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, rejected)
            : E_UNEXPECTED;
        if (firstHr != S_OK || !rejected.list) {
            FinishUmaBufferPrologueUpload(rejected, /*nativeExecuted=*/false);
            const auto statsAfter = SnapshotUmaBufferRefreshStats();
            const auto guardAfter = roGuard.QueryPageState(cpuVa);
            MEMORY_BASIC_INFORMATION protectionAfter{};
            VirtualQuery(cpuMem, &protectionAfter, sizeof(protectionAfter));
            const auto rec = uma_refresh_detail::FindBufferRecord(defBuf.Get());
            const auto domain = rec ? static_cast<unsigned>(rec->domain) : UINT_MAX;
            std::printf("FAIL: UMA-PROLOGUE-01 retry initial snapshot status=%u prepare=0x%08lX "
                        "domain=%u summary=%d va=%p epoch=%llu/%llu guard=%d/%d protect=%lX/%lX "
                        "skip(ro=%llu ww=%llu h=%llu shared=%llu) cpu=%08X/%08X\n",
                static_cast<unsigned>(firstStage.status), static_cast<unsigned long>(firstHr),
                domain, rec && rec->roSummaryAllCleanArmed, cpuMem,
                static_cast<unsigned long long>(seqBefore),
                static_cast<unsigned long long>(roGuard.CurrentFaultLogSeq()),
                guardBefore.armed, guardAfter.armed, protectionBefore.Protect, protectionAfter.Protect,
                static_cast<unsigned long long>(statsAfter.roGuardCleanSkips - statsBefore.roGuardCleanSkips),
                static_cast<unsigned long long>(statsAfter.writeWatchSkips - statsBefore.writeWatchSkips),
                static_cast<unsigned long long>(statsAfter.hashSkips - statsBefore.hashSkips),
                static_cast<unsigned long long>(statsAfter.sharedLockHits - statsBefore.sharedLockHits),
                words[0], words[secondPage / sizeof(uint32_t)]);
            return 1;
        }

        words[secondPage / sizeof(uint32_t)] = newest;
        ++ctxA.listGeneration;
        const auto secondStage = stage();
        FinishUmaBufferPrologueUpload(rejected, /*nativeExecuted=*/false);
        if (secondStage.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::printf("FAIL: UMA-PROLOGUE-01 retry newer snapshot status=%u pending=%d\n",
                static_cast<unsigned>(secondStage.status), HasPendingUmaBufferPrologueUploads() ? 1 : 0);
            return 1;
        }
        rejected = {};
        UmaBufferPrologueUpload retry;
        const HRESULT retryHr =
            PrepareUmaBufferPrologueUpload(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, retry);
        if (retryHr != S_OK || !retry.list) {
            FinishUmaBufferPrologueUpload(retry, /*nativeExecuted=*/false);
            std::printf("FAIL: UMA-PROLOGUE-01 restored snapshot prepare=0x%08lX\n",
                static_cast<unsigned long>(retryHr));
            return 1;
        }

        listA->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, sizeof(uint32_t));
        listA->CopyBufferRegion(rbBuf.Get(), sizeof(uint32_t), defBuf.Get(), secondPage, sizeof(uint32_t));
        if (FAILED(listA->Close())) {
            FinishUmaBufferPrologueUpload(retry, /*nativeExecuted=*/false);
            return fail();
        }
        ID3D12CommandList* retryBatch[]{retry.list.Get(), listA.Get()};
        directQueue->ExecuteCommandLists(static_cast<UINT>(std::size(retryBatch)), retryBatch);
        FinishUmaBufferPrologueUpload(retry, /*nativeExecuted=*/true);
        submitLock.unlock();
        if (FAILED(directQueue->Signal(directFence.Get(), 3ull)) ||
            FAILED(directFence->SetEventOnCompletion(3ull, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) return fail();
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return fail();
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
            if (FAILED(allocA->Reset()) || FAILED(listA->Reset(allocA.Get(), nullptr))) return fail();
            ++ctxA.listGeneration;
            const auto rPlaced = RefreshUmaBufferRange(
                ctxA, placedBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, kBufBytes);
            if (rPlaced.status != UmaBufferRefreshStatus::SyncedDefaultHeap || !HasPendingUmaBufferPrologueUploads()) {
                std::puts("FAIL: UMA-PROLOGUE-01 RND-28 placed buffer did not stage prologue copy");
                return 1;
            }
            listA->CopyBufferRegion(rbBuf.Get(), 0ull, placedBuf.Get(), 0ull, 8ull);
            if (FAILED(listA->Close())) return fail();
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
                WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) return fail();
            if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return fail();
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
            return fail();
        }
        UmaForgetGuard lateForget{lateInPlaceBuf.Get()};
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(lateInPlaceBuf.Get());
        if (FAILED(allocA->Reset()) || FAILED(listA->Reset(allocA.Get(), nullptr))) return fail();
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
            return fail();
        }
        if (FAILED(listA->Close())) return fail();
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

// Historical ID: BUG-A (device teardown COM cache release: indirect cmdSig, TLS root CBV, placed pool, staging pools).
int RunDeviceTeardownComCleanup()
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
                device.Get(), rootSig.Get(), csPlan, sigMeta, cmdSig, false, 0u) || !cmdSig) {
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

        // Race the same cold remap on independent recording threads. Every
        // result must retain one shared signature, with just one root pin.
        constexpr size_t callers = 8;
        std::array<ComPtr<ID3D12CommandSignature>, callers> results;
        {
            std::latch arrived(callers), start(1);
            std::array<std::jthread, callers> workers;
            try {
                for (size_t i = 0; i < callers; ++i) {
                    workers[i] = std::jthread([&, i] {
                        arrived.count_down();
                        start.wait();
                        if (!translated_gfx_detail::ResolveTranslatedComputeIndirectCommandSignature(
                                device.Get(), rootSig.Get(), csPlan, sigMeta, results[i], false, 0u))
                            results[i].Reset();
                    });
                }
                arrived.wait();
            } catch (...) {
                start.count_down();
                return 1;
            }
            start.count_down();
        }
        if (!results.front() || std::any_of(results.begin(),results.end(),
                [&](const auto& value) { return value.Get()!=results.front().Get(); }) ||
            ProbeComRefCount(rootSig.Get())!=cachedRootRefs) {
            std::puts("FAIL: concurrent indirect remap duplicated a signature or root pin");
            return 1;
        }
        // A cached descriptor must never cover a different user-data mapping.
        // Hold the first signature while tearing down and use it afterwards.
        auto shifted=csPlan;
        shifted.userData[0].index=1u;
        if (!translated_gfx_detail::ResolveTranslatedComputeIndirectCommandSignature(
                device.Get(),rootSig.Get(),shifted,sigMeta,cmdSig,false,0u) ||
            !cmdSig || cmdSig.Get()==results.front().Get()) return 1;
        cmdSig.Reset();
        translated_gfx_detail::ReleaseTranslatedIndirectCachesForDevice(device.Get());
        ComPtr<ID3D12Device> owner;
        if (FAILED(results.front()->GetDevice(IID_PPV_ARGS(owner.GetAddressOf()))) ||
            owner.Get()!=device.Get()) return 1;
        for (auto& sig : results) sig.Reset();
        if (ProbeComRefCount(rootSig.Get())!=baseRootRefs) {
            std::puts("FAIL: indirect teardown retained a root after the recording owners left");
            return 1;
        }

        // Wide-segment signature: [group-offset CONSTANT][Dispatch] must be
        // creatable on a real device (dispatch last is a D3D12 contract).
        CommandSignatureMeta wideMeta{};
        wideMeta.byteStride = 12u;
        wideMeta.constantArgCount = 0u;
        ComPtr<ID3D12CommandSignature> wideCmdSig;
        if (!translated_gfx_detail::ResolveTranslatedComputeIndirectCommandSignature(
                device.Get(), rootSig.Get(), csPlan, wideMeta, wideCmdSig, true, 0u) || !wideCmdSig) {
            std::puts("FAIL: BUG-A wide-segment ResolveTranslatedComputeIndirectCommandSignature failed");
            return 1;
        }
        wideCmdSig.Reset();
        translated_gfx_detail::ReleaseTranslatedIndirectCachesForDevice(device.Get());
        if (ProbeComRefCount(rootSig.Get()) != 1u) {
            std::puts("FAIL: BUG-A wide-segment cache release leaked rootSig refs");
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
    }

    std::puts("PASS: BUG-A teardown COM caches (indirect cmdSig, TLS root CBV, placed pool, staging pools) release zero leaked refs");
    return 0;
}

int RunCopyMemorySpanValidation()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;

    DirectQueueFixture fx;
    if (!fx.Init()) return ReturnTestBlocked("CopyMemory fixture device init failed");
    std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u,
            D3D12_COMMAND_LIST_TYPE_DIRECT, fx.queue, {}},
        &ScarlettCommandQueue::Release);
    const auto* const vtable = GetScarlettCommandListVTable(true, true, false);
    using CopyMemoryFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, UINT64, UINT64, UINT64, UINT);
    const auto copy = std::bit_cast<CopyMemoryFn>(vtable[0x1F0 / sizeof(FARPROC)]);
    const auto check = [](bool ok, const char* reason) {
        if (!ok) std::printf("FAIL CopyMemoryToMemoryX: %s\n", reason);
        return ok;
    };
    const auto runCopy = [&](unsigned char* dst, const unsigned char* src, SIZE_T bytes,
                             const std::shared_ptr<ScarlettResourceAddressRegistry>& registry = {},
                             const char* expectedFailure = nullptr) -> HRESULT {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> native;
        HRESULT hr = fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
        if (FAILED(hr)) return hr;
        hr = fx.device->CreateCommandList(
            0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&native));
        if (FAILED(hr)) return hr;
        std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
            new ScarlettCommandList(std::move(native), alloc.Get(), false, nullptr),
            &ScarlettCommandList::Release);
        if (!list->stream.Initialize(vtable, 64u)) return E_OUTOFMEMORY;
        list->resourceRegistry = registry;
        copy(list.get(), reinterpret_cast<UINT64>(dst), reinterpret_cast<UINT64>(src), bytes, 0u);
        if (expectedFailure) {
            const auto* side = cmdlist_core_detail::FindSideState(list.get());
            if (!side || std::strcmp(side->firstFailureOp, expectedFailure) != 0 ||
                side->firstFailureSlot != 0x1F0u || side->firstFailureHr != E_NOTIMPL) {
                return E_UNEXPECTED;
            }
        }
        hr = ScarlettCommandList::Close(list.get());
        if (FAILED(hr)) return hr;
        void* const lists[]{list.get()};
        ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
        DrainOrderedAsyncSubmitLaneForGlobalSync();
        hr = queue->submission.Drain();
        return FAILED(hr) ? hr : queue->dependencyFailure.load(std::memory_order_acquire);
    };

    constexpr SIZE_T kBoundary = 64u * 1024u;
    ScopedVirtualMem source, destination;
    if (!source.Allocate(2u * kBoundary) || !destination.Allocate(2u * kBoundary)) {
        return ReturnTestBlocked("CopyMemory boundary fixture allocations failed");
    }
    auto* const aroundBoundary = static_cast<unsigned char*>(source.ptr) + kBoundary - 8u;
    const auto checkOverlap = [&](unsigned char* writable, unsigned char* alias, bool reverse) {
        std::array<unsigned char, 16u> expected{};
        for (size_t i = 0u; i < expected.size(); ++i) expected[i] = static_cast<unsigned char>(i + 1u);
        std::memcpy(writable, expected.data(), expected.size());
        const SIZE_T srcOff = reverse ? 8u : 4u;
        const SIZE_T dstOff = reverse ? 4u : 8u;
        std::memmove(expected.data() + dstOff, expected.data() + srcOff, 8u);
        return SUCCEEDED(runCopy(writable + dstOff, alias + srcOff, 8u)) &&
            std::memcmp(writable, expected.data(), expected.size()) == 0;
    };
    if (!check(checkOverlap(aroundBoundary, aroundBoundary, false), "higher destination across 64 KiB") ||
        !check(checkOverlap(aroundBoundary, aroundBoundary, true), "lower destination across 64 KiB")) {
        return kTestRcFail;
    }

    const std::unique_ptr<void, decltype(&CloseHandle)> section(
        CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u,
                           static_cast<DWORD>(2u * kBoundary), nullptr),
        CloseHandle);
    if (!section) return ReturnTestBlocked("CopyMemory alias fixture section creation failed");
    const std::unique_ptr<void, decltype(&UnmapViewOfFile)> aliasA(
        MapViewOfFile(section.get(), FILE_MAP_WRITE, 0u, 0u, 0u), UnmapViewOfFile);
    const std::unique_ptr<void, decltype(&UnmapViewOfFile)> aliasB(
        MapViewOfFile(section.get(), FILE_MAP_WRITE, 0u, 0u, 0u), UnmapViewOfFile);
    if (!aliasA || !aliasB) return ReturnTestBlocked("CopyMemory alias fixture views failed");
    if (!check(checkOverlap(static_cast<unsigned char*>(aliasA.get()) + kBoundary - 8u,
                            static_cast<unsigned char*>(aliasB.get()) + kBoundary - 8u, false),
               "two distinct views overlap the same backing section")) {
        return kTestRcFail;
    }

    auto* const src = static_cast<unsigned char*>(source.ptr) + kBoundary - 4u;
    auto* const dst = static_cast<unsigned char*>(destination.ptr) + kBoundary - 4u;
    std::memset(src, 0xd3, 8u);
    std::array<unsigned char, 10u> canaries;
    canaries.fill(0x5a);
    std::memcpy(dst - 1u, canaries.data(), canaries.size());
    for (unsigned char* const inaccessibleTail : {src + 4u, dst + 4u}) {
        DWORD oldProtect = 0u;
        if (!VirtualProtect(inaccessibleTail, 4096u, PAGE_NOACCESS, &oldProtect)) {
            return ReturnTestBlocked("CopyMemory VirtualProtect(PAGE_NOACCESS) failed");
        }
        const HRESULT hr = runCopy(dst, src, 8u);
        DWORD unused = 0u;
        if (!VirtualProtect(inaccessibleTail, 4096u, oldProtect, &unused)) {
            return ReturnTestBlocked("CopyMemory VirtualProtect restore failed");
        }
        if (!check(hr == HRESULT_FROM_WIN32(ERROR_NOACCESS), "Close reports an inaccessible tail") ||
            !check(std::memcmp(dst - 1u, canaries.data(), canaries.size()) == 0,
                   "inaccessible tail leaves the entire destination and canaries intact")) {
            return kTestRcFail;
        }
    }
    if (!check(SUCCEEDED(runCopy(dst, src, 8u)) && std::memcmp(dst, src, 8u) == 0 &&
            dst[-1] == 0x5a && dst[8] == 0x5a, "restored ranges copy without touching canaries")) {
        return kTestRcFail;
    }

    // The same 16 KiB ABI call can fail at two different registration
    // boundaries. Surface their original rejection, and leave CPU memory intact.
    {
        constexpr SIZE_T kRejectedBytes = 16u * 1024u;
        auto* const registeredSource = static_cast<unsigned char*>(source.ptr) + kBoundary;
        auto* const rejectedDestination = static_cast<unsigned char*>(destination.ptr);
        const auto registry = ScarlettResourceAddressRegistry::Create();
        ComPtr<ID3D12Resource> backing;
        if (!registry || !fx.CreateBuffer(kRejectedBytes, D3D12_HEAP_TYPE_DEFAULT,
                                          D3D12_RESOURCE_STATE_COMMON, backing)) {
            return ReturnTestBlocked("CopyMemory rejected-range fixture setup failed");
        }
        const auto desc = backing->GetDesc();
        auto registration = registry->Register(reinterpret_cast<UINT64>(registeredSource),
                                               kRejectedBytes, backing.Get(), &desc);
        if (!registration.Valid()) return ReturnTestBlocked("CopyMemory rejected-range registration failed");
        std::memset(rejectedDestination, 0x5a, kRejectedBytes);
        if (!check(runCopy(rejectedDestination, registeredSource, kRejectedBytes, registry,
                           "CopyMemoryToMemoryX: destination-unregistered") == E_NOTIMPL,
                   "recording identifies the unregistered destination") ||
            !check(runCopy(rejectedDestination, registeredSource - 8u, kRejectedBytes, registry,
                           "CopyMemoryToMemoryX: source-range-overlap") == E_NOTIMPL,
                   "recording identifies the overlapping registered source tail") ||
            !check(std::all_of(rejectedDestination, rejectedDestination + kRejectedBytes,
                               [](unsigned char byte) { return byte == 0x5a; }),
                   "rejected copies leave the destination unchanged")) {
            return kTestRcFail;
        }
    }

    constexpr SIZE_T kLargeCopy = 64ull * 1024ull * 1024ull + 1ull;
    if (!source.Allocate(kLargeCopy) || !destination.Allocate(kLargeCopy + 2u)) {
        return ReturnTestBlocked("CopyMemory large fixture allocations failed");
    }
    auto* const largeSrc = static_cast<unsigned char*>(source.ptr);
    auto* const largeDst = static_cast<unsigned char*>(destination.ptr) + 1u;
    std::memset(largeSrc, 0xc6, kLargeCopy);
    largeDst[-1] = 0x11;
    largeDst[kLargeCopy] = 0x22;
    return check(SUCCEEDED(runCopy(largeDst, largeSrc, kLargeCopy)) &&
            std::memcmp(largeDst, largeSrc, kLargeCopy) == 0 &&
            largeDst[-1] == 0x11 && largeDst[kLargeCopy] == 0x22,
        "64 MiB + 1 copies every byte without touching canaries") ? kTestRcPass : kTestRcFail;
}

// Historical ID: Phase 30 Part J (R20 #341/#344 command-list and wrapped allocator Reset retention release).
int RunCmdListResetAndAllocatorRetention()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;

    DirectQueueFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("Command-list retention fixture device init failed");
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
        if (!fx.CreateBuffer(256ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, resA) ||
            !fx.CreateBuffer(256ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, resB) ||
            !fx.CreateBuffer(256ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, resC1) ||
            !fx.CreateBuffer(256ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, resC2) ||
            FAILED(fx.device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(nativeAllocJ.GetAddressOf()))) ||
            FAILED(pc_compat::ScarlettCommandAllocator::Wrap(
                nativeAllocJ.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(wrappedAllocJ.GetAddressOf()))) ||
            FAILED(fx.device->CreateCommandList(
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

    std::puts("PASS: command-list Reset (compute-only/pure-graphics) and wrapped allocator Reset retention release verified");
    return kTestRcPass;
}

int RunExternalRecordingLifetime()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::queue_state_detail;
    using Lease = pc_compat::tests::submission::detail::TrackedLeaseObject;

    // The asynchronous Release worker may hold the lease until queue teardown.
    std::atomic<uint32_t> destroyed{0u};
    std::atomic<uint32_t> destroyedByReset{0u};
    DirectQueueFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("External recording lifetime fixture device init failed");
    }
    const auto check = [](bool passed, const char* stage) {
        if (!passed) std::printf("FAIL external recording lifetime: %s\n", stage);
        return passed;
    };

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> nativeList;
    ComPtr<ID3D12Fence> gate;
    ComPtr<ID3D12Resource> upload, readback;
    if (FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator.Get(), nullptr, IID_PPV_ARGS(&nativeList))) ||
        FAILED(fx.device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))) ||
        !fx.CreateBuffer(4ull, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload) ||
        !fx.CreateBuffer(4ull, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback)) {
        return kTestRcFail;
    }
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(nativeList), allocator.Get(), false, nullptr),
        &ScarlettCommandList::Release);
    std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u,
            D3D12_COMMAND_LIST_TYPE_DIRECT, fx.queue, {}},
        &ScarlettCommandQueue::Release);
    const auto* const vtable = GetScarlettCommandListVTable(false, true, false);
    if (!list->stream.Initialize(vtable, 64u)) {
        return kTestRcFail;
    }
    using ResetFn = HRESULT(STDMETHODCALLTYPE*)(ScarlettCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
    using ClearStateFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, ID3D12PipelineState*);
    const auto fnReset = std::bit_cast<ResetFn>(vtable[0x50u / sizeof(FARPROC)]);
    const auto fnClearState = std::bit_cast<ClearStateFn>(vtable[0x58u / sizeof(FARPROC)]);

    ComPtr<Lease> lease;
    lease.Attach(new Lease(&destroyed));
    ComPtr<IScarlettExternalRecordingLifetime> lifetime;
    ComPtr<IScarlettExternalPassNotifier> notifier;
    if (!check(UnwrapScarlettNativeCommandList(list.get(), nativeList) &&
            QueryScarlettExternalPassNotifier(list.get(), notifier) &&
            QueryScarlettExternalRecordingLifetime(list.get(), lifetime), "unwrap and query private IIDs")) {
        return kTestRcFail;
    }
    {
        using Overlay = pc_compat::scarlett_pipeline::GraphicsPipelineRegistry::TranslatedOverlay;
        auto overlay = std::make_shared<Overlay>();
        const std::weak_ptr<Overlay> overlayLifetime = overlay;
        ComPtr<Lease> resetLease;
        resetLease.Attach(new Lease(&destroyedByReset));
        if (!check(SUCCEEDED(lifetime->RetainExternalRecordingObject(resetLease.Get())) &&
                list->graphicsRecording.RetainOverlay(overlay), "retain objects before ClearState")) {
            return kTestRcFail;
        }
        resetLease.Reset();
        overlay.reset();
        list->computeRecording.StageDescriptorTable(0u, 1ull);
        const UINT64 generation = list->recordingGeneration;
        fnClearState(list.get(), nullptr);
        if (!check(SUCCEEDED(list->recordingStatus) && list->recordingGeneration == generation &&
                list->desktop.Get() == nativeList.Get() && !list->computeRecording.HasAnyStagedRootBinding() &&
                destroyedByReset.load(std::memory_order_acquire) == 0u && !overlayLifetime.expired(),
                "ClearState resets bindings without releasing the current recording") ||
            !check(SUCCEEDED(ScarlettCommandList::Close(list.get())) &&
                SUCCEEDED(fnReset(list.get(), allocator.Get(), nullptr)) &&
                UnwrapScarlettNativeCommandList(list.get(), nativeList) &&
                list->recordingGeneration != generation &&
                destroyedByReset.load(std::memory_order_acquire) == 1u && overlayLifetime.expired(),
                "Reset releases the previous recording")) {
            return kTestRcFail;
        }
    }
    {
        ScopedExternalNativeComputePass externalPass(notifier.Get());
        if (!check(SUCCEEDED(lifetime->RetainExternalRecordingObject(lease.Get())),
                   "retain recording object before native work")) {
            return kTestRcFail;
        }
        nativeList->CopyBufferRegion(readback.Get(), 0u, upload.Get(), 0u, 4u);
    }
    lease.Reset();
    notifier.Reset();
    lifetime.Reset();
    fnClearState(list.get(), nullptr);
    if (!check(SUCCEEDED(ScarlettCommandList::Close(list.get())) &&
            destroyed.load(std::memory_order_acquire) == 0u, "record, ClearState and Close retain lease")) {
        return kTestRcFail;
    }

    void* const lists[]{list.get()};
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
    DrainOrderedAsyncSubmitLaneForGlobalSync();
    const UINT64 firstFence = queue->submission.LastSignaledValueSnapshot();
    if (!check(firstFence > 0ull && SUCCEEDED(queue->submission.Drain()) &&
            destroyed.load(std::memory_order_acquire) == 0u, "retirement leaves closed list replayable")) {
        return kTestRcFail;
    }

    if (!check(SUCCEEDED(queue->submission.WaitExternalFence(gate.Get(), 1ull)), "queue gate wait")) {
        return kTestRcFail;
    }
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, lists, 0ull, 0u);
    DrainOrderedAsyncSubmitLaneForGlobalSync();
    const bool replaySubmitted = queue->submission.LastSignaledValueSnapshot() > firstFence;
    list.reset();
    const bool retainedWhileBlocked = destroyed.load(std::memory_order_acquire) == 0u;
    // Always allow the queue to drain, including when the lifetime assertion fails.
    const HRESULT opened = gate->Signal(1ull);
    if (!check(SUCCEEDED(opened) && SUCCEEDED(queue->submission.Drain()), "retire the gated replay")) {
        return kTestRcFail;
    }
    queue.reset();
    const bool released = destroyed.load(std::memory_order_acquire) == 1u;
    if (!check(replaySubmitted, "closed list is submitted again behind gate") ||
        !check(retainedWhileBlocked, "lease survives caller list release during gated replay") ||
        !check(released, "lease released after recording and fence retirement")) {
        return kTestRcFail;
    }
    std::puts("PASS: ClearState preserves recording owners through Reset or GPU replay retirement");
    return kTestRcPass;
}

#if defined(BOXPCXS_TEST_FAULT_INJECTION)
int RunHeldQueueDeviceRemovalRetirement()
{
    using namespace pc_compat::d3d12_internal;
    using namespace queue_sync_detail;
    using Microsoft::WRL::ComPtr;
    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    DirectQueueFixture fx;
    ComPtr<ID3D12CommandQueue> secondNative;
    const D3D12_COMMAND_QUEUE_DESC desc{type};
    if (!fx.Init() || FAILED(fx.device->CreateCommandQueue(&desc, IID_PPV_ARGS(&secondNative)))) {
        return ReturnTestBlocked("Held queue retirement fixture unavailable");
    }
    const auto makeQueue = [](ID3D12CommandQueue* native) {
        return std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)>(
            new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, type, ComPtr<ID3D12CommandQueue>(native), {}},
            &ScarlettCommandQueue::Release);
    };
    auto idle = makeQueue(fx.queue.Get());
    auto active = makeQueue(secondNative.Get());
    HeldQueueHub hub;
    struct ReleaseObservation {
        HeldQueueHub& hub;
        ScarlettCommandQueue* queue;
        std::atomic<uint32_t> destroyed{0u};
        bool retainedOnRelease = false;
        ULONG queueRefsOnRelease = 0u;
    } idleRelease{hub, idle.get()}, activeTailRelease{hub, active.get()}, inFlightRelease{hub, active.get()};
    const auto makePacket = [&](HeldQueueOp& packet, ReleaseObservation& observed) {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> native;
        if (FAILED(fx.device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))) ||
            FAILED(fx.device->CreateCommandList(0u, type, allocator.Get(), nullptr, IID_PPV_ARGS(&native)))) return false;
        std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
            new ScarlettCommandList(std::move(native), allocator.Get(), false, nullptr), &ScarlettCommandList::Release);
        if (!list->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return false;
        ComPtr<IUnknown> lease;
        lease.Attach(new pc_compat::tests::submission::detail::TrackedLeaseObject(&observed.destroyed,
            +[](void* raw) noexcept {
                auto& observation = *static_cast<ReleaseObservation*>(raw);
                // The release can reenter the scheduler and must observe the
                // detached idle state and the still-owned active drain.
                observation.retainedOnRelease = observation.hub.HasRetainedWorkFor(observation.queue);
                observation.queueRefsOnRelease = observation.queue->refs.load(std::memory_order_relaxed);
            }, &observed));
        if (!list->computeRecording.RetainExternalObject(lease.Get()) || FAILED(ScarlettCommandList::Close(list.get()))) {
            return false;
        }
        void* const lists[]{list.get()};
        if (FAILED(packet.CaptureLists(1u, lists))) return false;
        packet.CaptureHeldAllocators();
        packet.RetainHeldResetReferences();
        return true;
    };
    HeldQueueOp idleTail, activeTail, inFlight;
    if (!makePacket(idleTail, idleRelease) || !makePacket(activeTail, activeTailRelease) ||
        !makePacket(inFlight, inFlightRelease)) {
        return ReturnTestBlocked("Held queue retirement recording fixture unavailable");
    }
    HeldQueueHubTestAccess::AddState(hub, idle.get(), std::move(idleTail));
    HeldQueueHubTestAccess::AddState(hub, active.get(), std::move(activeTail), &inFlight);
    HeldQueueHubTestAccess::Discard(hub);
    const bool keptDrain = HeldQueueHubTestAccess::RetainsOnlyDrain(hub, active.get(), inFlight) &&
        inFlightRelease.destroyed.load(std::memory_order_acquire) == 0u &&
        idleRelease.destroyed.load(std::memory_order_acquire) == 1u && !idleRelease.retainedOnRelease &&
        idleRelease.queueRefsOnRelease == 1u &&
        activeTailRelease.destroyed.load(std::memory_order_acquire) == 1u && activeTailRelease.retainedOnRelease &&
        activeTailRelease.queueRefsOnRelease == 2u;
    HeldQueueHubTestAccess::FinishDrain(hub, active.get());
    inFlight.ReleaseReferences();
    if (!keptDrain || hub.HasAnyHeld() || inFlightRelease.destroyed.load(std::memory_order_acquire) != 1u ||
        inFlightRelease.retainedOnRelease || inFlightRelease.queueRefsOnRelease != 1u) {
        std::puts("FAIL: Device removal dropped the active drain or released queued packets out of order");
        return kTestRcFail;
    }
    std::puts("PASS: Device removal discards queued packets outside the lock and preserves the active drain");
    return kTestRcPass;
}

int RunDeferredUmaCollectionFailure()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    constexpr UINT64 rangeBytes = 65536ull;
    constexpr std::array<UINT32, 2u> expected{0x31A58E02u, 0x9247BC63u};
    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    DirectQueueFixture fx;
    ScopedVirtualMem title;
    std::array<ComPtr<ID3D12Resource>, expected.size()> sources;
    ComPtr<ID3D12Resource> readback;
    if (!fx.Init() || !title.Allocate(rangeBytes * expected.size(), MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH) ||
        !fx.CreateBuffer(sizeof(expected), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback)) {
        return ReturnTestBlocked("Deferred UMA collection fixture unavailable");
    }
    ScopedUmaResourceHygiene hygiene{ {readback.Get()} };
    using ListPtr = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>;
    std::array<ListPtr, expected.size()> lists{{{nullptr, &ScarlettCommandList::Release},
                                                {nullptr, &ScarlettCommandList::Release}}};
    std::array<void*, expected.size()> submitted{};
    std::array<UmaSubmittedListKey, expected.size()> keys{};
    for (size_t i = 0u; i < lists.size(); ++i) {
        if (!fx.CreateBuffer(rangeBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, sources[i])) {
            return ReturnTestBlocked("Deferred UMA source buffer unavailable");
        }
        hygiene.TrackResource(sources[i].Get());
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> native;
        if (FAILED(fx.device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))) ||
            FAILED(fx.device->CreateCommandList(0u, type, allocator.Get(), nullptr, IID_PPV_ARGS(&native)))) {
            return ReturnTestBlocked("Deferred UMA command-list fixture unavailable");
        }
        auto& list = lists[i];
        list.reset(new ScarlettCommandList(std::move(native), allocator.Get(), false, nullptr));
        if (!list->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return kTestRcFail;
        auto* const titleBytes = static_cast<std::byte*>(title.ptr) + i * rangeBytes;
        std::memcpy(titleBytes, &expected[i], sizeof(expected[i]));
        UmaBufferRefreshContext ctx{};
        ctx.device = fx.device.Get();
        ctx.listKey = list.get();
        ctx.listIdentity = list->bindingIdentity;
        ctx.listGeneration = list->recordingGeneration;
        ctx.listRecordingGeneration = list->recordingGeneration;
        ctx.deferSyncToSubmit = true;
        ctx.deferGpuCopyToPrologue = true;
        if (RefreshUmaBufferRange(ctx, sources[i].Get(), reinterpret_cast<UINT64>(titleBytes),
                rangeBytes, 0ull, sizeof(UINT32)).status != UmaBufferRefreshStatus::UpToDate) {
            return kTestRcFail;
        }
        const UINT64 offset = i * sizeof(UINT32);
        RecordListDeferredGpuWriteRange(ctx.device, ctx.listKey, ctx.listIdentity,
            ctx.listRecordingGeneration, readback.Get(), offset, offset + sizeof(UINT32));
        list->desktop->CopyBufferRegion(readback.Get(), offset, sources[i].Get(), 0ull, sizeof(UINT32));
        cmdlist_core_detail::MarkListDirty(list.get(), cmdlist_core_detail::kDirtyNativeSegmentWork);
        if (FAILED(ScarlettCommandList::Close(list.get()))) return kTestRcFail;
        submitted[i] = list.get();
        keys[i] = {list.get(), list->bindingIdentity, list->recordingGeneration};
    }

    auto makeQueue = [&] {
        return std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)>(
            new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, type, fx.queue, {}},
            &ScarlettCommandQueue::Release);
    };
    auto queue = makeQueue();
    auto& tracker = GpuWrittenResourceTracker::Instance();
    SubmissionUmaPlan partial;
    FailUmaSubmissionCollectionAfterBucketsForTest(1);
    const HRESULT partialHr = BuildSubmissionUmaPlan(fx.device.Get(), keys, true, partial);
    FailUmaSubmissionCollectionAfterBucketsForTest(1);
    // This is the synchronous production entry also used by the ordered lane.
    queue_sync_detail::ExecuteCommandListsImmediate(queue.get(), static_cast<UINT>(submitted.size()),
        submitted.data(), 0ull, 0u);
    FailUmaSubmissionCollectionAfterBucketsForTest(-1);
    if (partialHr != E_OUTOFMEMORY || !partial.Empty() || !partial.readbackWaitRanges.empty() ||
        queue->dependencyFailure.load(std::memory_order_acquire) != E_OUTOFMEMORY ||
        queue->submission.LastSignaledValueSnapshot() != 0ull ||
        tracker.IsRangeWritten(readback.Get(), 0ull, sizeof(expected))) {
        std::puts("FAIL: Incomplete UMA collection did not reject the whole batch");
        return kTestRcFail;
    }

    // Reuse both closed recordings on a live queue. Their registry entries
    // must still drive the real GPU upload, copy and write ownership.
    queue.reset();
    queue = makeQueue();
    queue_sync_detail::ExecuteCommandListsImmediate(queue.get(), static_cast<UINT>(submitted.size()),
        submitted.data(), 0ull, 0u);
    if (queue->submission.LastSignaledValueSnapshot() == 0ull ||
        FAILED(queue->dependencyFailure.load(std::memory_order_acquire)) ||
        FAILED(queue->submission.Drain()) ||
        !tracker.IsRangeWritten(readback.Get(), 0ull, sizeof(UINT32)) ||
        !tracker.IsRangeWritten(readback.Get(), sizeof(UINT32), sizeof(UINT32))) {
        std::puts("FAIL: Rejected UMA collection consumed a replayable recording");
        return kTestRcFail;
    }
    void* mapped = nullptr;
    const D3D12_RANGE bytes{0u, sizeof(expected)}, noWrite{};
    if (FAILED(readback->Map(0u, &bytes, &mapped)) || !mapped) return kTestRcFail;
    const bool exact = std::memcmp(mapped, expected.data(), sizeof(expected)) == 0;
    readback->Unmap(0u, &noWrite);
    if (!exact) return kTestRcFail;
    std::puts("PASS: Partial UMA collection enqueues no native work and both closed recordings replay with exact bytes");
    return kTestRcPass;
}
#endif

int RunUrgentReadbackReleasesRecordingLock()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    constexpr UINT64 bytes = 4096u;
    constexpr UINT32 expected = 0x81BA72C3u;
    DirectQueueFixture fx;
    ScopedVirtualMem title;
    ComPtr<ID3D12Resource> upload, destination, readback, proxy;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> native;
    ComPtr<ID3D12Fence> gate;
    if (!fx.Init() || !title.Allocate(bytes) ||
        !fx.CreateBuffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload) ||
        !fx.CreateBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, destination) ||
        !fx.CreateBuffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback) ||
        FAILED(fx.device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))) ||
        FAILED(fx.device->CreateCommandList(0u, type, allocator.Get(), nullptr, IID_PPV_ARGS(&native))) ||
        FAILED(fx.device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)))) {
        return ReturnTestBlocked("Urgent readback fixture unavailable");
    }
    const auto desc = destination->GetDesc();
    if (FAILED(ScarlettResource::Wrap(destination.Get(), reinterpret_cast<UINT64>(title.ptr),
            bytes, true, IID_PPV_ARGS(proxy.GetAddressOf()), nullptr, &desc))) return kTestRcFail;
    void* mapped = nullptr;
    const D3D12_RANGE noRead{};
    if (FAILED(upload->Map(0u, &noRead, &mapped)) || !mapped) return kTestRcFail;
    std::memset(mapped, 0, bytes);
    std::memcpy(mapped, &expected, sizeof(expected));
    upload->Unmap(0u, nullptr);

    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(native), allocator.Get(), false, nullptr),
        &ScarlettCommandList::Release);
    if (!list->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return kTestRcFail;
    list->desktop->CopyBufferRegion(destination.Get(), 0ull, upload.Get(), 0ull, bytes);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {destination.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->desktop->ResourceBarrier(1u, &barrier);
    list->desktop->CopyBufferRegion(readback.Get(), 0ull, destination.Get(), 0ull, bytes);
    list->transferResources.push_back(upload);
    auto* side = cmdlist_core_detail::GetOrCreateSideState(list.get());
    if (!side) return kTestRcFail;
    PlacedBufferReadback rb{};
    rb.source = destination;
    rb.destination = destination;
    rb.readback = readback;
    rb.titleBuffer = proxy;
    rb.titleBacking = title.ptr;
    rb.rowBytes = rb.titlePitch = static_cast<UINT>(bytes);
    rb.hostFootprint = {0ull, {DXGI_FORMAT_UNKNOWN, static_cast<UINT>(bytes), 1u, 1u, static_cast<UINT>(bytes)}};
    rb.urgentSyncPublish = true;
    if (!rb.CaptureMappingGeneration()) return kTestRcFail;
    side->placedBufferReadbacks.push_back(std::move(rb));
    cmdlist_core_detail::MarkListDirty(list.get(), cmdlist_core_detail::kDirtyNativeSegmentWork);
    if (FAILED(ScarlettCommandList::Close(list.get()))) return kTestRcFail;

    std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, type, fx.queue, {}},
        &ScarlettCommandQueue::Release);
    if (FAILED(fx.queue->Wait(gate.Get(), 1ull))) return kTestRcFail;
    std::atomic<bool> returned{false};
    void* submitted[]{list.get()};
    std::thread submitter([&] {
        queue_sync_detail::ExecuteCommandListsImmediate(queue.get(), 1u, submitted, 0ull, 0u);
        returned.store(true, std::memory_order_release);
    });
    // A real GPU queue gate keeps the publication pending. The title wait
    // must remain in flight, but the recording lock and retirement identity
    // must already be available to another thread.
    bool unlockedWhilePending = false;
    const ULONGLONG deadline = GetTickCount64() + 2000ull;
    while (!returned.load(std::memory_order_acquire) && GetTickCount64() < deadline) {
        if (queue->submission.LastSignaledValueSnapshot() > 0ull) {
            std::unique_lock lock(list->translatedSubmitMutex, std::try_to_lock);
            if (lock.owns_lock() && list->translatedSubmitValue > 0ull &&
                list->translatedReadbackFence && list->translatedReadbackValue > 0ull &&
                list->translatedReadbackFence->GetCompletedValue() < list->translatedReadbackValue &&
                !returned.load(std::memory_order_acquire)) {
                unlockedWhilePending = true;
                break;
            }
        }
        Sleep(1u);
    }
    const HRESULT gateHr = gate->Signal(1ull);
    submitter.join();
    const HRESULT drainHr = queue->submission.Drain();
    UINT32 actual = 0u;
    std::memcpy(&actual, title.ptr, sizeof(actual));
    if (!unlockedWhilePending || FAILED(gateHr) || FAILED(drainHr) ||
        FAILED(queue->dependencyFailure.load(std::memory_order_acquire)) || actual != expected) {
        std::printf("FAIL: urgent publication lock/retirement/bytes (unlocked=%u, value=%08x)\n",
            unlockedWhilePending ? 1u : 0u, actual);
        return kTestRcFail;
    }
    std::puts("PASS: urgent CPU publication releases the recording lock before waiting and preserves retirement and exact GPU bytes");
    return kTestRcPass;
}

int RunDeferredUmaPrefixWaitReplay()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    constexpr auto type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    constexpr UINT64 titleBytes = 65536ull;
    constexpr UINT64 wordBytes = sizeof(UINT32);
    constexpr std::array prefixValues{0x71389CD4u, 0x1F373276u};
    constexpr std::array suffixValues{0x8BEFE497u, 0x23D4116Bu};
    alignas(4) volatile LONG condition = 0;
    DirectQueueFixture fx;
    ScopedVirtualMem title;
    ComPtr<ID3D12Resource> source, readback;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> native;
    if (!fx.Init() || !title.Allocate(titleBytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH) ||
        !fx.CreateBuffer(titleBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, source) ||
        !fx.CreateBuffer(2u * wordBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback) ||
        FAILED(fx.device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))) ||
        FAILED(fx.device->CreateCommandList(0u, type, allocator.Get(), nullptr, IID_PPV_ARGS(&native)))) {
        return ReturnTestBlocked("Deferred UMA prefix fixture unavailable");
    }
    ScopedUmaResourceHygiene hygiene{{source.Get(), readback.Get()}};
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(native), allocator.Get(), true, nullptr), &ScarlettCommandList::Release);
    std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, type, fx.queue, {}},
        &ScarlettCommandQueue::Release);
    const auto* const vtable = GetScarlettCommandListVTable(true, true, false);
    if (!list->stream.Initialize(vtable, 64u)) return kTestRcFail;
    std::memcpy(title.ptr, prefixValues.data(), sizeof(UINT32));

    UmaBufferRefreshContext ctx{};
    ctx.device = fx.device.Get();
    ctx.listKey = list.get();
    ctx.listIdentity = list->bindingIdentity;
    ctx.listGeneration = list->recordingGeneration;
    ctx.listRecordingGeneration = list->recordingGeneration;
    ctx.deferSyncToSubmit = true;
    ctx.deferGpuCopyToPrologue = true;
    // Record the same source range under the same logical key before and
    // after the split. Each segment must acquire its own submission record.
    const auto recordCopy = [&](UINT64 outputOffset) {
        const auto refreshed = RefreshUmaBufferRange(ctx, source.Get(),
            reinterpret_cast<UINT64>(title.ptr), titleBytes, 0ull, wordBytes);
        if (refreshed.status != UmaBufferRefreshStatus::UpToDate) return false;
        RecordListDeferredGpuWriteRange(ctx.device, ctx.listKey, ctx.listIdentity,
            ctx.listRecordingGeneration, readback.Get(), outputOffset, outputOffset + wordBytes);
        list->desktop->CopyBufferRegion(readback.Get(), outputOffset, source.Get(), 0ull, wordBytes);
        cmdlist_core_detail::MarkListDirty(list.get(), cmdlist_core_detail::kDirtyNativeSegmentWork);
        return true;
    };

    using Wait32 = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, UINT_PTR, UINT, UINT32, UINT32, UINT);
    const auto wait = std::bit_cast<Wait32>(vtable[0x248u / sizeof(FARPROC)]);
    if (!recordCopy(0ull)) return kTestRcFail;
    wait(list.get(), reinterpret_cast<UINT_PTR>(&condition), D3D12_COMPARISON_FUNC_EQUAL,
        1u, UINT32_MAX, 0u);
    if (FAILED(list->recordingStatus) || list->recordingPrefixes.size() != 1u ||
        list->recordingGeneration != ctx.listRecordingGeneration || !recordCopy(wordBytes) ||
        FAILED(ScarlettCommandList::Close(list.get()))) return kTestRcFail;

    auto& tracker = GpuWrittenResourceTracker::Instance();
    auto& held = queue_sync_detail::HeldQueueHub::Instance();
    const auto readWord = [&](size_t offset, UINT32& word) {
        const D3D12_RANGE range{offset, offset + sizeof(word)}, noWrites{};
        void* bytes = nullptr;
        if (FAILED(readback->Map(0u, &range, &bytes)) || !bytes) return false;
        std::memcpy(&word, static_cast<const std::byte*>(bytes) + offset, sizeof(word));
        readback->Unmap(0u, &noWrites);
        return true;
    };
    void* const submitted[]{list.get()};
    for (size_t i = 0u; i < prefixValues.size(); ++i) {
        tracker.ForgetResource(readback.Get());
        InterlockedExchange(&condition, 0);
        std::memcpy(title.ptr, &prefixValues[i], sizeof(UINT32));
        const UINT64 before = queue->submission.LastSignaledValueSnapshot();
        ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, submitted, 0ull, 0u);
        // Flush the optional ordered worker so it has submitted the prefix
        // and parked the suffix. A global drain also waits on the held suffix
        // and would time out before this thread can open its gate.
        auto* const lane = queue_sync_detail::OrderedAsyncSubmitLane::Instance();
        const HRESULT submitHr = lane ? lane->FlushQueue(queue.get(), /*eraseAfter=*/false) : S_OK;
        const UINT64 prefixFence = queue->submission.LastSignaledValueSnapshot();
        UINT32 prefixWord = 0u;
        const bool suffixHeld = held.HasRetainedWorkFor(queue.get());
        const bool prefixReady = SUCCEEDED(submitHr) && prefixFence > before && suffixHeld &&
            SUCCEEDED(queue->submission.WaitForCompletion(prefixFence)) && readWord(0u, prefixWord) &&
            prefixWord == prefixValues[i] && tracker.IsRangeWritten(readback.Get(), 0ull, wordBytes) &&
            !tracker.IsRangeWritten(readback.Get(), wordBytes, wordBytes);

        // Open the held suffix on both success and failure so command-list
        // and queue release cannot leave a retained packet referencing the fixture.
        std::memcpy(title.ptr, &suffixValues[i], sizeof(UINT32));
        InterlockedExchange(&condition, 1);
        held.ReleaseReadyQueues(false);
        const HRESULT drained = held.WaitForRetained(queue.get());
        const UINT64 suffixFence = queue->submission.LastSignaledValueSnapshot();
        UINT32 suffixWord = 0u;
        if (!prefixReady || FAILED(drained) || suffixFence <= prefixFence ||
            FAILED(queue->submission.WaitForCompletion(suffixFence)) ||
            !readWord(sizeof(UINT32), suffixWord) || suffixWord != suffixValues[i] ||
            !tracker.IsRangeWritten(readback.Get(), wordBytes, wordBytes)) {
            std::printf("FAIL: UMA wait split round %zu prefix=%08X fence=%llu held=%u suffix=%08X fence=%llu "
                        "submit=0x%08lX drain=0x%08lX\n", i, prefixWord, prefixFence,
                static_cast<unsigned>(suffixHeld), suffixWord, suffixFence,
                static_cast<unsigned long>(submitHr), static_cast<unsigned long>(drained));
            return kTestRcFail;
        }
    }
    std::puts("PASS: Sealed prefixes and held suffixes publish their own UMA bytes and writer ranges on replay");
    return kTestRcPass;
}

// Historical ID: Phase B + Step 2D entry cleanup (P0-R1 unified UMA plan, P0-R2 GPU write journal, P0-R3 binding cache, P0-R5 two-sided alias fast-skip).
int RunSubmissionPlanAndAliasFastSkip()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::cmdlist_core_detail;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;

    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    if (!d3d12Dll) {
        std::puts("BLOCKED: PhaseB test could not load d3d12.dll");
        return 2;
    }
    const auto fnCreateDevice = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice"));
    if (!fnCreateDevice) {
        return 2;
    }
    ComPtr<ID3D12Device> device;
    if (FAILED(fnCreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
        std::puts("BLOCKED: PhaseB test could not create D3D12 device");
        return 2;
    }

    auto makeBuf = [&](UINT64 bytes, D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& out) -> bool {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(out.GetAddressOf()))) && out != nullptr;
    };

    constexpr SIZE_T kTitleBytes = 65536u;
    void* titleMem = VirtualAlloc(
        nullptr, kTitleBytes * 2u, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    struct MemGuard {
        void* p = nullptr;
        ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); }
    } memGuard{titleMem};
    if (!titleMem) {
        return 2;
    }
    std::memset(titleMem, 0x3Cu, kTitleBytes * 2u);
    const UINT64 titleVaA = reinterpret_cast<UINT64>(titleMem);
    const UINT64 titleVaB = titleVaA + kTitleBytes;

    ComPtr<ID3D12Resource> bufA, uavBuf, aliasPoolBuf, peerBufA, peerBufB;
    if (!makeBuf(kTitleBytes, D3D12_RESOURCE_FLAG_NONE, bufA) ||
        !makeBuf(kTitleBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, uavBuf) ||
        !makeBuf(kTitleBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, aliasPoolBuf) ||
        !makeBuf(kTitleBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, peerBufA) ||
        !makeBuf(kTitleBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, peerBufB)) {
        return 2;
    }

    int listKeyStorageA = 1;
    int listKeyStorageB = 2;
    int listKeyStorageC = 3;
    const void* const listKeyA = &listKeyStorageA;
    const void* const listKeyB = &listKeyStorageB;
    const void* const listKeyC = &listKeyStorageC;
    auto& gpuTracker = GpuWrittenResourceTracker::Instance();
    struct CleanupGuard {
        ID3D12Device* dev = nullptr;
        const void* lA = nullptr;
        const void* lB = nullptr;
        const void* lC = nullptr;
        ID3D12Resource* r0 = nullptr;
        ID3D12Resource* r1 = nullptr;
        ID3D12Resource* r2 = nullptr;
        ID3D12Resource* r3 = nullptr;
        ID3D12Resource* r4 = nullptr;
        ~CleanupGuard()
        {
            ForgetUmaListRefs(lA);
            ForgetUmaListRefs(lB);
            ForgetUmaListRefs(lC);
            ForgetUmaRefreshedBuffer(r0);
            ForgetUmaRefreshedBuffer(r1);
            ForgetUmaRefreshedBuffer(r2);
            ForgetUmaRefreshedBuffer(r3);
            ForgetUmaRefreshedBuffer(r4);
            ForgetUmaBufferPrologueDevice(dev);
            auto& tr = GpuWrittenResourceTracker::Instance();
            if (r0) tr.ForgetResource(r0);
            if (r1) tr.ForgetResource(r1);
            if (r2) tr.ForgetResource(r2);
            if (r3) tr.ForgetResource(r3);
            if (r4) tr.ForgetResource(r4);
        }
    } cleanup{device.Get(), listKeyA, listKeyB, listKeyC,
              bufA.Get(), uavBuf.Get(), aliasPoolBuf.Get(), peerBufA.Get(), peerBufB.Get()};
    for (const void* l : {listKeyA, listKeyB, listKeyC}) {
        ForgetUmaListRefs(l);
    }
    for (ID3D12Resource* r : {bufA.Get(), uavBuf.Get(), aliasPoolBuf.Get(), peerBufA.Get(), peerBufB.Get()}) {
        ForgetUmaRefreshedBuffer(r);
        gpuTracker.ForgetResource(r);
    }

    // 1. P0-R1 + P0-R3: Deferred recording across two lists -> CmdListBindingCache,
    //    range expansion, unified BuildSubmissionUmaPlan coalesce + readbackWaitRanges + Execute.
    UmaBufferRefreshContext ctxA{};
    ctxA.device = device.Get();
    ctxA.listKey = listKeyA;
    ctxA.listIdentity = 9001ull;
    ctxA.listGeneration = 1ull;
    ctxA.listRecordingGeneration = 1ull;
    ctxA.deferSyncToSubmit = true;
    ctxA.deferGpuCopyToPrologue = true;

    const auto r1 = RefreshUmaBufferRange(ctxA, bufA.Get(), titleVaA, kTitleBytes, 0ull, 4096ull);
    const auto r2 = RefreshUmaBufferRange(ctxA, bufA.Get(), titleVaA, kTitleBytes, 0ull, 4096ull);
    const auto r3 = RefreshUmaBufferRange(ctxA, bufA.Get(), titleVaA, kTitleBytes, 0ull, 8192ull);
    if (r1.status != UmaBufferRefreshStatus::UpToDate ||
        r2.status != UmaBufferRefreshStatus::UpToDate ||
        r3.status != UmaBufferRefreshStatus::UpToDate) {
        std::puts("FAIL: PhaseB P0-R3 CmdListBindingCache deferred refresh failed");
        return 1;
    }

    UmaBufferRefreshContext ctxB = ctxA;
    ctxB.listKey = listKeyB;
    ctxB.listIdentity = 9002ull;
    const auto r4 = RefreshUmaBufferRange(ctxB, bufA.Get(), titleVaA, kTitleBytes, 4096ull, 8192ull);
    if (r4.status != UmaBufferRefreshStatus::UpToDate) {
        std::puts("FAIL: PhaseB listB deferred refresh failed");
        return 1;
    }

    // Both recordings share an immutable range that overlaps the ordinary
    // references and extends the submitted interval.
    constexpr UINT64 kSharedEnd = 16384ull;
    const uma_refresh_detail::ThreadLocalScratch::CoalescedBufferSpan sharedSpan{
        bufA.Get(), titleVaA, kTitleBytes, 8192ull, kSharedEnd, 0ull, 0ull, false};
    uma_refresh_detail::DeferredBufferRef sharedRef{};
    const auto captured = uma_refresh_detail::CaptureBindlessDeferredBufferRef(ctxA, sharedSpan, sharedRef);
    if (captured.status != UmaBufferRefreshStatus::UpToDate || sharedRef.nativeBuffer != bufA.Get()) {
        std::puts("FAIL: PhaseB shared bindless range capture failed");
        return 1;
    }
    auto sharedPlan = std::make_shared<uma_refresh_detail::BindlessDeferredAccessPlan>();
    sharedPlan->refs.push_back(std::move(sharedRef));
    std::weak_ptr<void> bucketA, bucketB;
    if (!uma_refresh_detail::RecordBindlessDeferredAccess(ctxA, bucketA, sharedPlan) ||
        !uma_refresh_detail::RecordBindlessDeferredAccess(ctxB, bucketB, sharedPlan)) {
        std::puts("FAIL: PhaseB shared bindless range registration failed");
        return 1;
    }

    // 2. P0-R2: RecordListDeferredLeaseUavWrites + RecordListDeferredGpuWriteRange merge & publish.
    constexpr UINT kBridgeSlots = 256u;
    constexpr UINT kBridgeStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
    void* rawMirror = VirtualAlloc(
        nullptr, SIZE_T{kBridgeSlots} * kBridgeStride, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    struct MirrorGuardB { void* p = nullptr; ~MirrorGuardB() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } mgB{rawMirror};
    if (!rawMirror) {
        return 2;
    }
    auto* const tokens = static_cast<Bridge::CpuMirrorToken*>(rawMirror);
    const SIZE_T visBase = reinterpret_cast<SIZE_T>(tokens);
    auto bridgePtr = std::make_unique<Bridge>(device.Get());
    Bridge& bridge = *bridgePtr;
    bridge.SetCpuCopyMirrorEnabled(true);
    Bridge::HeapOptions hOpts{};
    hOpts.xboxCpu = {visBase, kBridgeStride};
    hOpts.xboxGpu = {visBase, kBridgeStride};
    hOpts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC hd{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kBridgeSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> visHeap;
    if (FAILED(bridge.CreateHeap(hd, hOpts, visHeap)) || !visHeap) {
        std::puts("FAIL: PhaseB P0-R2 CreateHeap failed");
        return 1;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.FirstElement = 0ull;
    uavDesc.Buffer.NumElements = static_cast<UINT>(kTitleBytes / 4ull);
    uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    Bridge::CpuMirrorToken looseTok{};
    if (FAILED(bridge.CreateUnorderedAccessView(
            uavBuf.Get(), nullptr, &uavDesc, {reinterpret_cast<SIZE_T>(&looseTok)}))) {
        std::puts("FAIL: PhaseB P0-R2 CreateUnorderedAccessView failed");
        return 1;
    }
    tokens[128u] = looseTok;
    gpuTracker.ForgetResource(uavBuf.Get());
    D3D12_GPU_DESCRIPTOR_HANDLE dynGpu{};
    ComPtr<Bridge::DynamicTableLease> dynLease;
    if (FAILED(bridge.ResolveGpuTableForTranslated(
            visBase + SIZE_T{128u} * kBridgeStride, 1u, dynGpu, nullptr, nullptr, nullptr, &dynLease)) ||
        !dynLease || !dynLease->HasPublishedUavBindings()) {
        std::puts("FAIL: PhaseB P0-R2 ResolveGpuTableForTranslated failed");
        return 1;
    }
    RecordListDeferredLeaseUavWrites(device.Get(), listKeyA, 9001ull, 1ull, dynLease.Get());
    RecordListDeferredGpuWriteRange(device.Get(), listKeyB, 9002ull, 1ull, uavBuf.Get(), 0ull, 4096ull);
    if (gpuTracker.IsRangeWritten(uavBuf.Get(), 0ull, kTitleBytes)) {
        std::puts("FAIL: PhaseB P0-R2 UAV write prematurely marked before submission");
        return 1;
    }

    const UmaSubmittedListKey submitted[2] = {
        {listKeyA, 9001ull, 1ull},
        {listKeyB, 9002ull, 1ull},
    };
    SubmissionUmaPlan plan{};
    if (FAILED(BuildSubmissionUmaPlan(device.Get(), submitted, /*buildReadbackWaitRanges=*/true, plan)) ||
        plan.entries.size() != 1u ||
        plan.entries[0].nativeBuffer != bufA.Get() ||
        plan.entries[0].begin != 0ull ||
        plan.entries[0].end != kSharedEnd ||
        plan.readbackWaitRanges.empty() ||
        plan.gpuWrites.size() != 1u ||
        plan.gpuWrites[0].resource != uavBuf.Get() ||
        plan.gpuWrites[0].begin != 0ull ||
        plan.gpuWrites[0].end < kTitleBytes) {
        std::printf("FAIL: PhaseB P0-R1/R2 unified plan mismatch (entries=%zu span=%llu..%llu rb=%zu gpuW=%zu)\n",
            plan.entries.size(),
            plan.entries.empty() ? 0ull : static_cast<unsigned long long>(plan.entries[0].begin),
            plan.entries.empty() ? 0ull : static_cast<unsigned long long>(plan.entries[0].end),
            plan.readbackWaitRanges.size(),
            plan.gpuWrites.size());
        return 1;
    }
    ExecuteSubmissionUmaPlan(device.Get(), plan, /*waitedForReadbacks=*/true);
    UmaBufferPrologueUpload prologue{};
    {
        auto subLock = LockUmaBufferPrologueSubmission();
        const HRESULT pHr = PrepareUmaBufferPrologueUpload(
            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, prologue);
        if (FAILED(pHr) || prologue.copyCount == 0u) {
            std::printf("FAIL: PhaseB P0-R1 ExecuteSubmissionUmaPlan prologue failed (hr=0x%08lX copies=%u)\n",
                static_cast<unsigned long>(pHr), prologue.copyCount);
            FinishUmaBufferPrologueUpload(prologue, false);
            return 1;
        }
        FinishUmaBufferPrologueUpload(prologue, true);
    }
    PublishSubmissionGpuWrites(plan);
    if (!gpuTracker.IsRangeWritten(uavBuf.Get(), 0ull, kTitleBytes)) {
        std::puts("FAIL: PhaseB P0-R2 PublishSubmissionGpuWrites did not mark uavBuf");
        return 1;
    }
    plan.Clear();
    dynLease.Reset();

    // 3. P0-R3 ForgetUmaRefreshedBuffer invalidation & AliasPoolGpuOwned O(1) skip.
    ForgetUmaRefreshedBuffer(bufA.Get());
    const auto rAfterForget = RefreshUmaBufferRange(ctxA, bufA.Get(), titleVaA, kTitleBytes, 0ull, 4096ull);
    SubmissionUmaPlan forgetPlan{};
    BuildSubmissionUmaPlan(device.Get(), std::span(&submitted[0], 1u), false, forgetPlan);
    if (rAfterForget.status != UmaBufferRefreshStatus::UpToDate || forgetPlan.entries.size() != 1u) {
        std::printf("FAIL: PhaseB P0-R3 ForgetUmaRefreshedBuffer invalidation failed (entries=%zu)\n",
            forgetPlan.entries.size());
        return 1;
    }
    forgetPlan.Clear();

    const uint64_t sharedPoolStorageId = ScarlettResource::AllocatePhysicalStorageId();
    const AliasBackingTopologyInfo aliasPoolTopo{
        AliasBackingTopology::AliasPoolGpuOwned,
        sharedPoolStorageId,
        1ull,
        0ull};
    if (!ScarlettResource::SetNativeAliasBackingTopology(aliasPoolBuf.Get(), aliasPoolTopo) ||
        !IsUmaBufferKnownSkipForBindless(aliasPoolBuf.Get())) {
        std::puts("FAIL: PhaseB AliasPoolGpuOwned topology tagging / bindless skip failed");
        return 1;
    }
    UmaBufferRefreshContext ctxC = ctxA;
    ctxC.listKey = listKeyC;
    ctxC.listIdentity = 9003ull;
    const auto rAliasSkip = RefreshUmaBufferRange(ctxC, aliasPoolBuf.Get(), titleVaB, kTitleBytes, 0ull, 4096ull);
    const UmaSubmittedListKey subC{listKeyC, 9003ull, 1ull};
    SubmissionUmaPlan aliasSkipPlan{};
    BuildSubmissionUmaPlan(device.Get(), std::span(&subC, 1u), false, aliasSkipPlan);
    if (rAliasSkip.status != UmaBufferRefreshStatus::UpToDate || !aliasSkipPlan.entries.empty()) {
        std::printf("FAIL: PhaseB AliasPoolGpuOwned UMA skip failed (entries=%zu)\n",
            aliasSkipPlan.entries.size());
        return 1;
    }

    // 4. P0-R5 Same-Pool AliasPool Skip + Distinct-Pool/Fallback Two-Way Copies + shadow-overlap.
    ComPtr<ID3D12Resource> aliasPoolSameBuf, aliasPoolShiftedBuf, aliasPoolDiffOffBuf, aliasPoolOtherHeapBuf;
    if (!makeBuf(kTitleBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, aliasPoolSameBuf) ||
        !makeBuf(kTitleBytes - 4096ull, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, aliasPoolShiftedBuf) ||
        !makeBuf(kTitleBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, aliasPoolDiffOffBuf) ||
        !makeBuf(kTitleBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, aliasPoolOtherHeapBuf)) {
        return ReturnTestBlocked("PhaseB P0-R5 extra alias pool buffers failed");
    }
    const uint64_t otherPoolStorageId = ScarlettResource::AllocatePhysicalStorageId();
    const AliasBackingTopologyInfo aliasPoolSameTopo{
        AliasBackingTopology::AliasPoolGpuOwned, sharedPoolStorageId, 1ull, 0ull};
    const AliasBackingTopologyInfo aliasPoolShiftedTopo{
        AliasBackingTopology::AliasPoolGpuOwned, sharedPoolStorageId, 1ull, 4096ull};
    const AliasBackingTopologyInfo aliasPoolDiffOffTopo{
        AliasBackingTopology::AliasPoolGpuOwned, sharedPoolStorageId, 1ull, 65536ull};
    const AliasBackingTopologyInfo aliasPoolOtherHeapTopo{
        AliasBackingTopology::AliasPoolGpuOwned, otherPoolStorageId, 1ull, 0ull};
    if (!ScarlettResource::SetNativeAliasBackingTopology(aliasPoolSameBuf.Get(), aliasPoolSameTopo) ||
        !ScarlettResource::SetNativeAliasBackingTopology(aliasPoolShiftedBuf.Get(), aliasPoolShiftedTopo) ||
        !ScarlettResource::SetNativeAliasBackingTopology(aliasPoolDiffOffBuf.Get(), aliasPoolDiffOffTopo) ||
        !ScarlettResource::SetNativeAliasBackingTopology(aliasPoolOtherHeapBuf.Get(), aliasPoolOtherHeapTopo)) {
        std::puts("FAIL: PhaseB P0-R5 extra AliasPoolGpuOwned topology tagging failed");
        return 1;
    }
    ComPtr<ID3D12CommandAllocator> cmdAlloc;
    ComPtr<ID3D12GraphicsCommandList> nativeCl;
    if (FAILED(device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(cmdAlloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(
            0u, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAlloc.Get(), nullptr,
            IID_PPV_ARGS(nativeCl.GetAddressOf())))) {
        return ReturnTestBlocked("PhaseB P0-R5 command list setup failed");
    }
    auto reg = ScarlettResourceAddressRegistry::Create();
    const D3D12_RESOURCE_DESC regDesc = aliasPoolBuf->GetDesc();
    const D3D12_RESOURCE_DESC shiftedDesc = aliasPoolShiftedBuf->GetDesc();
    auto regPool = reg->Register(titleVaB, kTitleBytes, aliasPoolBuf.Get(), &regDesc);
    ComPtr<ID3D12GraphicsCommandList> nativeClCopy = nativeCl;
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> compatCl(
        new ScarlettCommandList(std::move(nativeClCopy), cmdAlloc.Get(), false, nullptr),
        &ScarlettCommandList::Release);
    compatCl->resourceRegistry = reg;

    std::vector<ComputeBufferAliasCopy> copies;
    ComputeBufferAliasFailure aliasFail{};
    const ComputeBufferAliasWriter poolWriter{aliasPoolBuf.Get(), 0ull, 8192ull, nullptr};

    // 4a-1: Same (physicalStorageId, aliasHeapOffset=0) AliasPoolGpuOwned pair -> 0 copies (both cold & cached).
    {
        auto regSame = reg->Register(titleVaB, kTitleBytes, aliasPoolSameBuf.Get(), &regDesc);
        if (FAILED(PrepareComputeUavCrossAliasCopies(
                compatCl.get(), std::span(&poolWriter, 1u), copies, &aliasFail)) ||
            !copies.empty() ||
            FAILED(PrepareComputeUavCrossAliasCopies(
                compatCl.get(), std::span(&poolWriter, 1u), copies, &aliasFail)) ||
            !copies.empty()) {
            std::printf("FAIL: PhaseB P0-R5 4a-1 same (storageId, offset=0) produced unexpected copies=%zu\n",
                copies.size());
            return 1;
        }
    }
    // 4a-2: Shifted sub-offset (storageId, aliasHeapOffset=4096) at titleVaB+4096 -> 0 copies.
    {
        auto regShifted = reg->Register(
            titleVaB + 4096ull, kTitleBytes - 4096ull, aliasPoolShiftedBuf.Get(), &shiftedDesc);
        if (FAILED(PrepareComputeUavCrossAliasCopies(
                compatCl.get(), std::span(&poolWriter, 1u), copies, &aliasFail)) ||
            !copies.empty()) {
            std::printf("FAIL: PhaseB P0-R5 4a-2 shifted (storageId, offset=4096) produced unexpected copies=%zu\n",
                copies.size());
            return 1;
        }
    }
    // 4a-3: AliasPoolGpuOwned <-> SinglePhysicalBacking fallback MUST emit real copies in BOTH directions
    //       (also verifies bufMutEpoch invalidates the kNoAlias/crossAliasSkipCache entries from 4a-1/4a-2).
    {
        auto regPeerA = reg->Register(titleVaB, kTitleBytes, peerBufA.Get(), &regDesc);
        if (FAILED(PrepareComputeUavCrossAliasCopies(
                compatCl.get(), std::span(&poolWriter, 1u), copies, &aliasFail)) ||
            copies.size() != 1u || copies[0].destination.Get() != peerBufA.Get()) {
            std::printf("FAIL: PhaseB P0-R5 4a-3 AliasPool->Fallback copy missing (copies=%zu)\n", copies.size());
            return 1;
        }
        const ComputeBufferAliasWriter fallbackWriter{peerBufA.Get(), 0ull, 4096ull, nullptr};
        if (FAILED(PrepareComputeUavCrossAliasCopies(
                compatCl.get(), std::span(&fallbackWriter, 1u), copies, &aliasFail)) ||
            copies.size() != 1u || copies[0].destination.Get() != aliasPoolBuf.Get()) {
            std::printf("FAIL: PhaseB P0-R5 4a-3 Fallback->AliasPool copy missing (copies=%zu)\n", copies.size());
            return 1;
        }
    }
    // 4a-4a: Two both-AliasPoolGpuOwned buffers in the SAME pool (same physicalStorageId) at
    //        different bin-packed aliasHeapOffsets (0 vs 65536) are temporally-disjoint transient
    //        render-graph buffers managed by ALIASING barriers -> MUST emit 0 cross-alias copies.
    {
        auto regDiffOff = reg->Register(titleVaB, kTitleBytes, aliasPoolDiffOffBuf.Get(), &regDesc);
        if (FAILED(PrepareComputeUavCrossAliasCopies(
                compatCl.get(), std::span(&poolWriter, 1u), copies, &aliasFail)) ||
            !copies.empty()) {
            std::printf("FAIL: PhaseB P0-R5 4a-4a same-pool distinct-offset produced unexpected copies=%zu\n",
                copies.size());
            return 1;
        }
    }
    // 4a-4b: Two AliasPoolGpuOwned buffers in DIFFERENT pools (distinct physicalStorageId) ->
    //        MUST emit real cross-alias copies in BOTH directions.
    {
        auto regOtherHeap = reg->Register(titleVaB, kTitleBytes, aliasPoolOtherHeapBuf.Get(), &regDesc);
        if (FAILED(PrepareComputeUavCrossAliasCopies(
                compatCl.get(), std::span(&poolWriter, 1u), copies, &aliasFail)) ||
            copies.size() != 1u || copies[0].destination.Get() != aliasPoolOtherHeapBuf.Get()) {
            std::printf("FAIL: PhaseB P0-R5 4a-4b distinct-pool A->B copy missing (copies=%zu)\n",
                copies.size());
            return 1;
        }
        const ComputeBufferAliasWriter otherWriter{aliasPoolOtherHeapBuf.Get(), 0ull, 4096ull, nullptr};
        if (FAILED(PrepareComputeUavCrossAliasCopies(
                compatCl.get(), std::span(&otherWriter, 1u), copies, &aliasFail)) ||
            copies.size() != 1u || copies[0].destination.Get() != aliasPoolBuf.Get()) {
            std::printf("FAIL: PhaseB P0-R5 4a-4b distinct-pool B->A copy missing (copies=%zu)\n",
                copies.size());
            return 1;
        }
    }
    // 4b: Intra-dispatch shadow-overlap conflict on AliasPoolGpuOwned MUST still reject.
    const ComputeBufferAliasWriter conflictWriters[2] = {
        {aliasPoolBuf.Get(), 0ull, 4096ull, reinterpret_cast<ID3D12Resource*>(0x1000)},
        {aliasPoolBuf.Get(), 2048ull, 6144ull, reinterpret_cast<ID3D12Resource*>(0x2000)},
    };
    if (PrepareComputeUavCrossAliasCopies(
            compatCl.get(), conflictWriters, copies, &aliasFail) != DXGI_ERROR_UNSUPPORTED ||
        !aliasFail.reason || std::strcmp(aliasFail.reason, "shadow-overlap") != 0) {
        std::puts("FAIL: PhaseB P0-R5 shadow-overlap detection was bypassed on AliasPoolGpuOwned");
        return 1;
    }
    // 4c: Real SinglePhysicalBacking multi-replica overlap (peerBufA -> peerBufB) MUST still plan copy.
    {
        auto regPeerA = reg->Register(titleVaB, kTitleBytes, peerBufA.Get(), &regDesc);
        auto regPeerB = reg->Register(titleVaB, kTitleBytes, peerBufB.Get(), &regDesc);
        const ComputeBufferAliasWriter peerWriter{peerBufA.Get(), 0ull, 4096ull, nullptr};
        if (FAILED(PrepareComputeUavCrossAliasCopies(
                compatCl.get(), std::span(&peerWriter, 1u), copies, &aliasFail)) ||
            std::none_of(copies.begin(), copies.end(), [&](const ComputeBufferAliasCopy& c) {
                return c.destination.Get() == peerBufB.Get();
            })) {
            std::printf("FAIL: PhaseB P0-R5 real cross-alias copy was lost (copies=%zu)\n", copies.size());
            return 1;
        }
    }

    // Separate title-resource registries can issue identical token and epoch
    // values for the same native resource but describe different alias sets.
    {
        auto isolated = ScarlettResourceAddressRegistry::Create();
        auto overlapping = ScarlettResourceAddressRegistry::Create();
        if (!isolated || !overlapping) {
            return ReturnTestBlocked("PhaseB P0-R5 registry isolation setup failed");
        }
        auto isolatedSource = isolated->Register(titleVaA, kTitleBytes, peerBufA.Get(), &regDesc);
        auto isolatedPeer = isolated->Register(titleVaB, kTitleBytes, aliasPoolBuf.Get(), &regDesc);
        auto overlappingSource = overlapping->Register(titleVaA, kTitleBytes, peerBufA.Get(), &regDesc);
        auto overlappingPeer = overlapping->Register(titleVaA, kTitleBytes, aliasPoolBuf.Get(), &regDesc);
        if (!isolatedSource.Valid() || !isolatedPeer.Valid() ||
            !overlappingSource.Valid() || !overlappingPeer.Valid() ||
            isolatedSource.Token() != overlappingSource.Token() ||
            isolated->BufferMutationEpoch() != overlapping->BufferMutationEpoch()) {
            std::puts("FAIL: PhaseB P0-R5 registry isolation did not align token and epoch");
            return 1;
        }
        const ComputeBufferAliasWriter writer{peerBufA.Get(), 0ull, kTitleBytes, nullptr};
        compatCl->resourceRegistry = isolated;
        if (FAILED(PrepareComputeUavCrossAliasCopies(compatCl.get(), std::span(&writer, 1u), copies, &aliasFail)) ||
            !copies.empty()) {
            std::puts("FAIL: PhaseB P0-R5 registry isolation unexpectedly found an independent peer");
            return 1;
        }
        ComPtr<ID3D12GraphicsCommandList> anotherNative = nativeCl;
        std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> anotherList(
            new ScarlettCommandList(std::move(anotherNative), cmdAlloc.Get(), false, nullptr),
            &ScarlettCommandList::Release);
        anotherList->resourceRegistry = overlapping;
        const HRESULT aliasHr =
            PrepareComputeUavCrossAliasCopies(anotherList.get(), std::span(&writer, 1u), copies, &aliasFail);
        if (FAILED(aliasHr) || copies.size() != 1u || copies[0].destination.Get() != aliasPoolBuf.Get() ||
            copies[0].srcOffset != 0ull || copies[0].dstOffset != 0ull || copies[0].bytes != kTitleBytes) {
            std::printf("FAIL: PhaseB P0-R5 independent registry suppressed a real alias copy (hr=0x%08lX copies=%zu)\n",
                static_cast<unsigned long>(aliasHr), copies.size());
            return 1;
        }
    }

    std::puts("PASS: PhaseB UMA submission, GPU write journal, binding cache, and exact alias identity across registries verified");
    return 0;
}

// Historical ID: T01 (submission touched-heap filter, undeclared native/prefix fallback, and monotonic-clock cadence policy).
int RunSubmissionTouchedHeapAndCadencePolicy()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using Microsoft::WRL::ComPtr;

    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    if (!d3d12Dll) {
        return ReturnTestBlocked("T01 could not load d3d12.dll");
    }
    const auto fnCreateDevice = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice"));
    if (!fnCreateDevice) {
        return ReturnTestBlocked("T01 missing D3D12CreateDevice export");
    }
    ComPtr<ID3D12Device> device;
    const HRESULT devHr = fnCreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()));
    if (FAILED(devHr) || !device) {
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "T01 D3D12CreateDevice failed hr=0x%08lX", static_cast<unsigned long>(devHr));
        return ReturnTestBlocked(msg);
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> nativeQueue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12CommandAllocator> prefixAllocator;
    ComPtr<ID3D12Fence> fence;
    const HRESULT qHr = device->CreateCommandQueue(&qd, IID_PPV_ARGS(nativeQueue.GetAddressOf()));
    const HRESULT a1Hr = SUCCEEDED(qHr) ? device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())) : qHr;
    const HRESULT a2Hr = SUCCEEDED(a1Hr) ? device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(prefixAllocator.GetAddressOf())) : a1Hr;
    const HRESULT fHr = SUCCEEDED(a2Hr) ? device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())) : a2Hr;
    if (FAILED(fHr)) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
            "T01 core object setup failed q=0x%08lX a1=0x%08lX a2=0x%08lX f=0x%08lX rem=0x%08lX",
            static_cast<unsigned long>(qHr), static_cast<unsigned long>(a1Hr),
            static_cast<unsigned long>(a2Hr), static_cast<unsigned long>(fHr),
            static_cast<unsigned long>(device->GetDeviceRemovedReason()));
        return ReturnTestBlocked(msg);
    }

    ComPtr<ID3D12Resource> bufRes;
    ComPtr<ID3D12Resource> texRes;
    {
        const D3D12_HEAP_PROPERTIES bufHp{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC createBufDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        const HRESULT bufHr = device->CreateCommittedResource(
            &bufHp, D3D12_HEAP_FLAG_NONE, &createBufDesc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(bufRes.GetAddressOf()));
        if (FAILED(bufHr)) {
            char msg[128]{};
            std::snprintf(msg, sizeof(msg), "T01 CreateCommittedResource(bufRes) failed hr=0x%08lX rem=0x%08lX",
                static_cast<unsigned long>(bufHr), static_cast<unsigned long>(device->GetDeviceRemovedReason()));
            return ReturnTestBlocked(msg);
        }
    }
    {
        const D3D12_HEAP_PROPERTIES texHp{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC texDesc{
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 64u, 64u, 1u, 1u,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
        const HRESULT texHr = device->CreateCommittedResource(
            &texHp, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(texRes.GetAddressOf()));
        if (FAILED(texHr)) {
            char msg[128]{};
            std::snprintf(msg, sizeof(msg), "T01 CreateCommittedResource(texRes) failed hr=0x%08lX rem=0x%08lX",
                static_cast<unsigned long>(texHr), static_cast<unsigned long>(device->GetDeviceRemovedReason()));
            return ReturnTestBlocked(msg);
        }
    }

    constexpr UINT kSlots = 256u;
    constexpr UINT kStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
    const UINT nativeInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (nativeInc != kStride) {
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "T01 incompatible CBV_SRV_UAV increment=%u expect=%u", nativeInc, kStride);
        return ReturnTestBlocked(msg);
    }
    void* memA = VirtualAlloc(nullptr, SIZE_T{kSlots} * kStride, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* memB = VirtualAlloc(nullptr, SIZE_T{kSlots} * kStride, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* texMem = VirtualAlloc(nullptr, 4096u * 3u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    struct T01MemGuard {
        void* a = nullptr;
        void* b = nullptr;
        void* t = nullptr;
        ~T01MemGuard()
        {
            if (a) VirtualFree(a, 0u, MEM_RELEASE);
            if (b) VirtualFree(b, 0u, MEM_RELEASE);
            if (t) VirtualFree(t, 0u, MEM_RELEASE);
        }
    } memGuard{memA, memB, texMem};
    if (!memA || !memB || !texMem) {
        return ReturnTestBlocked("T01 VirtualAlloc failed");
    }
    std::memset(texMem, 0x55, 4096u * 3u);

    auto bridgeOwner = std::make_shared<Bridge>(device.Get());
    Bridge& bridge = *bridgeOwner;
    bridge.SetCpuCopyMirrorEnabled(true);
    struct T01Decoder {
        ID3D12Resource* buf = nullptr;
        ID3D12Resource* tex = nullptr;
        UINT64 texVaBase = 0ull;
    } decoder{bufRes.Get(), texRes.Get(), reinterpret_cast<UINT64>(texMem)};
    bridge.SetPendingRawMaterializeCallback(
        [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
           Bridge::PendingRawMaterializeResult& out) noexcept {
            auto& d = *static_cast<T01Decoder*>(context);
            D3D12_RESOURCE_DESC rdesc{};
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            if (req.isUav || req.resLen < sizeof(rdesc) || req.viewLen < sizeof(srv)) return false;
            std::memcpy(&rdesc, req.resBytes, sizeof(rdesc));
            std::memcpy(&srv, req.viewBytes, sizeof(srv));
            if (srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                out.ok = true;
                out.resource = d.buf;
                out.resourceIsNativeUnwrapped = true;
                out.srvDesc = srv;
                return true;
            }
            if (srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
                out.ok = true;
                out.isDeferredUmaTex = true;
                auto& t = out.deferredUmaTex;
                t.titleAddr = d.texVaBase + UINT64{srv.Texture2D.MostDetailedMip} * 4096ull;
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
        }, &decoder);
    bridge.SetDeferredUmaTexMaterializeCallback(
        [](void* context, const Bridge::DeferredUmaTexMirrorDesc& desc, bool allowCreate,
           ComPtr<ID3D12Resource>& outRes, D3D12_SHADER_RESOURCE_VIEW_DESC& outSrv) noexcept -> HRESULT {
            auto& d = *static_cast<T01Decoder*>(context);
            if (!allowCreate) return S_FALSE;
            outRes = d.tex;
            outSrv = {};
            outSrv.Format = desc.viewFmt;
            outSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            outSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            outSrv.Texture2D.MipLevels = 1u;
            return S_OK;
        }, &decoder);
    struct CallbackResetGuard {
        Bridge& b;
        ~CallbackResetGuard()
        {
            b.SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            b.SetPendingRawMaterializeCallback(nullptr, nullptr);
        }
    } cbGuard{bridge};

    auto* const tokensA = static_cast<Bridge::CpuMirrorToken*>(memA);
    auto* const tokensB = static_cast<Bridge::CpuMirrorToken*>(memB);
    const SIZE_T baseA = reinterpret_cast<SIZE_T>(tokensA);
    const SIZE_T baseB = reinterpret_cast<SIZE_T>(tokensB);
    D3D12_DESCRIPTOR_HEAP_DESC hd{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    Bridge::HeapOptions optsA{};
    optsA.xboxCpu = {baseA, kStride};
    optsA.xboxGpu = {baseA, kStride};
    optsA.mirrorXboxCpu = true;
    Bridge::HeapOptions optsB{};
    optsB.xboxCpu = {baseB, kStride};
    optsB.xboxGpu = {baseB, kStride};
    optsB.mirrorXboxCpu = true;
    std::unique_ptr<Bridge::Heap> heapA, heapB;
    if (FAILED(bridge.CreateHeap(hd, optsA, heapA)) || !heapA ||
        FAILED(bridge.CreateHeap(hd, optsB, heapB)) || !heapB) {
        std::puts("FAIL: T01 CreateHeap A/B failed");
        return 1;
    }
    ID3D12DescriptorHeap* const visA = heapA->NativeVisibleHeap();
    ID3D12DescriptorHeap* const visB = heapB->NativeVisibleHeap();
    std::unique_ptr<ScarlettDescriptorHeap, decltype(&ScarlettDescriptorHeap::Release)> titleHeapA(
        new ScarlettDescriptorHeap{GetScarlettDescriptorHeapVTable(), {}, 0u, {}, bridgeOwner, std::move(heapA)},
        &ScarlettDescriptorHeap::Release);
    std::unique_ptr<ScarlettDescriptorHeap, decltype(&ScarlettDescriptorHeap::Release)> titleHeapB(
        new ScarlettDescriptorHeap{GetScarlettDescriptorHeapVTable(), {}, 0u, {}, bridgeOwner, std::move(heapB)},
        &ScarlettDescriptorHeap::Release);

    const std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> titleQueue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, D3D12_COMMAND_LIST_TYPE_DIRECT, nativeQueue, {}},
        &ScarlettCommandQueue::Release);

    static std::atomic<UINT64> s_t01ClockMs{1000ull};
    struct T01ClockGuard {
        queue_state_detail::MirrorSyncClockMsFn prev = nullptr;
        T01ClockGuard() noexcept
        {
            s_t01ClockMs.store(1000ull, std::memory_order_release);
            queue_state_detail::ResetMirrorSyncCadenceState();
            prev = queue_state_detail::SetMirrorSyncClockMsProvider(
                []() noexcept -> UINT64 { return s_t01ClockMs.load(std::memory_order_acquire); });
        }
        ~T01ClockGuard() noexcept
        {
            (void)queue_state_detail::SetMirrorSyncClockMsProvider(prev);
            queue_state_detail::ResetMirrorSyncCadenceState();
        }
    } clockGuard;

    UINT64 nextFenceVal = 1ull;
    const std::unique_ptr<void, decltype(&CloseHandle)> fenceEvt(
        CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    if (!fenceEvt) {
        return ReturnTestBlocked("T01 CreateEventW failed");
    }
    auto submitList = [&](auto&& recordFn, UINT64 frameToken) -> bool {
        const auto failSub = [&](const char* stage, HRESULT hr) -> bool {
            std::printf("T01 submitList failed at %s hr=0x%08lX depFail=0x%08lX devRem=0x%08lX\n",
                stage,
                static_cast<unsigned long>(hr),
                static_cast<unsigned long>(titleQueue->dependencyFailure.load(std::memory_order_acquire)),
                static_cast<unsigned long>(device->GetDeviceRemovedReason()));
            return false;
        };
        if (const HRESULT hr = titleQueue->submission.Drain(); FAILED(hr)) return failSub("preDrain", hr);
        if (const HRESULT hr = allocator->Reset(); FAILED(hr)) return failSub("allocReset", hr);
        ComPtr<ID3D12GraphicsCommandList> nativeCl;
        if (const HRESULT hr = device->CreateCommandList(
                0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                IID_PPV_ARGS(nativeCl.GetAddressOf())); FAILED(hr)) {
            return failSub("createCl", hr);
        }
        std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> titleList(
            new ScarlettCommandList(ComPtr<ID3D12GraphicsCommandList>(nativeCl), allocator.Get(), false, bridgeOwner),
            &ScarlettCommandList::Release);
        if (!titleList->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) {
            return failSub("streamInit", E_FAIL);
        }
        recordFn(*titleList);
        if (const HRESULT hr = ScarlettCommandList::Close(titleList.get()); FAILED(hr)) {
            return failSub("close", hr);
        }
        void* const lists[]{titleList.get()};
        ScarlettCommandQueue::ExecuteCommandListsX(titleQueue.get(), 1u, lists, frameToken, 0u);
        DrainOrderedAsyncSubmitLaneForGlobalSync();
        if (const HRESULT hr = titleQueue->submission.Drain(); FAILED(hr)) return failSub("postDrain", hr);
        const UINT64 target = nextFenceVal++;
        if (const HRESULT hr = nativeQueue->Signal(fence.Get(), target); FAILED(hr)) return failSub("signal", hr);
        const UINT64 doneVal = fence->GetCompletedValue();
        if (doneVal == UINT64_MAX || FAILED(device->GetDeviceRemovedReason())) {
            return failSub("postSignalRemoved", device->GetDeviceRemovedReason());
        }
        if (doneVal < target) {
            if (const HRESULT hr = fence->SetEventOnCompletion(target, fenceEvt.get()); FAILED(hr)) {
                return failSub("setEvent", hr);
            }
            if (WaitForSingleObject(fenceEvt.get(), 5000u) != WAIT_OBJECT_0) {
                return failSub("waitTimeout", HRESULT_FROM_WIN32(WAIT_TIMEOUT));
            }
        }
        if (const HRESULT remHr = device->GetDeviceRemovedReason(); FAILED(remHr)) {
            return failSub("endRemoved", remHr);
        }
        return true;
    };

    const D3D12_RESOURCE_DESC bufDesc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    D3D12_SHADER_RESOURCE_VIEW_DESC bufSrv{};
    bufSrv.Format = DXGI_FORMAT_R32_TYPELESS;
    bufSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    bufSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    bufSrv.Buffer = {0ull, 64u, 0u, D3D12_BUFFER_SRV_FLAG_RAW};

    auto stageBufRaw = [&](Bridge::CpuMirrorToken* dstTokens, UINT slot, UINT firstElem) -> bool {
        D3D12_SHADER_RESOURCE_VIEW_DESC s = bufSrv;
        s.Buffer.FirstElement = firstElem;
        Bridge::CpuMirrorToken tok{};
        if (FAILED(bridge.StagePendingRawWrite(
                reinterpret_cast<SIZE_T>(&tok), false,
                &bufDesc, static_cast<uint8_t>(sizeof(bufDesc)),
                &s, static_cast<uint8_t>(sizeof(s))))) {
            return false;
        }
        std::memcpy(&dstTokens[slot], &tok, sizeof(tok));
        return true;
    };

    constexpr UINT kSlotA0 = 10u;
    constexpr UINT kSlotB0 = 12u;
    constexpr UINT kSlotB1 = 14u;
    if (!stageBufRaw(tokensA, kSlotA0, 0u) || !stageBufRaw(tokensB, kSlotB0, 4u)) {
        std::puts("FAIL: T01 stageBufRaw failed");
        return 1;
    }

    // 1. Zero heaps referenced: neither heapA nor heapB may be synced.
    if (!submitList([](ScarlettCommandList&) {}, 1ull)) {
        std::puts("FAIL: T01 zero-heap submit failed");
        return 1;
    }
    DescriptorBridgeTestAccess::DirectSlotInspection insA{}, insB{};
    if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visA, kSlotA0, insA) ||
        !DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visB, kSlotB0, insB) ||
        insA.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateUninitialized ||
        insB.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateUninitialized) {
        std::printf("FAIL: T01 zero-heap batch unexpectedly synced mirrored heaps (A=%u B=%u)\n",
            static_cast<unsigned>(insA.slotState), static_cast<unsigned>(insB.slotState));
        return 1;
    }

    // 2. Two heaps exist, ONLY heapA referenced via SetDescriptorHeapsX:
    //    heapA MUST sync while unreferenced heapB MUST remain untouched.
    if (!submitList([&](ScarlettCommandList& cl) {
            void* const heaps[]{titleHeapA.get()};
            ScarlettCommandList::SetDescriptorHeapsX(&cl, 1u, heaps);
        }, 1ull)) {
        std::puts("FAIL: T01 single-heap submit failed");
        return 1;
    }
    if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visA, kSlotA0, insA) ||
        !DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visB, kSlotB0, insB) ||
        insA.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative ||
        insB.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateUninitialized) {
        std::printf("FAIL: T01 2-heap touched filter mismatch (A=%u B=%u)\n",
            static_cast<unsigned>(insA.slotState), static_cast<unsigned>(insB.slotState));
        return 1;
    }

    // 3. Undeclared external native / bundle fallback (externalNativeUsedInRecording=true):
    //    syncAllWhenEmpty fallback MUST sync heapB even without SetDescriptorHeapsX(heapB).
    if (!submitList([](ScarlettCommandList& cl) {
            cl.externalNativeUsedInRecording = true;
        }, 2ull)) {
        std::puts("FAIL: T01 externalNative fallback submit failed");
        return 1;
    }
    if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visB, kSlotB0, insB) ||
        insB.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative) {
        std::printf("FAIL: T01 externalNative fallback failed to sync heapB (B=%u)\n",
            static_cast<unsigned>(insB.slotState));
        return 1;
    }

    // 4. Undeclared recordingPrefixes fallback:
    //    stage a new slot in heapB and submit a list with a real closed prefix list
    //    without binding heapB -> syncAllWhenEmpty fallback MUST sync heapB slot kSlotB1.
    if (!stageBufRaw(tokensB, kSlotB1, 8u)) {
        std::puts("FAIL: T01 stageBufRaw kSlotB1 failed");
        return 1;
    }
    const HRESULT prefResetHr = prefixAllocator->Reset();
    if (FAILED(prefResetHr)) {
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "T01 prefixAllocator->Reset failed hr=0x%08lX rem=0x%08lX",
            static_cast<unsigned long>(prefResetHr), static_cast<unsigned long>(device->GetDeviceRemovedReason()));
        return ReturnTestBlocked(msg);
    }
    ComPtr<ID3D12GraphicsCommandList> prefixNativeCl;
    const HRESULT prefClHr = device->CreateCommandList(
        0u, D3D12_COMMAND_LIST_TYPE_DIRECT, prefixAllocator.Get(), nullptr,
        IID_PPV_ARGS(prefixNativeCl.GetAddressOf()));
    if (FAILED(prefClHr)) {
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "T01 CreateCommandList(prefix) failed hr=0x%08lX rem=0x%08lX",
            static_cast<unsigned long>(prefClHr), static_cast<unsigned long>(device->GetDeviceRemovedReason()));
        return ReturnTestBlocked(msg);
    }
    ComPtr<IUnknown> prefixOwner;
    {
        auto* rawPrefix = new ScarlettCommandList(
            ComPtr<ID3D12GraphicsCommandList>(prefixNativeCl), prefixAllocator.Get(), false, bridgeOwner);
        prefixOwner.Attach(reinterpret_cast<IUnknown*>(rawPrefix));
        if (!rawPrefix->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u) ||
            FAILED(ScarlettCommandList::Close(rawPrefix))) {
            std::puts("FAIL: T01 prefix list setup failed");
            return 1;
        }
    }
    if (!submitList([&](ScarlettCommandList& cl) {
            cl.recordingPrefixes.push_back(prefixOwner);
        }, 3ull)) {
        std::puts("FAIL: T01 prefix fallback submit failed");
        return 1;
    }
    if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visB, kSlotB1, insB) ||
        insB.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative) {
        std::printf("FAIL: T01 recordingPrefixes fallback failed to sync heapB (B1=%u)\n",
            static_cast<unsigned>(insB.slotState));
        return 1;
    }

    // 5. Controllable monotonic clock deferred-texture cadence policy (exact production code):
    //    verify initial cadence window upgrades, intra-frame <64 ms submit throttles to
    //    placeholder, and advancing clock >=64 ms upgrades cleanly without IsTestProcess bypass.
    queue_state_detail::ResetMirrorSyncCadenceState();
    s_t01ClockMs.store(2000ull, std::memory_order_release);
    const D3D12_RESOURCE_DESC texDesc{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 64u, 64u, 1u, 1u,
        DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    auto stageTexRaw = [&](UINT slot, UINT mipTag) -> bool {
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Texture2D.MostDetailedMip = mipTag;
        s.Texture2D.MipLevels = 1u;
        Bridge::CpuMirrorToken tok{};
        if (FAILED(bridge.StagePendingRawWrite(
                reinterpret_cast<SIZE_T>(&tok), false,
                &texDesc, static_cast<uint8_t>(sizeof(texDesc)),
                &s, static_cast<uint8_t>(sizeof(s))))) {
            return false;
        }
        std::memcpy(&tokensA[slot], &tok, sizeof(tok));
        return true;
    };
    auto bindHeapA = [&](ScarlettCommandList& cl) {
        void* const heaps[]{titleHeapA.get()};
        ScarlettCommandList::SetDescriptorHeapsX(&cl, 1u, heaps);
    };

    constexpr UINT kSlotTex0 = 20u;
    constexpr UINT kSlotTex1 = 21u;
    constexpr UINT kSlotTex2 = 22u;
    if (!stageTexRaw(kSlotTex0, 0u) || !submitList(bindHeapA, 10ull)) {
        std::puts("FAIL: T01 cadence tex0 submit failed");
        return 1;
    }
    DescriptorBridgeTestAccess::DirectSlotInspection insT0{}, insT1{}, insT2{};
    if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visA, kSlotTex0, insT0) ||
        insT0.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative) {
        std::printf("FAIL: T01 initial cadence window did not upgrade tex0 (state=%u)\n",
            static_cast<unsigned>(insT0.slotState));
        return 1;
    }

    // Same present token (10), +10 ms: tex1 stages as deferred placeholder, then drains on next submit
    // (setting lastDeferredTexSyncMs = 2020).
    s_t01ClockMs.store(2010ull, std::memory_order_release);
    if (!stageTexRaw(kSlotTex1, 1u) || !submitList(bindHeapA, 10ull)) {
        std::puts("FAIL: T01 cadence tex1 stage submit failed");
        return 1;
    }
    if (!DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visA, kSlotTex1, insT1) ||
        insT1.slotState == DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative) {
        std::printf("FAIL: T01 intra-frame submit bypassed cadence throttle on tex1 (state=%u)\n",
            static_cast<unsigned>(insT1.slotState));
        return 1;
    }
    s_t01ClockMs.store(2020ull, std::memory_order_release);
    if (!submitList(bindHeapA, 10ull) ||
        !DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visA, kSlotTex1, insT1) ||
        insT1.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative) {
        std::printf("FAIL: T01 deferred drain did not upgrade tex1 (state=%u)\n",
            static_cast<unsigned>(insT1.slotState));
        return 1;
    }

    // Stage tex2 at +10 ms (2030) and re-submit at +20 ms (2040, < 64 ms since 2020): MUST stay throttled!
    s_t01ClockMs.store(2030ull, std::memory_order_release);
    if (!stageTexRaw(kSlotTex2, 2u) || !submitList(bindHeapA, 10ull)) {
        std::puts("FAIL: T01 cadence tex2 stage submit failed");
        return 1;
    }
    s_t01ClockMs.store(2040ull, std::memory_order_release);
    if (!submitList(bindHeapA, 10ull) ||
        !DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visA, kSlotTex2, insT2) ||
        insT2.slotState == DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative) {
        std::printf("FAIL: T01 <64ms deferred cadence throttle bypassed on tex2 (state=%u)\n",
            static_cast<unsigned>(insT2.slotState));
        return 1;
    }
    // Advance clock >= 128 ms past 2020 (to 2200, exceeding max 64+64ms slowBackoff): MUST now upgrade tex2 cleanly!
    s_t01ClockMs.store(2200ull, std::memory_order_release);
    if (!submitList(bindHeapA, 10ull) ||
        !DescriptorBridgeTestAccess::InspectDirectVisibleSlot(bridge, visA, kSlotTex2, insT2) ||
        insT2.slotState != DescriptorBridgeTestAccess::DirectSlotInspection::kSlotStateNative) {
        std::printf("FAIL: T01 >=64ms deferred cadence advance did not upgrade tex2 (state=%u)\n",
            static_cast<unsigned>(insT2.slotState));
        return 1;
    }

    std::puts("PASS: T01 submission touched-heap filter, undeclared native/prefix fallback, and monotonic-clock cadence policy verified");
    return 0;
}

} // namespace

int RunNativeComputeLeaseRetentionOnAppendFailure()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    using Bridge = pc_compat::ScarlettDescriptorBridge;

    DirectQueueFixture fx;
    if (!fx.Init()) return ReturnTestBlocked("lease-retention fixture device init failed");
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> native;
    HRESULT hr = fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    if (SUCCEEDED(hr)) {
        hr = fx.device->CreateCommandList(
            0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&native));
    }
    if (FAILED(hr)) return ReturnTestBlocked("lease-retention fixture list create failed");
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(native), alloc.Get(), false, nullptr),
        &ScarlettCommandList::Release);
    const auto check = [](bool ok, const char* reason) {
        if (!ok) std::printf("FAIL R149 lease retention: %s\n", reason);
        return ok;
    };
    const auto makeLease = []() noexcept -> ComPtr<Bridge::DynamicTableLease> {
        ComPtr<Bridge::DynamicTableLease> lease;
        lease.Attach(new (std::nothrow) Bridge::DynamicTableLease());
        return lease;
    };

    // Normal retaining append holds the lease exactly once.
    auto lease1 = makeLease();
    if (!lease1) return 1;
    Bridge::DynamicTableLease* const lease1Raw = lease1.Get();
    if (!check(list->AppendDynamicTableLeaseRetainingOnFailure(lease1), "normal append failed") ||
        list->dynamicTableLeases.size() != 1u || list->dynamicTableLeases[0].Get() != lease1Raw) {
        std::puts("FAIL R149 lease retention: normal append did not retain lease");
        return 1;
    }
    // Duplicate append of the same lease object is a retained no-op.
    ComPtr<Bridge::DynamicTableLease> lease1Again = list->dynamicTableLeases[0];
    if (!check(list->AppendDynamicTableLeaseRetainingOnFailure(lease1Again), "duplicate append failed") ||
        list->dynamicTableLeases.size() != 1u) {
        std::puts("FAIL R149 lease retention: duplicate append changed holdings");
        return 1;
    }
    // Injected allocation failure: the unique append reports UINT_MAX and
    // the retaining helper falls back to direct append, keeping the lease
    // in the submission-visible container with the caller's copy consumed
    // only by the successful retention move.
    auto lease2 = makeLease();
    if (!lease2) return 1;
    Bridge::DynamicTableLease* const lease2Raw = lease2.Get();
    ScarlettCommandList::ArmDynamicTableLeaseAppendFailureForTest(0);
    if (!check(list->AppendDynamicTableLeaseRetainingOnFailure(lease2), "injected-failure append failed") ||
        lease2 || list->dynamicTableLeases.size() != 2u || list->dynamicTableLeases[1].Get() != lease2Raw) {
        std::puts("FAIL R149 lease retention: injected failure was not retained by fallback append");
        ScarlettCommandList::ArmDynamicTableLeaseAppendFailureForTest(-1);
        return 1;
    }
    // The plain unique append reports the injected failure without consuming
    // the caller's lease; the retaining helper then succeeds normally.
    auto lease3 = makeLease();
    if (!lease3) return 1;
    Bridge::DynamicTableLease* const lease3Raw = lease3.Get();
    ScarlettCommandList::ArmDynamicTableLeaseAppendFailureForTest(0);
    if (!check(list->AppendDynamicTableLeaseUnique(lease3) == UINT_MAX, "injected unique append did not fail") ||
        !lease3 || lease3.Get() != lease3Raw) {
        std::puts("FAIL R149 lease retention: injected unique-append failure consumed caller lease");
        ScarlettCommandList::ArmDynamicTableLeaseAppendFailureForTest(-1);
        return 1;
    }
    if (!check(list->AppendDynamicTableLeaseRetainingOnFailure(lease3), "post-injection retaining append failed") ||
        list->dynamicTableLeases.size() != 3u || list->dynamicTableLeases[2].Get() != lease3Raw) {
        std::puts("FAIL R149 lease retention: post-injection append did not retain lease");
        ScarlettCommandList::ArmDynamicTableLeaseAppendFailureForTest(-1);
        return 1;
    }
    ScarlettCommandList::ArmDynamicTableLeaseAppendFailureForTest(-1);
    std::puts("PASS: R149 native compute lease retention on append failure");
    return 0;
}

void RegisterRetirementAndSubmissionPlanCases(std::vector<pc_compat::test_runner::CaseSpec>& cases)
{
    using pc_compat::test_runner::kDepGpu;

    cases.push_back(MakeCaseSpec(
        "copy-memory-span-validation", "submission", "copy", kDepGpu, true, true, false,
        "CopyMemoryToMemoryX complete range validation, overlap, and large transfers",
        []() { return RunCopyMemorySpanValidation(); }));
    cases.push_back(MakeCaseSpec(
        "native-compute-lease-retention", "submission", "retirement,lease", kDepGpu, true, true, false,
        "R149 native compute dynamic-table lease retention on injected append failure",
        []() { return RunNativeComputeLeaseRetentionOnAppendFailure(); }));
    cases.push_back(MakeCaseSpec(
        "native-backing-retirement", "submission", "retirement", kDepGpu, true, true, false,
        "Native backing retirement under GPU fence",
        []() { return RunNativeBackingRetirement(); }));
    cases.push_back(MakeCaseSpec(
        "native-slot-retirement", "submission", "retirement", kDepGpu, true, true, false,
        "Native slot submission retirement",
        []() { return RunNativeSlotSubmissionRetirement(false); }));
    cases.push_back(MakeCaseSpec(
        "arena-slot-retirement", "submission", "retirement", kDepGpu, true, true, false,
        "Arena-backed native slot submission retirement",
        []() { return RunNativeSlotSubmissionRetirement(true); }));
    cases.push_back(MakeCaseSpec(
        "deferred-uma-prologue-cross-list-queue", "submission", "uma,prologue", kDepGpu, true, true, false,
        "Deferred UMA prologue across lists and queues",
        []() { return RunDeferredUmaPrologueCrossListAndQueue(); }));
    cases.push_back(MakeCaseSpec(
        "deferred-uma-prefix-wait-replay", "submission", "uma,replay", kDepGpu, true, true, false,
        "Address-wait prefix and held suffix retain their own deferred UMA reads and writes through replay",
        []() { return RunDeferredUmaPrefixWaitReplay(); }));
    cases.push_back(MakeCaseSpec(
        "device-teardown-com-cleanup", "submission", "retirement,teardown", kDepGpu, true, true, false,
        "Device teardown COM caches release zero leaked refs",
        []() { return RunDeviceTeardownComCleanup(); }));
    cases.push_back(MakeCaseSpec(
        "cmdlist-reset-and-allocator-retention", "submission", "retirement", kDepGpu, true, true, false,
        "Command-list Reset (compute-only/pure-graphics) and wrapped allocator Reset retention release",
        []() { return RunCmdListResetAndAllocatorRetention(); }));
    cases.push_back(MakeCaseSpec(
        "external-recording-lifetime", "submission", "retirement,ffx", kDepGpu, true, true, false,
        "ClearState preserves recording lifetime through Reset and gated closed-list replay",
        []() { return RunExternalRecordingLifetime(); }));
    cases.push_back(MakeCaseSpec(
        "submission-plan-journal-and-alias-fastskip", "submission", "uma,journal,alias", kDepGpu, true, true, false,
        "Unified submission UMA plan, GPU write journal, list binding cache, and two-sided alias fast-skip",
        []() { return RunSubmissionPlanAndAliasFastSkip(); }));
#if defined(BOXPCXS_TEST_FAULT_INJECTION)
    cases.push_back(MakeCaseSpec(
        "held-queue-device-removal-retirement", "submission", "queue,retirement", kDepGpu, true, true, false,
        "Device removal releases idle and queued packets while preserving the active drain",
        []() { return RunHeldQueueDeviceRemovalRetirement(); }));
    cases.push_back(MakeCaseSpec(
        "deferred-uma-collection-failure", "submission", "uma,replay", kDepGpu, true, true, false,
        "Deferred UMA collection rejects partial plans and preserves closed replayable recordings",
        []() { return RunDeferredUmaCollectionFailure(); }));
#endif
    cases.push_back(MakeCaseSpec(
        "urgent-readback-releases-recording-lock", "submission", "queue,retirement,readback", kDepGpu, true, true, false,
        "Urgent CPU publication waits after recording lock release and preserves exact GPU bytes",
        []() { return RunUrgentReadbackReleasesRecordingLock(); }));
    cases.push_back(MakeCaseSpec(
        "submission-touched-heap-and-cadence-policy", "submission", "descriptors,cadence", kDepGpu, true, true, false,
        "Submission touched-heap filter, undeclared native/prefix fallback, and monotonic-clock cadence policy",
        []() { return RunSubmissionTouchedHeapAndCadencePolicy(); }));

    using pc_compat::test_runner::CaseContext;
    using pc_compat::test_runner::CaseResult;
    using pc_compat::test_runner::CaseSpec;
    using pc_compat::test_runner::kDepCpu;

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
        "c01-always-on-submit-and-fence-ring", "submission", "c01,diagnostics",
        kDepGpu, true, true, false,
        "C01 always-on Direct/Compute/Copy submit ring, live fence snapshots, and TDR registry query",
        runWithDevice([](ID3D12Device* dev) {
            return pc_compat::tests::submission::RunC01AlwaysOnSubmitAndFenceRingOracle(dev);
        })});
    cases.push_back(CaseSpec{
        "c06-concurrent-remap-and-virtual-protect", "submission", "c06,readback,ro-guard",
        kDepGpu, true, true, false,
        "C06 readback target validation, multi-granule VirtualProtect RO-guard reconciliation, and remap cancel",
        runWithDevice([](ID3D12Device* dev) {
            return pc_compat::tests::submission::RunC06ConcurrentRemapAndVirtualProtectOracle(dev);
        })});
    cases.push_back(CaseSpec{
        "c06-cpu-gpu-dual-write-coherency", "submission", "c06,readback",
        kDepGpu, true, true, false,
        "C06 CPU/GPU dual-write coherency and publication-before-marker ordering",
        runWithDevice([](ID3D12Device* dev) {
            return pc_compat::tests::submission::RunC06CpuGpuDualWriteCoherencyOracle(dev);
        })});
    cases.push_back(CaseSpec{
        "c06-descriptor-snapshot-and-short-span", "submission", "c06,descriptors",
        kDepGpu, true, true, false,
        "C06 CBV snapshot immutability, descriptor slot reuse, and short-span guard",
        runWithDevice([](ID3D12Device* dev) {
            return pc_compat::tests::submission::RunC06DescriptorSnapshotAndShortSpanOracle(dev);
        })});
    cases.push_back(CaseSpec{
        "c06-incomplete-uav-scan-diagnostics", "submission", "c06,readback",
        kDepCpu, true, true, false,
        "C06 incomplete UAV scan diagnostic surfacing and sync_diag enum contract",
        [](const CaseContext&) {
            return pc_compat::tests::submission::RunC06IncompleteUavScanDiagnosticsOracle();
        }});
    cases.push_back(CaseSpec{
        "p03-submission-envelope-and-transient-lease", "submission", "p03,retirement",
        kDepGpu, true, true, false,
        "P03 SubmissionAccessEnvelope, immediate transient lease retirement, and solo cross-queue fast path",
        runWithDevice([](ID3D12Device* dev) {
            return pc_compat::tests::submission::RunP03SubmissionEnvelopeAndTransientLeaseOracle(dev);
        })});
    cases.push_back(CaseSpec{
        "p03-empty-list-skip-safety", "submission", "p03",
        kDepCpu, true, true, false,
        "P03 provably-empty command list skip safety invariants across side-state flags",
        [](const CaseContext&) {
            return pc_compat::tests::submission::RunP03EmptyListSkipSafetyOracle(nullptr);
        }});
}

} // namespace pc_compat::uma_coherency_test
