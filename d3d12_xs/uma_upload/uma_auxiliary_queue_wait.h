#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include "../../common/srw_lock.h"
#include "../scarlett_fence_wait.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <new>
#include <unordered_map>
#include <vector>

namespace pc_compat::uma_upload {

enum ProducerDomain : uint32_t {
    kDomainNone           = 0u,
    kDomainGeometryBuffer = 1u << 0u,
    kDomainTexture        = 1u << 1u,
    kDomainAll            = kDomainGeometryBuffer | kDomainTexture,
};

using AuxiliaryQueueWaitFn = HRESULT (*)(ID3D12CommandQueue* consumerQueue) noexcept;

enum class UploadWaitCallSite : uint8_t {
    Unspecified       = 0u,
    ExecutePending    = 1u,
    ExecuteCrossUma   = 2u,
    PresentPending    = 3u,
    AuxiliaryInternal = 4u,
};

struct ConsumerResourceWaitFilter {
    const ID3D12Resource* const* sortedResources = nullptr;
    size_t resourceCount = 0u;
    uint32_t domainMask = kDomainAll;
    UploadWaitCallSite callSite = UploadWaitCallSite::Unspecified;
    bool provenComplete = false;
    // Set true when the calling consumer holds strong COM references to every
    // resource in sortedResources for the duration of the wait call.
    bool callerHoldsStrongRefs = false;

    [[nodiscard]] bool CanNarrowToResources() const noexcept
    {
        return provenComplete && (resourceCount == 0u || sortedResources != nullptr);
    }

    [[nodiscard]] bool Contains(const ID3D12Resource* res) const noexcept
    {
        if (!res) return false;
        if (!provenComplete) return true; // Fail-closed
        if (resourceCount == 0u || !sortedResources) return false;
        if (resourceCount <= 16u) {
            for (size_t i = 0u; i < resourceCount; ++i) {
                if (sortedResources[i] == res) return true;
            }
            return false;
        }
        return std::binary_search(
            sortedResources, sortedResources + resourceCount, res, std::less<const ID3D12Resource*>{});
    }
};

using AuxiliaryQueueWaitFilteredFn = HRESULT (*)(
    ID3D12CommandQueue* consumerQueue,
    const ConsumerResourceWaitFilter* filter) noexcept;

using AsyncSubmitNotifyFn = void (*)() noexcept;

// A failed Signal can follow a successful Execute. Only a completed marker on
// the same queue proves that the submitted recording and its leases can retire.
inline HRESULT DrainSubmittedTextureUploads(
    ID3D12CommandQueue* queue, ID3D12Fence* fence, ID3D12Device* device, UINT64 target,
    std::atomic<UINT64>& submitted, DWORD timeoutMs,
    HRESULT (*signal)(ID3D12CommandQueue*, ID3D12Fence*, UINT64) noexcept) noexcept
{
    if (target == 0ull) return S_OK;
    const HRESULT progress = CheckFenceProgress(fence, target, device);
    if (progress != S_FALSE) return progress;
    if (submitted.load(std::memory_order_relaxed) < target) {
        if (!queue) return E_UNEXPECTED;
        const HRESULT hr = signal(queue, fence, target);
        if (FAILED(hr)) return hr;
        submitted.store(target, std::memory_order_release);
    }
    return WaitForFenceProgress(fence, target, timeoutMs, device);
}

inline bool TextureUploadDeviceRemoved(ID3D12Fence* fence, ID3D12Device* device) noexcept
{
    return (fence && fence->GetCompletedValue() == UINT64_MAX) ||
        (device && FAILED(device->GetDeviceRemovedReason()));
}

// Snapshot of an active consumer queue fence point (C04): allows auxiliary copy/unmap
// queues to defer tile unmaps or retirements until in-flight Graphics/Compute readers
// finish, or to insert an explicit copyQueue->Wait before an immediate tile remap.
struct ConsumerQueueFencePoint {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 value = 0ull;
};

// A fresh collection may omit a formerly active queue. Keep the highest
// known watermark for each previously observed fence until it completes.
inline bool RetainEarlierConsumerFencePoints(
    std::vector<ConsumerQueueFencePoint>& fresh,
    const std::vector<ConsumerQueueFencePoint>& earlier)
{
    bool unchanged = true;
    for (const auto& point : earlier) {
        if (!point.fence || point.value == 0ull) continue;
        const auto it = std::find_if(fresh.begin(), fresh.end(), [&](const auto& candidate) {
            return candidate.fence.Get() == point.fence.Get();
        });
        if (it == fresh.end()) {
            fresh.push_back(point);
            unchanged = false;
        } else if (it->value < point.value) {
            it->value = point.value;
            unchanged = false;
        }
    }
    return unchanged;
}

using ConsumerQueueFenceProviderFn = void (*)(
    ID3D12Device* device,
    std::vector<ConsumerQueueFencePoint>& outFences) noexcept;

// Returning false means this collection is incomplete; outFences must not be used as a complete dependency set.
using ConsumerQueueFenceProviderFnEx = bool (*)(
    ID3D12Device* device,
    std::vector<ConsumerQueueFencePoint>& outFences) noexcept;

// Consumer fence snapshot tri-state: Complete means collection complete (the set may be empty),
// Empty means no provider is registered, and Failed means null device or incomplete collection.
enum class ConsumerFenceSnapshotStatus : uint8_t {
    Complete,
    Empty,
    Failed,
};

struct AuxiliaryQueueWaitStats {
    UINT64 gpuWaitsIssued = 0ull;
    UINT64 gpuWaitsDedupSkipped = 0ull;
    UINT64 gpuWaitsCompletedSkipped = 0ull;
    UINT64 domainFilteredSkips = 0ull;
    UINT64 narrowedDisjointSkips = 0ull;
    UINT64 narrowedSubTailWaits = 0ull;
    UINT64 tailFallbackWaits = 0ull;
    UINT64 narrowedFenceGapTotal = 0ull;
    UINT64 provenWaitedTargetsMarked = 0ull;
    UINT64 provenWaitedPrefixSplits = 0ull;
    UINT64 execPendingCalls = 0ull;
    UINT64 execPendingNarrowed = 0ull;
    UINT64 execPendingIssued = 0ull;
    UINT64 execCrossUmaCalls = 0ull;
    UINT64 execCrossUmaNarrowed = 0ull;
    UINT64 execCrossUmaIssued = 0ull;
    UINT64 presentPendingCalls = 0ull;
    UINT64 presentPendingNarrowed = 0ull;
    UINT64 presentPendingIssued = 0ull;
};

// Process-wide fan-out registry for auxiliary GPU queues (async neutral-gray
// uploads, on-card CopyTextureRegion mip transitions, sparse buffer tile
// mappings), consumer-queue fence snapshots (C04), and per-(consumerQueue,
// producerFence) high-water GPU wait deduplication (P06 / R07).
class UmaAuxiliaryQueueWaitRegistry final {
public:
    static constexpr size_t kMaxListeners = 16u;
    static constexpr size_t kMaxDedupEntries = 128u;
    static constexpr size_t kMaxProvenWaitedResources = 128u;

    static UmaAuxiliaryQueueWaitRegistry& Instance() noexcept
    {
        static auto* s_inst = new UmaAuxiliaryQueueWaitRegistry();
        return *s_inst;
    }

    bool RegisterAuxiliaryQueueWait(
        AuxiliaryQueueWaitFn fn,
        uint32_t domainMask = kDomainAll,
        AuxiliaryQueueWaitFilteredFn filteredFn = nullptr) noexcept
    {
        if (!fn) return false;
        const uint32_t effectiveDomain = (domainMask == kDomainNone) ? kDomainAll : domainMask;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < waitCount_; ++i) {
            if (waitFns_[i] == fn) {
                waitDomains_[i] = effectiveDomain;
                waitFilteredFns_[i] = filteredFn;
                return true;
            }
        }
        if (waitCount_ >= kMaxListeners) return false;
        waitFns_[waitCount_] = fn;
        waitFilteredFns_[waitCount_] = filteredFn;
        waitDomains_[waitCount_] = effectiveDomain;
        ++waitCount_;
        waitCountAtomic_.store(waitCount_, std::memory_order_release);
        return true;
    }

    void UnregisterAuxiliaryQueueWait(AuxiliaryQueueWaitFn fn) noexcept
    {
        if (!fn) return;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < waitCount_; ++i) {
            if (waitFns_[i] == fn) {
                waitFns_[i] = waitFns_[waitCount_ - 1u];
                waitFilteredFns_[i] = waitFilteredFns_[waitCount_ - 1u];
                waitDomains_[i] = waitDomains_[waitCount_ - 1u];
                waitFns_[waitCount_ - 1u] = nullptr;
                waitFilteredFns_[waitCount_ - 1u] = nullptr;
                waitDomains_[waitCount_ - 1u] = kDomainNone;
                --waitCount_;
                waitCountAtomic_.store(waitCount_, std::memory_order_release);
                return;
            }
        }
    }

    bool RegisterAsyncSubmitNotify(AsyncSubmitNotifyFn fn) noexcept
    {
        if (!fn) return false;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < submitCount_; ++i) {
            if (submitFns_[i] == fn) return true;
        }
        if (submitCount_ >= kMaxListeners) return false;
        submitFns_[submitCount_++] = fn;
        submitCountAtomic_.store(submitCount_, std::memory_order_release);
        return true;
    }

    void UnregisterAsyncSubmitNotify(AsyncSubmitNotifyFn fn) noexcept
    {
        if (!fn) return;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < submitCount_; ++i) {
            if (submitFns_[i] == fn) {
                submitFns_[i] = submitFns_[submitCount_ - 1u];
                submitFns_[submitCount_ - 1u] = nullptr;
                --submitCount_;
                submitCountAtomic_.store(submitCount_, std::memory_order_release);
                return;
            }
        }
    }

    bool RegisterConsumerQueueFenceProvider(ConsumerQueueFenceProviderFn fn) noexcept
    {
        if (!fn) return false;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < consumerFenceCount_; ++i) {
            if (consumerFenceFns_[i].legacyFn == fn) return true;
        }
        if (consumerFenceCount_ >= kMaxListeners) return false;
        consumerFenceFns_[consumerFenceCount_++] = ConsumerFenceProviderEntry{fn, nullptr};
        consumerFenceCountAtomic_.store(consumerFenceCount_, std::memory_order_release);
        return true;
    }

    bool RegisterConsumerQueueFenceProvider(ConsumerQueueFenceProviderFnEx fn) noexcept
    {
        if (!fn) return false;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < consumerFenceCount_; ++i) {
            if (consumerFenceFns_[i].exFn == fn) return true;
        }
        if (consumerFenceCount_ >= kMaxListeners) return false;
        consumerFenceFns_[consumerFenceCount_++] = ConsumerFenceProviderEntry{nullptr, fn};
        consumerFenceCountAtomic_.store(consumerFenceCount_, std::memory_order_release);
        return true;
    }

    void UnregisterConsumerQueueFenceProvider(ConsumerQueueFenceProviderFn fn) noexcept
    {
        if (!fn) return;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < consumerFenceCount_; ++i) {
            if (consumerFenceFns_[i].legacyFn == fn) {
                consumerFenceFns_[i] = consumerFenceFns_[consumerFenceCount_ - 1u];
                consumerFenceFns_[consumerFenceCount_ - 1u] = ConsumerFenceProviderEntry{};
                --consumerFenceCount_;
                consumerFenceCountAtomic_.store(consumerFenceCount_, std::memory_order_release);
                return;
            }
        }
    }

    void UnregisterConsumerQueueFenceProvider(ConsumerQueueFenceProviderFnEx fn) noexcept
    {
        if (!fn) return;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < consumerFenceCount_; ++i) {
            if (consumerFenceFns_[i].exFn == fn) {
                consumerFenceFns_[i] = consumerFenceFns_[consumerFenceCount_ - 1u];
                consumerFenceFns_[consumerFenceCount_ - 1u] = ConsumerFenceProviderEntry{};
                --consumerFenceCount_;
                consumerFenceCountAtomic_.store(consumerFenceCount_, std::memory_order_release);
                return;
            }
        }
    }

    ConsumerFenceSnapshotStatus TryCollectActiveConsumerQueueFences(
        ID3D12Device* device,
        std::vector<ConsumerQueueFencePoint>& outFences) const noexcept
    {
        if (!device) return ConsumerFenceSnapshotStatus::Failed;
        std::array<ConsumerFenceProviderEntry, kMaxListeners> snap{};
        size_t n = 0u;
        {
            SrwSharedGuard guard(lock_);
            n = consumerFenceCount_;
            for (size_t i = 0u; i < n; ++i) snap[i] = consumerFenceFns_[i];
        }
        if (n == 0u) return ConsumerFenceSnapshotStatus::Empty;
        ConsumerFenceSnapshotStatus status = ConsumerFenceSnapshotStatus::Complete;
        for (size_t i = 0u; i < n; ++i) {
            if (snap[i].legacyFn) {
                snap[i].legacyFn(device, outFences);
            } else if (snap[i].exFn && !snap[i].exFn(device, outFences)) {
                status = ConsumerFenceSnapshotStatus::Failed;
            }
        }
        return status;
    }

    void CollectActiveConsumerQueueFences(
        ID3D12Device* device,
        std::vector<ConsumerQueueFencePoint>& outFences) const noexcept
    {
        static_cast<void>(TryCollectActiveConsumerQueueFences(device, outFences));
    }

    void NotifyAsyncSubmit() const noexcept
    {
        if (submitCountAtomic_.load(std::memory_order_acquire) == 0u) return;
        std::array<AsyncSubmitNotifyFn, kMaxListeners> snap{};
        size_t n = 0u;
        {
            SrwSharedGuard guard(lock_);
            n = submitCount_;
            for (size_t i = 0u; i < n; ++i) snap[i] = submitFns_[i];
        }
        for (size_t i = 0u; i < n; ++i) {
            if (snap[i]) snap[i]();
        }
    }

    HRESULT QueueGpuWaitLatest(
        ID3D12CommandQueue* consumerQueue,
        uint32_t domainMask = kDomainAll) const noexcept
    {
        if (!consumerQueue || domainMask == kDomainNone ||
            waitCountAtomic_.load(std::memory_order_acquire) == 0u) {
            return S_OK;
        }
        std::array<AuxiliaryQueueWaitFn, kMaxListeners> snap{};
        std::array<uint32_t, kMaxListeners> snapDomains{};
        size_t n = 0u;
        {
            SrwSharedGuard guard(lock_);
            n = waitCount_;
            for (size_t i = 0u; i < n; ++i) {
                snap[i] = waitFns_[i];
                snapDomains[i] = waitDomains_[i];
            }
        }
        for (size_t i = 0u; i < n; ++i) {
            if (!snap[i]) continue;
            if ((snapDomains[i] & domainMask) == 0u) {
                domainFilteredSkips_.fetch_add(1ull, std::memory_order_relaxed);
                continue;
            }
            const HRESULT hr = snap[i](consumerQueue);
            if (FAILED(hr)) return hr;
        }
        return S_OK;
    }

    HRESULT QueueGpuWaitFiltered(
        ID3D12CommandQueue* consumerQueue,
        const ConsumerResourceWaitFilter& filter) const noexcept
    {
        if (!consumerQueue || filter.domainMask == kDomainNone ||
            waitCountAtomic_.load(std::memory_order_acquire) == 0u) {
            return S_OK;
        }
        std::array<AuxiliaryQueueWaitFn, kMaxListeners> snap{};
        std::array<AuxiliaryQueueWaitFilteredFn, kMaxListeners> snapFiltered{};
        std::array<uint32_t, kMaxListeners> snapDomains{};
        size_t n = 0u;
        {
            SrwSharedGuard guard(lock_);
            n = waitCount_;
            for (size_t i = 0u; i < n; ++i) {
                snap[i] = waitFns_[i];
                snapFiltered[i] = waitFilteredFns_[i];
                snapDomains[i] = waitDomains_[i];
            }
        }
        for (size_t i = 0u; i < n; ++i) {
            if (!snap[i] && !snapFiltered[i]) continue;
            if ((snapDomains[i] & filter.domainMask) == 0u) {
                domainFilteredSkips_.fetch_add(1ull, std::memory_order_relaxed);
                continue;
            }
            const HRESULT hr = snapFiltered[i]
                ? snapFiltered[i](consumerQueue, &filter)
                : snap[i](consumerQueue);
            if (FAILED(hr)) return hr;
        }
        return S_OK;
    }

    void NoteNarrowedDisjointSkip(UINT64 fenceGap) const noexcept
    {
        narrowedDisjointSkips_.fetch_add(1ull, std::memory_order_relaxed);
        if (fenceGap > 0ull) {
            narrowedFenceGapTotal_.fetch_add(fenceGap, std::memory_order_relaxed);
        }
    }

    void NoteNarrowedSubTailWait(UINT64 fenceGap) const noexcept
    {
        narrowedSubTailWaits_.fetch_add(1ull, std::memory_order_relaxed);
        if (fenceGap > 0ull) {
            narrowedFenceGapTotal_.fetch_add(fenceGap, std::memory_order_relaxed);
        }
    }

    void NoteTailFallbackWait() const noexcept
    {
        tailFallbackWaits_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void NoteCallSiteInvocation(
        UploadWaitCallSite site,
        bool narrowedInput,
        UINT64 issuedDelta) const noexcept
    {
        switch (site) {
        case UploadWaitCallSite::ExecutePending:
            execPendingCalls_.fetch_add(1ull, std::memory_order_relaxed);
            if (narrowedInput) execPendingNarrowed_.fetch_add(1ull, std::memory_order_relaxed);
            if (issuedDelta > 0ull) execPendingIssued_.fetch_add(issuedDelta, std::memory_order_relaxed);
            break;
        case UploadWaitCallSite::ExecuteCrossUma:
            execCrossUmaCalls_.fetch_add(1ull, std::memory_order_relaxed);
            if (narrowedInput) execCrossUmaNarrowed_.fetch_add(1ull, std::memory_order_relaxed);
            if (issuedDelta > 0ull) execCrossUmaIssued_.fetch_add(issuedDelta, std::memory_order_relaxed);
            break;
        case UploadWaitCallSite::PresentPending:
            presentPendingCalls_.fetch_add(1ull, std::memory_order_relaxed);
            if (narrowedInput) presentPendingNarrowed_.fetch_add(1ull, std::memory_order_relaxed);
            if (issuedDelta > 0ull) presentPendingIssued_.fetch_add(issuedDelta, std::memory_order_relaxed);
            break;
        case UploadWaitCallSite::Unspecified:
        case UploadWaitCallSite::AuxiliaryInternal:
        default:
            break;
        }
    }

    void NoteProvenWaitedPrefixSplit() const noexcept
    {
        provenWaitedPrefixSplits_.fetch_add(1ull, std::memory_order_relaxed);
    }

    bool HasProvenWaitedResources() const noexcept
    {
        return provenWaitedCountAtomic_.load(std::memory_order_acquire) != 0u;
    }

    bool IsProvenWaitedResource(const ID3D12Resource* resource) const noexcept
    {
        if (!resource || !HasProvenWaitedResources()) {
            return false;
        }
        SrwSharedGuard guard(provenLock_);
        for (size_t i = 0u; i < provenActiveCount_; ++i) {
            if (provenEntries_[i].resource == resource) {
                return true;
            }
        }
        return false;
    }

    void NoteProvenWaitedResource(ID3D12Resource* resource) const noexcept
    {
        if (!resource) return;
        {
            SrwSharedGuard guard(provenLock_);
            for (size_t i = 0u; i < provenActiveCount_; ++i) {
                if (provenEntries_[i].resource == resource) {
                    return;
                }
            }
        }
        if (!EnsureResourceLifetimeTagAttached(resource)) {
            return;
        }
        SrwExclusiveGuard guard(provenLock_);
        const auto tagIt = taggedResources_.find(resource);
        if (tagIt == taggedResources_.end() || tagIt->second != TagState::Attached) {
            return;
        }
        const uint64_t stamp = ++provenLruClock_;
        for (size_t i = 0u; i < provenActiveCount_; ++i) {
            if (provenEntries_[i].resource == resource) {
                provenEntries_[i].lruStamp = stamp;
                return;
            }
        }
        size_t slot = provenActiveCount_;
        if (provenActiveCount_ < kMaxProvenWaitedResources) {
            ++provenActiveCount_;
            provenWaitedCountAtomic_.store(provenActiveCount_, std::memory_order_release);
        } else {
            slot = 0u;
            for (size_t i = 1u; i < kMaxProvenWaitedResources; ++i) {
                if (provenEntries_[i].lruStamp < provenEntries_[slot].lruStamp) {
                    slot = i;
                }
            }
        }
        provenEntries_[slot] = ProvenWaitedEntry{resource, stamp};
        provenWaitedTargetsMarked_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void InvalidateProvenWaitedResource(const ID3D12Resource* resource) const noexcept
    {
        if (!resource) return;
        SrwExclusiveGuard guard(provenLock_);
        taggedResources_.erase(resource);
        size_t write = 0u;
        for (size_t i = 0u; i < provenActiveCount_; ++i) {
            if (provenEntries_[i].resource != resource) {
                if (write != i) provenEntries_[write] = provenEntries_[i];
                ++write;
            }
        }
        provenActiveCount_ = write;
        provenWaitedCountAtomic_.store(provenActiveCount_, std::memory_order_release);
    }

    // Deduplicated, COM-lifetime-safe GPU fence wait (P06 / R07):
    // - Skips immediately when producerQueue == consumerQueue or fence already completed.
    // - Always propagates DXGI_ERROR_DEVICE_REMOVED when completed == UINT64_MAX.
    // - Tracks the highest targetValue already enqueued via consumerQueue->Wait(fence, val)
    //   for each live (consumerQueue, producerFence) pair, automatically invalidating on
    //   object destruction via SetPrivateDataInterface so COM address reuse can never skip
    //   a required wait.
    HRESULT QueueGpuWaitOnce(
        ID3D12CommandQueue* consumerQueue,
        ID3D12Fence* producerFence,
        UINT64 targetValue,
        ID3D12Device* producerDevice = nullptr,
        ID3D12CommandQueue* producerQueue = nullptr,
        bool strictDeviceMismatch = false) const noexcept
    {
        if (!consumerQueue || !producerFence || targetValue == 0ull) return S_OK;
        if (targetValue == UINT64_MAX) return E_INVALIDARG;
        if (producerQueue && consumerQueue == producerQueue) return S_OK;

        const UINT64 completed = producerFence->GetCompletedValue();
        if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        if (completed >= targetValue) {
            gpuWaitsCompletedSkipped_.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        }

        bool foundPair = false;
        bool alreadyWaited = false;
        bool deviceVerified = false;
        {
            SrwSharedGuard guard(dedupLock_);
            for (size_t i = 0u; i < dedupActiveCount_; ++i) {
                const auto& e = dedupEntries_[i];
                if (e.queue == consumerQueue && e.fence == producerFence) {
                    foundPair = true;
                    alreadyWaited = (e.lastWaitedValue >= targetValue);
                    deviceVerified = e.deviceVerified;
                    break;
                }
            }
        }
        if (alreadyWaited && (!producerDevice || deviceVerified)) {
            gpuWaitsDedupSkipped_.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        }

        if (producerDevice && !deviceVerified) {
            Microsoft::WRL::ComPtr<ID3D12Device> consumerDev;
            const HRESULT devHr = consumerQueue->GetDevice(IID_PPV_ARGS(consumerDev.GetAddressOf()));
            if (FAILED(devHr)) return devHr;
            if (!consumerDev) return E_UNEXPECTED;
            const HRESULT match = CheckFenceDeviceIdentity(consumerDev.Get(), producerDevice);
            if (FAILED(match)) return match;
            if (match == S_FALSE) {
                return strictDeviceMismatch ? E_INVALIDARG : S_FALSE;
            }
            deviceVerified = true;
        }

        if (alreadyWaited) {
            if (deviceVerified) {
                SrwExclusiveGuard guard(dedupLock_);
                for (size_t i = 0u; i < dedupActiveCount_; ++i) {
                    if (dedupEntries_[i].queue == consumerQueue &&
                        dedupEntries_[i].fence == producerFence) {
                        dedupEntries_[i].deviceVerified = true;
                        break;
                    }
                }
            }
            gpuWaitsDedupSkipped_.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        }

        const bool canCache =
            EnsureLifetimeTagAttached(consumerQueue, /*isQueue=*/true) &&
            EnsureLifetimeTagAttached(producerFence, /*isQueue=*/false);

        const HRESULT waitHr = consumerQueue->Wait(producerFence, targetValue);
        if (FAILED(waitHr)) return waitHr;
        gpuWaitsIssued_.fetch_add(1ull, std::memory_order_relaxed);

        if (canCache) {
            SrwExclusiveGuard guard(dedupLock_);
            const auto qIt = taggedQueues_.find(consumerQueue);
            const auto fIt = taggedFences_.find(producerFence);
            if (qIt != taggedQueues_.end() && qIt->second == TagState::Attached &&
                fIt != taggedFences_.end() && fIt->second == TagState::Attached) {
                const uint64_t stamp = ++dedupLruClock_;
                if (foundPair) {
                    for (size_t i = 0u; i < dedupActiveCount_; ++i) {
                        if (dedupEntries_[i].queue == consumerQueue &&
                            dedupEntries_[i].fence == producerFence) {
                            dedupEntries_[i].lastWaitedValue =
                                (std::max)(dedupEntries_[i].lastWaitedValue, targetValue);
                            dedupEntries_[i].deviceVerified =
                                dedupEntries_[i].deviceVerified || deviceVerified;
                            dedupEntries_[i].lruStamp = stamp;
                            return S_OK;
                        }
                    }
                }
                size_t slot = dedupActiveCount_;
                if (dedupActiveCount_ < kMaxDedupEntries) {
                    ++dedupActiveCount_;
                } else {
                    slot = 0u;
                    for (size_t i = 1u; i < kMaxDedupEntries; ++i) {
                        if (dedupEntries_[i].lruStamp < dedupEntries_[slot].lruStamp) {
                            slot = i;
                        }
                    }
                }
                dedupEntries_[slot] = DedupEntry{
                    consumerQueue, producerFence, targetValue, stamp, deviceVerified};
            }
        }
        return S_OK;
    }

    void InvalidateConsumerQueue(const ID3D12CommandQueue* consumerQueue) const noexcept
    {
        if (!consumerQueue) return;
        SrwExclusiveGuard guard(dedupLock_);
        taggedQueues_.erase(consumerQueue);
        size_t write = 0u;
        for (size_t i = 0u; i < dedupActiveCount_; ++i) {
            if (dedupEntries_[i].queue != consumerQueue) {
                if (write != i) dedupEntries_[write] = dedupEntries_[i];
                ++write;
            }
        }
        dedupActiveCount_ = write;
    }

    void InvalidateProducerFence(const ID3D12Fence* producerFence) const noexcept
    {
        if (!producerFence) return;
        SrwExclusiveGuard guard(dedupLock_);
        taggedFences_.erase(producerFence);
        size_t write = 0u;
        for (size_t i = 0u; i < dedupActiveCount_; ++i) {
            if (dedupEntries_[i].fence != producerFence) {
                if (write != i) dedupEntries_[write] = dedupEntries_[i];
                ++write;
            }
        }
        dedupActiveCount_ = write;
    }

    AuxiliaryQueueWaitStats SnapshotStats() const noexcept
    {
        AuxiliaryQueueWaitStats st{};
        st.gpuWaitsIssued = gpuWaitsIssued_.load(std::memory_order_relaxed);
        st.gpuWaitsDedupSkipped = gpuWaitsDedupSkipped_.load(std::memory_order_relaxed);
        st.gpuWaitsCompletedSkipped = gpuWaitsCompletedSkipped_.load(std::memory_order_relaxed);
        st.domainFilteredSkips = domainFilteredSkips_.load(std::memory_order_relaxed);
        st.narrowedDisjointSkips = narrowedDisjointSkips_.load(std::memory_order_relaxed);
        st.narrowedSubTailWaits = narrowedSubTailWaits_.load(std::memory_order_relaxed);
        st.tailFallbackWaits = tailFallbackWaits_.load(std::memory_order_relaxed);
        st.narrowedFenceGapTotal = narrowedFenceGapTotal_.load(std::memory_order_relaxed);
        st.provenWaitedTargetsMarked = provenWaitedTargetsMarked_.load(std::memory_order_relaxed);
        st.provenWaitedPrefixSplits = provenWaitedPrefixSplits_.load(std::memory_order_relaxed);
        st.execPendingCalls = execPendingCalls_.load(std::memory_order_relaxed);
        st.execPendingNarrowed = execPendingNarrowed_.load(std::memory_order_relaxed);
        st.execPendingIssued = execPendingIssued_.load(std::memory_order_relaxed);
        st.execCrossUmaCalls = execCrossUmaCalls_.load(std::memory_order_relaxed);
        st.execCrossUmaNarrowed = execCrossUmaNarrowed_.load(std::memory_order_relaxed);
        st.execCrossUmaIssued = execCrossUmaIssued_.load(std::memory_order_relaxed);
        st.presentPendingCalls = presentPendingCalls_.load(std::memory_order_relaxed);
        st.presentPendingNarrowed = presentPendingNarrowed_.load(std::memory_order_relaxed);
        st.presentPendingIssued = presentPendingIssued_.load(std::memory_order_relaxed);
        return st;
    }

private:
    struct ConsumerFenceProviderEntry {
        ConsumerQueueFenceProviderFn legacyFn = nullptr;
        ConsumerQueueFenceProviderFnEx exFn = nullptr;
    };

    enum class TagState : uint8_t {
        Attaching = 0u,
        Attached = 1u,
    };

    enum class TagKind : uint8_t {
        Queue = 0u,
        Fence = 1u,
        Resource = 2u,
    };

    struct DedupEntry {
        const ID3D12CommandQueue* queue = nullptr;
        const ID3D12Fence* fence = nullptr;
        UINT64 lastWaitedValue = 0ull;
        uint64_t lruStamp = 0ull;
        bool deviceVerified = false;
    };

    struct ProvenWaitedEntry {
        const ID3D12Resource* resource = nullptr;
        uint64_t lruStamp = 0ull;
    };

    class LifetimeTag final : public IUnknown {
    public:
        LifetimeTag(const void* rawObj, TagKind kind) noexcept
            : rawObj_(rawObj), kind_(kind) {}

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
        {
            if (!ppvObject) return E_POINTER;
            if (IsEqualIID(riid, __uuidof(IUnknown))) {
                *ppvObject = static_cast<IUnknown*>(this);
                AddRef();
                return S_OK;
            }
            *ppvObject = nullptr;
            return E_NOINTERFACE;
        }

        ULONG STDMETHODCALLTYPE AddRef() override
        {
            return refCount_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        }

        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG next = refCount_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (next == 0u) {
                if (kind_ == TagKind::Queue) {
                    UmaAuxiliaryQueueWaitRegistry::Instance().InvalidateConsumerQueue(
                        static_cast<const ID3D12CommandQueue*>(rawObj_));
                } else if (kind_ == TagKind::Fence) {
                    UmaAuxiliaryQueueWaitRegistry::Instance().InvalidateProducerFence(
                        static_cast<const ID3D12Fence*>(rawObj_));
                } else {
                    UmaAuxiliaryQueueWaitRegistry::Instance().InvalidateProvenWaitedResource(
                        static_cast<const ID3D12Resource*>(rawObj_));
                }
                delete this;
            }
            return next;
        }

    private:
        std::atomic<ULONG> refCount_{1u};
        const void* rawObj_ = nullptr;
        TagKind kind_ = TagKind::Queue;
    };

    static constexpr GUID kQueueLifetimeTagGuid = {
        0x7f4c2b91u, 0x3a6eu, 0x4d82u, {0x9au, 0x15u, 0x4eu, 0x71u, 0x28u, 0xc3u, 0x56u, 0x09u}};
    static constexpr GUID kFenceLifetimeTagGuid = {
        0x6e8d51a4u, 0x9b1cu, 0x47f3u, {0xb2u, 0x48u, 0x3cu, 0x95u, 0x10u, 0x7du, 0xe4u, 0x2bu}};
    static constexpr GUID kResourceLifetimeTagGuid = {
        0x9a2e4d17u, 0x5c30u, 0x4e68u, {0x8fu, 0x21u, 0x73u, 0x0au, 0x64u, 0xb9u, 0xd2u, 0x5cu}};

    bool EnsureLifetimeTagAttached(ID3D12Object* obj, bool isQueue) const noexcept
    {
        if (!obj) return false;
        auto& table = isQueue ? taggedQueues_ : taggedFences_;
        {
            SrwSharedGuard guard(dedupLock_);
            const auto it = table.find(obj);
            if (it != table.end()) {
                return it->second == TagState::Attached;
            }
        }
        {
            SrwExclusiveGuard guard(dedupLock_);
            const auto it = table.find(obj);
            if (it != table.end()) {
                return it->second == TagState::Attached;
            }
            try {
                table.emplace(obj, TagState::Attaching);
            } catch (...) {
                return false;
            }
        }

        auto* tag = new (std::nothrow) LifetimeTag(
            obj, isQueue ? TagKind::Queue : TagKind::Fence);
        if (!tag) {
            SrwExclusiveGuard guard(dedupLock_);
            table.erase(obj);
            return false;
        }
        const HRESULT hr = obj->SetPrivateDataInterface(
            isQueue ? kQueueLifetimeTagGuid : kFenceLifetimeTagGuid, tag);
        tag->Release(); // D3D12 holds the sole surviving ref if SUCCEEDED(hr).
        if (FAILED(hr)) {
            SrwExclusiveGuard guard(dedupLock_);
            table.erase(obj);
            return false;
        }
        {
            SrwExclusiveGuard guard(dedupLock_);
            const auto it = table.find(obj);
            if (it == table.end()) return false;
            it->second = TagState::Attached;
        }
        return true;
    }

    bool EnsureResourceLifetimeTagAttached(ID3D12Resource* res) const noexcept
    {
        if (!res) return false;
        {
            SrwSharedGuard guard(provenLock_);
            const auto it = taggedResources_.find(res);
            if (it != taggedResources_.end()) {
                return it->second == TagState::Attached;
            }
        }
        {
            SrwExclusiveGuard guard(provenLock_);
            const auto it = taggedResources_.find(res);
            if (it != taggedResources_.end()) {
                return it->second == TagState::Attached;
            }
            try {
                taggedResources_.emplace(res, TagState::Attaching);
            } catch (...) {
                return false;
            }
        }

        auto* tag = new (std::nothrow) LifetimeTag(res, TagKind::Resource);
        if (!tag) {
            SrwExclusiveGuard guard(provenLock_);
            taggedResources_.erase(res);
            return false;
        }
        const HRESULT hr = res->SetPrivateDataInterface(kResourceLifetimeTagGuid, tag);
        tag->Release();
        if (FAILED(hr)) {
            SrwExclusiveGuard guard(provenLock_);
            taggedResources_.erase(res);
            return false;
        }
        {
            SrwExclusiveGuard guard(provenLock_);
            const auto it = taggedResources_.find(res);
            if (it == taggedResources_.end()) return false;
            it->second = TagState::Attached;
        }
        return true;
    }

    UmaAuxiliaryQueueWaitRegistry() noexcept = default;

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::array<AuxiliaryQueueWaitFn, kMaxListeners> waitFns_{};
    std::array<AuxiliaryQueueWaitFilteredFn, kMaxListeners> waitFilteredFns_{};
    std::array<uint32_t, kMaxListeners> waitDomains_{};
    std::array<AsyncSubmitNotifyFn, kMaxListeners> submitFns_{};
    std::array<ConsumerFenceProviderEntry, kMaxListeners> consumerFenceFns_{};
    size_t waitCount_ = 0u;
    size_t submitCount_ = 0u;
    size_t consumerFenceCount_ = 0u;
    std::atomic<size_t> waitCountAtomic_{0u};
    std::atomic<size_t> submitCountAtomic_{0u};
    std::atomic<size_t> consumerFenceCountAtomic_{0u};

    mutable SRWLOCK dedupLock_ = SRWLOCK_INIT;
    mutable std::array<DedupEntry, kMaxDedupEntries> dedupEntries_{};
    mutable size_t dedupActiveCount_ = 0u;
    mutable uint64_t dedupLruClock_ = 0ull;
    mutable std::unordered_map<const void*, TagState> taggedQueues_;
    mutable std::unordered_map<const void*, TagState> taggedFences_;

    mutable SRWLOCK provenLock_ = SRWLOCK_INIT;
    mutable std::array<ProvenWaitedEntry, kMaxProvenWaitedResources> provenEntries_{};
    mutable size_t provenActiveCount_ = 0u;
    mutable uint64_t provenLruClock_ = 0ull;
    mutable std::unordered_map<const void*, TagState> taggedResources_;
    mutable std::atomic<size_t> provenWaitedCountAtomic_{0u};

    mutable std::atomic<UINT64> gpuWaitsIssued_{0ull};
    mutable std::atomic<UINT64> gpuWaitsDedupSkipped_{0ull};
    mutable std::atomic<UINT64> gpuWaitsCompletedSkipped_{0ull};
    mutable std::atomic<UINT64> domainFilteredSkips_{0ull};
    mutable std::atomic<UINT64> narrowedDisjointSkips_{0ull};
    mutable std::atomic<UINT64> narrowedSubTailWaits_{0ull};
    mutable std::atomic<UINT64> tailFallbackWaits_{0ull};
    mutable std::atomic<UINT64> narrowedFenceGapTotal_{0ull};
    mutable std::atomic<UINT64> provenWaitedTargetsMarked_{0ull};
    mutable std::atomic<UINT64> provenWaitedPrefixSplits_{0ull};
    mutable std::atomic<UINT64> execPendingCalls_{0ull};
    mutable std::atomic<UINT64> execPendingNarrowed_{0ull};
    mutable std::atomic<UINT64> execPendingIssued_{0ull};
    mutable std::atomic<UINT64> execCrossUmaCalls_{0ull};
    mutable std::atomic<UINT64> execCrossUmaNarrowed_{0ull};
    mutable std::atomic<UINT64> execCrossUmaIssued_{0ull};
    mutable std::atomic<UINT64> presentPendingCalls_{0ull};
    mutable std::atomic<UINT64> presentPendingNarrowed_{0ull};
    mutable std::atomic<UINT64> presentPendingIssued_{0ull};
};

// Returns true when all snapshotted consumer queue fences have reached their target
// values (or device removal was detected, reported via optional outDeviceRemoved).
inline bool AreConsumerQueueFencesCompleted(
    const std::vector<ConsumerQueueFencePoint>& fences,
    bool* outDeviceRemoved = nullptr) noexcept
{
    if (outDeviceRemoved) *outDeviceRemoved = false;
    for (const auto& pt : fences) {
        if (!pt.fence || pt.value == 0ull) continue;
        const UINT64 completed = pt.fence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            if (outDeviceRemoved) *outDeviceRemoved = true;
            return true;
        }
        if (completed < pt.value) return false;
    }
    return true;
}

// Enqueues GPU-side waits on targetQueue for any still-pending snapshotted consumer
// fences (C04 immediate remap ordering), optionally retaining ComPtr<ID3D12Fence>
// in outRetainedFences so fences remain alive through targetQueue completion.
inline HRESULT QueueWaitForConsumerFences(
    ID3D12CommandQueue* targetQueue,
    const std::vector<ConsumerQueueFencePoint>& fences,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Fence>>* outRetainedFences = nullptr,
    ID3D12Device* targetDevice = nullptr) noexcept
{
    if (!targetQueue) return S_OK;
    auto& reg = UmaAuxiliaryQueueWaitRegistry::Instance();
    for (const auto& pt : fences) {
        if (!pt.fence || pt.value == 0ull) continue;
        const UINT64 completed = pt.fence->GetCompletedValue();
        if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        if (completed >= pt.value) continue;
        const HRESULT hr = reg.QueueGpuWaitOnce(
            targetQueue, pt.fence.Get(), pt.value, targetDevice);
        if (FAILED(hr)) return hr;
        if (hr == S_OK && outRetainedFences) {
            try {
                outRetainedFences->push_back(pt.fence);
            } catch (...) {
                return E_OUTOFMEMORY;
            }
        }
    }
    return S_OK;
}

} // namespace pc_compat::uma_upload
