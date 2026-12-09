#pragma once

#include "../common/srw_lock.h"

#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

namespace pc_compat {

inline constexpr GUID kScarlettDebugObjectNameW = {
    0x429b8c22u, 0x9188u, 0x4b0cu, {0x87u, 0x42u, 0xacu, 0xb0u, 0xbfu, 0x85u, 0xc2u, 0x00u}};

// Keep title metadata on the COM identity. A projected resource or cached PSO
// can share its native backing with another title object.
class ScarlettObjectPrivateData final {
public:
    HRESULT GetPrivateData(REFGUID guid, UINT* size, void* data) const noexcept
    {
        if (!size) return E_INVALIDARG;
        std::shared_ptr<const Entry> entry;
        {
            SrwSharedGuard guard(lock_);
            if (entries_) {
                const auto found = Find(*entries_, guid);
                if (found != entries_->cend()) entry = *found;
            }
        }
        if (!entry) {
            *size = 0u;
            return DXGI_ERROR_NOT_FOUND;
        }
        const UINT required = entry->iface ? static_cast<UINT>(sizeof(IUnknown*)) :
            static_cast<UINT>(entry->bytes.size());
        const UINT capacity = data ? *size : 0u;
        *size = required;
        if (!data) return S_OK;
        if (capacity < required) return DXGI_ERROR_MORE_DATA;
        if (auto* iface = entry->iface.Get()) {
            iface->AddRef();
            std::memcpy(data, &iface, sizeof(iface));
        } else {
            std::memcpy(data, entry->bytes.data(), required);
        }
        return S_OK;
    }

    HRESULT SetPrivateData(REFGUID guid, UINT size, const void* data) noexcept
    try {
        if (!size) return Store(guid, {});
        if (!data) return E_INVALIDARG;
        auto entry = std::make_shared<Entry>(guid);
        entry->bytes.resize(size);
        std::memcpy(entry->bytes.data(), data, size);
        return Store(guid, std::move(entry));
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }

    HRESULT SetPrivateDataInterface(REFGUID guid, const IUnknown* iface) noexcept
    try {
        if (!iface) return Store(guid, {});
        auto entry = std::make_shared<Entry>(guid);
        entry->iface = const_cast<IUnknown*>(iface);
        return Store(guid, std::move(entry));
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }

    HRESULT SetName(LPCWSTR name) noexcept
    {
        const size_t length = name ? std::wcslen(name) : 0u;
        if (length > (std::numeric_limits<UINT>::max)() / sizeof(wchar_t)) return E_INVALIDARG;
        return SetPrivateData(kScarlettDebugObjectNameW, static_cast<UINT>(length * sizeof(wchar_t)), name);
    }

    // The caller owns the name target for at least as long as the wrapper can
    // be called. Serialize publication with SetName to avoid replaying an older name.
    void AttachNameTarget(ID3D12Object& target) noexcept
    {
        SrwExclusiveGuard guard(lock_);
        nameTarget_ = &target;
        if (entries_) {
            const auto found = Find(*entries_, kScarlettDebugObjectNameW);
            if (found != entries_->cend()) ApplyName(*found);
        }
    }

private:
    struct Entry {
        explicit Entry(REFGUID key) noexcept : guid(key) {}
        GUID guid;
        std::vector<std::byte> bytes;
        Microsoft::WRL::ComPtr<IUnknown> iface;
    };
    using Entries = std::vector<std::shared_ptr<const Entry>>;

    static Entries::const_iterator Find(const Entries& entries, REFGUID guid) noexcept
    {
        return std::find_if(entries.cbegin(), entries.cend(),
            [&](const auto& entry) { return IsEqualGUID(entry->guid, guid); });
    }

    HRESULT Store(REFGUID guid, std::shared_ptr<const Entry> entry) noexcept
    try {
        // Release a replaced interface after leaving the lock. Get also takes
        // an entry snapshot so neither AddRef nor Release runs under the lock.
        std::shared_ptr<const Entry> replaced;
        {
            SrwExclusiveGuard guard(lock_);
            if (!entries_) {
                if (!entry) return S_OK;
                entries_ = std::make_unique<Entries>();
            }
            auto& entries = *entries_;
            const auto found = Find(entries, guid);
            if (found != entries.cend()) {
                auto slot = entries.begin() + (found - entries.cbegin());
                replaced = std::move(*slot);
                if (entry) {
                    *slot = entry;
                } else {
                    entries.erase(slot);
                }
            } else if (entry) {
                entries.push_back(entry);
            }
            if (nameTarget_ && IsEqualGUID(guid, kScarlettDebugObjectNameW)) ApplyName(entry);
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }

    void ApplyName(const std::shared_ptr<const Entry>& entry) const noexcept
    {
        // Only the diagnostic name crosses to the native object. Application
        // interfaces must be retained by exactly one title object.
        const bool hasName = entry && !entry->bytes.empty();
        static_cast<void>(nameTarget_->SetPrivateData(kScarlettDebugObjectNameW,
            hasName ? static_cast<UINT>(entry->bytes.size()) : 0u,
            hasName ? entry->bytes.data() : nullptr));
    }

    SrwLock lock_;
    std::unique_ptr<Entries> entries_;
    ID3D12Object* nameTarget_ = nullptr;
};

} // namespace pc_compat
