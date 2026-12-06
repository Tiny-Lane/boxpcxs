#include "scarlett_writable_buffer_publication.h"
#include "scarlett_writable_buffer_initialization.h"
#include "scarlett_writable_buffer_use.h"
#include "../scarlett_resource_proxy.h"
#include "../uma_upload/uma_upload_recorder.h"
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
            proxy->TitleRegistrationToken() != binding.token) return {};
        const auto matches = [&](const Projection& member) noexcept {
            return member.token == binding.token && member.titleBase == binding.baseAddress &&
                member.nativeOrigin == binding.nativeBaseOffset && member.logicalBytes == binding.backingBytes;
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

bool CanShareColdBacking(const ScarlettResource& proxy, const D3D12_RESOURCE_DESC& desc) noexcept
{
    const auto& planned = proxy.PlannedNativeDesc();
    const auto& heap = proxy.PlannedHeap();
    return proxy.MayMaterializeProjectedBuffer() && proxy.IsDefaultHeap() &&
        proxy.ActiveCpuAddress() == reinterpret_cast<const void*>(static_cast<UINT_PTR>(proxy.TitleAddress())) &&
        proxy.InitialState() == D3D12_RESOURCE_STATE_COMMON &&
        heap.Type == D3D12_HEAP_TYPE_DEFAULT && heap.CreationNodeMask == 1u &&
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
    const ScarlettResourceAddressRegistry::ResolvedEntry& binding) noexcept
{
    if (!binding.native || !binding.isProjectedBuffer || !binding.token) return {};
    const auto tag = ReadWritableBufferLayoutTag(*binding.native.Get());
    return tag ? tag->LeaseFor(binding) : nullptr;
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

std::shared_lock<SrwLock> LockWithoutWritableBufferBackings()
{
    auto& index = *WritableBufferLayouts();
    std::shared_lock lock(index.mutex);
    if (!index.byBacking.empty()) lock.unlock();
    return lock;
}

void CollectWritableBufferBackingIdentities(std::vector<const ID3D12Resource*>& backings)
{
    backings.clear();
    if (!HasWritableBufferBackingLayouts()) return;
    const auto& index = *WritableBufferLayouts();
    SrwSharedGuard lock(index.mutex);
    backings.reserve(index.byBacking.size());
    for (const auto& entry : index.byBacking) {
        backings.push_back(static_cast<const ID3D12Resource*>(entry.first));
    }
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
        !plan.physicalLayout || !plan.mappingGeneration || !plan.registryEpoch) return E_INVALIDARG;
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
    std::vector<ScarlettResourceAddressRegistry::ColdProjectedAttachment> attachments;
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
        projections.push_back({member.token, proxy.TitleAddress(), proxy.ScarlettDesc().Width, member.nativeOrigin});
    }

    Microsoft::WRL::ComPtr<WritableBufferLayoutTag> tag;
    tag.Attach(new (std::nothrow) WritableBufferLayoutTag(plan.physicalLayout, registry->RegistryId(),
        std::move(projections)));
    if (!tag) return E_OUTOFMEMORY;
    if (!tag->IndexBacking(initializedBacking)) return E_INVALIDARG;
    HRESULT hr = initializedBacking.SetPrivateDataInterface(kWritableBufferLayoutGuid, tag.Get());
    if (FAILED(hr)) return hr;
    hr = TrackWritableBufferUses(initializedBacking);
    if (FAILED(hr)) {
        static_cast<void>(initializedBacking.SetPrivateDataInterface(kWritableBufferLayoutGuid, nullptr));
        return hr;
    }
    const XMemCompatPhysicalLayoutLease* const layout = plan.physicalLayout.get();
    hr = registry->AttachProjectedFamily(attachments, &initializedBacking, desc,
        plan.registryEpoch, {&layout, 1u}, plan.mappingGeneration);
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
    const auto seed = std::find_if(plan.members.begin(), plan.members.end(), [&](const auto& member) {
        return member.binding.token == registration_.Token();
    });
    if (seed == plan.members.end() || seed->binding.hasNative || !plan.physicalLayout) return E_INVALIDARG;

    Microsoft::WRL::ComPtr<ID3D12Resource> backing;
    Microsoft::WRL::ComPtr<WritableBufferLayoutTag> tag;
    std::vector<mapped_identity::PhysicalLayoutLease> retained{plan.physicalLayout};
    std::vector<std::pair<UINT64, UINT64>> coverage;
    UINT64 nativeOrigin = 0ull;
    for (const auto& member : plan.members) {
        if (!member.binding.hasNative) continue;
        ScarlettResourceAddressRegistry::ResolvedEntry existing;
        if (!registry_->ResolveBufferRegistration(member.binding.token, existing) || !existing.native)
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        if (!existing.isProjectedBuffer || (backing && existing.native.Get() != backing.Get())) return S_FALSE;
        const bool memberAfterSeed = member.nativeOrigin >= seed->nativeOrigin;
        const UINT64 delta = memberAfterSeed ? member.nativeOrigin - seed->nativeOrigin :
            seed->nativeOrigin - member.nativeOrigin;
        if (memberAfterSeed ? delta > existing.nativeBaseOffset :
                delta > UINT64_MAX - existing.nativeBaseOffset) return S_FALSE;
        const UINT64 origin = memberAfterSeed ? existing.nativeBaseOffset - delta : existing.nativeBaseOffset + delta;
        if (!backing) {
            backing = existing.native;
            tag = ReadWritableBufferLayoutTag(*backing.Get());
            if (!tag || !CanShareColdBacking(*this, existing.desc)) return S_FALSE;
            nativeOrigin = origin;
        }
        if (origin != nativeOrigin) return S_FALSE;
        auto lease = tag->LeaseFor(existing);
        if (!lease) return S_FALSE;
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
    joined->projection = {registration_.Token(), window.startTitleVa, logicalBytes, nativeOrigin};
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

    struct JoinPublication {
        WritableBufferLayoutTag& tag;
        std::unique_ptr<WritableBufferLayoutTag::JoinedProjection>& projection;
    } publish{*tag.Get(), joined};
    const ScarlettResourceAddressRegistry::ColdProjectedAttachment attachment{&registration_, nativeOrigin};
    const HRESULT attach = registry_->AttachProjectedFamily({&attachment, 1u}, backing.Get(), desc,
        plan.registryEpoch, layouts, plan.mappingGeneration, [](void* context) noexcept {
            auto& join = *static_cast<JoinPublication*>(context);
            join.tag.PublishJoin(std::move(join.projection));
        }, &publish);
    if (FAILED(attach)) return attach;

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
    if (!uploader_) uploader_ = ScarlettUmaUploader::Create(device_.Get());
    if (!uploader_) return E_OUTOFMEMORY;
    Microsoft::WRL::ComPtr<ID3D12Resource> backing;
    hr = InitializeWritableBufferFamily(*device_.Get(), *uploader_, plan, expected, backing);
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

} // namespace pc_compat
