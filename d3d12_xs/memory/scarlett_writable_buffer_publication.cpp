#include "scarlett_writable_buffer_publication.h"
#include "scarlett_writable_buffer_initialization.h"
#include "scarlett_writable_buffer_use.h"
#include "scarlett_write_watch_journal.h"
#include "../scarlett_command_submission.h"
#include "../scarlett_resource_proxy.h"
#include "../../common/srw_lock.h"

#include <algorithm>
#include <atomic>
#include <new>
#include <stdexcept>
#include <unordered_map>

namespace pc_compat {

namespace {

constexpr GUID kWritableBufferLayoutGuid{0x383a6f95u, 0xdb41u, 0x4ce6u,
    {0xaau, 0x28u, 0x85u, 0xf2u, 0x97u, 0x71u, 0xc3u, 0xe6u}};

class WritableBufferLayoutTag;
struct WritableBufferLayoutIndex {
    SrwLock mutex;
    std::unordered_map<const IUnknown*, WritableBufferLayoutTag*> byBacking;
};

std::atomic<size_t> gWritableBufferLayoutCount{0u};
std::atomic<size_t> gJoinedProjectionCount{0u};

const std::shared_ptr<WritableBufferLayoutIndex>& WritableBufferLayouts()
{
    static const auto index = std::make_shared<WritableBufferLayoutIndex>();
    return index;
}

class WritableBufferLayoutTag final : public IUnknown {
public:
    struct Projection {
        UINT64 token;
        UINT64 titleBase;
        UINT64 logicalBytes;
        UINT64 nativeOrigin;
        // Standalone title registrations retain their original allocation
        // extent. A joined projection trims that extent to logicalBytes.
        UINT64 standaloneBackingBytes = 0ull;
        UINT64 mappingGeneration = 0ull;
    };
    struct JoinedProjection {
        Projection projection;
        mapped_identity::PhysicalLayoutLease lease;
        std::unique_ptr<JoinedProjection> next;
    };

    WritableBufferLayoutTag(mapped_identity::PhysicalLayoutLease layout, UINT64 registryId,
        std::vector<Projection> members) noexcept
        : layout_(std::move(layout)), registryId_(registryId), members_(std::move(members)) {}

    bool IndexBacking(ID3D12Resource& resource)
    {
        index_ = WritableBufferLayouts();
        SrwExclusiveGuard lock(index_->mutex);
        if (!index_->byBacking.try_emplace(&resource, this).second) return false;
        backing_ = &resource;
        gWritableBufferLayoutCount.fetch_add(1u, std::memory_order_release);
        return true;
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
        const ULONG refs = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (!refs) delete this;
        return refs;
    }

    mapped_identity::PhysicalLayoutLease Lease() const noexcept { return layout_; }
    bool HasLease() const noexcept { return static_cast<bool>(layout_); }

    void PublishJoin(std::unique_ptr<JoinedProjection> projection) noexcept
    {
        SrwExclusiveGuard lock(index_->mutex);
        projection->next = std::move(joined_);
        joined_ = std::move(projection);
        gJoinedProjectionCount.fetch_add(1u, std::memory_order_release);
    }

    void RetireJoin(UINT64 token) noexcept
    {
        std::unique_ptr<JoinedProjection> retired;
        {
            SrwExclusiveGuard lock(index_->mutex);
            for (auto* link = &joined_; *link; link = &(*link)->next) {
                if ((*link)->projection.token != token) continue;
                retired = std::move(*link);
                *link = std::move(retired->next);
                gJoinedProjectionCount.fetch_sub(1u, std::memory_order_release);
                break;
            }
        }
    }

    // The caller holds the backing index read lock and retains the native object.
    void AppendLayouts(std::vector<mapped_identity::PhysicalLayoutLease>& layouts,
        bool joinedOnly) const
    {
        const auto append = [&](const auto& lease) {
            if (std::find(layouts.begin(), layouts.end(), lease) == layouts.end()) layouts.push_back(lease);
        };
        if (!joinedOnly) append(layout_);
        for (auto* item = joined_.get(); item; item = item->next.get()) append(item->lease);
    }

    mapped_identity::PhysicalLayoutLease LeaseFor(
        const ScarlettResourceAddressRegistry::ResolvedEntry& binding) const noexcept
    {
        const auto* proxy = ScarlettResource::TryFromResource(binding.proxy.Get());
        if (!proxy || proxy->TitleRegistrationRegistryId() != registryId_ ||
            proxy->TitleRegistrationToken() != binding.token ||
            proxy->ActiveCpuAddress() == nullptr) return {};
        const auto matches = [&](const Projection& member) noexcept {
            const bool standalone = member.standaloneBackingBytes != 0ull;
            const UINT64 backingBytes = standalone ? member.standaloneBackingBytes : member.logicalBytes;
            return member.token == binding.token && member.titleBase == binding.baseAddress &&
                member.nativeOrigin == binding.nativeBaseOffset &&
                binding.isProjectedBuffer == !standalone && binding.scarlettDesc.Width == member.logicalBytes &&
                binding.backingBytes == backingBytes;
        };
        const auto it = std::lower_bound(members_.begin(), members_.end(), binding.token,
            [](const Projection& member, UINT64 token) { return member.token < token; });
        if (it != members_.end() && matches(*it)) return layout_;
        SrwSharedGuard lock(index_->mutex);
        for (auto* item = joined_.get(); item; item = item->next.get()) {
            if (matches(item->projection)) return item->lease;
        }
        return {};
    }

private:
    ~WritableBufferLayoutTag() noexcept
    {
        if (!backing_) return;
        SrwExclusiveGuard lock(index_->mutex);
        index_->byBacking.erase(backing_);
        for (auto* item = joined_.get(); item; item = item->next.get()) {
            gJoinedProjectionCount.fetch_sub(1u, std::memory_order_release);
        }
        gWritableBufferLayoutCount.fetch_sub(1u, std::memory_order_release);
    }
    std::atomic<ULONG> refs_{1u};
    const mapped_identity::PhysicalLayoutLease layout_;
    const UINT64 registryId_;
    const std::vector<Projection> members_;
    std::unique_ptr<JoinedProjection> joined_;
    std::shared_ptr<WritableBufferLayoutIndex> index_;
    const IUnknown* backing_ = nullptr;
};

bool CanShareColdBacking(const ScarlettResource& proxy, const D3D12_RESOURCE_DESC& desc,
    bool exactNonLocalJoin = false) noexcept
{
    const auto& planned = proxy.PlannedNativeDesc();
    const auto& heap = proxy.PlannedHeap();
    return proxy.MayMaterializeProjectedBuffer() && proxy.IsDefaultHeap() &&
        proxy.ActiveCpuAddress() == reinterpret_cast<const void*>(static_cast<UINT_PTR>(proxy.TitleAddress())) &&
        proxy.InitialState() == D3D12_RESOURCE_STATE_COMMON &&
        (heap.Type == D3D12_HEAP_TYPE_DEFAULT || (exactNonLocalJoin && IsGpuOnlyNonLocalBufferHeap(heap))) &&
        heap.CreationNodeMask == 1u &&
        heap.VisibleNodeMask == 1u && planned.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        planned.Format == desc.Format && planned.Layout == desc.Layout && planned.Flags == desc.Flags;
}

Microsoft::WRL::ComPtr<WritableBufferLayoutTag> ReadWritableBufferLayoutTag(ID3D12Resource& backing) noexcept
{
    IUnknown* value = nullptr;
    UINT bytes = sizeof(value);
    if (FAILED(backing.GetPrivateData(kWritableBufferLayoutGuid, &bytes, &value)) ||
        bytes != sizeof(value) || !value) return {};
    Microsoft::WRL::ComPtr<WritableBufferLayoutTag> tag;
    tag.Attach(static_cast<WritableBufferLayoutTag*>(value));
    return tag;
}

} // namespace

mapped_identity::PhysicalLayoutLease GetWritableBufferBackingLayout(ID3D12Resource& backing) noexcept
{
    const auto tag = ReadWritableBufferLayoutTag(backing);
    return tag ? tag->Lease() : nullptr;
}

mapped_identity::PhysicalLayoutLease GetWritableBufferRegistrationLayout(
    const ScarlettResourceAddressRegistry::ResolvedEntry& binding,
    bool* hasBackingLayout) noexcept
{
    if (hasBackingLayout) *hasBackingLayout = false;
    if (!binding.native || (!binding.token && !hasBackingLayout)) return {};
    const auto tag = ReadWritableBufferLayoutTag(*binding.native.Get());
    if (!tag) return {};
    if (hasBackingLayout) {
        *hasBackingLayout = tag->HasLease();
        if (!*hasBackingLayout) return {};
    }
    return binding.token ? tag->LeaseFor(binding) : nullptr;
}

bool HasWritableBufferBackingLayouts() noexcept
{
    return gWritableBufferLayoutCount.load(std::memory_order_acquire) != 0u;
}

bool HasJoinedWritableBufferLayouts() noexcept
{
    return gJoinedProjectionCount.load(std::memory_order_acquire) != 0u;
}

static void RetireJoinedWritableBufferProjection(ID3D12Resource& backing, UINT64 token) noexcept
{
    if (!token || !HasJoinedWritableBufferLayouts()) return;
    if (const auto tag = ReadWritableBufferLayoutTag(backing)) tag->RetireJoin(token);
}

void AppendWritableBufferBackingLayouts(std::span<IUnknown* const> retainedObjects,
    std::vector<mapped_identity::PhysicalLayoutLease>& layouts, bool joinedOnly)
{
    if (retainedObjects.empty() || !HasWritableBufferBackingLayouts()) return;
    // The recorded COM references keep the exact native objects alive.
    // No lookup by the current guest VA may replace their original leases.
    const auto& index = *WritableBufferLayouts();
    SrwSharedGuard lock(index.mutex);
    for (auto* object : retainedObjects) {
        const auto found = index.byBacking.find(object);
        if (found != index.byBacking.end()) found->second->AppendLayouts(layouts, joinedOnly);
    }
}

HRESULT ScarlettResource::PublishColdWritableBufferFamily(
    const WritableBufferFamilyPlan& plan, std::span<ScarlettResource* const> members,
    ID3D12Resource& initializedBacking) noexcept
try
{
    if (members.size() < 2u || members.size() != plan.members.size() ||
        !plan.physicalLayout || !plan.mappingGeneration || !plan.registryEpoch ||
        !IsWritableBufferUseTracked(&initializedBacking) ||
        GetWritableBufferTileLayout(initializedBacking) != plan.tiles) return E_INVALIDARG;
    const auto desc = initializedBacking.GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc.Width != plan.nativeBytes)
        return E_INVALIDARG;

    struct Member {
        ScarlettResource* proxy;
        UINT64 token;
        UINT64 nativeOrigin;
    };
    std::vector<Member> sorted;
    sorted.reserve(members.size());
    for (size_t i = 0u; i < members.size(); ++i) {
        auto* proxy = members[i];
        const auto& member = plan.members[i];
        if (!proxy || proxy->TitleRegistrationToken() != member.binding.token ||
            proxy->TitleAddress() != member.binding.baseAddress ||
            member.binding.hasNative || !CanShareColdBacking(*proxy, desc)) return E_INVALIDARG;
        sorted.push_back({proxy, member.binding.token, member.nativeOrigin});
    }
    std::sort(sorted.begin(), sorted.end(), [](const Member& a, const Member& b) { return a.token < b.token; });
    if (!sorted[0].token || std::adjacent_find(sorted.begin(), sorted.end(), [](const Member& a, const Member& b) {
            return a.token == b.token || a.proxy == b.proxy;
        }) != sorted.end()) return E_INVALIDARG;

    auto* registry = sorted.front().proxy->registry_.get();
    if (!registry) return E_INVALIDARG;
    std::vector<ScarlettResourceAddressRegistry::ProjectedAttachment> attachments;
    attachments.reserve(sorted.size());
    std::vector<WritableBufferLayoutTag::Projection> projections;
    projections.reserve(sorted.size());
    // Drop the released materializer contexts after unlocking the proxies.
    std::vector<std::shared_ptr<void>> releasedSpecs(sorted.size());
    struct MemberLocks {
        std::vector<SRWLOCK*> locks;
        void Acquire(SRWLOCK& lock) {
            locks.push_back(&lock);
            AcquireSRWLockExclusive(&lock);
        }
        ~MemberLocks() {
            for (auto it = locks.rbegin(); it != locks.rend(); ++it) ReleaseSRWLockExclusive(*it);
        }
    } held;
    if (sorted.size() > held.locks.max_size() / 2u) return E_OUTOFMEMORY;
    held.locks.reserve(2u * sorted.size());
    for (const auto& member : sorted) held.Acquire(member.proxy->nativeLock_);
    for (const auto& member : sorted) held.Acquire(member.proxy->backingLock_);
    for (const auto& member : sorted) {
        auto& proxy = *member.proxy;
        if (proxy.registry_.get() != registry || proxy.nativeMaterialized_.load(std::memory_order_relaxed) ||
            !proxy.lazySpec_.fn || proxy.ownedBacking_.load(std::memory_order_relaxed) ||
            proxy.ownedRegistration_.Valid()) return HRESULT_FROM_WIN32(ERROR_RETRY);
        attachments.push_back({&proxy.registration_, member.nativeOrigin});
        projections.push_back({member.token, proxy.TitleAddress(), proxy.ScarlettDesc().Width,
            member.nativeOrigin, 0ull, plan.mappingGeneration});
    }

    Microsoft::WRL::ComPtr<WritableBufferLayoutTag> tag;
    tag.Attach(new (std::nothrow) WritableBufferLayoutTag(plan.physicalLayout, registry->RegistryId(),
        std::move(projections)));
    if (!tag) return E_OUTOFMEMORY;
    if (!tag->IndexBacking(initializedBacking)) return E_INVALIDARG;
    HRESULT hr = initializedBacking.SetPrivateDataInterface(kWritableBufferLayoutGuid, tag.Get());
    if (FAILED(hr)) return hr;
    const XMemCompatPhysicalLayoutLease* const layout = plan.physicalLayout.get();
    hr = registry->AttachProjectedFamily(attachments, &initializedBacking, desc,
        plan.registryEpoch, {&layout, 1u}, plan.mappingGeneration, {});
    if (FAILED(hr)) {
        static_cast<void>(initializedBacking.SetPrivateDataInterface(kWritableBufferLayoutGuid, nullptr));
        return hr;
    }
    for (size_t i = 0u; i < sorted.size(); ++i) {
        auto& proxy = *sorted[i].proxy;
        proxy.native_ = &initializedBacking;
        proxy.nativeBufferOrigin_ = sorted[i].nativeOrigin;
        proxy.nativeOwnerRegistered_ = true;
        proxy.ReleaseDeferredCharge();
        proxy.lazySpec_.fn = nullptr;
        proxy.lazySpec_.ctx = nullptr;
        releasedSpecs[i] = std::move(proxy.lazySpec_.owner);
        proxy.nativeMaterialized_.store(true, std::memory_order_release);
    }
    sLazyResourcesMaterialized_.fetch_add(sorted.size(), std::memory_order_relaxed);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

HRESULT ScarlettResource::JoinWritableBufferFamily(const WritableBufferFamilyPlan& plan) noexcept
try
{
    // Relative linear origins do not establish a valid join into a tiled
    // backing. A new window needs a live mapping or a replacement plan.
    if (plan.tiles) return S_FALSE;
    const auto seed = std::find_if(plan.members.begin(), plan.members.end(), [&](const auto& member) {
        return member.binding.token == registration_.Token();
    });
    if (seed == plan.members.end() || seed->binding.hasNative || !plan.physicalLayout) return E_INVALIDARG;

    Microsoft::WRL::ComPtr<ID3D12Resource> backing;
    Microsoft::WRL::ComPtr<WritableBufferLayoutTag> tag;
    std::vector<mapped_identity::PhysicalLayoutLease> retained{plan.physicalLayout};
    std::vector<std::pair<UINT64, UINT64>> coverage;
    mapped_identity::PhysicalLayoutLease standaloneLayout;
    std::vector<WritableBufferLayoutTag::Projection> standaloneRegistrations;
    UINT64 nativeOrigin = 0ull;
    for (const auto& member : plan.members) {
        if (!member.binding.hasNative) continue;
        ScarlettResourceAddressRegistry::ResolvedEntry existing;
        if (!registry_->ResolveBufferRegistration(member.binding.token, existing) || !existing.native)
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        if (GetWritableBufferTileLayout(*existing.native.Get()) ||
            (backing && existing.native.Get() != backing.Get())) return S_FALSE;
        const bool exactWindow = existing.baseAddress == TitleAddress() &&
            existing.nativeBaseOffset == 0ull && existing.scarlettDesc.Width == ScarlettDesc().Width &&
            existing.scarlettDesc.Flags == ScarlettDesc().Flags && existing.desc.Width == ScarlettDesc().Width;
        D3D12_HEAP_PROPERTIES heap{};
        const bool nonLocal = SUCCEEDED(existing.native->GetHeapProperties(&heap, nullptr)) &&
            IsGpuOnlyNonLocalBufferHeap(heap);
        if (nonLocal && !existing.isProjectedBuffer && !exactWindow) return S_FALSE;
        const bool exactNonLocal = nonLocal && !existing.isProjectedBuffer && exactWindow;
        if (!existing.isProjectedBuffer && !exactNonLocal) return S_FALSE;
        if (exactNonLocal) {
            const auto* proxy = ScarlettResource::TryFromResource(existing.proxy.Get());
            if (!proxy || !proxy->IsDefaultHeap() || proxy->TitleRegistrationToken() != existing.token ||
                proxy->ActiveCpuAddress() != reinterpret_cast<const void*>(static_cast<UINT_PTR>(TitleAddress()))) {
                return S_FALSE;
            }
        }
        const bool memberAfterSeed = member.nativeOrigin >= seed->nativeOrigin;
        const UINT64 delta = memberAfterSeed ? member.nativeOrigin - seed->nativeOrigin :
            seed->nativeOrigin - member.nativeOrigin;
        if (memberAfterSeed ? delta > existing.nativeBaseOffset :
                delta > UINT64_MAX - existing.nativeBaseOffset) return S_FALSE;
        const UINT64 origin = memberAfterSeed ? existing.nativeBaseOffset - delta : existing.nativeBaseOffset + delta;
        if (!backing) {
            backing = existing.native;
            tag = ReadWritableBufferLayoutTag(*backing.Get());
            if (!CanShareColdBacking(*this, existing.desc, exactNonLocal)) return S_FALSE;
            nativeOrigin = origin;
        }
        if (origin != nativeOrigin) return S_FALSE;
        // A standalone backing can only prove the exact window whose lease
        // was captured before its initial upload. Never reconstruct it from
        // the current VA mapping when attaching a second title resource.
        auto lease = existing.isProjectedBuffer
            ? (tag ? tag->LeaseFor(existing) : nullptr)
            : GetStandaloneWritableBufferLayout(*backing.Get());
        if (!lease) return S_FALSE;
        if (!existing.isProjectedBuffer && !tag) {
            standaloneLayout = lease;
            standaloneRegistrations.push_back({existing.token, existing.baseAddress, existing.scarlettDesc.Width,
                existing.nativeBaseOffset, existing.backingBytes});
        }
        if (std::find(retained.begin(), retained.end(), lease) == retained.end()) {
            retained.push_back(std::move(lease));
        }
        coverage.emplace_back(existing.nativeBaseOffset, existing.nativeBaseOffset + existing.backingBytes);
    }
    if (!backing) return S_FALSE;
    const auto desc = backing->GetDesc();
    const UINT64 logicalBytes = ScarlettDesc().Width;
    if (!logicalBytes || nativeOrigin > desc.Width || logicalBytes > desc.Width - nativeOrigin) return S_FALSE;

    // Match every byte to a live projection. Capacity alone cannot authorize
    // a join into allocation padding or a range vacated by a retired member.
    std::sort(coverage.begin(), coverage.end());
    const UINT64 nativeEnd = nativeOrigin + logicalBytes;
    UINT64 covered = nativeOrigin;
    for (const auto& [begin, end] : coverage) {
        if (begin > covered) break;
        covered = (std::max)(covered, end);
        if (covered >= nativeEnd) break;
    }
    if (covered < nativeEnd) return S_FALSE;

    const XMemCompatPhysicalAliasQuery window{TitleAddress(), logicalBytes};
    auto joined = std::make_unique<WritableBufferLayoutTag::JoinedProjection>();
    joined->projection = {registration_.Token(), window.startTitleVa, logicalBytes, nativeOrigin,
        0ull, plan.mappingGeneration};
    const HRESULT capture = mapped_identity::AcquireDirectPhysicalLayoutLease({&window, 1u},
        plan.mappingGeneration, joined->lease);
    if (FAILED(capture)) return capture;
    std::vector<const XMemCompatPhysicalLayoutLease*> layouts;
    layouts.reserve(retained.size() + 1u);
    for (const auto& lease : retained) layouts.push_back(lease.get());
    layouts.push_back(joined->lease.get());

    std::shared_ptr<void> releasedSpec;
    struct ProxyLocks {
        SRWLOCK& native;
        SRWLOCK& cpuBacking;
        ProxyLocks(SRWLOCK& native, SRWLOCK& cpuBacking) noexcept : native(native), cpuBacking(cpuBacking)
        {
            AcquireSRWLockExclusive(&native);
            AcquireSRWLockExclusive(&cpuBacking);
        }
        ~ProxyLocks()
        {
            ReleaseSRWLockExclusive(&cpuBacking);
            ReleaseSRWLockExclusive(&native);
        }
    } locks{nativeLock_, backingLock_};
    if (nativeMaterialized_.load(std::memory_order_relaxed)) return S_OK;
    if (!lazySpec_.fn || ownedBacking_.load(std::memory_order_relaxed) || ownedRegistration_.Valid())
        return HRESULT_FROM_WIN32(ERROR_RETRY);

    const bool installTag = !tag;
    if (installTag) {
        if (!standaloneLayout || standaloneRegistrations.empty() || nativeOrigin != 0ull) return S_FALSE;
        std::sort(standaloneRegistrations.begin(), standaloneRegistrations.end(),
            [](const auto& a, const auto& b) noexcept { return a.token < b.token; });
        // The native is already visible and can be inspected while publication
        // is pending. Describe only its existing, tracked registrations now;
        // the new token is added by the registry's commit callback.
        tag.Attach(new (std::nothrow) WritableBufferLayoutTag(standaloneLayout, registry_->RegistryId(),
            std::move(standaloneRegistrations)));
        if (!tag) return E_OUTOFMEMORY;
        if (!tag->IndexBacking(*backing.Get())) return HRESULT_FROM_WIN32(ERROR_RETRY);
        const HRESULT hr = backing->SetPrivateDataInterface(kWritableBufferLayoutGuid, tag.Get());
        if (FAILED(hr)) return hr;
    }
    struct JoinPublication {
        WritableBufferLayoutTag& tag;
        std::unique_ptr<WritableBufferLayoutTag::JoinedProjection>& projection;
    } publish{*tag.Get(), joined};
    const ScarlettResourceAddressRegistry::ProjectedAttachment attachment{&registration_, nativeOrigin};
    const HRESULT attach = registry_->AttachProjectedFamily({&attachment, 1u}, backing.Get(), desc,
        plan.registryEpoch, layouts, plan.mappingGeneration, {.publish = [](void* context) noexcept {
            auto& join = *static_cast<JoinPublication*>(context);
            join.tag.PublishJoin(std::move(join.projection));
        }, .context = &publish, .joinExistingBacking = true});
    if (FAILED(attach)) {
        if (installTag) {
            static_cast<void>(backing->SetPrivateDataInterface(kWritableBufferLayoutGuid, nullptr));
        }
        return attach;
    }

    native_ = std::move(backing);
    nativeBufferOrigin_ = nativeOrigin;
    retireJoinedProjection_ = &RetireJoinedWritableBufferProjection;
    nativeOwnerRegistered_ = true;
    ReleaseDeferredCharge();
    lazySpec_.fn = nullptr;
    lazySpec_.ctx = nullptr;
    releasedSpec = std::move(lazySpec_.owner);
    nativeMaterialized_.store(true, std::memory_order_release);
    sLazyResourcesMaterialized_.fetch_add(1ull, std::memory_order_relaxed);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

ColdWritableBufferFamilies::ColdWritableBufferFamilies(ID3D12Device& device,
    std::shared_ptr<ScarlettResourceAddressRegistry> registry) noexcept
    : device_(&device), registry_(std::move(registry)) {}

ColdWritableBufferFamilies::~ColdWritableBufferFamilies() = default;

HRESULT ColdWritableBufferFamilies::Materialize(ScarlettResource& seed,
    PrepareBackingFn prepareBacking, void* context) noexcept
try
{
    if (!registry_) return E_INVALIDARG;
    // A second first use of the same family observes the first publication.
    // No proxy, registry or XMem locks are held during the seed upload wait.
    std::lock_guard guard(mutex_);
    if (seed.IsMaterialized()) return S_OK;
    WritableBufferFamilyPlan plan;
    HRESULT hr = PlanWritableBufferFamily(*registry_, seed.TitleRegistrationToken(), plan);
    if (hr == DXGI_ERROR_UNSUPPORTED) return S_FALSE;
    if (hr != S_OK) return hr;
    if (std::any_of(plan.members.begin(), plan.members.end(), [](const auto& member) {
            return member.binding.hasNative;
        })) return seed.JoinWritableBufferFamily(plan);

    const auto expected = seed.PlannedNativeDesc();
    std::vector<Microsoft::WRL::ComPtr<ScarlettResource>> retained;
    std::vector<ScarlettResource*> members;
    retained.reserve(plan.members.size());
    members.reserve(plan.members.size());
    for (const auto& member : plan.members) {
        if (member.binding.hasNative || !member.binding.hasProxy) return S_FALSE;
        ScarlettResourceAddressRegistry::ResolvedEntry entry;
        if (!registry_->ResolveBufferRegistration(member.binding.token, entry))
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        auto proxy = ScarlettResource::AcquireFromResource(entry.proxy.Get());
        if (!proxy || !CanShareColdBacking(*proxy.Get(), expected)) return S_FALSE;
        members.push_back(proxy.Get());
        retained.push_back(std::move(proxy));
    }
    if (!copyQueue_) {
        constexpr D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_COPY, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
            D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
        hr = device_->CreateCommandQueue(&desc, IID_PPV_ARGS(queue.GetAddressOf()));
        if (FAILED(hr)) return hr;
        copyQueue_ = std::make_unique<ScarlettCommandSubmission>(queue.Get());
    }
    Microsoft::WRL::ComPtr<ID3D12Resource> backing;
    hr = InitializeWritableBufferFamily(*device_.Get(), *copyQueue_, plan, expected, backing);
    if (hr == DXGI_ERROR_UNSUPPORTED) return S_FALSE;
    if (hr != S_OK) return hr;
    if (prepareBacking) {
        hr = prepareBacking(context, *backing.Get());
        if (FAILED(hr)) return hr;
    }
    return ScarlettResource::PublishColdWritableBufferFamily(plan, members, *backing.Get());
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

void CaptureReadbackPublicationIdentity(ReadbackPublicationTargetSnapshot& snapshot) noexcept
{
    snapshot.capturedMappingGen = mapped_identity::MappingGeneration();
    snapshot.capturedPfn = 0ull;
    snapshot.capturedResolvedCpu = 0ull;
    snapshot.capturedUmaRangeState = 0u;
    snapshot.hasCapturedPfn = false;
    snapshot.capturedPrivateNonMapped = false;
    if (snapshot.titleBuffer && snapshot.expectedToken == 0ull) {
        if (const auto* proxy = ScarlettResource::TryFromResource(snapshot.titleBuffer)) {
            snapshot.expectedToken = proxy->TitleRegistrationToken();
        }
    }
    if (!snapshot.expectedTitleBacking || snapshot.spanBytes == 0ull) {
        return;
    }
    const UINT64 baseVa = static_cast<UINT64>(reinterpret_cast<uintptr_t>(snapshot.expectedTitleBacking));
    const UINT64 maxVa = static_cast<UINT64>((std::numeric_limits<UINT_PTR>::max)());
    if (snapshot.destinationOffset > maxVa - baseVa) {
        return;
    }
    const UINT64 rawStart = baseVa + snapshot.destinationOffset;
    const UINT64 bytesToPageEnd = 4096ull - (rawStart & 4095ull);
    const SIZE_T probeBytes = static_cast<SIZE_T>((std::min<UINT64>)(snapshot.spanBytes, bytesToPageEnd));
    const auto api = mapped_identity::Resolve();
    UINT64 resolvedCpu = rawStart;
    if (api.queryUmaRange) {
        snapshot.capturedUmaRangeState = api.queryUmaRange(rawStart, probeBytes, &resolvedCpu);
    }
    snapshot.capturedResolvedCpu = resolvedCpu;
    if (api.query) {
        UINT64 pfn = 0ull;
        const int qRes = api.query(rawStart, resolvedCpu, probeBytes, &pfn);
        if (qRes == 1 && pfn != 0ull) {
            snapshot.capturedPfn = pfn;
            snapshot.hasCapturedPfn = true;
        } else if (qRes == 0) {
            snapshot.capturedPrivateNonMapped = true;
        }
    }
}

ReadbackPublicationValidationResult ValidateReadbackPublicationTarget(
    const ReadbackPublicationTargetSnapshot& snapshot) noexcept
{
    ReadbackPublicationValidationResult res{};
    res.observedMappingGen = mapped_identity::MappingGeneration();

    if (snapshot.titleBuffer) {
        const auto* proxy = ScarlettResource::TryFromResource(snapshot.titleBuffer);
        if (proxy) {
            res.observedToken = proxy->TitleRegistrationToken();
            const void* const curCpu = proxy->ActiveCpuAddress();
            if (snapshot.expectedNative) {
                if (!proxy->IsMaterialized()) {
                    res.rejectKind = ReadbackRejectKind::Native;
                    res.rejectReason = "proxy-not-materialized";
                    return res;
                }
                ID3D12Resource* const curNative =
                    ScarlettResource::UnwrapIfMaterialized(snapshot.titleBuffer);
                if (curNative != snapshot.expectedNative) {
                    res.rejectKind = ReadbackRejectKind::Native;
                    res.rejectReason = "native-backing-changed";
                    return res;
                }
            }
            if (snapshot.expectedToken != 0ull && res.observedToken != snapshot.expectedToken) {
                res.rejectKind = ReadbackRejectKind::Token;
                res.rejectReason = "stale-binding-token";
                return res;
            }
            if (snapshot.expectedTitleBacking && curCpu != snapshot.expectedTitleBacking) {
                res.rejectKind = ReadbackRejectKind::Va;
                res.rejectReason = "stale-title-backing-va";
                return res;
            }
        }
    }

    if (snapshot.hasLeasedPhysicalLayout) {
        // Leased physical-layout readbacks write directly to pinned physical sections
        // via XMemCompatWriteLeasedPhysical inside PlacedBufferReadback::Publish(),
        // validating PFN liveness atomically even if the title VA was reused.
        res.valid = true;
        return res;
    }

    if (snapshot.expectedTitleBacking && snapshot.spanBytes > 0ull) {
        const UINT64 baseVa = static_cast<UINT64>(reinterpret_cast<uintptr_t>(snapshot.expectedTitleBacking));
        const UINT64 maxVa = static_cast<UINT64>((std::numeric_limits<UINT_PTR>::max)());
        if (snapshot.destinationOffset > maxVa - baseVa) {
            res.rejectKind = ReadbackRejectKind::Va;
            res.rejectReason = "va-offset-overflow";
            return res;
        }
        const UINT64 rawStart = baseVa + snapshot.destinationOffset;
        if (snapshot.spanBytes > (maxVa - rawStart) + 1ull) {
            res.rejectKind = ReadbackRejectKind::Va;
            res.rejectReason = "va-span-overflow";
            return res;
        }
        const UINT64 bytesToPageEnd = 4096ull - (rawStart & 4095ull);
        const SIZE_T probeBytes = static_cast<SIZE_T>((std::min<UINT64>)(snapshot.spanBytes, bytesToPageEnd));
        const auto api = mapped_identity::Resolve();
        if (snapshot.hasCapturedPfn && snapshot.capturedPfn != 0ull) {
            if (res.observedMappingGen != snapshot.capturedMappingGen) {
                UINT64 curResolvedCpu = rawStart;
                if (api.queryUmaRange) {
                    (void)api.queryUmaRange(rawStart, probeBytes, &curResolvedCpu);
                }
                UINT64 curPfn = 0ull;
                if (!api.query || api.query(rawStart, curResolvedCpu, probeBytes, &curPfn) != 1 ||
                    curPfn != snapshot.capturedPfn) {
                    res.observedPfn = curPfn;
                    res.rejectKind = ReadbackRejectKind::Pfn;
                    res.rejectReason = "stale-pfn-remap";
                    return res;
                }
                res.observedPfn = curPfn;
            } else {
                res.observedPfn = snapshot.capturedPfn;
            }
        } else if (snapshot.capturedUmaRangeState == MEM_COMMIT) {
            if (snapshot.capturedMappingGen != 0ull &&
                res.observedMappingGen != snapshot.capturedMappingGen &&
                api.queryUmaRange) {
                UINT64 curResolvedCpu = rawStart;
                const DWORD state = api.queryUmaRange(rawStart, probeBytes, &curResolvedCpu);
                if (state != MEM_COMMIT || curResolvedCpu != snapshot.capturedResolvedCpu) {
                    res.rejectKind = ReadbackRejectKind::MappingGen;
                    res.rejectReason = "stale-mapping-generation";
                    return res;
                }
            }
        } else if (snapshot.capturedPrivateNonMapped &&
                   snapshot.capturedMappingGen != 0ull &&
                   res.observedMappingGen != snapshot.capturedMappingGen) {
            // Unrelated XMem streaming MappingGeneration bumps do NOT invalidate live
            // MEM_PRIVATE allocations (where QueryUmaRange returns 0 because the VA is
            // not in a placeholder pool). Only reject if XMem mapped a physical section
            // or placeholder pool over this formerly-private VA.
            if (api.query) {
                UINT64 curPfn = 0ull;
                if (api.query(rawStart, rawStart, probeBytes, &curPfn) == 1) {
                    res.observedPfn = curPfn;
                    res.rejectKind = ReadbackRejectKind::Pfn;
                    res.rejectReason = "stale-pfn-remap";
                    return res;
                }
            }
            if (api.queryUmaRange) {
                UINT64 curResolvedCpu = rawStart;
                const DWORD state = api.queryUmaRange(rawStart, probeBytes, &curResolvedCpu);
                if (state == MEM_COMMIT || state == MEM_RESERVE) {
                    res.rejectKind = ReadbackRejectKind::MappingGen;
                    res.rejectReason = "stale-mapping-generation";
                    return res;
                }
            }
        }

        // Re-verify live OS virtual memory protection (detecting external VirtualProtect /
        // unmap / remap) and reconcile ScarlettReadOnlyPageGuard when protection changed
        // without triggering VEH. For differential readbacks, defer per-page PAGE_READONLY
        // checks to PlacedBufferReadback::Publish() so untouched read-only neighbors do
        // not suppress writable-prefix publication or mask ERROR_NOACCESS on written pages.
        UINT64 cursor = rawStart;
        UINT64 remaining = snapshot.spanBytes;
        auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
        while (remaining > 0ull) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!::VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(cursor)),
                                &mbi, sizeof(mbi))) {
                res.rejectKind = ReadbackRejectKind::Protect;
                res.rejectReason = "virtual-query-failed";
                return res;
            }
            const UINT64 segBase = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(mbi.BaseAddress));
            const UINT64 segEnd = segBase + mbi.RegionSize;
            const UINT64 granuleBase = cursor & ~65535ull;
            const UINT64 granuleEnd = (granuleBase <= ((std::numeric_limits<UINT64>::max)() - 65536ull))
                ? (granuleBase + 65536ull) : (std::numeric_limits<UINT64>::max)();
            const UINT64 boundEnd = (std::min)(segEnd, granuleEnd);
            if (boundEnd <= cursor) {
                res.rejectKind = ReadbackRejectKind::Protect;
                res.rejectReason = "virtual-query-empty-region";
                return res;
            }
            const UINT64 step = (std::min<UINT64>)(remaining, boundEnd - cursor);
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
                roGuard.DisarmRange(granuleBase, 65536ull);
                res.rejectKind = ReadbackRejectKind::Protect;
                res.rejectReason = "page-unmapped-or-noaccess";
                return res;
            }
            const DWORD baseProtect = mbi.Protect & 0xFFu;
            const bool isWritableNow =
                (baseProtect == PAGE_READWRITE || baseProtect == PAGE_EXECUTE_READWRITE);
            const auto roState = roGuard.QueryPageState(granuleBase);
            if (roState.armed && isWritableNow) {
                roGuard.DisarmRange(cursor, step);
                res.roGuardReconciled = true;
            } else if (!isWritableNow) {
                const DWORD allocProtect = mbi.AllocationProtect & 0xFFu;
                const bool readableNow =
                    (baseProtect == PAGE_READONLY || baseProtect == PAGE_EXECUTE_READ);
                const bool writableAlloc =
                    (allocProtect == PAGE_READWRITE || allocProtect == PAGE_EXECUTE_READWRITE);
                if (!(readableNow && writableAlloc && roState.OwnsProtection(mbi))) {
                    // An exact, direct-mapped differential publishes only changed bytes.
                    // Let Publish check those bytes so an untouched read-only neighbor
                    // does not suppress a valid delta. Leased writes use independent
                    // section views, and must not bypass the current VA protection here.
                    UINT64 directPfn = 0ull;
                    const bool canDefer =
                        snapshot.deferDirectReadOnlyCheckToPublish && baseProtect == PAGE_READONLY &&
                        api.query && api.write &&
                        api.query(cursor, cursor, static_cast<SIZE_T>(step), &directPfn) == 1 &&
                        directPfn != 0ull &&
                        (!HasWritableBufferBackingLayouts() || !snapshot.expectedNative ||
                            !GetWritableBufferBackingLayout(*snapshot.expectedNative));
                    if (!canDefer) {
                        res.rejectKind = ReadbackRejectKind::Protect;
                        res.rejectReason = "protection-not-writable";
                        return res;
                    }
                }
            }
            cursor += step;
            remaining -= step;
        }
    }

    res.valid = true;
    return res;
}

} // namespace pc_compat
