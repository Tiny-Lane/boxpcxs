#pragma once

#include "pso_cache_formats.h"
#include "pso_cache_key.h"
#include "pso_cache_lifetime.h"
#include "pso_cache_shaders.h"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

namespace pc_compat {

// ---------------------------------------------------------------------------
// Per-Device Thread-Safe Generic Diagnostic PSO Cache
// ---------------------------------------------------------------------------
// IMPORTANT PROXY INVARIANT:
//   This cache ONLY stores immutable native Desktop ID3D12PipelineState* objects
//   produced by CreateGenericGraphicsReplacement. It NEVER caches or shares
//   title-facing proxy objects (such as GraphicsPipelineView). Callers using
//   GraphicsPipelineRegistry MUST wrap each returned native PSO in a fresh
//   GraphicsPipelineView so title-facing pointers, registrations, and lifetimes
//   are never aliased across calls.

class ScarlettDiagnosticPsoCache {
public:
    struct Config {
        size_t maxEntries = 512u;
        bool normalizeUnusedDsvFormat = true;
        bool normalizeUnsupportedRtvFormats = true;
    };

    struct LookupInfo {
        bool cacheHit = false;
        bool dsvNormalized = false;
        bool rtvFormatNormalized = false;
        bool concurrentMissMerged = false;
        uint64_t rootGeneration = 0;
    };

    struct Stats {
        uint64_t lookups = 0;
        uint64_t hits = 0;
        uint64_t misses = 0;
        uint64_t nativeCreated = 0;
        uint64_t concurrentMissMerged = 0;
        uint64_t dsvNormalizedCount = 0;
        uint64_t rtvNormalizedCount = 0;
        uint64_t evictionsOnCapacity = 0;
        uint64_t evictionsOnRootDestroy = 0;
        uint64_t rootSentinelsAttached = 0;
        uint64_t rootSentinelsDestroyed = 0;
        uint64_t failedClosed = 0;
        uint64_t emptyRootCreated = 0;
        uint64_t emptyRootReused = 0;
        size_t currentEntries = 0;
    };

    static std::shared_ptr<ScarlettDiagnosticPsoCache> Create(
        ID3D12Device* device,
        const Config& config = {}) noexcept
    {
        if (!device) {
            return nullptr;
        }
        Microsoft::WRL::ComPtr<IUnknown> deviceUnknown;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(deviceUnknown.GetAddressOf()))) || !deviceUnknown) {
            return nullptr;
        }
        try {
            auto cache = std::shared_ptr<ScarlettDiagnosticPsoCache>(
                new ScarlettDiagnosticPsoCache(deviceUnknown.Get(), config));
            return cache;
        } catch (...) {
            return nullptr;
        }
    }

    ~ScarlettDiagnosticPsoCache() noexcept
    {
        // Release cached native COM objects outside any lock.
        std::vector<Microsoft::WRL::ComPtr<ID3D12PipelineState>> drained;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> emptyRoot;
        if (state_) {
            {
                std::lock_guard lock(state_->cacheMutex);
                drained.reserve(state_->lru.size());
                for (auto& node : state_->lru) {
                    drained.push_back(std::move(node.pipeline));
                }
                state_->index.clear();
                state_->lru.clear();
            }
            {
                std::lock_guard lock(state_->emptyRootMutex);
                emptyRoot = std::move(state_->emptyRoot);
            }
        }
        drained.clear();
        emptyRoot.Reset();
    }

    ScarlettDiagnosticPsoCache(const ScarlettDiagnosticPsoCache&) = delete;
    ScarlettDiagnosticPsoCache& operator=(const ScarlettDiagnosticPsoCache&) = delete;

    // Reusable per-device empty root signature for DeserializeGraphicsPipelineStateX (0x1C8),
    // eliminating 10,000+ redundant SerializeVersionedRootSignature + CreateRootSignature calls.
    HRESULT GetOrCreateEmptyRootSignature(
        ID3D12Device* device,
        PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serializeFn,
        Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRoot) noexcept
    {
        outRoot.Reset();
        if (!device || !serializeFn || !state_) {
            RecordFailedClosed();
            return E_INVALIDARG;
        }
        const HRESULT devHr = diagnostic_pso_detail::VerifyDiagnosticCacheDevice(
            device, state_->deviceUnknown);
        if (FAILED(devHr)) {
            RecordFailedClosed();
            return devHr;
        }

        std::lock_guard lock(state_->emptyRootMutex);
        if (state_->emptyRoot) {
            outRoot = state_->emptyRoot;
            state_->emptyRootReused.fetch_add(1u, std::memory_order_relaxed);
            return S_OK;
        }

        D3D12_VERSIONED_ROOT_SIGNATURE_DESC emptyDesc{};
        emptyDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        Microsoft::WRL::ComPtr<ID3DBlob> rootBlob;
        const HRESULT serializeHr = serializeFn(&emptyDesc, rootBlob.GetAddressOf(), nullptr);
        if (FAILED(serializeHr) || !rootBlob) {
            RecordFailedClosed();
            return FAILED(serializeHr) ? serializeHr : E_FAIL;
        }

        Microsoft::WRL::ComPtr<ID3D12RootSignature> created;
        const HRESULT rootHr = device->CreateRootSignature(
            0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
            IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(rootHr) || !created) {
            RecordFailedClosed();
            return FAILED(rootHr) ? rootHr : E_FAIL;
        }

        state_->emptyRoot = created;
        outRoot = std::move(created);
        state_->emptyRootCreated.fetch_add(1u, std::memory_order_relaxed);
        return S_OK;
    }

    // Thread-safe cached factory around pc_compat::CreateGenericGraphicsReplacement.
    // Fails closed on null pointers, unsupported IID, invalid NumRenderTargets,
    // mismatched device, or any COM QueryInterface/GetDevice/PrivateData anomaly.
    HRESULT GetOrCreateGenericGraphics(
        ID3D12Device* device,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& originalDesc,
        REFIID iid,
        void** out,
        LookupInfo* outInfo = nullptr) noexcept
    {
        if (outInfo) {
            *outInfo = LookupInfo{};
        }
        if (!out) {
            RecordFailedClosed();
            return E_POINTER;
        }
        *out = nullptr;

        if (!state_ || !device || !originalDesc.pRootSignature) {
            RecordFailedClosed();
            return E_INVALIDARG;
        }
        if (!IsSupportedDiagnosticPipelineIid(iid)) {
            RecordFailedClosed();
            return E_NOINTERFACE;
        }
        if (originalDesc.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
            RecordFailedClosed();
            return E_INVALIDARG;
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC effectiveDesc = originalDesc;
        bool scarlettDsvMapped = false;
        if (state_->normalizeUnsupportedRtvFormats) {
            scarlettDsvMapped = NormalizeScarlettDiagnosticDsvFormat(effectiveDesc);
        }
        if (!IsValidDesktopPsoDsvFormat(effectiveDesc.DSVFormat)) {
            RecordFailedClosed();
            return E_INVALIDARG;
        }

        const HRESULT devHr = diagnostic_pso_detail::VerifyDiagnosticCacheDevice(
            device, state_->deviceUnknown);
        if (FAILED(devHr)) {
            RecordFailedClosed();
            return devHr;
        }

        Microsoft::WRL::ComPtr<IUnknown> rootUnknown;
        uint64_t rootGeneration = 0;
        const HRESULT rootHr = diagnostic_pso_detail::ResolveRootSignatureIdentity(
            state_, originalDesc.pRootSignature, rootUnknown, rootGeneration);
        if (FAILED(rootHr)) {
            RecordFailedClosed();
            return rootHr;
        }

        bool unusedDsvCleared = false;
        if (state_->normalizeUnusedDsvFormat) {
            unusedDsvCleared = NormalizeUnusedDiagnosticDsvFormat(effectiveDesc);
        }
        const bool dsvNormalized = scarlettDsvMapped || unusedDsvCleared;
        if (dsvNormalized) {
            state_->dsvNormalizedCount.fetch_add(1u, std::memory_order_relaxed);
        }

        bool rtvFormatNormalized = false;
        if (state_->normalizeUnsupportedRtvFormats) {
            rtvFormatNormalized = diagnostic_pso_detail::NormalizeDiagnosticRtvFormatsWithPredicate(
                effectiveDesc,
                [this, device](DXGI_FORMAT fmt) noexcept {
                    return IsRtvFormatSupportedCached(device, fmt);
                });
            if (rtvFormatNormalized) {
                state_->rtvNormalizedCount.fetch_add(1u, std::memory_order_relaxed);
            }
        }

        if (ComputeDiagnosticPsOutputSignatureMask(effectiveDesc) == 0u) {
            effectiveDesc.PS = {};
        }

        const auto key = diagnostic_pso_detail::BuildCanonicalKey(
            rootUnknown.Get(), rootGeneration, effectiveDesc);

        state_->lookups.fetch_add(1u, std::memory_order_relaxed);

        Microsoft::WRL::ComPtr<ID3D12PipelineState> hitPso;
        {
            std::lock_guard lock(state_->cacheMutex);
            const auto it = state_->index.find(key);
            if (it != state_->index.end()) {
                state_->lru.splice(state_->lru.begin(), state_->lru, it->second);
                hitPso = it->second->pipeline;
            }
        }

        if (hitPso) {
            const HRESULT qiHr = diagnostic_pso_detail::ExportDiagnosticPipelineInterface(
                hitPso.Get(), iid, out);
            if (FAILED(qiHr)) {
                RecordFailedClosed();
                return qiHr;
            }
            state_->hits.fetch_add(1u, std::memory_order_relaxed);
            if (outInfo) {
                outInfo->cacheHit = true;
                outInfo->dsvNormalized = dsvNormalized;
                outInfo->rtvFormatNormalized = rtvFormatNormalized;
                outInfo->rootGeneration = rootGeneration;
            }
            return S_OK;
        }

        state_->misses.fetch_add(1u, std::memory_order_relaxed);

        // Compile outside the cache mutex so concurrent hits never stall.
        Microsoft::WRL::ComPtr<ID3D12PipelineState> created;
        const HRESULT createHr = pc_compat::CreateDiagnosticGraphicsReplacement(
            device, effectiveDesc, IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(createHr) || !created) {
            RecordFailedClosed();
            return FAILED(createHr) ? createHr : E_FAIL;
        }

        // Verify the created PSO actually belongs to the same Desktop device.
        Microsoft::WRL::ComPtr<IUnknown> psoDevice;
        const HRESULT psoDevHr = created->GetDevice(IID_PPV_ARGS(psoDevice.GetAddressOf()));
        if (FAILED(psoDevHr) || psoDevice.Get() != state_->deviceUnknown) {
            RecordFailedClosed();
            return FAILED(psoDevHr) ? psoDevHr : E_UNEXPECTED;
        }

        Microsoft::WRL::ComPtr<ID3D12PipelineState> chosen = created;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> evicted;
        bool mergedConcurrent = false;

        try {
            std::lock_guard lock(state_->cacheMutex);
            const auto existing = state_->index.find(key);
            if (existing != state_->index.end()) {
                state_->lru.splice(state_->lru.begin(), state_->lru, existing->second);
                chosen = existing->second->pipeline;
                mergedConcurrent = true;
            } else if (state_->maxEntries > 0u) {
                if (state_->lru.size() >= state_->maxEntries) {
                    auto lastIt = std::prev(state_->lru.end());
                    state_->index.erase(lastIt->key);
                    evicted = std::move(lastIt->pipeline);
                    state_->lru.erase(lastIt);
                    state_->evictionsOnCapacity.fetch_add(1u, std::memory_order_relaxed);
                }
                state_->lru.push_front(CacheNode{key, created});
                state_->index.emplace(key, state_->lru.begin());
                state_->nativeCreated.fetch_add(1u, std::memory_order_relaxed);
            } else {
                state_->nativeCreated.fetch_add(1u, std::memory_order_relaxed);
            }
        } catch (const std::bad_alloc&) {
            // Fail closed on allocation failure instead of leaving inconsistent state.
            RecordFailedClosed();
            return E_OUTOFMEMORY;
        } catch (...) {
            RecordFailedClosed();
            return E_UNEXPECTED;
        }

        evicted.Reset(); // Destroy outside lock.
        if (mergedConcurrent) {
            state_->concurrentMissMerged.fetch_add(1u, std::memory_order_relaxed);
        }

        const HRESULT qiHr = diagnostic_pso_detail::ExportDiagnosticPipelineInterface(
            chosen.Get(), iid, out);
        if (FAILED(qiHr)) {
            RecordFailedClosed();
            return qiHr;
        }
        if (outInfo) {
            outInfo->cacheHit = false;
            outInfo->dsvNormalized = dsvNormalized;
            outInfo->rtvFormatNormalized = rtvFormatNormalized;
            outInfo->concurrentMissMerged = mergedConcurrent;
            outInfo->rootGeneration = rootGeneration;
        }
        return S_OK;
    }

    // Explicitly evicts all cached PSOs for a specific root signature (releasing
    // cached native PSO references outside the cache lock).
    void InvalidateRootSignature(ID3D12RootSignature* rootSig) noexcept
    {
        if (!state_ || !rootSig) {
            return;
        }
        Microsoft::WRL::ComPtr<IUnknown> rootUnknown;
        if (FAILED(rootSig->QueryInterface(IID_PPV_ARGS(rootUnknown.GetAddressOf()))) || !rootUnknown) {
            return;
        }
        state_->EvictRootSignatureByAddress(rootUnknown.Get());
    }

    // Clears all cached native PSOs (releasing them outside the cache lock).
    void Clear() noexcept
    {
        if (!state_) {
            return;
        }
        std::vector<Microsoft::WRL::ComPtr<ID3D12PipelineState>> drained;
        {
            std::lock_guard lock(state_->cacheMutex);
            drained.reserve(state_->lru.size());
            for (auto& node : state_->lru) {
                drained.push_back(std::move(node.pipeline));
            }
            state_->index.clear();
            state_->lru.clear();
        }
        drained.clear();
    }

    Stats GetStats() const noexcept
    {
        Stats stats{};
        if (!state_) {
            return stats;
        }
        stats.lookups = state_->lookups.load(std::memory_order_relaxed);
        stats.hits = state_->hits.load(std::memory_order_relaxed);
        stats.misses = state_->misses.load(std::memory_order_relaxed);
        stats.nativeCreated = state_->nativeCreated.load(std::memory_order_relaxed);
        stats.concurrentMissMerged = state_->concurrentMissMerged.load(std::memory_order_relaxed);
        stats.dsvNormalizedCount = state_->dsvNormalizedCount.load(std::memory_order_relaxed);
        stats.rtvNormalizedCount = state_->rtvNormalizedCount.load(std::memory_order_relaxed);
        stats.evictionsOnCapacity = state_->evictionsOnCapacity.load(std::memory_order_relaxed);
        stats.evictionsOnRootDestroy = state_->evictionsOnRootDestroy.load(std::memory_order_relaxed);
        stats.rootSentinelsAttached = state_->rootSentinelsAttached.load(std::memory_order_relaxed);
        stats.rootSentinelsDestroyed = state_->rootSentinelsDestroyed.load(std::memory_order_relaxed);
        stats.failedClosed = state_->failedClosed.load(std::memory_order_relaxed);
        stats.emptyRootCreated = state_->emptyRootCreated.load(std::memory_order_relaxed);
        stats.emptyRootReused = state_->emptyRootReused.load(std::memory_order_relaxed);
        {
            std::lock_guard lock(state_->cacheMutex);
            stats.currentEntries = state_->lru.size();
        }
        return stats;
    }

private:
    using CacheNode = diagnostic_pso_detail::DiagnosticPsoCacheNode;
    using SharedState = diagnostic_pso_detail::DiagnosticPsoCacheState;

    ScarlettDiagnosticPsoCache(const void* deviceUnknown, const Config& config)
        : state_(std::make_shared<SharedState>())
    {
        static std::atomic<uint64_t> sNextCacheInstanceId{1u};
        state_->deviceUnknown = deviceUnknown;
        state_->cacheInstanceId = sNextCacheInstanceId.fetch_add(1u, std::memory_order_relaxed);
        state_->sentinelGuid = diagnostic_pso_detail::MakeCacheScopedGuid(state_->cacheInstanceId);
        state_->maxEntries = config.maxEntries;
        state_->normalizeUnusedDsvFormat = config.normalizeUnusedDsvFormat;
        state_->normalizeUnsupportedRtvFormats = config.normalizeUnsupportedRtvFormats;
    }

    bool IsRtvFormatSupportedCached(ID3D12Device* device, DXGI_FORMAT format) const noexcept
    {
        const UINT raw = static_cast<UINT>(format);
        if (raw == 0u || raw >= state_->rtvFormatSupportCache_.size()) {
            return false;
        }
        const uint8_t cached = state_->rtvFormatSupportCache_[raw].load(std::memory_order_acquire);
        if (cached != 0u) {
            return cached == 2u;
        }
        std::lock_guard lock(state_->formatSupportMutex);
        const uint8_t rechecked = state_->rtvFormatSupportCache_[raw].load(std::memory_order_relaxed);
        if (rechecked != 0u) {
            return rechecked == 2u;
        }
        const bool supported = diagnostic_pso_detail::QueryDesktopRtvFormatSupport(device, format);
        state_->rtvFormatSupportCache_[raw].store(supported ? 2u : 1u, std::memory_order_release);
        return supported;
    }

    void RecordFailedClosed() const noexcept
    {
        if (state_) {
            state_->failedClosed.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    std::shared_ptr<SharedState> state_;
};

} // namespace pc_compat
