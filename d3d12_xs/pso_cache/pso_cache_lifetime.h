#pragma once

#include "pso_cache_key.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat {
namespace diagnostic_pso_detail {

struct DiagnosticPsoCacheNode {
    CanonicalGenericGraphicsKey key;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
};

struct DiagnosticPsoCacheState {
    const void* deviceUnknown = nullptr;
    uint64_t cacheInstanceId = 0;
    GUID sentinelGuid{};
    size_t maxEntries = 512u;
    bool normalizeUnusedDsvFormat = true;
    bool normalizeUnsupportedRtvFormats = true;

    std::atomic<uint64_t> nextRootGeneration{0u};

    std::mutex sentinelMutex;
    std::mutex emptyRootMutex;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> emptyRoot;

    mutable std::mutex formatSupportMutex;
    // Per-format RTV support memoization (0=unknown, 1=unsupported, 2=supported)
    // so CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT) runs at most once per format.
    std::array<std::atomic<uint8_t>, 256> rtvFormatSupportCache_{};

    mutable std::mutex cacheMutex;
    std::list<DiagnosticPsoCacheNode> lru;
    std::unordered_map<
        CanonicalGenericGraphicsKey,
        std::list<DiagnosticPsoCacheNode>::iterator,
        CanonicalGenericGraphicsKeyHash>
        index;

    std::atomic<uint64_t> lookups{0u};
    std::atomic<uint64_t> hits{0u};
    std::atomic<uint64_t> misses{0u};
    std::atomic<uint64_t> nativeCreated{0u};
    std::atomic<uint64_t> concurrentMissMerged{0u};
    std::atomic<uint64_t> dsvNormalizedCount{0u};
    std::atomic<uint64_t> rtvNormalizedCount{0u};
    std::atomic<uint64_t> evictionsOnCapacity{0u};
    std::atomic<uint64_t> evictionsOnRootDestroy{0u};
    std::atomic<uint64_t> rootSentinelsAttached{0u};
    std::atomic<uint64_t> rootSentinelsDestroyed{0u};
    std::atomic<uint64_t> failedClosed{0u};
    std::atomic<uint64_t> emptyRootCreated{0u};
    std::atomic<uint64_t> emptyRootReused{0u};

    void EvictRootSignature(const void* rootUnknown, uint64_t rootGeneration) noexcept
    {
        std::vector<Microsoft::WRL::ComPtr<ID3D12PipelineState>> removed;
        const auto targetAddr = reinterpret_cast<std::uintptr_t>(rootUnknown);
        {
            std::lock_guard lock(cacheMutex);
            for (auto it = lru.begin(); it != lru.end();) {
                if (it->key.rootUnknown == targetAddr && it->key.rootGeneration == rootGeneration) {
                    index.erase(it->key);
                    try {
                        removed.push_back(std::move(it->pipeline));
                    } catch (...) {
                        // If vector growth fails, still erase entry; pipeline will release here.
                    }
                    it = lru.erase(it);
                    evictionsOnRootDestroy.fetch_add(1u, std::memory_order_relaxed);
                } else {
                    ++it;
                }
            }
        }
        // Destroy native PSO references outside cacheMutex.
        removed.clear();
    }

    void EvictRootSignatureByAddress(const void* rootUnknown) noexcept
    {
        std::vector<Microsoft::WRL::ComPtr<ID3D12PipelineState>> removed;
        const auto targetAddr = reinterpret_cast<std::uintptr_t>(rootUnknown);
        {
            std::lock_guard lock(cacheMutex);
            for (auto it = lru.begin(); it != lru.end();) {
                if (it->key.rootUnknown == targetAddr) {
                    index.erase(it->key);
                    try {
                        removed.push_back(std::move(it->pipeline));
                    } catch (...) {
                    }
                    it = lru.erase(it);
                } else {
                    ++it;
                }
            }
        }
        removed.clear();
    }
};

// COM private-data lifetime sentinel attached to each live ID3D12RootSignature.
// Holds only a std::weak_ptr<DiagnosticPsoCacheState> (never cycles with the cache or root sig).
// When D3D12 destroys the root signature, this object's Release() hits 0 and
// evicts every cached PSO bound to (rootUnknown, generation) before pointer reuse.
class RootSignatureLifetimeSentinel final : public IUnknown {
public:
    RootSignatureLifetimeSentinel(
        std::weak_ptr<DiagnosticPsoCacheState> state,
        uint64_t cacheInstanceId,
        const void* rootUnknown,
        uint64_t generation) noexcept
        : state_(std::move(state)),
          cacheInstanceId_(cacheInstanceId),
          rootUnknown_(rootUnknown),
          generation_(generation)
    {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (IsEqualIID(iid, __uuidof(IUnknown)) ||
            IsEqualIID(iid, kRootSignatureSentinelIid)) {
            *out = this;
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) {
            delete this;
        }
        return remaining;
    }

    uint64_t CacheInstanceId() const noexcept { return cacheInstanceId_; }
    const void* RootUnknown() const noexcept { return rootUnknown_; }
    uint64_t Generation() const noexcept { return generation_; }
    ULONG RefCount() const noexcept { return refs_.load(std::memory_order_acquire); }

private:
    ~RootSignatureLifetimeSentinel() noexcept
    {
        if (auto locked = state_.lock()) {
            locked->rootSentinelsDestroyed.fetch_add(1u, std::memory_order_relaxed);
            locked->EvictRootSignature(rootUnknown_, generation_);
        }
    }

    std::atomic<ULONG> refs_{1u};
    std::weak_ptr<DiagnosticPsoCacheState> state_;
    uint64_t cacheInstanceId_ = 0;
    const void* rootUnknown_ = nullptr;
    uint64_t generation_ = 0;
};

inline HRESULT VerifyDiagnosticCacheDevice(
    ID3D12Device* device,
    const void* expectedDeviceUnknown) noexcept
{
    Microsoft::WRL::ComPtr<IUnknown> callerUnknown;
    const HRESULT hr = device->QueryInterface(IID_PPV_ARGS(callerUnknown.GetAddressOf()));
    if (FAILED(hr) || !callerUnknown) {
        return FAILED(hr) ? hr : E_UNEXPECTED;
    }
    return callerUnknown.Get() == expectedDeviceUnknown ? S_OK : E_INVALIDARG;
}

inline HRESULT ExportDiagnosticPipelineInterface(
    ID3D12PipelineState* pipeline,
    REFIID iid,
    void** out) noexcept
{
    if (!pipeline || !out) {
        return E_INVALIDARG;
    }
    *out = nullptr;
    const HRESULT hr = pipeline->QueryInterface(iid, out);
    if (FAILED(hr)) {
        *out = nullptr;
        return hr;
    }
    if (!*out) {
        return E_UNEXPECTED;
    }
    return S_OK;
}

inline HRESULT ResolveRootSignatureIdentity(
    const std::shared_ptr<DiagnosticPsoCacheState>& state,
    ID3D12RootSignature* rootSig,
    Microsoft::WRL::ComPtr<IUnknown>& outRootUnknown,
    uint64_t& outGeneration) noexcept
{
    outRootUnknown.Reset();
    outGeneration = 0;

    Microsoft::WRL::ComPtr<IUnknown> rootDevice;
    HRESULT hr = rootSig->GetDevice(IID_PPV_ARGS(rootDevice.GetAddressOf()));
    if (FAILED(hr) || !rootDevice) {
        return FAILED(hr) ? hr : E_UNEXPECTED;
    }
    if (rootDevice.Get() != state->deviceUnknown) {
        return E_INVALIDARG;
    }

    hr = rootSig->QueryInterface(IID_PPV_ARGS(outRootUnknown.GetAddressOf()));
    if (FAILED(hr) || !outRootUnknown) {
        return FAILED(hr) ? hr : E_UNEXPECTED;
    }

    std::lock_guard lock(state->sentinelMutex);

    IUnknown* rawPrivate = nullptr;
    UINT dataSize = sizeof(rawPrivate);
    hr = rootSig->GetPrivateData(state->sentinelGuid, &dataSize, &rawPrivate);
    if (SUCCEEDED(hr)) {
        Microsoft::WRL::ComPtr<IUnknown> heldPrivate;
        heldPrivate.Attach(rawPrivate); // GetPrivateData AddRef'd interface pointer.
        if (dataSize != sizeof(rawPrivate) || !heldPrivate) {
            return E_UNEXPECTED;
        }
        void* rawSentinel = nullptr;
        const HRESULT qiHr = heldPrivate->QueryInterface(kRootSignatureSentinelIid, &rawSentinel);
        if (FAILED(qiHr) || !rawSentinel) {
            return E_UNEXPECTED;
        }
        Microsoft::WRL::ComPtr<RootSignatureLifetimeSentinel> sentinel;
        sentinel.Attach(static_cast<RootSignatureLifetimeSentinel*>(rawSentinel));
        if (sentinel->CacheInstanceId() != state->cacheInstanceId ||
            sentinel->RootUnknown() != outRootUnknown.Get()) {
            return E_UNEXPECTED;
        }
        outGeneration = sentinel->Generation();
        return S_OK;
    }

    if (hr != DXGI_ERROR_NOT_FOUND) {
        return hr;
    }

    const uint64_t generation = state->nextRootGeneration.fetch_add(1u, std::memory_order_relaxed) + 1u;
    Microsoft::WRL::ComPtr<RootSignatureLifetimeSentinel> sentinel;
    sentinel.Attach(new (std::nothrow) RootSignatureLifetimeSentinel(
        state, state->cacheInstanceId, outRootUnknown.Get(), generation));
    if (!sentinel) {
        return E_OUTOFMEMORY;
    }

    hr = rootSig->SetPrivateDataInterface(state->sentinelGuid, sentinel.Get());
    if (FAILED(hr)) {
        return hr;
    }
    // Fail closed if a non-standard/mock root signature did not retain the sentinel.
    if (sentinel->RefCount() < 2u) {
        return E_UNEXPECTED;
    }

    state->rootSentinelsAttached.fetch_add(1u, std::memory_order_relaxed);
    outGeneration = generation;
    return S_OK;
}

} // namespace diagnostic_pso_detail
} // namespace pc_compat
