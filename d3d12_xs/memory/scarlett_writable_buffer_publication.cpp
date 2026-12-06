#include "scarlett_writable_buffer_publication.h"
#include "scarlett_writable_buffer_initialization.h"
#include "../scarlett_resource_proxy.h"
#include "../uma_upload/uma_upload_recorder.h"

#include <algorithm>
#include <atomic>
#include <new>
#include <stdexcept>

namespace pc_compat {

namespace {

constexpr GUID kWritableBufferLayoutGuid{0x383a6f95u, 0xdb41u, 0x4ce6u,
    {0xaau, 0x28u, 0x85u, 0xf2u, 0x97u, 0x71u, 0xc3u, 0xe6u}};

class WritableBufferLayoutTag final : public IUnknown {
public:
    explicit WritableBufferLayoutTag(mapped_identity::PhysicalLayoutLease layout) noexcept
        : layout_(std::move(layout)) {}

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

private:
    std::atomic<ULONG> refs_{1u};
    const mapped_identity::PhysicalLayoutLease layout_;
};

bool CanShareColdBacking(const ScarlettResource& proxy, const D3D12_RESOURCE_DESC& desc) noexcept
{
    const auto& planned = proxy.PlannedNativeDesc();
    const auto& heap = proxy.PlannedHeap();
    return proxy.MayMaterializeProjectedBuffer() && proxy.IsDefaultHeap() &&
        proxy.InitialState() == D3D12_RESOURCE_STATE_COMMON &&
        heap.Type == D3D12_HEAP_TYPE_DEFAULT && heap.CreationNodeMask == 1u &&
        heap.VisibleNodeMask == 1u && planned.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        planned.Format == desc.Format && planned.Layout == desc.Layout && planned.Flags == desc.Flags;
}

} // namespace

mapped_identity::PhysicalLayoutLease GetWritableBufferBackingLayout(ID3D12Resource& backing) noexcept
{
    IUnknown* value = nullptr;
    UINT bytes = sizeof(value);
    if (FAILED(backing.GetPrivateData(kWritableBufferLayoutGuid, &bytes, &value)) ||
        bytes != sizeof(value) || !value) return {};
    Microsoft::WRL::ComPtr<IUnknown> keep;
    keep.Attach(value);
    return static_cast<const WritableBufferLayoutTag*>(value)->Lease();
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
    }

    Microsoft::WRL::ComPtr<WritableBufferLayoutTag> tag;
    tag.Attach(new (std::nothrow) WritableBufferLayoutTag(plan.physicalLayout));
    if (!tag) return E_OUTOFMEMORY;
    HRESULT hr = initializedBacking.SetPrivateDataInterface(kWritableBufferLayoutGuid, tag.Get());
    if (FAILED(hr)) return hr;
    hr = registry->AttachColdProjectedFamily(attachments, &initializedBacking, desc,
        plan.registryEpoch, *plan.physicalLayout, plan.mappingGeneration);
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
