#pragma once

#include "../../common/pc_compat_config.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <new>

namespace pc_compat {

inline bool NativeAllocationTelemetryEnabled() noexcept
{
    // Preserve the launch flag used by the native backing diagnostics.
    static const bool enabled = ReadEnvBoolFlag(L"PC_COMPAT_D3D12_HWRT_MEMORY_TELEMETRY");
    return enabled;
}

struct NativeAllocationTotals {
    uint64_t liveCount;
    uint64_t liveBytes;
    uint64_t allocatedBytes;
    uint64_t releasedBytes;
};

class NativeAllocationCounters final {
public:
    NativeAllocationTotals Snapshot() const noexcept
    {
        // A release observed by this thread also publishes its original create.
        const uint64_t retiredBytes = releasedBytes_.load(std::memory_order_acquire);
        const uint64_t retiredCount = releasedCount_.load(std::memory_order_acquire);
        const uint64_t createdBytes = allocatedBytes_.load(std::memory_order_relaxed);
        const uint64_t createdCount = allocatedCount_.load(std::memory_order_relaxed);
        return {createdCount - retiredCount, createdBytes - retiredBytes, createdBytes, retiredBytes};
    }

private:
    friend class NativeAllocationTelemetryTag;

    std::atomic<uint64_t> allocatedCount_{0ull};
    std::atomic<uint64_t> releasedCount_{0ull};
    std::atomic<uint64_t> allocatedBytes_{0ull};
    std::atomic<uint64_t> releasedBytes_{0ull};
};

// Attach once to a newly committed resource before publishing it. Private data
// follows the native COM object through pool reuse and submission retirement.
// The tag holds no reference back to the resource or to a budget object.
class NativeAllocationTelemetryTag final : public IUnknown {
public:
    static void Attach(ID3D12Device& device, ID3D12Resource& resource, REFGUID key,
                       NativeAllocationCounters& counters, std::atomic<uint64_t>& failures) noexcept
    {
        if (!NativeAllocationTelemetryEnabled()) return;

        const auto desc = resource.GetDesc();
        const uint64_t bytes = device.GetResourceAllocationInfo(1u, 1u, &desc).SizeInBytes;
        if (bytes == 0ull || bytes == UINT64_MAX) {
            failures.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }

        Microsoft::WRL::ComPtr<NativeAllocationTelemetryTag> tag;
        tag.Attach(new (std::nothrow) NativeAllocationTelemetryTag(counters, bytes));
        if (!tag || FAILED(resource.SetPrivateDataInterface(key, tag.Get()))) {
            failures.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }

        counters.allocatedBytes_.fetch_add(bytes, std::memory_order_relaxed);
        counters.allocatedCount_.fetch_add(1ull, std::memory_order_relaxed);
        tag->attached_ = true;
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
        if (remaining == 0u) delete this;
        return remaining;
    }

private:
    NativeAllocationTelemetryTag(NativeAllocationCounters& counters, uint64_t bytes) noexcept
        : counters_(counters), bytes_(bytes) {}

    ~NativeAllocationTelemetryTag() noexcept
    {
        if (!attached_) return;
        counters_.releasedBytes_.fetch_add(bytes_, std::memory_order_release);
        counters_.releasedCount_.fetch_add(1ull, std::memory_order_release);
    }

    NativeAllocationCounters& counters_;
    uint64_t bytes_;
    std::atomic<ULONG> refs_{1u};
    bool attached_ = false;
};

} // namespace pc_compat
