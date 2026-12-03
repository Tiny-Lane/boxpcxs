#pragma once

#include "../scarlett_vram_budget.h"
#include <new>
#include <utility>

namespace pc_compat {

// Charge the native allocation, not the number of title wrappers or VA
// bindings. The tag must never hold a reference to its owning D3D12 object.
class ScarlettBackingBudgetTag final : public IUnknown {
public:
    static HRESULT Attach(ID3D12Object* backing,
                          const std::shared_ptr<ScarlettVramBudget>& budget,
                          UINT64 bytes, bool isL1) noexcept
    {
        if (!backing || !budget || !bytes) return E_INVALIDARG;
        // Registration occurs at native allocation/wrapping time, not on the
        // draw/dispatch hot path. Serialize duplicate attachments.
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
            return tag->budget_.get() == budget.get() &&
                   tag->bytes_ == bytes && tag->isL1_ == isL1
                ? S_FALSE : E_INVALIDARG;
        }
        if (queryHr != DXGI_ERROR_NOT_FOUND) return queryHr;
        Microsoft::WRL::ComPtr<ScarlettBackingBudgetTag> tag;
        tag.Attach(new (std::nothrow) ScarlettBackingBudgetTag(budget, bytes, isL1));
        if (!tag) return E_OUTOFMEMORY;
        const HRESULT hr = backing->SetPrivateDataInterface(key, tag.Get());
        if (FAILED(hr)) return hr;
        budget->RecordUmaAlloc(bytes, isL1);
        tag->active_ = true;
        return S_OK;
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
    ScarlettBackingBudgetTag(std::shared_ptr<ScarlettVramBudget> budget,
                             UINT64 bytes, bool isL1) noexcept
        : budget_(std::move(budget)), bytes_(bytes), isL1_(isL1) {}
    ~ScarlettBackingBudgetTag() noexcept
    {
        if (active_) budget_->RecordUmaFree(bytes_, isL1_);
    }
    std::atomic<ULONG> refs_{1u};
    std::shared_ptr<ScarlettVramBudget> budget_;
    UINT64 bytes_ = 0;
    bool isL1_ = false;
    bool active_ = false;
};

} // namespace pc_compat
