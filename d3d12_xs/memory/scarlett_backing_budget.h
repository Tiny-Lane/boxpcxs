#pragma once

#include "../scarlett_gpu_written_tracker.h"
#include "../scarlett_vram_budget.h"
#include <new>
#include <utility>

namespace pc_compat {

// One lifetime tag per native allocation. Budget and pointer-keyed ownership
// metadata retire with the backing, not with a title proxy or VA binding.
// Never retain the owning D3D12 object from its private-data tag.
class ScarlettBackingBudgetTag final : public IUnknown {
public:
    using RetireResourceFn = void (*)(void*, ID3D12Resource*) noexcept;

    static HRESULT Attach(ID3D12Object* backing,
                          const std::shared_ptr<ScarlettVramBudget>& budget,
                          UINT64 bytes, bool isL1) noexcept
    {
        if (!budget || !bytes) return E_INVALIDARG;
        return AttachImpl(backing, budget, bytes, isL1, nullptr, {}, nullptr);
    }

    // Internal GPU buffers use the same lifetime tag but a separate budget bucket.
    static HRESULT AttachInternalL1(ID3D12Object* backing,
                                    const std::shared_ptr<ScarlettVramBudget>& budget,
                                    UINT64 bytes) noexcept
    {
        if (!budget || !bytes) return E_INVALIDARG;
        return AttachImpl(backing, budget, bytes, true, nullptr, {}, nullptr, true);
    }

    // Placed and imported resources may carry a native retirement callback
    // without a separate allocation charge (their heap owns that charge).
    static HRESULT AttachResource(ID3D12Resource* resource,
                                  const std::shared_ptr<ScarlettVramBudget>& budget,
                                  UINT64 bytes, bool isL1,
                                  std::shared_ptr<void> retireOwner,
                                  RetireResourceFn retireFn) noexcept
    {
        if (!resource || !retireFn || (bytes && !budget)) return E_INVALIDARG;
        return AttachImpl(resource, budget, bytes, isL1, resource,
                          std::move(retireOwner), retireFn);
    }

    // Attach before publishing an internal native allocation that can be a GPU
    // writer. Its pool owns budget accounting and may release its reference
    // before a recorded or in-flight command list releases the native object.
    static HRESULT AttachGpuWriteTracking(ID3D12Resource* resource) noexcept
    {
        return AttachResource(resource, {}, 0ull, false, {},
            +[](void*, ID3D12Resource* native) noexcept {
                GpuWrittenResourceTracker::Instance().RetireNativeResource(native);
            });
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
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (!remaining) delete this;
        return remaining;
    }

private:
    static HRESULT AttachImpl(ID3D12Object* backing,
                              const std::shared_ptr<ScarlettVramBudget>& budget,
                              UINT64 bytes, bool isL1,
                              ID3D12Resource* resource,
                              std::shared_ptr<void> retireOwner,
                              RetireResourceFn retireFn, bool internal = false) noexcept
    {
        if (!backing) return E_INVALIDARG;
        // This lock covers allocation/wrapping only, never GPU command recording.
        static std::mutex attachMutex;
        std::lock_guard lock(attachMutex);
        constexpr GUID key{0x7a4e91c3u, 0x2f61u, 0x4b8du,
            {0x91u, 0x5cu, 0x38u, 0x6au, 0x0du, 0xe4u, 0x72u, 0x1bu}};
        IUnknown* existing = nullptr;
        UINT size = sizeof(existing);
        const HRESULT queryHr = backing->GetPrivateData(key, &size, &existing);
        if (SUCCEEDED(queryHr)) {
            if (!existing || size != sizeof(existing)) return E_UNEXPECTED;
            Microsoft::WRL::ComPtr<IUnknown> keep;
            keep.Attach(existing);
            const auto* tag = static_cast<const ScarlettBackingBudgetTag*>(existing);
            const bool sameCharge = tag->budget_.get() == budget.get() &&
                tag->bytes_ == bytes && tag->isL1_ == isL1 && tag->internal_ == internal;
            const bool unchargedAlias = resource && bytes == 0;
            return (sameCharge || unchargedAlias) && tag->resource_ == resource &&
                   tag->retireOwner_.get() == retireOwner.get() &&
                   tag->retireFn_ == retireFn ? S_FALSE : E_INVALIDARG;
        }
        if (queryHr != DXGI_ERROR_NOT_FOUND) return queryHr;
        Microsoft::WRL::ComPtr<ScarlettBackingBudgetTag> tag;
        tag.Attach(new (std::nothrow) ScarlettBackingBudgetTag(
            budget, bytes, isL1, resource, std::move(retireOwner), retireFn, internal));
        if (!tag) return E_OUTOFMEMORY;
        const HRESULT hr = backing->SetPrivateDataInterface(key, tag.Get());
        if (FAILED(hr)) return hr;
        if (bytes) {
            if (internal) budget->RecordInternalL1Alloc(bytes);
            else budget->RecordUmaAlloc(bytes, isL1);
        }
        tag->active_ = true;
        return S_OK;
    }

    ScarlettBackingBudgetTag(std::shared_ptr<ScarlettVramBudget> budget,
                             UINT64 bytes, bool isL1, ID3D12Resource* resource,
                             std::shared_ptr<void> retireOwner, RetireResourceFn retireFn,
                             bool internal) noexcept
        : budget_(std::move(budget)), bytes_(bytes), isL1_(isL1), internal_(internal),
          resource_(resource), retireOwner_(std::move(retireOwner)), retireFn_(retireFn) {}
    ~ScarlettBackingBudgetTag() noexcept
    {
        if (!active_) return;
        // The callback may use the resource pointer as an identity only:
        // the native object is already being destroyed.
        if (retireFn_) retireFn_(retireOwner_.get(), resource_);
        if (bytes_) {
            if (internal_) budget_->RecordInternalL1Free(bytes_);
            else budget_->RecordUmaFree(bytes_, isL1_);
        }
    }
    std::atomic<ULONG> refs_{1u};
    std::shared_ptr<ScarlettVramBudget> budget_;
    UINT64 bytes_ = 0;
    bool isL1_ = false;
    bool internal_ = false;
    bool active_ = false;
    ID3D12Resource* resource_ = nullptr;
    std::shared_ptr<void> retireOwner_;
    RetireResourceFn retireFn_ = nullptr;
};

} // namespace pc_compat
