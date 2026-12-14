#include "queue_state_internal.h"
#include "../../../common/phase_profile_clock.h"
#include "../../../common/scarlett_page_mapping_abi.h"
#include "gpu_keep_awake.h"
#include "queue_async_sync.h"
#include "queue_direct_heap_admission.h"
#include "queue_execution_metrics.h"
#include "queue_recorded_sync.h"
#include "../../hwrt/scarlett_hwrt.h"
#include "../../scarlett_sync_diagnostics.h"
#include "../../scarlett_command_allocator.h"
#include "../../scarlett_fence.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../scarlett_present_capture.h"
#include "../../memory/scarlett_texture_readback.h"
#include "../../memory/scarlett_resource_pool_core.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "../../memory/scarlett_translated_page_directory.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_writable_buffer_publication.h"
#include "../../srv_backing/srv_backing_uma_texture.h"
#include "../../translated/translated_pipeline_library.h"
#include "../uma/uma_budget_trim.h"
#include "../uma/uma_buffer_refresh.h"
#include "../uma/uma_sync_shared.h"
#include "../cmdlist/cmdlist_barriers_state.h"
#include "../cmdlist/cmdlist_core_internal.h"
#include "../gpu_pass_profiler.h"
#include "../../uma_upload/uma_auxiliary_queue_wait.h"

namespace pc_compat::d3d12_internal {

using namespace queue_state_detail;
using namespace queue_sync_detail;

HRESULT queue_state_detail::ImportedCopyProof::Capture(std::span<ScarlettCommandList* const> lists) noexcept
try {
    std::vector<XMemCompatPhysicalAliasQuery> aliases;
    // Layout, reverse aliases and every copy in this batch must describe
    // one generation. Retry only the read-only observation, never commands,
    // waits or publications. Discard partial physical intervals each time.
    for (UINT attempt = 0; attempt < 3; ++attempt) {
        mappingGeneration = 0;
        reads.clear();
        windows.clear();
        registry = nullptr;
        directory = nullptr;
        HRESULT hr = S_OK;
        for (const auto* list : lists) {
            if (list->recordedUnregisteredCopies.empty()) continue;
            const auto* owner = list->recordingOwner ? list->recordingOwner : list;
            if (!owner->resourceRegistry) return E_INVALIDARG;
            if (!registry) {
                registry = owner->resourceRegistry.get();
                directory = list->translatedPageDirectory.get();
                registryEpoch = registry->MutationEpoch();
            } else if (registry != owner->resourceRegistry.get() ||
                       directory != list->translatedPageDirectory.get()) return E_INVALIDARG;
            for (const auto& copy : list->recordedUnregisteredCopies) {
                hr = ValidateUnregisteredCopyWindows(*list, copy, mappingGeneration, aliases, &reads);
                if (FAILED(hr)) break;
                for (const auto& window : aliases) {
                    const ReadbackPublicationRange range{
                        window.startTitleVa, window.startTitleVa + window.totalBytes};
                    windows.push_back(range);
                    if (window.startTitleVa != copy.destinationVa) reads.push_back(range);
                }
            }
            if (FAILED(hr)) break;
        }
        if (hr != HRESULT_FROM_WIN32(ERROR_RETRY)) return hr;
    }
    return HRESULT_FROM_WIN32(ERROR_RETRY);
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

HRESULT queue_state_detail::ImportedCopyProof::Refresh(std::span<ScarlettCommandList* const> lists) noexcept
{
    UINT64 current = 0;
    if (mapped_identity::TryGetStableMappingGeneration(current) && current == mappingGeneration)
        return S_OK;
    // Streaming may change unrelated mappings while UMA uploads and
    // writeback waits are prepared. Re-establish all inputs before taking
    // the admission locks. The final locked generation and recorded source
    // layout checks still reject a remap racing the native enqueue.
    ImportedCopyProof fresh;
    const HRESULT hr = fresh.Capture(lists);
    if (FAILED(hr)) return hr;
    const auto equal = [](const auto& lhs, const auto& rhs) {
        return std::equal(lhs.begin(), lhs.end(), rhs.begin(), rhs.end(),
            [](const auto& a, const auto& b) { return a.begin == b.begin && a.end == b.end; });
    };
    if (fresh.registry != registry || fresh.directory != directory ||
        !equal(windows, fresh.windows) || !equal(reads, fresh.reads))
        return HRESULT_FROM_WIN32(ERROR_RETRY);
    mappingGeneration = fresh.mappingGeneration;
    registryEpoch = fresh.registryEpoch;
    return S_OK;
}

namespace {

// The ordinary descriptor admission remains active while we exclude raw
// arena registrations for the imported copy's exact title windows.
struct ImportedCopyAdmission : ImportedCopyProof {
    SubmissionLayoutAdmission underlying;
    std::unique_lock<std::mutex> arenaGuard;

    SubmissionLayoutAdmission Callbacks() noexcept
    {
        auto callbacks = underlying;
        callbacks.context = this;
        callbacks.capture = [](void* context, std::vector<ComPtr<IUnknown>>& objects,
                               std::vector<mapped_identity::PhysicalLayoutLease>& layouts) noexcept {
            auto& proof = *static_cast<ImportedCopyAdmission*>(context);
            const HRESULT hr = proof.directory
                ? proof.directory->TryLockRawArenaCopyRanges(proof.windows, proof.arenaGuard) : S_OK;
            if (FAILED(hr) || !proof.underlying.capture) return hr;
            return proof.underlying.capture(proof.underlying.context, objects, layouts);
        };
        callbacks.release = [](void* context) noexcept {
            auto& proof = *static_cast<ImportedCopyAdmission*>(context);
            if (proof.underlying.release) proof.underlying.release(proof.underlying.context);
            if (proof.arenaGuard) proof.arenaGuard.unlock();
        };
        callbacks.withBindings = [](void* context, HRESULT (*enqueue)(void*) noexcept, void* payload) noexcept {
            const auto& proof = *static_cast<const ImportedCopyAdmission*>(context);
            struct Callback {
                const ImportedCopyAdmission& proof;
                HRESULT (*enqueue)(void*) noexcept;
                void* payload;
            } callback{proof, enqueue, payload};
            return proof.registry->WithBufferAliasReadView([](const auto& view, void* context) noexcept -> HRESULT {
                const auto& call = *static_cast<const Callback*>(context);
                // Unrelated registry churn does not invalidate these exact
                // windows. Keep the reader stripe through the native enqueue.
                if (call.proof.registry->MutationEpoch() != call.proof.registryEpoch) {
                    for (const auto& range : call.proof.windows) {
                        if (view.HasResourceOverlap(range.begin, range.end)) return DXGI_ERROR_UNSUPPORTED;
                    }
                }
                return call.enqueue(call.payload);
            }, &callback);
        };
        callbacks.validateUnderLayouts = [](void* context) noexcept {
            const auto& proof = *static_cast<const ImportedCopyAdmission*>(context);
            UINT64 generation = 0ull;
            if (!mapped_identity::TryGetStableMappingGeneration(generation) ||
                generation != proof.mappingGeneration) {
                return HRESULT_FROM_WIN32(ERROR_RETRY);
            }
            return S_OK;
        };
        return callbacks;
    }
};

struct MappedTextureSourceContext {
    std::span<ScarlettCommandList* const> lists;
    D3D12_COMMAND_LIST_TYPE queueType;
};

bool ResolveMappedTextureSourceState(
    const void* context, ID3D12Resource* resource, D3D12_RESOURCE_STATES& state) noexcept
{
    const auto& source = *static_cast<const MappedTextureSourceContext*>(context);
    bool managedCommonRest = false;
    // The snapshot follows the last title list. An earlier transition only proves
    // the state when every later list is observable and leaves subresource 0 alone.
    for (auto it = source.lists.rbegin(); it != source.lists.rend(); ++it) {
        ScarlettCommandList& list = **it;
        if (list.externalNativeUsedInRecording) {
            return false;
        }
        const auto q = cmdlist_barrier_state::QueryResourceHostState(list, resource, 0u);
        if (q.fixedHeapState || q.splitTransitionInFlight) {
            return false;
        }
        const auto wroteTexture = [&]() noexcept {
            return std::find(list.mappedTexReadbackWrites.begin(), list.mappedTexReadbackWrites.end(), resource) !=
                list.mappedTexReadbackWrites.end();
        };
        if (q.trackedStatefulTransition || q.trackedInTextureStates) {
            state = q.state;
            if ((resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0u) {
                // The separate ExecuteCommandLists call follows resource decay.
                state = D3D12_RESOURCE_STATE_COMMON;
            } else if (state == D3D12_RESOURCE_STATE_COMMON && !q.managedCommonRest && wroteTexture() &&
                       !cmdlist_core_detail::HasClearRestoreCommonTag(resource, nullptr)) {
                // For an unmanaged texture the write may be an implicit destination
                // copy after the last explicit transition to COMMON in this list.
                return false;
            }
            return cmdlist_core_detail::SanitizeDesktopResourceStates(state, source.queueType) == state;
        }
        if (!q.managedCommonRest && wroteTexture()) {
            // An untracked destination copy can implicitly promote to COPY_DEST.
            // It invalidates evidence from any earlier list.
            return false;
        }
        managedCommonRest |= q.managedCommonRest;
    }
    state = D3D12_RESOURCE_STATE_COMMON;
    return managedCommonRest;
}

std::mutex g_presentDescBridgeMutex;
std::weak_ptr<pc_compat::ScarlettDescriptorBridge> g_presentDescBridge;
std::atomic<const pc_compat::ScarlettDescriptorBridge*> g_presentDescBridgeRaw{nullptr};

// Per-reason C06 stale-readback drop breakdown counters for forensic telemetry.
std::atomic<uint64_t> g_c06RbDropToken{0ull};
std::atomic<uint64_t> g_c06RbDropNative{0ull};
std::atomic<uint64_t> g_c06RbDropVa{0ull};
std::atomic<uint64_t> g_c06RbDropPfn{0ull};
std::atomic<uint64_t> g_c06RbDropMappingGen{0ull};
std::atomic<uint64_t> g_c06RbDropProtect{0ull};

void RecordC06ReadbackDropReason(pc_compat::ReadbackRejectKind kind) noexcept
{
    switch (kind) {
    case pc_compat::ReadbackRejectKind::Token:
        g_c06RbDropToken.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case pc_compat::ReadbackRejectKind::Native:
        g_c06RbDropNative.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case pc_compat::ReadbackRejectKind::Va:
        g_c06RbDropVa.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case pc_compat::ReadbackRejectKind::Pfn:
        g_c06RbDropPfn.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case pc_compat::ReadbackRejectKind::MappingGen:
        g_c06RbDropMappingGen.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case pc_compat::ReadbackRejectKind::Protect:
        g_c06RbDropProtect.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case pc_compat::ReadbackRejectKind::None:
    default:
        break;
    }
}

void RememberExecDescriptorBridge(const std::shared_ptr<pc_compat::ScarlettDescriptorBridge>& bridge) noexcept
{
    if (!bridge) {
        return;
    }
    const auto* raw = bridge.get();
    if (g_presentDescBridgeRaw.load(std::memory_order_acquire) == raw) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_presentDescBridgeMutex);
    g_presentDescBridge = bridge;
    g_presentDescBridgeRaw.store(raw, std::memory_order_release);
}

std::shared_ptr<pc_compat::ScarlettDescriptorBridge> LockExecDescriptorBridge() noexcept
{
    if (g_presentDescBridgeRaw.load(std::memory_order_acquire) == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_presentDescBridgeMutex);
    return g_presentDescBridge.lock();
}

struct MirrorSyncCadenceState {
    mutable SRWLOCK providerLock = SRWLOCK_INIT;
    std::atomic<UINT64 (*)() noexcept> clockMsProvider{nullptr};
    std::atomic<UINT64> lastDeferredPresent{UINT64_MAX};
    std::atomic<UINT64> lastDeferredScanMs{0ull};
    std::atomic<UINT64> last3dActiveMs{0ull};
    std::atomic<uint32_t> emptyScanStreak{0u};
    std::atomic<uint32_t> deferredCooldownScans{0u};
    std::atomic<UINT64> slowScanExtraBackoffMs{0ull};
    std::atomic<ULONGLONG> lastDeferredTexSyncMs{0ull};
    std::atomic<UINT64> deferredDrainPresent{UINT64_MAX};
    std::atomic<uint32_t> deferredDrainsThisPresent{0u};

    [[nodiscard]] UINT64 QueryNowMs() const noexcept
    {
        // Fast path: production leaves clockMsProvider null (single atomic load, zero lock).
        // When a provider is installed, take the shared SRWLOCK and re-load the function
        // pointer so SetMirrorSyncClockMsProvider drains all in-flight readers before returning.
        if (clockMsProvider.load(std::memory_order_acquire) != nullptr) {
            AcquireSRWLockShared(&providerLock);
            const auto fn = clockMsProvider.load(std::memory_order_acquire);
            const UINT64 now = fn ? fn() : ::GetTickCount64();
            ReleaseSRWLockShared(&providerLock);
            return now;
        }
        return ::GetTickCount64();
    }

    void Reset() noexcept
    {
        lastDeferredPresent.store(UINT64_MAX, std::memory_order_release);
        lastDeferredScanMs.store(0ull, std::memory_order_release);
        last3dActiveMs.store(0ull, std::memory_order_release);
        emptyScanStreak.store(0u, std::memory_order_release);
        deferredCooldownScans.store(0u, std::memory_order_release);
        slowScanExtraBackoffMs.store(0ull, std::memory_order_release);
        lastDeferredTexSyncMs.store(0ull, std::memory_order_release);
        deferredDrainPresent.store(UINT64_MAX, std::memory_order_release);
        deferredDrainsThisPresent.store(0u, std::memory_order_release);
    }
};

MirrorSyncCadenceState g_mirrorSyncCadence{};

struct ReadbackCopyRecording {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<pc_compat::pool_core::ResourcePoolLeaseToken> lease;
};

std::mutex g_readbackCopyPoolsMutex;
std::unordered_map<const ScarlettCommandQueue*, std::unique_ptr<pc_compat::pool_core::CommandRecorderPool>>
    g_readbackCopyPools;

void ForgetReadbackCopyQueue(const ScarlettCommandQueue* queue) noexcept
{
    std::unique_ptr<pc_compat::pool_core::CommandRecorderPool> doomed;
    {
        std::lock_guard<std::mutex> lock(g_readbackCopyPoolsMutex);
        const auto it = g_readbackCopyPools.find(queue);
        if (it != g_readbackCopyPools.end()) {
            doomed = std::move(it->second);
            g_readbackCopyPools.erase(it);
        }
    }
    if (doomed) {
        doomed->Clear();
    }
}

HRESULT AcquireReadbackCopyList(
    const ScarlettCommandQueue* queue, ID3D12Device* device,
    D3D12_COMMAND_LIST_TYPE listType, ReadbackCopyRecording& out)
{
    pc_compat::pool_core::CommandRecorderPool* pool = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_readbackCopyPoolsMutex);
        auto& slot = g_readbackCopyPools[queue];
        if (!slot) slot = std::make_unique<pc_compat::pool_core::CommandRecorderPool>(16u);
        pool = slot.get();
    }
    const HRESULT hr = pool->Acquire(device, listType, out.allocator, out.list, out.lease);
    if (FAILED(hr) || !out.allocator || !out.list || !out.lease) {
        out = {};
        return FAILED(hr) ? hr : E_UNEXPECTED;
    }
    return S_OK;
}

HRESULT RecordPredicatedCopyResets(
    const ScarlettCommandQueue* queue, ID3D12Device* device, D3D12_COMMAND_LIST_TYPE listType,
    std::span<const WritableBufferPredicateExecution> copies, ReadbackCopyRecording& out) noexcept
try
{
    const HRESULT hr = AcquireReadbackCopyList(queue, device, listType, out);
    if (FAILED(hr)) return hr;
    // Native list replay waits for the preceding CPU publication before
    // resetting these same slots. There is no active title predicate here.
    for (const auto& copy : copies) copy.predicate->RecordReset(*out.list.Get());
    return out.list->Close();
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}

HRESULT RecordSelectiveUavAfterList(
    const ScarlettCommandQueue* queue,
    ID3D12Device* device,
    D3D12_COMMAND_LIST_TYPE listType,
    std::span<const pc_compat::PlacedBufferReadback> readbacks,
    ReadbackCopyRecording& out) noexcept
try
{
    out = {};
    if (!queue || !device ||
        (listType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
         listType != D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
        return E_INVALIDARG;
    }
    size_t deferredCount = 0u;
    for (const auto& rb : readbacks) {
        if (!rb.deferAfterCopyToSubmit) {
            continue;
        }
        if (!rb.source || !rb.readback || rb.rowBytes == 0u ||
            (rb.IsRegisterFault() && (!rb.scratch || rb.rowBytes!=sizeof(UINT)))) {
            return E_INVALIDARG;
        }
        ++deferredCount;
    }
    if (deferredCount == 0u) {
        return E_INVALIDARG;
    }

    const HRESULT acquireHr = AcquireReadbackCopyList(queue, device, listType, out);
    if (FAILED(acquireHr)) return acquireHr;

    struct SelectiveUavScratch {
        std::vector<ID3D12Resource*> uniqueSources;
        std::vector<D3D12_RESOURCE_BARRIER> preBarriers;
        std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
        void Reset() noexcept
        {
            auto trim = [](auto& v, size_t maxCap) noexcept {
                if (v.capacity() > maxCap) {
                    std::decay_t<decltype(v)>{}.swap(v);
                } else {
                    v.clear();
                }
            };
            trim(uniqueSources, 512u);
            trim(preBarriers, 512u);
            trim(postBarriers, 512u);
        }
    };
    static thread_local SelectiveUavScratch tlSelScratch;
    struct SelectiveUavScratchGuard {
        SelectiveUavScratch& s;
        ~SelectiveUavScratchGuard() noexcept { s.Reset(); }
    } selScratchGuard{tlSelScratch};
    auto& uniqueSources = tlSelScratch.uniqueSources;
    auto& preBarriers = tlSelScratch.preBarriers;
    auto& postBarriers = tlSelScratch.postBarriers;
    uniqueSources.clear();
    preBarriers.clear();
    postBarriers.clear();
    if (uniqueSources.capacity() < deferredCount) uniqueSources.reserve(deferredCount);
    if (preBarriers.capacity() < deferredCount + 1u) preBarriers.reserve(deferredCount + 1u);
    if (postBarriers.capacity() < deferredCount) postBarriers.reserve(deferredCount);

    D3D12_RESOURCE_BARRIER uavBarrier{};
    uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uavBarrier.UAV.pResource = nullptr;
    preBarriers.push_back(uavBarrier);

    for (const auto& rb : readbacks) {
        if (!rb.deferAfterCopyToSubmit) {
            continue;
        }
        ID3D12Resource* const src = rb.source.Get();
        if (std::find(uniqueSources.begin(), uniqueSources.end(), src) == uniqueSources.end()) {
            uniqueSources.push_back(src);
            D3D12_RESOURCE_BARRIER toCopy{};
            toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCopy.Transition.pResource = src;
            toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            preBarriers.push_back(toCopy);

            D3D12_RESOURCE_BARRIER toCommon = toCopy;
            toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            postBarriers.push_back(toCommon);
        }
    }

    out.list->ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());
    for (const auto& rb : readbacks) {
        if (!rb.deferAfterCopyToSubmit) {
            continue;
        }
        out.list->CopyBufferRegion(
            rb.readback.Get(), rb.hostFootprint.Offset,
            rb.source.Get(), rb.SelectiveNativeOffset(), rb.rowBytes);
    }
    if (!postBarriers.empty()) {
        out.list->ResourceBarrier(static_cast<UINT>(postBarriers.size()), postBarriers.data());
    }
    // COPY_DEST promotes from COMMON and decays at the submit boundary.
    // Reset after the snapshot, outside any guest predication.
    for (const auto& rb:readbacks) {
        if (rb.IsRegisterFault())
            out.list->CopyBufferRegion(rb.source.Get(),0,rb.scratch.Get(),
                                      rb.registerFaultResetOffset,sizeof(UINT));
    }
    const HRESULT closeHr = out.list->Close();
    if (FAILED(closeHr)) {
        out = {};
        return closeHr;
    }
    out.lease->MarkClosed(true);
    return S_OK;
}
catch (const std::bad_alloc&)
{
    out = {};
    return E_OUTOFMEMORY;
}
catch (const std::length_error&)
{
    out = {};
    return E_OUTOFMEMORY;
}
catch (...)
{
    out = {};
    return E_FAIL;
}

// Thread-local suppression so title-queue submissions record once with full
// metadata (wrapper ptr, frameToken, flags, recordingGenerations) while raw
// ScarlettCommandSubmission::Execute callers (e.g. Copy queues) record via observer.
thread_local bool g_suppressSubmissionAlwaysOnObserver = false;

void ObserveRawSubmissionAlwaysOn(
    const void* queueNative,
    D3D12_COMMAND_LIST_TYPE queueType,
    UINT64 submittedFence,
    UINT64 completedFence,
    UINT listCount,
    ID3D12CommandList* const* lists) noexcept
{
    if (g_suppressSubmissionAlwaysOnObserver) {
        return;
    }
    RecordAlwaysOnQueueSubmit(
        nullptr, queueNative, queueType, submittedFence, completedFence,
        listCount, lists, nullptr, 0ull, 0u);
}

// R150: direct wiring to the registry's concrete bool-returning
// consumer-fence provider interface (R151 completeness). A named function
// gives RegisterConsumerQueueFenceProvider a stable function pointer for
// its duplicate-registration check, and the false return propagates an
// incomplete snapshot instead of a truncated fence set.
bool CollectTitleQueueConsumerFencePoints(
    ID3D12Device* device,
    std::vector<pc_compat::uma_upload::ConsumerQueueFencePoint>& outFences) noexcept
{
    return pc_compat::ScarlettCommandSubmission::TryCollectActiveTitleQueueFencePoints(
        device, outFences);
}

// Dynamic descriptor-table pool slots only return when fence-tracked keepAlive
// batches retire. Register the queue-side drain once so a near-exhausted pool
// can harvest completed batches and wait for enough contiguous slots to fit.
void RegisterDescriptorPoolPressureDrainOnce() noexcept
{
    // R151 wiring boundary: registration failure must not be consumed by
    // the once-only block below, or consumers would observe an empty
    // provider set with no failure state. Retry on the next submission
    // until the registry accepts this provider, and surface failures.
    static std::atomic<bool> s_consumerFenceProviderRegistered{false};
    if (!s_consumerFenceProviderRegistered.load(std::memory_order_acquire)) {
        if (pc_compat::uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance()
                .RegisterConsumerQueueFenceProvider(&CollectTitleQueueConsumerFencePoints)) {
            s_consumerFenceProviderRegistered.store(true, std::memory_order_release);
        } else {
            static std::atomic<uint64_t> s_consumerFenceRegisterTrace{0ull};
            if (pc_compat::ShouldSampleHotTrace(s_consumerFenceRegisterTrace)) {
                pc_compat::Trace("[pc_compat] consumer fence provider registration failed; "
                                 "retirement proofs remain unproven until registration succeeds");
            }
        }
    }
    static std::once_flag s_once;
    std::call_once(s_once, []() noexcept {
        pc_compat::ScarlettCommandSubmission::SetAlwaysOnSubmitObserver(&ObserveRawSubmissionAlwaysOn);
        pc_compat::ScarlettDescriptorBridge::DynamicTablePool::s_pressureDrainCtx.store(
            nullptr, std::memory_order_release);
        pc_compat::ScarlettDescriptorBridge::DynamicTablePool::s_pressureDrainFn.store(
            [](void*, UINT, pc_compat::ScarlettDescriptorBridge::DynamicTablePool::CanSatisfyFn canSatisfy,
               void* canSatisfyCtx) noexcept {
                static const UINT64 waitMs = []() noexcept -> UINT64 {
                    char raw[32]{};
                    const DWORD len = GetEnvironmentVariableA(
                        "PC_COMPAT_D3D12_POOL_DRAIN_WAIT_MS", raw, static_cast<DWORD>(sizeof(raw)));
                    if (len == 0u || len >= sizeof(raw)) {
                        return 500ull;
                    }
                    UINT64 parsed = 0ull;
                    for (DWORD i = 0u; i < len; ++i) {
                        if (raw[i] < '0' || raw[i] > '9') return 500ull;
                        parsed = (std::min)(5000ull, parsed * 10ull + static_cast<UINT64>(raw[i] - '0'));
                    }
                    return parsed;
                }();
                pc_compat::ScarlettCommandSubmission::DrainAllForDescriptorPoolPressure(
                    waitMs, canSatisfy, canSatisfyCtx, nullptr);
            },
            std::memory_order_release);
        // Allow translated-memory arena pressure to harvest completed queue
        // batches (releasing RecordingReferences and PageLeaseHolder leases)
        // while unlocked.
        pc_compat::ScarlettTranslatedPageDirectory::SetSubmissionDrainCallback(
            [](void*) noexcept {
                pc_compat::ScarlettCommandSubmission::DrainAllForDescriptorPoolPressure(250u);
            },
            nullptr);
    });
}

StripedAtomicU64<16u> g_execReuseWaitTicks{};
StripedAtomicU64<16u> g_execMirrorSyncTicks{};
StripedAtomicU64<16u> g_execUploadSyncTicks{};
// R129 / A03 per-call-site counts and phase ticks for Execute and Present wait points.
// Execute Site A (own-queue async/auxiliary uploads) accumulates into g_execUploadSyncTicks;
// Execute Site B (cross-queue UMA prologue uploads) accumulates into g_execCrossUploadWaitTicks;
// Present Sites P1..P4 track async-lane drain, held-queue drain, writeback-landed drain,
// and auxiliary/immediate async upload waits symmetrically.
StripedAtomicU64<16u> g_execPendingUploadWaitCalls{};
StripedAtomicU64<16u> g_execCrossUploadWaitTicks{};
StripedAtomicU64<16u> g_execCrossUploadWaitCalls{};
StripedAtomicU64<16u> g_presentAsyncLaneDrainCalls{};
StripedAtomicU64<16u> g_presentAsyncLaneDrainTicks{};
StripedAtomicU64<16u> g_presentHeldQueueWaitCalls{};
StripedAtomicU64<16u> g_presentHeldQueueWaitTicks{};
StripedAtomicU64<16u> g_presentWritebackWaitCalls{};
StripedAtomicU64<16u> g_presentWritebackWaitTicks{};
StripedAtomicU64<16u> g_presentPendingUploadWaitCalls{};
StripedAtomicU64<16u> g_presentUploadSyncTicks{};

constexpr size_t kA03SubmitLatencyBucketCount = 24u;
constexpr std::array<UINT64, kA03SubmitLatencyBucketCount> kA03SubmitLatencyUpperUs = {
    8ull, 16ull, 24ull, 32ull, 48ull, 64ull, 96ull, 128ull,
    192ull, 256ull, 384ull, 512ull, 768ull, 1024ull, 1536ull, 2048ull,
    3072ull, 4096ull, 6144ull, 8192ull, 12288ull, 16384ull, 32768ull, UINT64_MAX
};
std::array<std::atomic<UINT64>, kA03SubmitLatencyBucketCount> g_a03CpuSubmitLatencyBuckets{};
std::atomic<UINT64> g_a03CpuSubmitSampleCount{0ull};
std::atomic<UINT64> g_a03CpuSubmitMaxTicks{0ull};
StripedAtomicU64<16u> g_a03SubmittedTitleListsTotal{};
StripedAtomicU64<16u> g_a03SubmittedProloguesTotal{};
StripedAtomicU64<16u> g_a03SubmittedNativeListsTotal{};
std::array<std::atomic<UINT64>, 4u> g_a03BatchSizeBuckets{}; // [0]=1, [1]=2..4, [2]=5..16, [3]=17+

void RecordA03CpuSubmitLatencyTicks(UINT64 elapsedTicks) noexcept
{
    const UINT64 freq = QueryPerfFreqCached();
    if (freq == 0ull) return;
    const UINT64 elapsedUs = (elapsedTicks * 1000000ull) / freq;
    size_t bucket = kA03SubmitLatencyBucketCount - 1u;
    for (size_t i = 0u; i < kA03SubmitLatencyBucketCount - 1u; ++i) {
        if (elapsedUs <= kA03SubmitLatencyUpperUs[i]) {
            bucket = i;
            break;
        }
    }
    g_a03CpuSubmitLatencyBuckets[bucket].fetch_add(1ull, std::memory_order_relaxed);
    g_a03CpuSubmitSampleCount.fetch_add(1ull, std::memory_order_relaxed);
    UINT64 prevMax = g_a03CpuSubmitMaxTicks.load(std::memory_order_relaxed);
    while (elapsedTicks > prevMax &&
           !g_a03CpuSubmitMaxTicks.compare_exchange_weak(
               prevMax, elapsedTicks, std::memory_order_relaxed, std::memory_order_relaxed)) {}
}

void RecordA03SubmitBatchSizes(size_t titleLists, UINT prologueLists, size_t totalNativeLists) noexcept
{
    g_a03SubmittedTitleListsTotal.fetch_add(static_cast<UINT64>(titleLists), std::memory_order_relaxed);
    g_a03SubmittedProloguesTotal.fetch_add(static_cast<UINT64>(prologueLists), std::memory_order_relaxed);
    g_a03SubmittedNativeListsTotal.fetch_add(static_cast<UINT64>(totalNativeLists), std::memory_order_relaxed);
    const size_t idx = (titleLists <= 1u) ? 0u : (titleLists <= 4u ? 1u : (titleLists <= 16u ? 2u : 3u));
    g_a03BatchSizeBuckets[idx].fetch_add(1ull, std::memory_order_relaxed);
}

UINT64 ComputeA03CpuSubmitPercentileUs(
    const std::array<UINT64, kA03SubmitLatencyBucketCount>& counts,
    UINT64 totalSamples,
    UINT64 maxUs,
    UINT32 permille) noexcept
{
    if (totalSamples == 0ull) return 0ull;
    const UINT64 rank = (std::max)(UINT64{1u}, (totalSamples * UINT64{permille} + 999ull) / 1000ull);
    UINT64 accum = 0ull;
    for (size_t i = 0u; i < kA03SubmitLatencyBucketCount; ++i) {
        accum += counts[i];
        if (accum >= rank) {
            const UINT64 upper = kA03SubmitLatencyUpperUs[i];
            if (upper == UINT64_MAX) {
                return (std::max)(maxUs, UINT64{32768u});
            }
            return (maxUs > 0ull && maxUs < upper) ? maxUs : upper;
        }
    }
    return maxUs;
}
StripedAtomicU64<16u> g_execRetainTicks{};
StripedAtomicU64<16u> g_execSelUavRecTicks{};
StripedAtomicU64<16u> g_execRbOrderWaitTicks{};
StripedAtomicU64<16u> g_execSubPrepTicks{};

class BindlessWriteWatchAdapter final {
public:
    using PfnXMemQueryWriteWatch5 = BOOL(WINAPI*)(
        const void* address,
        SIZE_T sizeBytes,
        void** outDirtyPages,
        ULONG_PTR* inOutPageCount,
        BOOL resetDirty);
    using PfnXMemHasWriteWatch2 = BOOL(WINAPI*)(const void* address, SIZE_T sizeBytes);

    enum class Mode : uint8_t {
        Unknown = 0u,
        None = 1u,
        XMem = 2u,
        Win32 = 3u,
        MultiSegment = 4u,
    };

    static BOOL WINAPI HasWriteWatchCallback(LPCVOID addr, SIZE_T size) noexcept
    {
        ResolvedInfo info{};
        Instance().ResolveInfo(addr, size, info);
        return (info.mode == Mode::XMem ||
                info.mode == Mode::Win32 ||
                info.mode == Mode::MultiSegment) ? TRUE : FALSE;
    }

    static BOOL WINAPI QueryWriteWatchCallback(
        PVOID baseAddr,
        SIZE_T regionSize,
        PVOID* outAddrs,
        ULONG_PTR* inOutCount,
        LPDWORD outGranularity,
        BOOL reset) noexcept
    {
        if (!baseAddr || regionSize == 0u || !outAddrs || !inOutCount || *inOutCount == 0u) {
            return FALSE;
        }
        auto& inst = Instance();
        ResolvedInfo info{};
        inst.ResolveInfo(baseAddr, regionSize, info);
        const uintptr_t callerBase = reinterpret_cast<uintptr_t>(baseAddr);
        auto remapPagesToCaller = [callerBase, queryBase = info.queryBase](
            PVOID* pages, ULONG_PTR count) noexcept {
            if (queryBase == callerBase || count == 0u) {
                return;
            }
            for (ULONG_PTR i = 0u; i < count; ++i) {
                const uintptr_t p = reinterpret_cast<uintptr_t>(pages[i]);
                if (p >= queryBase) {
                    pages[i] = reinterpret_cast<PVOID>(callerBase + (p - queryBase));
                }
            }
        };

        if (info.mode == Mode::XMem) {
            const auto fn = inst.xmemQuery_.load(std::memory_order_acquire);
            if (!fn) {
                return FALSE;
            }
            if (reset) {
                PVOID probeOne = nullptr;
                ULONG_PTR probeCount = 1u;
                const BOOL probeOk = fn(
                    reinterpret_cast<const void*>(info.queryBase), regionSize, &probeOne, &probeCount, FALSE);
                if (!probeOk) {
                    inst.Invalidate(baseAddr, regionSize);
                    return FALSE;
                }
                if (probeCount == 0u) {
                    *inOutCount = 0u;
                    if (outGranularity != nullptr) {
                        *outGranularity = 4096u;
                    }
                    return TRUE;
                }
            }
            const BOOL ok = fn(
                reinterpret_cast<const void*>(info.queryBase), regionSize, outAddrs, inOutCount, reset);
            if (ok && outGranularity != nullptr) {
                *outGranularity = 4096u;
            }
            if (!ok) {
                inst.Invalidate(baseAddr, regionSize);
            } else {
                remapPagesToCaller(outAddrs, *inOutCount);
            }
            return ok;
        }
        if (info.mode == Mode::Win32) {
            if (reset) {
                PVOID probeOne = nullptr;
                ULONG_PTR probeCount = 1u;
                DWORD probeGran = 4096u;
                const UINT probeRc = ::GetWriteWatch(
                    0u,
                    reinterpret_cast<PVOID>(info.queryBase),
                    regionSize,
                    &probeOne,
                    &probeCount,
                    &probeGran);
                if (probeRc != 0u) {
                    inst.Invalidate(baseAddr, regionSize);
                    return FALSE;
                }
                if (probeCount == 0u) {
                    *inOutCount = 0u;
                    if (outGranularity != nullptr) {
                        *outGranularity = (probeGran != 0u) ? probeGran : 4096u;
                    }
                    return TRUE;
                }
            }
            DWORD gran = 4096u;
            const UINT rc = ::GetWriteWatch(
                reset ? WRITE_WATCH_FLAG_RESET : 0u,
                reinterpret_cast<PVOID>(info.queryBase),
                regionSize,
                outAddrs,
                inOutCount,
                &gran);
            if (rc != 0u) {
                inst.Invalidate(baseAddr, regionSize);
                return FALSE;
            }
            remapPagesToCaller(outAddrs, *inOutCount);
            if (outGranularity != nullptr) {
                *outGranularity = (gran != 0u) ? gran : 4096u;
            }
            return TRUE;
        }
        if (info.mode == Mode::MultiSegment && info.segmentCount > 0u) {
            const auto fn = inst.xmemQuery_.load(std::memory_order_acquire);
            const ULONG_PTR capacity = *inOutCount;
            ULONG_PTR totalPages = 0u;
            DWORD effectiveGran = 4096u;
            for (uint8_t s = 0u; s < info.segmentCount && totalPages < capacity; ++s) {
                const Segment& seg = info.segments[s];
                ULONG_PTR segCount = capacity - totalPages;
                if (seg.useXmem) {
                    if (!fn) {
                        inst.Invalidate(baseAddr, regionSize);
                        return FALSE;
                    }
                    if (reset) {
                        PVOID probeOne = nullptr;
                        ULONG_PTR probeCount = 1u;
                        if (!fn(reinterpret_cast<const void*>(seg.base), seg.size,
                                &probeOne, &probeCount, FALSE)) {
                            inst.Invalidate(baseAddr, regionSize);
                            return FALSE;
                        }
                        if (probeCount == 0u) {
                            continue;
                        }
                    }
                    if (!fn(reinterpret_cast<const void*>(seg.base), seg.size,
                            outAddrs + totalPages, &segCount, reset)) {
                        inst.Invalidate(baseAddr, regionSize);
                        return FALSE;
                    }
                } else {
                    if (reset) {
                        PVOID probeOne = nullptr;
                        ULONG_PTR probeCount = 1u;
                        DWORD probeGran = 4096u;
                        if (::GetWriteWatch(
                                0u,
                                reinterpret_cast<PVOID>(seg.base),
                                seg.size,
                                &probeOne,
                                &probeCount,
                                &probeGran) != 0u) {
                            inst.Invalidate(baseAddr, regionSize);
                            return FALSE;
                        }
                        if (probeGran != 0u) {
                            effectiveGran = probeGran;
                        }
                        if (probeCount == 0u) {
                            continue;
                        }
                    }
                    DWORD segGran = 4096u;
                    if (::GetWriteWatch(
                            reset ? WRITE_WATCH_FLAG_RESET : 0u,
                            reinterpret_cast<PVOID>(seg.base),
                            seg.size,
                            outAddrs + totalPages,
                            &segCount,
                            &segGran) != 0u) {
                        inst.Invalidate(baseAddr, regionSize);
                        return FALSE;
                    }
                    if (segGran != 0u) {
                        effectiveGran = segGran;
                    }
                }
                remapPagesToCaller(outAddrs + totalPages, segCount);
                totalPages += segCount;
            }
            *inOutCount = totalPages;
            if (outGranularity != nullptr) {
                *outGranularity = effectiveGran;
            }
            return TRUE;
        }
        return FALSE;
    }

private:
    static constexpr size_t kShardCount = 16u;
    static constexpr size_t kSlotsPerShard = 8u;
    static constexpr size_t kMaxSegments = 16u;
    static constexpr UINT64 kProbeTtlMs = 4096ull;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    struct Segment {
        uintptr_t base = 0u;
        SIZE_T size = 0u;
        bool useXmem = false;
    };

    struct ResolvedInfo {
        uintptr_t queryBase = 0u;
        Mode mode = Mode::None;
        uint8_t segmentCount = 0u;
        std::array<Segment, kMaxSegments> segments{};
    };

    struct Entry {
        uintptr_t base = 0u;
        SIZE_T size = 0u;
        UINT64 lastProbeMs = 0ull;
        uint32_t xmemEpoch = 0u;
        uintptr_t queryBase = 0u;
        Mode mode = Mode::Unknown;
        uint8_t segmentCount = 0u;
        std::array<Segment, kMaxSegments> segments{};
    };

#pragma warning(push)
#pragma warning(disable : 4324)
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::array<Entry, kSlotsPerShard> entries{};
        uint32_t nextEvict = 0u;
    };
#pragma warning(pop)

    static BindlessWriteWatchAdapter& Instance() noexcept
    {
        static auto* s_adapter = new BindlessWriteWatchAdapter();
        return *s_adapter;
    }

    static size_t ShardIndex(uintptr_t base, SIZE_T size) noexcept
    {
        uintptr_t v = (base >> 12u) ^ (size >> 12u);
        v = (v ^ (v >> 30u)) * uintptr_t{0xBF58476D1CE4E5B9ull};
        v ^= v >> 27u;
        return static_cast<size_t>(v) & (kShardCount - 1u);
    }

    void EnsureXMemResolved() noexcept
    {
        if (xmemResolved_.load(std::memory_order_acquire)) {
            return;
        }
        const auto api = pc_compat::mapped_identity::Resolve();
        if (api.queryWriteWatch != nullptr || api.hasWriteWatch != nullptr ||
            ::GetModuleHandleW(L"xmem.dll") != nullptr) {
            xmemQuery_.store(api.queryWriteWatch, std::memory_order_release);
            xmemHas_.store(api.hasWriteWatch, std::memory_order_release);
            xmemResolved_.store(true, std::memory_order_release);
            if (api.queryWriteWatch != nullptr && api.hasWriteWatch != nullptr) {
                xmemResolveEpoch_.fetch_add(1u, std::memory_order_release);
            }
        }
    }

    bool ProbeCandidateRange(
        uintptr_t probeBase,
        SIZE_T size,
        PfnXMemHasWriteWatch2 hasFn,
        PfnXMemQueryWriteWatch5 queryFn,
        ResolvedInfo& out) const noexcept
    {
        out = ResolvedInfo{};
        out.queryBase = probeBase;
        if (probeBase < 0x10000u || size == 0u || size > (std::numeric_limits<uintptr_t>::max)() - probeBase) {
            return false;
        }
        const void* const probePtr = reinterpret_cast<const void*>(probeBase);
        if (hasFn != nullptr && queryFn != nullptr && hasFn(probePtr, size) != FALSE) {
            out.mode = Mode::XMem;
            return true;
        }

        // Walk VirtualQuery segments across the full range to verify every reservation
        // supports write-watch (avoiding false positives on multi-segment or MEM_MAPPED heaps).
        const uintptr_t rangeEnd = probeBase + size;
        uintptr_t cursor = probeBase;
        uintptr_t curAllocBase = 0u;
        uintptr_t curSpanStart = 0u;
        uintptr_t curSpanEnd = 0u;
        uint8_t segCount = 0u;
        std::array<Segment, kMaxSegments> segs{};

        auto finalizeSpan = [&]() noexcept -> bool {
            if (curSpanEnd <= curSpanStart) {
                return true;
            }
            if (segCount >= kMaxSegments) {
                return false;
            }
            const SIZE_T spanLen = static_cast<SIZE_T>(curSpanEnd - curSpanStart);
            const void* const spanPtr = reinterpret_cast<const void*>(curSpanStart);
            bool useXmem = false;
            if (hasFn != nullptr && queryFn != nullptr && hasFn(spanPtr, spanLen) != FALSE) {
                useXmem = true;
            } else {
                PVOID dummyPage = nullptr;
                ULONG_PTR dummyCount = 1u;
                DWORD dummyGran = 0u;
                const SIZE_T checkBytes = (std::min)(spanLen, SIZE_T{4096u});
                if (::GetWriteWatch(0u, const_cast<PVOID>(spanPtr), checkBytes,
                                    &dummyPage, &dummyCount, &dummyGran) != 0u) {
                    return false;
                }
            }
            segs[segCount++] = Segment{curSpanStart, spanLen, useXmem};
            return true;
        };

        while (cursor < rangeEnd) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (::VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) != sizeof(mbi) ||
                mbi.State == MEM_FREE ||
                mbi.Type != MEM_PRIVATE ||
                mbi.RegionSize == 0u) {
                return false;
            }
            const uintptr_t segBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const uintptr_t allocBase = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
            if (segBase > cursor || mbi.RegionSize <= (cursor - segBase)) {
                return false;
            }
            const uintptr_t segNext = (mbi.RegionSize > (std::numeric_limits<uintptr_t>::max)() - segBase)
                ? rangeEnd
                : (std::min)(rangeEnd, segBase + mbi.RegionSize);
            if (segNext <= cursor) {
                return false;
            }
            if (curSpanEnd == 0u) {
                curAllocBase = allocBase;
                curSpanStart = cursor;
                curSpanEnd = segNext;
            } else if (allocBase == curAllocBase && cursor == curSpanEnd) {
                curSpanEnd = segNext;
            } else {
                if (!finalizeSpan()) {
                    return false;
                }
                curAllocBase = allocBase;
                curSpanStart = cursor;
                curSpanEnd = segNext;
            }
            cursor = segNext;
        }
        if (!finalizeSpan() || segCount == 0u) {
            return false;
        }
        if (segCount == 1u) {
            out.mode = segs[0].useXmem ? Mode::XMem : Mode::Win32;
            return true;
        }
        out.mode = Mode::MultiSegment;
        out.segmentCount = segCount;
        out.segments = segs;
        return true;
    }

    void ResolveInfo(LPCVOID addr, SIZE_T size, ResolvedInfo& out) noexcept
    {
        out = ResolvedInfo{};
        if (!addr || size == 0u) {
            return;
        }
        EnsureXMemResolved();
        const uintptr_t base = reinterpret_cast<uintptr_t>(addr);
        const UINT64 nowMs = ::GetTickCount64();
        const uint32_t curXmemEpoch = xmemResolveEpoch_.load(std::memory_order_acquire);
        auto& shard = shards_[ShardIndex(base, size)];
        {
            AcquireSRWLockShared(&shard.lock);
            for (const auto& e : shard.entries) {
                if (e.base == base && e.size == size &&
                    e.xmemEpoch == curXmemEpoch &&
                    e.mode != Mode::Unknown) {
                    if (nowMs >= e.lastProbeMs && (nowMs - e.lastProbeMs) < kProbeTtlMs) {
                        out.queryBase = e.queryBase;
                        out.mode = e.mode;
                        out.segmentCount = e.segmentCount;
                        out.segments = e.segments;
                        ReleaseSRWLockShared(&shard.lock);
                        return;
                    }
                    break;
                }
            }
            ReleaseSRWLockShared(&shard.lock);
        }

        const auto hasFn = xmemHas_.load(std::memory_order_acquire);
        const auto queryFn = xmemQuery_.load(std::memory_order_acquire);
        ResolvedInfo probed{};
        probed.queryBase = base;
        if (!ProbeCandidateRange(base, size, hasFn, queryFn, probed)) {
            const UINT64 aliasVa = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(base));
            if (aliasVa >= 0x10000ull && aliasVa != static_cast<UINT64>(base)) {
                if (!ProbeCandidateRange(static_cast<uintptr_t>(aliasVa), size, hasFn, queryFn, probed)) {
                    probed = ResolvedInfo{};
                    probed.queryBase = base;
                }
            }
        }

        AcquireSRWLockExclusive(&shard.lock);
        bool updated = false;
        for (auto& e : shard.entries) {
            if (e.base == base && e.size == size) {
                e.lastProbeMs = nowMs;
                e.xmemEpoch = curXmemEpoch;
                e.queryBase = probed.queryBase;
                e.mode = probed.mode;
                e.segmentCount = probed.segmentCount;
                e.segments = probed.segments;
                updated = true;
                break;
            }
        }
        if (!updated) {
            auto& slot = shard.entries[shard.nextEvict & (kSlotsPerShard - 1u)];
            ++shard.nextEvict;
            slot = Entry{base, size, nowMs, curXmemEpoch, probed.queryBase,
                         probed.mode, probed.segmentCount, probed.segments};
        }
        ReleaseSRWLockExclusive(&shard.lock);
        out = probed;
    }

    void Invalidate(LPCVOID addr, SIZE_T size) noexcept
    {
        if (!addr || size == 0u) {
            return;
        }
        const uintptr_t base = reinterpret_cast<uintptr_t>(addr);
        auto& shard = shards_[ShardIndex(base, size)];
        AcquireSRWLockExclusive(&shard.lock);
        for (auto& e : shard.entries) {
            if (e.base == base && e.size == size) {
                e.mode = Mode::Unknown;
                e.lastProbeMs = 0ull;
                break;
            }
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

    std::atomic<bool> xmemResolved_{false};
    std::atomic<uint32_t> xmemResolveEpoch_{0u};
    std::atomic<PfnXMemQueryWriteWatch5> xmemQuery_{nullptr};
    std::atomic<PfnXMemHasWriteWatch2> xmemHas_{nullptr};
    std::array<Shard, kShardCount> shards_{};
};

using UmaTextureRange = std::pair<UINT64, UINT64>;

UINT64 UmaRangeEnd(UINT64 base, UINT64 bytes) noexcept
{
    return base + (std::min)(bytes, (std::numeric_limits<UINT64>::max)() - base);
}

UmaTextureRange TranslateUmaTextureRange(const UmaTextureRange& range) noexcept
{
    const UINT64 start = pc_compat::TranslateScarlettUmaAlias(range.first);
    // The exclusive end may be on an unmapped page.
    return {start, UmaRangeEnd(start, range.second - range.first)};
}

void CoalesceUmaTextureRanges(std::vector<UmaTextureRange>& ranges) noexcept
{
    std::sort(ranges.begin(), ranges.end());
    size_t mergedCount = 0u;
    for (const auto range : ranges) {
        if (mergedCount > 0u && range.first <= ranges[mergedCount - 1u].second) {
            auto& end = ranges[mergedCount - 1u].second;
            end = (std::max)(end, range.second);
        } else {
            ranges[mergedCount++] = range;
        }
    }
    ranges.resize(mergedCount);
}

struct FlushGpuPageTableScratch {
    std::vector<UmaTextureRange> mapTitleRanges;
    std::vector<UmaTextureRange> mapCpuRanges;
    std::vector<UmaTextureRange> unmapTitleRanges;
    std::vector<UmaTextureRange> unmapCpuRanges;
    bool overflow = false;

    static void Report(void* context, uint64_t begin, uint64_t end, bool isMap) noexcept
    {
        auto& self = *static_cast<FlushGpuPageTableScratch*>(context);
        if (self.overflow || begin >= end) return;
        auto& dst = isMap ? self.mapTitleRanges : self.unmapTitleRanges;
        try {
            if (!dst.empty() && dst.back().second == begin) dst.back().second = end;
            else dst.emplace_back(begin, end);
        } catch (const std::bad_alloc&) {
            self.overflow = true;
        }
    }

    void Reset() noexcept
    {
        auto resetVec = [](auto& v, size_t maxCap) noexcept {
            if (v.capacity() > maxCap) {
                std::decay_t<decltype(v)>{}.swap(v);
            } else {
                v.clear();
            }
        };
        resetVec(mapTitleRanges, 512u);
        resetVec(mapCpuRanges, 512u);
        resetVec(unmapTitleRanges, 512u);
        resetVec(unmapCpuRanges, 512u);
        overflow = false;
    }
};

FlushGpuPageTableScratch& AcquireFlushGpuPageTableScratch() noexcept
{
    static thread_local FlushGpuPageTableScratch tlScratch;
    return tlScratch;
}

} // namespace

// XMem publishes the actual processed/attempted ranges from its validated
// snapshot. Never re-read the title's arrays after mutating the page table.
void ProcessFlushGpuPageTableInvalidations(FlushGpuPageTableScratch& scratch)
{
    auto& mapTitleRanges = scratch.mapTitleRanges;
    auto& mapCpuRanges = scratch.mapCpuRanges;
    auto& unmapTitleRanges = scratch.unmapTitleRanges;
    auto& unmapCpuRanges = scratch.unmapCpuRanges;

    if (mapTitleRanges.empty() && unmapTitleRanges.empty()) {
        return;
    }

    // Any map or unmap invalidates cached writable-completion OS regions across all threads.
    BumpWritableCompletionCacheGlobalEpoch();

    auto buildCpuAndCoalesce = [](std::vector<UmaTextureRange>& titleVec,
                                  std::vector<UmaTextureRange>& cpuVec) {
        if (titleVec.empty()) {
            return;
        }
        // Adjacent title ranges can map to different CPU aliases.
        cpuVec.reserve(titleVec.size());
        for (const auto& range : titleVec) {
            const auto cpuRange = TranslateUmaTextureRange(range);
            if (cpuRange.first < cpuRange.second) {
                cpuVec.push_back(cpuRange);
            }
        }
        CoalesceUmaTextureRanges(titleVec);
        CoalesceUmaTextureRanges(cpuVec);
    };
    buildCpuAndCoalesce(mapTitleRanges, mapCpuRanges);
    buildCpuAndCoalesce(unmapTitleRanges, unmapCpuRanges);
    // Both map and unmap can replace the memory identity of a title address.
    for (const auto& range : mapTitleRanges) InvalidateRecordedValueProducers(range.first, range.second);
    for (const auto& range : mapCpuRanges) InvalidateRecordedValueProducers(range.first, range.second);
    for (const auto& range : unmapTitleRanges) InvalidateRecordedValueProducers(range.first, range.second);
    for (const auto& range : unmapCpuRanges) InvalidateRecordedValueProducers(range.first, range.second);
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    uint64_t totalCancelledDeferredWrites = 0ull;
    for (const auto& range : unmapTitleRanges) {
        if (range.first < range.second) {
            roGuard.DisarmRange(range.first, range.second - range.first);
            pc_compat::hwrt::NotifyHwRtRangeUnmapped(range.first, range.second - range.first);
            totalCancelledDeferredWrites +=
                pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(
                    range.first, range.second);
        }
    }
    for (const auto& range : mapTitleRanges) {
        if (range.first < range.second) {
            roGuard.DisarmRange(range.first, range.second - range.first);
            totalCancelledDeferredWrites +=
                pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(
                    range.first, range.second);
        }
    }
    if (!unmapTitleRanges.empty()) {
        InvalidateUmaBufferPoolRanges(unmapTitleRanges.data(), unmapTitleRanges.size());
        pc_compat::srv_backing::RetireUnmappedUmaBufferSlabRanges(
            unmapTitleRanges.data(), unmapTitleRanges.size(), /*verifyWithdrawn=*/true);
        if (auto descBridge = LockExecDescriptorBridge()) {
            (void)descBridge->PurgeUnmappedNativeViews(
                unmapTitleRanges.data(), unmapTitleRanges.size());
        }
    }
    if (!mapTitleRanges.empty()) {
        InvalidateUmaBufferPoolRanges(mapTitleRanges.data(), mapTitleRanges.size());
        pc_compat::srv_backing::InvalidateUmaBufferSlabPoolRanges(
            mapTitleRanges.data(), mapTitleRanges.size());
        if (auto descBridge = LockExecDescriptorBridge()) {
            for (const auto& [begin, end] : mapTitleRanges) {
                (void)descBridge->NotifyTitleVaResourceCreated(begin, end - begin, /*skipRegistryMutationNotify=*/true);
            }
            for (const auto& [begin, end] : mapCpuRanges) {
                (void)descBridge->NotifyTitleVaResourceCreated(begin, end - begin, /*skipRegistryMutationNotify=*/true);
            }
        }
    }
    if (!unmapCpuRanges.empty()) {
        pc_compat::srv_backing::InvalidateUmaBufferSlabPoolRanges(
            unmapCpuRanges.data(), unmapCpuRanges.size());
    }
    for (const auto& range : unmapCpuRanges) {
        if (range.first < range.second) {
            totalCancelledDeferredWrites +=
                pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(
                    range.first, range.second);
        }
    }
    for (const auto& range : mapCpuRanges) {
        if (range.first < range.second) {
            totalCancelledDeferredWrites +=
                pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(
                    range.first, range.second);
        }
    }
    if (totalCancelledDeferredWrites != 0ull) {
        GetSubmissionSoundnessCounters().deferredWriteCancelledOnRemap.fetch_add(
            totalCancelledDeferredWrites, std::memory_order_relaxed);
    }
}

namespace {

bool TryPublishDeferredCompletionQword(UINT64 resolvedAddress, UINT64 value) noexcept
{
    if (!IsWritableCompletionQword(resolvedAddress)) {
        sync_diag::Note(sync_diag::PublishWrite, resolvedAddress, value, 64, 0);
        return false;
    }
    __try {
        *reinterpret_cast<volatile UINT64*>(static_cast<UINT_PTR>(resolvedAddress)) = value;
        sync_diag::Note(sync_diag::PublishWrite, resolvedAddress, value, 64, 1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        InvalidateWritableCompletionCache(resolvedAddress);
        return false;
    }
}

__declspec(noinline) bool TryPublishDeferredCompletionDword(UINT64 resolvedAddress, UINT32 value) noexcept
{
    if (resolvedAddress == 0ull || (resolvedAddress % sizeof(UINT32)) != 0ull) {
        return false;
    }
    const UINT64 alignedQword = resolvedAddress & ~7ull;
    if (!IsWritableCompletionQword(alignedQword)) {
        return false;
    }
    __try {
        *reinterpret_cast<volatile UINT32*>(static_cast<UINT_PTR>(resolvedAddress)) = value;
        sync_diag::Note(sync_diag::PublishWrite, resolvedAddress, value, 32, 1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        InvalidateWritableCompletionCache(alignedQword);
        return false;
    }
}

bool PublishProfiledDeferredCompletionDword(UINT64 address, UINT32 value) noexcept
{
    LARGE_INTEGER begin{}, end{};
    QueryPerformanceCounter(&begin);
    const bool published = TryPublishDeferredCompletionDword(address, value);
    QueryPerformanceCounter(&end);
    if (end.QuadPart >= begin.QuadPart) {
        NoteReadbackCompletionProfileTicks(0ull, 0ull,
            static_cast<UINT64>(end.QuadPart - begin.QuadPart));
    }
    return published;
}

} // namespace

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::QueryInterface(ScarlettCommandQueue* self, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!IsEqualIID(iid, __uuidof(ID3D12CommandQueue)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Pageable)) &&
        !IsEqualIID(iid, __uuidof(ID3D12DeviceChild)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Object)) &&
        !IsEqualIID(iid, __uuidof(IUnknown))) {
        return E_NOINTERFACE;
    }
    AddRef(self);
    *out = self;
    return S_OK;
}

ULONG STDMETHODCALLTYPE ScarlettCommandQueue::AddRef(ScarlettCommandQueue* self)
{
    return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE ScarlettCommandQueue::Release(ScarlettCommandQueue* self)
{
    const ULONG remaining = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (!remaining) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
            asyncLane->FlushQueue(self, /*eraseAfter=*/true);
        }
        HeldQueueHub::Instance().FlushQueue(self, /*eraseAfter=*/true);
        GpuValueSyncHub::Instance().ForgetQueue(self);
        QueueWritebackTimeline::Instance().ForgetQueue(self);
        ForgetReadbackCopyQueue(self);
        // Keep the queue identity stable until native retirement is finished.
        const auto retiringQueue = self->desktop;
        delete self;
        // Native retirement has drained. Release range-ledger fence/device
        // references even when no subsequent list will invoke admission.
        QueueWritebackTimeline::Instance().CollectCompletedReadbacks();
        CrossQueueWriteSerializer::Instance().ForgetQueue(retiringQueue.Get());
        ForgetUmaBufferPrologueQueue(retiringQueue.Get());
    }
    return remaining;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::GetPrivateData(
    ScarlettCommandQueue* self, REFGUID guid, UINT* pDataSize, void* pData)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->GetPrivateData(guid, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::SetPrivateData(
    ScarlettCommandQueue* self, REFGUID guid, UINT dataSize, const void* pData)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->SetPrivateData(guid, dataSize, pData);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::SetPrivateDataInterface(
    ScarlettCommandQueue* self, REFGUID guid, const IUnknown* pData)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->SetPrivateDataInterface(guid, pData);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::SetName(
    ScarlettCommandQueue* self, LPCWSTR name)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->SetName(name);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::GetTimestampFrequency(ScarlettCommandQueue* self, UINT64* frequency)
{
    if (frequency) *frequency = 0;
    if (!self || !self->desktop || !frequency) {
        return E_POINTER;
    }
    const HRESULT hr = self->desktop->GetTimestampFrequency(frequency);
    static std::atomic<uint64_t> s_tsFreqTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_tsFreqTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett queue timestamp frequency=%llu -> 0x%08lX",
                         SUCCEEDED(hr) ? *frequency : 0ULL, static_cast<DWORD>(hr));
    }
    return hr;
}

namespace queue_sync_detail {

HRESULT SignalImmediate(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    if (!fence) {
        return E_POINTER;
    }
    HRESULT observedRemoved = S_OK;
    if (IsDeviceRemovedObserved(&observedRemoved)) {
        return observedRemoved;
    }
    auto& writebacks = QueueWritebackTimeline::Instance();
    const auto order = writebacks.LockSubmission(self);
    const HRESULT dependencyHr = self->dependencyFailure.load(std::memory_order_acquire);
    if (FAILED(dependencyHr)) return dependencyHr;
    HRESULT hr = writebacks.CheckSignalPublication(self);
    if (hr == S_FALSE) return hr;
    if (SUCCEEDED(hr)) {
        if (const auto wrapper = pc_compat::ScarlettFence::WrapperReference(fence)) {
            UINT64 marker = 0ull;
            hr = self->submission.SignalExternalFence(wrapper->NativeFence(), value, &marker);
            // The marker is exact for this native submission. The latest
            // queue-wide marker can already cover unrelated later work.
            if (wrapper->RecordQueueSignal(value, self->submission.CachedCompletionFenceRaw(), marker)) {
                HeldQueueHub::Instance().NotifyNativeSignalSubmitted();
            }
        } else {
            hr = self->submission.WithActiveQueue([fence, value](ID3D12CommandQueue* queue) {
                return queue->Signal(fence, value);
            });
        }
    }
    // Avoid flooding the ring with tens of thousands of ordinary frame
    // signals. The held-front trace records the actual blocked signal.
    if (FAILED(hr)) sync_diag::Note(sync_diag::TitleFenceSignal, sync_diag::Ptr(self),
        sync_diag::Ptr(fence), value, static_cast<UINT32>(hr));
    if (FAILED(hr)) {
        LogDeviceRemovedOnce(self, "Signal", hr, 1u, "fenceValue", value);
    }
    static std::atomic<uint64_t> s_signalTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_signalTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett queue signal value=%llu -> 0x%08lX",
                         value, static_cast<DWORD>(hr));
    }
    return hr;
}

HRESULT CheckTitleFenceWait(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value,
                            RequiredCrossQueueFenceWait& outWait) noexcept
{
    HRESULT observedRemoved = S_OK;
    if (IsDeviceRemovedObserved(&observedRemoved)) return observedRemoved;
    const HRESULT dependencyHr = self->dependencyFailure.load(std::memory_order_acquire);
    if (FAILED(dependencyHr)) return dependencyHr;
    const auto wrapper = pc_compat::ScarlettFence::WrapperReference(fence);
    const HRESULT hr = pc_compat::CheckFenceProgress(wrapper ? wrapper->NativeFence() : fence, value);
    if (IsDeviceRemovedHResult(hr)) MarkDeviceRemovedObserved(hr);
    if (hr != S_FALSE || !wrapper) return hr;

    // Never send a future title wait to the GPU. This marker is from a
    // completed CPU submission and cannot be rewound by title fence writes.
    wrapper->GetSubmittedQueueSignal(value, outWait.fence, outWait.value);
    if (!outWait.fence) return S_FALSE;
    if (outWait.fence.Get() == self->submission.CachedCompletionFenceRaw()) {
        // The producer precedes this consumer on the same native queue.
        outWait = {};
    }
    return S_OK;
}

} // namespace queue_sync_detail

namespace {

// Signal and Wait have distinct native semantics but the same held-queue
// ordering contract. Keep admission and deferred ownership in one place.
HRESULT DispatchSynchronousFenceOp(ScarlettCommandQueue* self, ID3D12Fence* fence,
                                  UINT64 value, HeldQueueOp::Kind kind)
{
    if (!self || !fence) return E_POINTER;
    auto makeOp = [&] {
        HeldQueueOp op{};
        op.kind = kind;
        op.fence = fence;
        op.fenceValue = value;
        return op;
    };
    auto& held = HeldQueueHub::Instance();
    if (held.HasAnyHeld() && held.TryEnqueueIfQueueHeldOrDraining(self, makeOp())) {
        return S_OK;
    }
    const bool signal = kind == HeldQueueOp::Kind::Signal;
    RequiredCrossQueueFenceWait titleFenceWait{};
    HRESULT hr = signal ? SignalImmediate(self, fence, value)
                        : CheckTitleFenceWait(self, fence, value, titleFenceWait);
    if (!signal) {
        if (hr == S_OK && titleFenceWait.fence) {
            hr = EnqueueRequiredFenceWaits(self, {&titleFenceWait, 1u});
        }
        sync_diag::Note(sync_diag::TitleFenceWait, sync_diag::Ptr(self),
            sync_diag::Ptr(fence), value, hr == S_OK, static_cast<UINT32>(hr));
    }
    if (hr != S_FALSE) return hr;
    if (!held.TryEnqueueIfQueueHeldOrDraining(self, makeOp(), false)) {
        HRESULT removed = DXGI_ERROR_DEVICE_REMOVED;
        IsDeviceRemovedObserved(&removed);
        return removed;
    }
    return self->dependencyFailure.load(std::memory_order_acquire);
}

} // namespace

namespace queue_sync_detail {

HRESULT SignalSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    return DispatchSynchronousFenceOp(self, fence, value, HeldQueueOp::Kind::Signal);
}

HRESULT WaitSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    return DispatchSynchronousFenceOp(self, fence, value, HeldQueueOp::Kind::Wait);
}

} // namespace queue_sync_detail

namespace {

HRESULT DispatchTitleFenceOp(ScarlettCommandQueue* self, ID3D12Fence* fence,
                             UINT64 value, bool signal)
{
    if (!self || !fence) return E_POINTER;
    // UINT64_MAX is D3D12's device-removed sentinel, never a title fence point.
    // Validate before asynchronous admission, where an error would otherwise
    // be returned only after the caller has already observed S_OK.
    if (value == pc_compat::ScarlettFence::kRemoved) return E_INVALIDARG;
    const HRESULT dependencyHr = self->dependencyFailure.load(std::memory_order_acquire);
    if (FAILED(dependencyHr)) return dependencyHr;
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            HRESULT observedRemoved = S_OK;
            if (IsDeviceRemovedObserved(&observedRemoved)) return observedRemoved;
            if (asyncLane->TryEnqueueFenceOpIfQueueActive(
                    signal ? OrderedAsyncOp::Kind::Signal : OrderedAsyncOp::Kind::Wait,
                    self, fence, value)) {
                return S_OK;
            }
        }
    }
    return signal ? SignalSynchronousDispatch(self, fence, value)
                  : WaitSynchronousDispatch(self, fence, value);
}

HRESULT FlushTitleQueueAsyncLane(ScarlettCommandQueue* self)
{
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            return asyncLane->FlushQueue(self, /*eraseAfter=*/false, 5000u);
        }
    }
    return S_OK;
}

} // namespace

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::Signal(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    return DispatchTitleFenceOp(self, fence, value, true);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::Wait(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    return DispatchTitleFenceOp(self, fence, value, false);
}

namespace {

HRESULT PresentXImmediate(ScarlettCommandQueue* self, UINT count,
                          const pc_compat::ScarlettPresentPlane* planes)
{
    if (!self) return E_POINTER;
    LARGE_INTEGER apiStart{};
    UINT submittedPlaneMask = 0u;
    if (self->frameTiming && count && count <= 2u && planes) {
        QueryPerformanceCounter(&apiStart);
    }
    const bool tracePerf = pc_compat::TraceEnabled();
    const bool timePresent = tracePerf || PhaseProfileEnabled();
    const auto queryPresentTicks = []() noexcept -> UINT64 {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart > 0 ? static_cast<UINT64>(now.QuadPart) : 0ull;
    };
    g_presentAsyncLaneDrainCalls.fetch_add(1ull, std::memory_order_relaxed);
    const UINT64 asyncDrainStart = timePresent ? queryPresentTicks() : 0ull;
    const HRESULT asyncHr = FlushTitleQueueAsyncLane(self);
    if (timePresent && asyncDrainStart != 0ull) {
        const UINT64 asyncDrainEnd = queryPresentTicks();
        if (asyncDrainEnd >= asyncDrainStart) {
            g_presentAsyncLaneDrainTicks.fetch_add(asyncDrainEnd - asyncDrainStart, std::memory_order_relaxed);
        }
    }
    if (FAILED(asyncHr)) return asyncHr;
    HRESULT observedRemoved = S_OK;
    if (IsDeviceRemovedObserved(&observedRemoved)) {
        if (HeldQueueHub::Instance().HasAnyHeld()) {
            HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/true);
        }
        LogDeviceRemovedOnce(self, "PresentX", observedRemoved, count);
        return observedRemoved;
    }
    if (HeldQueueHub::Instance().HasRetainedWorkFor(self)) {
        // Present orders only its own queue and leaves a timed-out recording
        // retained for the producer to release later.
        // This wait can dominate UI frames. Use the existing counters in
        // Release telemetry so the wall time is available without tracing.
        g_presentHeldQueueWaitCalls.fetch_add(1ull, std::memory_order_relaxed);
        const UINT64 heldStart = queryPresentTicks();
        const HRESULT flushHr = HeldQueueHub::Instance().WaitForRetained(self);
        const UINT64 heldEnd = queryPresentTicks();
        if (heldStart != 0ull && heldEnd >= heldStart) {
            g_presentHeldQueueWaitTicks.fetch_add(heldEnd - heldStart, std::memory_order_relaxed);
        }
        if (FAILED(flushHr)) return flushHr;
    }
    const HRESULT dependencyHr = self->dependencyFailure.load(std::memory_order_acquire);
    if (FAILED(dependencyHr)) return dependencyHr;
    g_presentWritebackWaitCalls.fetch_add(1ull, std::memory_order_relaxed);
    {
        const UINT64 wbStart = queryPresentTicks();
        // Present only waits on publication within a best-effort budget.
        const HRESULT landedHr = QueueWritebackTimeline::EnsureLanded(10u);
        const UINT64 wbEnd = queryPresentTicks();
        if (wbStart != 0ull && wbEnd >= wbStart) {
            g_presentWritebackWaitTicks.fetch_add(wbEnd - wbStart, std::memory_order_relaxed);
        }
        if (landedHr == E_OUTOFMEMORY) {
            pc_compat::Trace("[pc_compat] Present skipped its publication wait: out of memory");
        }
    }
    GpuValueSyncHub::Instance().CollectCompleted();
    if (IsDeviceRemovedObserved(&observedRemoved)) return observedRemoved;
    EnsureDirectStorageWriteNotifyHooked();
    if (self->activePassShared) {
        self->activePassShared->frameCounter.fetch_add(1u, std::memory_order_relaxed);
    }
    static std::atomic<uint64_t> s_presentTrace{0};
    const bool logPresent = pc_compat::ShouldSampleHotTrace(s_presentTrace);
    if (logPresent) {
        pc_compat::Trace("[pc_compat] Scarlett PresentX planes=%u resources=%u",
                         count, count && planes ? planes->resourceCount : 0u);
        if (count == 1u && planes &&
            planes->resourceCount == 1u && planes->resources && planes->resources[0]) {
            if (auto* source = pc_compat::ScarlettResource::Unwrap(planes->resources[0])) {
                const auto desc = source->GetDesc();
                pc_compat::Trace("[pc_compat][translated-present-source] res=%p extent=%llux%u fmt=%u",
                    static_cast<const void*>(source), static_cast<unsigned long long>(desc.Width),
                    desc.Height, static_cast<UINT>(desc.Format));
            }
        }
    }
    LARGE_INTEGER presentStart{};
    LARGE_INTEGER presentEnd{};
    ComPtr<ID3D12CommandQueue> activeQueue;
    ComPtr<IDXGIFactory2> activeFactory;
    pc_compat::ScarlettCaptureFrame selectedCaptureFrame{};
    bool selectedCaptureIsGbuffer = false;
    HRESULT hr = self->submission.WithActiveQueue([&](ID3D12CommandQueue* queue) -> HRESULT {
        if (count && !self->cachedDxgiFactory) {
            const auto& runtime = Runtime();
            if (!runtime.createDxgiFactory2) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            ComPtr<IDXGIFactory2> factory;
            const HRESULT status = runtime.createDxgiFactory2(0, IID_PPV_ARGS(factory.GetAddressOf()));
            if (FAILED(status)) {
                return status;
            }
            self->cachedDxgiFactory = std::move(factory);
        }
        activeQueue = queue;
        activeFactory = self->cachedDxgiFactory;
        return S_OK;
    });
    if (SUCCEEDED(hr)) {
        if (timePresent) {
            QueryPerformanceCounter(&presentStart);
        }
        if (const auto* hudShared = self->activePassShared.get()) {
            const uint64_t trDraws = hudShared->translatedDrawsThisFrame.load(std::memory_order_relaxed);
            const uint64_t trMesh = hudShared->translatedMeshDrawsThisFrame.load(std::memory_order_relaxed);
            const uint64_t tr3d = hudShared->translated3dDrawsThisFrame.load(std::memory_order_relaxed);
            const uint64_t fIdx = hudShared->frameIndex.load(std::memory_order_relaxed) + 1ull;
            const uint64_t hudGbCnt = trMesh;
            const uint64_t hudUiCnt = (trDraws >= tr3d) ? (trDraws - tr3d) : 0ull;
            const uint64_t hudTotCnt = trDraws;
            const bool is3dMode = (trMesh > 0ull) || (tr3d >= 8ull);
            if (is3dMode && (pc_compat::ScarlettGbufferCapture::IsEnabled() ||
                             pc_compat::ScarlettPassProbeCapture::IsEnabled())) {
                const auto frame = hudShared->NextCaptureFrame();
                selectedCaptureIsGbuffer = pc_compat::ScarlettGbufferCapture::IsEnabled() &&
                    pc_compat::ScarlettGbufferCapture::IsTarget3dFrame(frame.scene);
                if (selectedCaptureIsGbuffer || pc_compat::ScarlettPassProbeCapture::IsTarget3dFrame(frame.scene)) {
                    selectedCaptureFrame = frame;
                }
            }
            pc_compat::PresenterTelemetryInput panelTel{};
            panelTel.gbDraws = static_cast<uint32_t>(hudGbCnt > UINT32_MAX ? UINT32_MAX : hudGbCnt);
            panelTel.uiDraws = static_cast<uint32_t>(hudUiCnt > UINT32_MAX ? UINT32_MAX : hudUiCnt);
            panelTel.totalDraws = static_cast<uint32_t>(hudTotCnt > UINT32_MAX ? UINT32_MAX : hudTotCnt);
            panelTel.frameIndex = fIdx;
            panelTel.is3d = is3dMode;
            const auto bufStats = pc_compat::d3d12_internal::SnapshotUmaBufferRefreshStats();
            const auto& detileStats = pc_compat::d3d12_internal::cmdlist3d::uma_internal::GlobalUmaDetileTelemetry();
            const uint64_t totalDispatches =
                pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters()
                    .recorded.load(std::memory_order_relaxed);
            static std::atomic<uint64_t> s_prevPresentDispatches{0ull};
            const uint64_t prevDispatches =
                s_prevPresentDispatches.exchange(totalDispatches, std::memory_order_relaxed);
            const uint64_t frameDispatches =
                (totalDispatches >= prevDispatches) ? (totalDispatches - prevDispatches) : 0ull;
            panelTel.dispatchCount = static_cast<uint32_t>(
                frameDispatches > UINT32_MAX ? UINT32_MAX : frameDispatches);
            panelTel.meshDispatchCount = static_cast<uint32_t>(trMesh > UINT32_MAX ? UINT32_MAX : trMesh);
            panelTel.umaBufferSyncCount = bufStats.uploadHeapSyncs + bufStats.defaultHeapSyncs;
            panelTel.umaBufferSyncBytes = bufStats.uploadHeapBytes + bufStats.defaultHeapBytes;
            panelTel.umaTextureSyncCount = detileStats.gpuHits.load(std::memory_order_relaxed) +
                detileStats.cpuFallbackSmall.load(std::memory_order_relaxed) +
                detileStats.cpuFallbackOther.load(std::memory_order_relaxed);
            panelTel.umaCacheHits = bufStats.writeWatchSkips + bufStats.memoSkips;
            panelTel.umaCacheMisses = panelTel.umaBufferSyncCount + panelTel.umaTextureSyncCount;
            ComPtr<ID3D12Resource> renderTargetRes;
            if (is3dMode && self->activePassShared) {
                renderTargetRes = self->activePassShared->SnapshotHdrSceneTarget();
                if (!renderTargetRes) {
                    ComPtr<ID3D12Resource> gb0, gb1, gb2, gbDsv;
                    DXGI_FORMAT f0{}, f1{}, f2{}, fd{};
                    self->activePassShared->SnapshotGBufferTargets(gb0, f0, gb1, f1, gb2, f2, gbDsv, fd);
                    renderTargetRes = std::move(gb0);
                }
            }
            ID3D12Resource* dimSrc = renderTargetRes.Get();
            if (!dimSrc && count >= 1u && planes &&
                planes[0].resourceCount >= 1u && planes[0].resources && planes[0].resources[0]) {
                dimSrc = pc_compat::ScarlettResource::Unwrap(planes[0].resources[0]);
            }
            if (dimSrc) {
                // NEW-Q2-5: the scene target persists across frames, so its
                // immutable description is read once and reused. The cache
                // holds a strong reference to the resource it keyed on, so
                // the address cannot be reused by a newly created resource
                // while the entry lives (no same-address-new ABA), and a
                // different target simply replaces the entry.
                static thread_local ComPtr<ID3D12Resource> s_cachedDimRes;
                static thread_local D3D12_RESOURCE_DESC s_cachedDimDesc{};
                if (s_cachedDimRes.Get() != dimSrc) {
                    s_cachedDimRes = dimSrc;
                    s_cachedDimDesc = dimSrc->GetDesc();
                }
                const D3D12_RESOURCE_DESC& dimDesc = s_cachedDimDesc;
                if (dimDesc.Width > 0ull && dimDesc.Height > 0u) {
                    panelTel.renderWidth = static_cast<uint32_t>(
                        dimDesc.Width > UINT32_MAX ? UINT32_MAX : dimDesc.Width);
                    panelTel.renderHeight = dimDesc.Height;
                }
            }
            self->presenter.SetPanelTelemetry(panelTel);
        }
        {
            // A03 / R129: Narrow Present upload waits from auxiliary queue tail to the
            // actual presented plane resources whenever no diagnostic frame capture is active
            // and every plane resource unwraps cleanly.
            std::array<const ID3D12Resource*, 16u> presentResources{};
            size_t presentResCount = 0u;
            bool presentSetComplete =
                (selectedCaptureFrame == pc_compat::ScarlettCaptureFrame{}) && !selectedCaptureIsGbuffer;
            uint32_t presentDomainMask = pc_compat::uma_upload::kDomainTexture;
            if (count > 0u) {
                if (!planes) {
                    presentSetComplete = false;
                    presentDomainMask = pc_compat::uma_upload::kDomainAll;
                } else {
                    for (UINT p = 0u; presentSetComplete && p < count; ++p) {
                        if (planes[p].resourceCount > 0u && !planes[p].resources) {
                            presentSetComplete = false;
                            presentDomainMask = pc_compat::uma_upload::kDomainAll;
                            break;
                        }
                        for (UINT r = 0u; r < planes[p].resourceCount; ++r) {
                            if (!planes[p].resources[r]) continue;
                            ID3D12Resource* unwrapped =
                                pc_compat::ScarlettResource::Unwrap(planes[p].resources[r]);
                            if (!unwrapped) {
                                presentSetComplete = false;
                                presentDomainMask = pc_compat::uma_upload::kDomainAll;
                                break;
                            }
                            if (unwrapped->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                                presentDomainMask = pc_compat::uma_upload::kDomainAll;
                            }
                            bool dup = false;
                            for (size_t k = 0u; k < presentResCount; ++k) {
                                if (presentResources[k] == unwrapped) {
                                    dup = true;
                                    break;
                                }
                            }
                            if (!dup) {
                                if (presentResCount >= presentResources.size()) {
                                    presentSetComplete = false;
                                    break;
                                }
                                presentResources[presentResCount++] = unwrapped;
                            }
                        }
                    }
                }
            }
            if (presentSetComplete && presentResCount > 1u) {
                std::sort(presentResources.begin(),
                          presentResources.begin() + static_cast<std::ptrdiff_t>(presentResCount),
                          std::less<const ID3D12Resource*>{});
            }
            pc_compat::uma_upload::ConsumerResourceWaitFilter presentWaitFilter{};
            presentWaitFilter.sortedResources =
                (presentSetComplete && presentResCount > 0u) ? presentResources.data() : nullptr;
            presentWaitFilter.resourceCount = presentSetComplete ? presentResCount : 0u;
            presentWaitFilter.domainMask = presentDomainMask;
            presentWaitFilter.callSite = pc_compat::uma_upload::UploadWaitCallSite::PresentPending;
            presentWaitFilter.provenComplete = presentSetComplete;
            presentWaitFilter.callerHoldsStrongRefs = presentSetComplete;

            const auto order = QueueWritebackTimeline::Instance().LockSubmission(self);
            g_presentPendingUploadWaitCalls.fetch_add(1ull, std::memory_order_relaxed);
            const UINT64 presentWaitStart = timePresent ? queryPresentTicks() : 0ull;
            hr = pc_compat::uma_upload::WaitPendingAsyncUploadsOnQueue(
                activeQueue.Get(), presentDomainMask, &presentWaitFilter);
            if (timePresent && presentWaitStart != 0ull) {
                const UINT64 presentWaitEnd = queryPresentTicks();
                if (presentWaitEnd >= presentWaitStart) {
                    g_presentUploadSyncTicks.fetch_add(
                        presentWaitEnd - presentWaitStart, std::memory_order_relaxed);
                }
            }
            if (FAILED(hr)) queue_sync_detail::RecordQueueDependencyFailure(self, hr);
        }
        queue_state_detail::NoteUnconditionalQueueWork();
        if (SUCCEEDED(hr)) {
            // Scarlett present planes transition to COMMON (desktop PRESENT) before PresentX.
            hr = self->presenter.Present(
                activeQueue.Get(), count, planes, activeFactory.Get(),
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
                &submittedPlaneMask, selectedCaptureFrame);
        }
        pc_compat::translated_shader_cache::AdvancePsoLruClockMs(GetTickCount64());
        pc_compat::translated_shader_cache::NotifyPresentFrameEnd();
        if (SUCCEEDED(hr)) {
            if (auto descBridge = LockExecDescriptorBridge()) {
                descBridge->RetireCompletedDirectCbvBounds(/*allowFlip=*/true);
            }
            const uint64_t presentedFrameIdx = self->activePassShared
                ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
                : 0ull;
            NotifyGpuKeepAwakePresent();
            pc_compat::hwrt::NotifyHwRtFramePresented(presentedFrameIdx);
        }
        if (timePresent) {
            QueryPerformanceCounter(&presentEnd);
        }
    }
    if (logPresent || FAILED(hr)) {
        pc_compat::Trace("[pc_compat] Scarlett PresentX -> 0x%08lX", static_cast<DWORD>(hr));
    }
    if (FAILED(hr)) {
        LogDeviceRemovedOnce(self, "PresentX", hr, count);
    }
    pc_compat::ScarlettCaptureFrame confirmedCaptureFrame{};
    bool had3dActivityThisFrame = false;
    UINT64 telemetry3dDraws = 0ull;
    if (SUCCEEDED(hr) && self->activePassShared) {
        const UINT64 mesh = self->activePassShared->translatedMeshDrawsThisFrame.load(std::memory_order_relaxed);
        const UINT64 draws = self->activePassShared->translated3dDrawsThisFrame.load(std::memory_order_relaxed);
        had3dActivityThisFrame = mesh > 0u || draws >= 8u;
        telemetry3dDraws = mesh > 0u ? mesh : draws;
        if (had3dActivityThisFrame) {
            const UINT scene = self->activePassShared->scene3dFramesPresented.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (selectedCaptureFrame.present) {
                confirmedCaptureFrame = {scene, self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull};
            }
        }
    }
    std::shared_ptr<pc_compat::PhysicalMemoryAccount> budget = self->vramBudget.lock();
    if (!budget) {
        budget = LookupPhysicalAccountForSharedState(self->activePassShared.get());
        if (!budget) {
            budget = pc_compat::PhysicalMemoryAccount::GetPrimaryAccount();
        }
        if (budget) {
            self->vramBudget = budget;
        }
    }
    LARGE_INTEGER reclaimStart{}, reclaimEnd{};
    if (SUCCEEDED(hr) && budget) {
        if (timePresent) {
            QueryPerformanceCounter(&reclaimStart);
        }
        const UINT64 curMaintFrame = self->activePassShared
            ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
            : pc_compat::srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
        auto srvBackingHold = self->srvBacking.lock();
        auto descriptorsHold = self->descriptors.lock();
        // CreateCommandQueue retains its owning ScarlettDevice in guestDevice.
        const auto* guest = reinterpret_cast<const ScarlettDevice*>(self->guestDevice.Get());
        auto* rootBuffers = (guest && guest->computeRegistry) ? &guest->computeRegistry->UmaRootBuffers() : nullptr;
        cmdlist3d::uma_internal::MaybeRunPresentSmoothVramMaintenance(
            self->activePassShared,
            srvBackingHold.get(),
            descriptorsHold.get(),
            rootBuffers,
            budget,
            curMaintFrame);
        if (timePresent) {
            QueryPerformanceCounter(&reclaimEnd);
        }
    }
    double recordedPresMs = 0.0;
    double recordedReclaimMs = 0.0;
    if (timePresent && SUCCEEDED(hr)) {
        const double msPerTick = 1000.0 / static_cast<double>(QueryPerfFreqCached());
        if (presentEnd.QuadPart > presentStart.QuadPart) {
            recordedPresMs = static_cast<double>(presentEnd.QuadPart - presentStart.QuadPart) * msPerTick;
        }
        if (reclaimEnd.QuadPart > reclaimStart.QuadPart) {
            recordedReclaimMs = static_cast<double>(reclaimEnd.QuadPart - reclaimStart.QuadPart) * msPerTick;
        }
        if (presentEnd.QuadPart > 0) {
            RecordFramewaitsPresent(static_cast<UINT64>(presentEnd.QuadPart));
        }
    }
    if (tracePerf && SUCCEEDED(hr)) {
        static const LONGLONG kQpcFreq = []() noexcept {
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            return freq.QuadPart > 0 ? freq.QuadPart : 1LL;
        }();
        static std::atomic<uint64_t> s_perfPresentCount{0};
        static std::atomic<LONGLONG> s_firstPresentQpc{0};
        static std::atomic<LONGLONG> s_prevPresentQpc{0};
        const LONGLONG now = presentEnd.QuadPart;
        const uint64_t frameIdx = s_perfPresentCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        LONGLONG expectedFirst = 0;
        s_firstPresentQpc.compare_exchange_strong(expectedFirst, now, std::memory_order_relaxed);
        const LONGLONG firstQpc = (expectedFirst == 0) ? now : expectedFirst;
        const LONGLONG prevQpc = s_prevPresentQpc.exchange(now, std::memory_order_relaxed);
        const auto* shared = self->activePassShared.get();
        const uint64_t trDraws = shared
            ? shared->translatedDrawsThisFrame.load(std::memory_order_relaxed) : 0ull;
        const uint64_t trMesh = shared
            ? shared->translatedMeshDrawsThisFrame.load(std::memory_order_relaxed) : 0ull;
        const uint64_t tr3d = shared
            ? shared->translated3dDrawsThisFrame.load(std::memory_order_relaxed) : 0ull;
        const uint64_t effectiveGbDraws = trMesh;
        const bool is3dPerfFrame = (trMesh > 0ull) || (tr3d >= 8ull);
        if (frameIdx <= 8u || (frameIdx % 30u) == 0u || (frameIdx & (frameIdx - 1u)) == 0u ||
            (is3dPerfFrame && (frameIdx % 10u) == 0u)) {
            const double msPerTick = 1000.0 / static_cast<double>(kQpcFreq);
            const double dtMs = (prevQpc > 0 && now >= prevQpc)
                ? static_cast<double>(now - prevQpc) * msPerTick : 0.0;
            const double presMs = static_cast<double>(now - presentStart.QuadPart) * msPerTick;
            const double reclaimMs = (reclaimEnd.QuadPart > reclaimStart.QuadPart)
                ? static_cast<double>(reclaimEnd.QuadPart - reclaimStart.QuadPart) * msPerTick : 0.0;
            const double avgFps = (firstQpc > 0 && now > firstQpc)
                ? static_cast<double>(frameIdx - 1u) * static_cast<double>(kQpcFreq) /
                      static_cast<double>(now - firstQpc) : 0.0;
            pc_compat::Trace("[pc_compat][perf] Present #%llu dtMs=%.1f presMs=%.2f reclaimMs=%.2f avgFps=%.1f "
                             "gbDraws=%llu trDraws=%llu trMesh=%llu tr3d=%llu",
                             static_cast<unsigned long long>(frameIdx), dtMs, presMs, reclaimMs, avgFps,
                             static_cast<unsigned long long>(effectiveGbDraws),
                             static_cast<unsigned long long>(trDraws),
                             static_cast<unsigned long long>(trMesh),
                             static_cast<unsigned long long>(tr3d));
        }
        if (budget && (frameIdx <= 4u || (frameIdx % 15u) == 0u || (frameIdx & (frameIdx - 1u)) == 0u)) {
            const auto vs = budget->SnapshotStats();
            constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
            const char* umaMode = vs.isUma ? (vs.isCacheCoherentUma ? "ccUMA" : "UMA") : "discrete";
            pc_compat::Trace("[pc_compat][vram] #%llu mode=%s L1=%.1fMB L0=%.1fMB lazy=%.1fMB srvTex=%.1fMB "
                             "cardTracked=%.1f/%.1fMB pcTracked=%.1fMB",
                             static_cast<unsigned long long>(frameIdx),
                             umaMode,
                             static_cast<double>(vs.liveUmaL1Bytes) * kInvMiB,
                             static_cast<double>(vs.liveUmaL0Bytes) * kInvMiB,
                             static_cast<double>(vs.liveLazyDeferredUmaBytes) * kInvMiB,
                             static_cast<double>(vs.liveSrvTexL1Bytes) * kInvMiB,
                             static_cast<double>(vs.totalCardTrackedBytes) * kInvMiB,
                             static_cast<double>(vs.dedicatedBytes) * kInvMiB,
                             static_cast<double>(vs.totalPcTrackedBytes) * kInvMiB);
        }
    }
    if (SUCCEEDED(hr) && self->activePassShared) {
        RecordPresentTelemetry(
            telemetry3dDraws,
            had3dActivityThisFrame,
            recordedPresMs,
            recordedReclaimMs);
        self->activePassShared->ResetFrameCounters();
        if (auto descriptors = self->descriptors.lock()) {
            descriptors->AdvanceRetainedTableFrame();
        }
    }
    if (selectedCaptureFrame.present) {
        const UINT64 plane0Token = count && planes ? planes[0].token : 0ull;
        const UINT64 plane1Token = count >= 2u && planes ? planes[1].token : 0ull;
        if (selectedCaptureIsGbuffer) {
            pc_compat::ScarlettGbufferCapture::RecordPresent(
                selectedCaptureFrame, confirmedCaptureFrame, activeQueue.Get(), plane0Token, plane1Token, hr);
        } else {
            pc_compat::ScarlettPassProbeCapture::RecordPresent(
                selectedCaptureFrame, confirmedCaptureFrame, activeQueue.Get(), plane0Token, plane1Token, hr);
        }
    }
    if (hr == S_OK && apiStart.QuadPart > 0 && submittedPlaneMask && self->frameTiming) {
        LARGE_INTEGER apiReturn{};
        QueryPerformanceCounter(&apiReturn);
        if (apiReturn.QuadPart >= apiStart.QuadPart) {
            for (UINT plane = 0; plane < count; ++plane) {
                if (submittedPlaneMask & (1u << plane)) {
                    self->frameTiming->RecordPresent(planes[plane].token, plane, count,
                        static_cast<UINT64>(apiStart.QuadPart), static_cast<UINT64>(apiReturn.QuadPart));
                }
            }
        }
    }
    return hr;
}

} // namespace

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::PresentX(ScarlettCommandQueue* self, UINT count,
                                                         const pc_compat::ScarlettPresentPlane* planes, const void*)
{
    if (!self) return E_POINTER;
    if (Enabled(L"PC_COMPAT_D3D12_ASYNC_PRESENT") &&
        count <= 2u &&
        !OrderedAsyncSubmitLane::IsOnWorkerThread() &&
        !IsDeviceRemovedObserved()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
            bool canCapture = true;
            for (UINT i = 0u; i < count; ++i) {
                if (!planes || planes[i].extendedDescCount != 0u) {
                    canCapture = false;
                    break;
                }
            }
            if (canCapture) {
                struct AsyncPresentCapture {
                    struct PlaneStorage {
                        std::vector<ComPtr<ID3D12Resource>> retainedResources;
                        std::vector<ID3D12Resource*> rawResources;
                        std::vector<D3D12_RECT> sourceRects;
                        pc_compat::ScarlettViewRect destRect{};
                    };
                    std::vector<PlaneStorage> storage;
                    std::vector<pc_compat::ScarlettPresentPlane> planes;
                };
                try {
                    auto cap = std::make_shared<AsyncPresentCapture>();
                    cap->storage.resize(count);
                    cap->planes.resize(count);
                    for (UINT i = 0u; i < count; ++i) {
                        const auto& src = planes[i];
                        auto& st = cap->storage[i];
                        auto& dst = cap->planes[i];
                        dst = src;
                        dst.extendedDescCount = 0u;
                        dst.extendedDescs = nullptr;
                        if (src.resourceCount > 0u && src.resources) {
                            st.retainedResources.reserve(src.resourceCount);
                            st.rawResources.reserve(src.resourceCount);
                            for (UINT r = 0u; r < src.resourceCount; ++r) {
                                st.retainedResources.emplace_back(src.resources[r]);
                                st.rawResources.push_back(src.resources[r]);
                            }
                            dst.resources = st.rawResources.data();
                        } else {
                            dst.resources = nullptr;
                        }
                        if (src.resourceCount > 0u && src.sourceRects) {
                            st.sourceRects.assign(src.sourceRects, src.sourceRects + src.resourceCount);
                            dst.sourceRects = st.sourceRects.data();
                        } else {
                            dst.sourceRects = nullptr;
                        }
                        if (src.destinationRect) {
                            st.destRect = *src.destinationRect;
                            dst.destinationRect = &st.destRect;
                        } else {
                            dst.destinationRect = nullptr;
                        }
                    }
                    if (asyncLane->TryEnqueuePresent(self, [self, cap]() noexcept -> HRESULT {
                            return PresentXImmediate(
                                self,
                                static_cast<UINT>(cap->planes.size()),
                                cap->planes.empty() ? nullptr : cap->planes.data());
                        })) {
                        return S_OK;
                    }
                } catch (...) {
                }
            }
        }
    }
    return PresentXImmediate(self, count, planes);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::SuspendX(ScarlettCommandQueue* self, UINT flags)
{
    const HRESULT asyncHr = FlushTitleQueueAsyncLane(self);
    if (FAILED(asyncHr)) return asyncHr;
    const HRESULT heldHr = HeldQueueHub::Instance().WaitForRetained(self);
    if (FAILED(heldHr)) return heldHr;
    const HRESULT hr = self->submission.Suspend(flags);
    if (SUCCEEDED(hr)) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
            asyncLane->SetQueueSuspended(self, true);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::ResumeX(ScarlettCommandQueue* self)
{
    const HRESULT hr = self->submission.Resume();
    if (SUCCEEDED(hr)) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
            asyncLane->SetQueueSuspended(self, false);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::CopyPageMappingsX(
    ScarlettCommandQueue* self, UINT64 destination, UINT count, const void* ranges,
    UINT64 gpuBase, UINT pageCount, UINT flags)
{
    const pc_compat::page_mapping::ScarlettVmRange batch{
        destination, count, 0, static_cast<const pc_compat::page_mapping::ScarlettVmMappingOp*>(ranges)};
    return CopyPageMappingsBatchX(self, 1u, &batch, gpuBase, pageCount, flags);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::ClearPageMappingsX(
    ScarlettCommandQueue* self, UINT64 destination, UINT pageCount, UINT flags)
{
    const pc_compat::page_mapping::ScarlettVmMappingOp range{
        pc_compat::page_mapping::kNull, 0u, pageCount};
    return CopyPageMappingsX(self, destination, 1u, &range, 0u, 0u, flags);
}

// All three GDKX page mapping methods share one backend and hazard boundary.
HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::CopyPageMappingsBatchX(
    ScarlettCommandQueue* self, UINT count, const void* ranges, UINT64 gpuBase, UINT pageCount, UINT flags)
{
    using namespace pc_compat::page_mapping;
    if ((flags & ~kValidFlags) != 0u) return E_INVALIDARG;
    if (count == 0u) return S_OK;
    if (!ranges) return E_INVALIDARG;
    // NO_HAZARD does not authorize skipping host-side publication. Keep
    // the same conservative synchronization for both flag values.
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            const HRESULT hr = asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::PageTable, 5000u);
            if (FAILED(hr)) return hr;
        }
    }
    const HRESULT heldHr = HeldQueueHub::Instance().WaitForRetained(self);
    if (FAILED(heldHr)) return heldHr;
    const HRESULT dependencyHr = self->dependencyFailure.load(std::memory_order_acquire);
    if (FAILED(dependencyHr)) return dependencyHr;
    const HRESULT landedHr = QueueWritebackTimeline::EnsureLanded(5000u);
    if (FAILED(landedHr)) return landedHr;
    static std::atomic<UpdateGpuPageMappingsFn> s_updateFn{nullptr};
    UpdateGpuPageMappingsFn updateFn = s_updateFn.load(std::memory_order_acquire);
    if (!updateFn) {
        if (const HMODULE xmemMod = GetModuleHandleW(L"xmem.dll")) {
            updateFn = reinterpret_cast<UpdateGpuPageMappingsFn>(
                GetProcAddress(xmemMod, "XMemCompatUpdateGpuPageMappingsV2"));
            if (updateFn) {
                s_updateFn.store(updateFn, std::memory_order_release);
            }
        }
    }

    if (!updateFn) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    try {
        auto& scratch = AcquireFlushGpuPageTableScratch();
        struct ScratchResetGuard {
            FlushGpuPageTableScratch& s;
            ~ScratchResetGuard() noexcept { s.Reset(); }
        } scratchGuard{scratch};
        scratch.Reset();
        SetLastError(ERROR_SUCCESS);
        const BOOL ok = updateFn(count, ranges, gpuBase, pageCount, flags, nullptr, nullptr,
            &FlushGpuPageTableScratch::Report, &scratch);
        const DWORD mappingError = ok ? ERROR_SUCCESS : GetLastError();

        if (scratch.overflow) throw std::bad_alloc{};
        ProcessFlushGpuPageTableInvalidations(scratch);

        return ok ? S_OK : (mappingError ? HRESULT_FROM_WIN32(mappingError) : E_FAIL);
    } catch (const std::bad_alloc&) {
        // XMem may have changed mappings even on failure. If the affected
        // ranges were lost, stale content or publication cannot be trusted.
        BumpWritableCompletionCacheGlobalEpoch();
        InvalidateUmaBufferPoolRanges(nullptr, 1u);
        pc_compat::hwrt::NotifyHwRtRangeUnmapped(0ull, (std::numeric_limits<UINT64>::max)());
        InvalidateRecordedValueProducers(0ull, UINT64_MAX);
        static_cast<void>(pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(
            0ull, (std::numeric_limits<UINT64>::max)()));
        if (self && self->activePassShared) {
            self->activePassShared->InvalidateUmaTextureRange(0ull, (std::numeric_limits<UINT64>::max)());
        }
        return E_OUTOFMEMORY;
    }
}

namespace queue_sync_detail {

static void ExecuteCommandListsImmediateImpl(ScarlettCommandQueue* self, UINT count,
                                  void* const* lists, UINT64 frameToken, UINT flags,
                                  const QueueSubmissionPacket* capturedPacket)
{
    // capturedPacket is set only for held/async dispatch, where the snapshot
    // must survive across calls. The synchronous direct path (packetPtr ==
    // nullptr) reads generation/native/heaps from the lists in the prep loop
    // below while their submit locks are held, and RetainRecordingObjects
    // builds the retirement keep-alive there; it must not first build an
    // owning packet copy of the same lists only to discard it at return.
    const QueueSubmissionPacket* packetPtr = capturedPacket;
    if (count == 0u) return;
    auto& phase = GetPhaseProfileCounters();
    const bool phaseProfileEnabled = PhaseProfileEnabled();
    const auto queryNowTicks = []() noexcept -> UINT64 {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart > 0 ? static_cast<UINT64>(now.QuadPart) : 0ull;
    };
    bool shouldReleaseHeldQueues = false;
    {
    const UINT64 execStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
    UINT64 trapTicks = 0ull;
    bool subphasesAccounted = false;
    struct ExecListsPhaseAccountant {
        PhaseProfileCounters& counters;
        bool enabled;
        UINT64 startTicks;
        UINT64& trapTicksRef;
        bool& subphasesAccountedRef;
        decltype(queryNowTicks)& nowFn;
        ~ExecListsPhaseAccountant() noexcept
        {
            if (!enabled) {
                return;
            }
            const UINT64 endTicks = nowFn();
            const UINT64 rawElapsed = (endTicks >= startTicks) ? (endTicks - startTicks) : 0ull;
            const UINT64 accountedElapsed = (rawElapsed >= trapTicksRef) ? (rawElapsed - trapTicksRef) : 0ull;
            if (!subphasesAccountedRef && accountedElapsed > 0ull) {
                counters.execPrepTicks.fetch_add(accountedElapsed, std::memory_order_relaxed);
            }
            counters.execListsTicks.fetch_add(accountedElapsed, std::memory_order_relaxed);
            counters.execListsCount.fetch_add(1ull, std::memory_order_relaxed);
            RecordA03CpuSubmitLatencyTicks(accountedElapsed);
        }
    } execAccountant{phase, phaseProfileEnabled, execStart, trapTicks, subphasesAccounted, queryNowTicks};
    if (phaseProfileEnabled) {
        RecordFramewaitsExecute();
    }
    queue_state_detail::NoteUnconditionalQueueWork();
    HRESULT result = self ? self->dependencyFailure.load(std::memory_order_acquire) : E_POINTER;
    if (SUCCEEDED(result)) result = E_INVALIDARG;
    if (self && SUCCEEDED(self->dependencyFailure.load(std::memory_order_acquire)) &&
        lists && count && (flags & ~3u) == 0u) {
        result = S_OK;
        try {
            struct ExecScratch {
                struct KeepAliveDedupSlot {
                    const IUnknown* ptr = nullptr;
                    uint32_t gen = 0u;
                };
                struct LeaseScanEntry {
                    pc_compat::ScarlettDescriptorBridge::DynamicTableLease* table = nullptr;
                    pc_compat::ScarlettDescriptorBridge::DynamicTableLease::UnresolvedUavPublication unresolved{};
                };
                std::vector<ID3D12CommandList*> native;
                std::vector<uint8_t> decayAfter;
                std::vector<ScarlettCommandList*> guardedLists;
                std::vector<ScarlettCommandList*> submittedLists;
                std::vector<UINT64> submittedRecGens;
                // NEW-Q-10: per-submitted-list placed-readback non-empty marks,
                // parallel to submittedLists, saved during prep.
                std::vector<uint8_t> listPlacedReadbackMarks;
                std::vector<std::unique_lock<std::mutex>> listLocks;
                std::vector<IUnknown*> keepAlive;
                std::vector<IUnknown*> transientLeases;
                std::vector<IUnknown*> tempAppend;
                std::vector<IUnknown*> layoutObjects;
                std::vector<mapped_identity::PhysicalLayoutLease> physicalLayouts;
                std::vector<DirectDescriptorHeapBinding> directHeaps;
                std::vector<WritableBufferOwnershipChange> writableBufferOwnership;
                SubmissionAccessEnvelope accessEnvelope;
                std::vector<KeepAliveDedupSlot> keepAliveDedup;
                uint32_t keepAliveDedupGen = 0u;
                size_t keepAliveDedupUsed = 0u;
                bool keepAliveDedupActive = false;
                std::vector<KeepAliveDedupSlot> transientDedup;
                uint32_t transientDedupGen = 0u;
                size_t transientDedupUsed = 0u;
                bool transientDedupActive = false;
                std::vector<pc_compat::ScarlettTimestampReadback*> timestamps;
                std::vector<pc_compat::DeferredCompletionWrite> deferredCompletionWrites;
                std::vector<pc_compat::PlacedBufferReadback> placedBufferReadbacks;
                std::vector<ScarlettRecordedValueWrite> recordedValueWrites;
                std::vector<ID3D12Resource*> mappedTexWrites;
                std::vector<const ID3D12Resource*> consumerWaitResources;
                std::vector<IUnknown*> leaseResourcesScratch;
                std::vector<LeaseScanEntry> leaseScan;
                void BeginKeepAliveDedup()
                {
                    keepAliveDedupActive = false;
                    keepAliveDedupUsed = 0u;
                    transientDedupActive = false;
                    transientDedupUsed = 0u;
                }
                static size_t DedupHash(const IUnknown* ptr) noexcept
                {
                    uintptr_t v = reinterpret_cast<uintptr_t>(ptr) >> 4u;
                    v = (v ^ (v >> 30u)) * uintptr_t{0xBF58476D1CE4E5B9ull};
                    v ^= v >> 27u;
                    return static_cast<size_t>(v);
                }
                static void ActivateDedupTable(std::vector<IUnknown*>& vec,
                    std::vector<KeepAliveDedupSlot>& slots, uint32_t& gen,
                    size_t& used, bool& active)
                {
                    if (slots.size() < 256u) {
                        slots.assign(256u, KeepAliveDedupSlot{});
                        gen = 1u;
                    } else if (++gen == 0u) {
                        for (auto& s : slots) {
                            s.gen = 0u;
                        }
                        gen = 1u;
                    }
                    used = 0u;
                    active = true;
                    const size_t mask = slots.size() - 1u;
                    for (IUnknown* existing : vec) {
                        if (!existing) {
                            continue;
                        }
                        size_t idx = DedupHash(existing) & mask;
                        while (slots[idx].gen == gen) {
                            idx = (idx + 1u) & mask;
                        }
                        slots[idx] = KeepAliveDedupSlot{existing, gen};
                        ++used;
                    }
                }
                static void PushUniqueInto(std::vector<IUnknown*>& vec,
                    std::vector<KeepAliveDedupSlot>& slots, uint32_t& gen,
                    size_t& used, bool& active, IUnknown* ptr)
                {
                    if (!ptr) {
                        return;
                    }
                    // Small-batch inline linear scan keeps hot ExecuteCommandListsX calls within
                    // 1-2 cache lines with zero hash computation and zero hash table touches.
                    if (!active) {
                        for (IUnknown* existing : vec) {
                            if (existing == ptr) {
                                return;
                            }
                        }
                        if (vec.size() < 16u) {
                            vec.push_back(ptr);
                            return;
                        }
                        ActivateDedupTable(vec, slots, gen, used, active);
                    }
                    if ((used + 1u) * 2u > slots.size()) {
                        if (slots.size() < (size_t{1} << 20u)) {
                            std::vector<KeepAliveDedupSlot> grown(slots.size() * 2u);
                            const size_t newMask = grown.size() - 1u;
                            for (const auto& s : slots) {
                                if (s.gen == gen) {
                                    size_t idx = DedupHash(s.ptr) & newMask;
                                    while (grown[idx].gen == gen) {
                                        idx = (idx + 1u) & newMask;
                                    }
                                    grown[idx] = s;
                                }
                            }
                            slots.swap(grown);
                        } else if (used + 1u >= slots.size()) {
                            vec.push_back(ptr);
                            return;
                        }
                    }
                    const size_t mask = slots.size() - 1u;
                    size_t idx = DedupHash(ptr) & mask;
                    while (slots[idx].gen == gen) {
                        if (slots[idx].ptr == ptr) {
                            return;
                        }
                        idx = (idx + 1u) & mask;
                    }
                    slots[idx] = KeepAliveDedupSlot{ptr, gen};
                    ++used;
                    vec.push_back(ptr);
                }
                void PushUniqueKeepAlive(IUnknown* ptr)
                {
                    PushUniqueInto(keepAlive, keepAliveDedup, keepAliveDedupGen,
                        keepAliveDedupUsed, keepAliveDedupActive, ptr);
                }
                void FlushTempAppend()
                {
                    for (IUnknown* p : tempAppend) {
                        PushUniqueKeepAlive(p);
                    }
                    tempAppend.clear();
                }
                void PushUniqueTransientLease(IUnknown* ptr)
                {
                    // The caller only passes leases from a list whose
                    // dynamicTableLeasesGeneration matches its recordingGeneration,
                    // and every lease stays alive in its list during collection, so
                    // the lease pointer alone identifies this immutable snapshot.
                    // Reuse the keepAlive dedup implementation so the same identity
                    // is retained once regardless of how often binding hits appended it.
                    PushUniqueInto(transientLeases, transientDedup, transientDedupGen,
                        transientDedupUsed, transientDedupActive, ptr);
                }
                // tempAppendPreloaded (NEW-Q-8): the provably-empty probe already
                // appended this list's vertex/graphics/compute/side objects to
                // tempAppend; flush them here instead of appending a second time.
                void RetainRecordingObjects(ScarlettCommandList& list, bool tempAppendPreloaded = false)
                {
                    if (list.recordingOwner) {
                        // Sealed segments own immutable GPU references.
                        PushUniqueKeepAlive(reinterpret_cast<IUnknown*>(&list));
                        return;
                    }
                    PushUniqueKeepAlive(list.allocator.Get());
                    if (!list.scratchArenaBlocks.empty()) {
                        for (const auto& block : list.scratchArenaBlocks) PushUniqueKeepAlive(block.lifetime.Get());
                    }
                    const auto retain = [&](const auto& objects) {
                        for (const auto& object : objects) PushUniqueKeepAlive(object.Get());
                    };
                    retain(list.frameMarkerUploads);
                    retain(list.transferResources);
                    // Bound-heap owners are registered by the prep loop's single
                    // bound-heap pass (NEW-Q-2); matching-generation transient
                    // leases are registered there from its single lease scan
                    // (NEW-Q-1, after the retired-backing verdict). Separate
                    // lightweight dynamic descriptor leases from heavy COM
                    // resources so fence-completed leases retire immediately without
                    // waiting behind heavy resource destruction on ReleaseWorkerLoop,
                    // while replayable lists keep their own refs until Reset/Release.
                    retain(list.clearResources);
                    if (list.slotMemoryReferences) {
                        PushUniqueKeepAlive(list.slotMemoryReferences.Get());
                    }
                    if (!tempAppendPreloaded) {
                        list.vertexBufferStaging.AppendSubmissionObjects(tempAppend);
                        list.graphicsRecording.AppendSubmissionObjects(tempAppend);
                        list.computeRecording.AppendSubmissionObjects(tempAppend);
                        AppendRecordedSideSubmissionObjects(&list, tempAppend);
                    }
                    FlushTempAppend();
                }
                void Reset() noexcept
                {
                    auto resetVec = [](auto& v, size_t maxCap) noexcept {
                        if (v.capacity() > maxCap) {
                            std::decay_t<decltype(v)>{}.swap(v);
                        } else {
                            v.clear();
                        }
                    };
                    resetVec(native, 256u);
                    resetVec(decayAfter, 256u);
                    resetVec(listLocks, 256u);
                    resetVec(guardedLists, 256u);
                    resetVec(submittedLists, 256u);
                    resetVec(submittedRecGens, 256u);
                    resetVec(listPlacedReadbackMarks, 256u);
                    resetVec(keepAlive, 4096u);
                    resetVec(transientLeases, 2048u);
                    resetVec(tempAppend, 2048u);
                    resetVec(layoutObjects, 4096u);
                    resetVec(physicalLayouts, 64u);
                    resetVec(directHeaps, 64u);
                    resetVec(writableBufferOwnership, 256u);
                    accessEnvelope.Clear();
                    if (accessEnvelope.touchedMirroredHeaps.capacity() > 64u) {
                        std::vector<ID3D12DescriptorHeap*>{}.swap(accessEnvelope.touchedMirroredHeaps);
                    }
                    if (keepAliveDedup.capacity() > 16384u) {
                        std::vector<KeepAliveDedupSlot>{}.swap(keepAliveDedup);
                        keepAliveDedupGen = 0u;
                        keepAliveDedupUsed = 0u;
                    }
                    keepAliveDedupActive = false;
                    if (transientDedup.capacity() > 16384u) {
                        std::vector<KeepAliveDedupSlot>{}.swap(transientDedup);
                        transientDedupGen = 0u;
                        transientDedupUsed = 0u;
                    }
                    transientDedupActive = false;
                    resetVec(timestamps, 256u);
                    resetVec(deferredCompletionWrites, 512u);
                    resetVec(placedBufferReadbacks, 64u);
                    resetVec(recordedValueWrites, 256u);
                    resetVec(mappedTexWrites, 64u);
                    resetVec(consumerWaitResources, 4096u);
                    resetVec(leaseResourcesScratch, 4096u);
                    resetVec(leaseScan, 256u);
                }
            };
            static thread_local ExecScratch tlExecScratch;
            struct ExecScratchGuard {
                ExecScratch& s;
                bool active = true;
                ~ExecScratchGuard() noexcept { if (active) s.Reset(); }
                void Finish() noexcept { s.Reset(); active = false; }
            } scratchGuard{tlExecScratch};
            auto& native = tlExecScratch.native;
            auto& decayAfter = tlExecScratch.decayAfter;
            auto& keepAlive = tlExecScratch.keepAlive;
            auto& timestamps = tlExecScratch.timestamps;
            auto& deferredCompletionWrites = tlExecScratch.deferredCompletionWrites;
            auto& placedBufferReadbacks = tlExecScratch.placedBufferReadbacks;
            auto& recordedValueWrites = tlExecScratch.recordedValueWrites;
            native.clear();
            decayAfter.clear();
            tlExecScratch.BeginKeepAliveDedup();
            if (native.capacity() < count) native.reserve(count);
            if (decayAfter.capacity() < count) decayAfter.reserve(count);
            if (keepAlive.capacity() < count) keepAlive.reserve(count);
            ComPtr<ID3D12Device> queueDesktopDeviceHold;
            ID3D12Device* queueDesktopDevice = nullptr;
            D3D12_COMMAND_LIST_TYPE queueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
            bool allListDevicesValidated = false;
            bool anyTimestamps = false;
            bool anyImportedCopies = false;
            pc_compat::ScarlettDescriptorBridge* execDescriptors = nullptr;
            if (self->desktop) {
                if (!self->submission.TryGetCachedDeviceAndType(queueDesktopDevice, queueType)) {
                    if (SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(queueDesktopDeviceHold.GetAddressOf()))) &&
                        queueDesktopDeviceHold) {
                        queueDesktopDevice = queueDesktopDeviceHold.Get();
                        queueType = self->desktop->GetDesc().Type;
                    }
                }
                allListDevicesValidated = (queueDesktopDevice != nullptr);
            }
            ComPtr<ID3D12Fence> currentQueueFenceHold;
            ID3D12Fence* currentQueueFence = self->submission.CachedCompletionFenceRaw();
            const auto ensureCurrentQueueFence = [&]() noexcept -> ID3D12Fence* {
                if (!currentQueueFence) {
                    currentQueueFence = self->submission.CachedCompletionFenceRaw();
                    if (!currentQueueFence) {
                        currentQueueFenceHold = self->submission.ReferenceCompletionFence();
                        currentQueueFence = currentQueueFenceHold.Get();
                    }
                }
                return currentQueueFence;
            };
            auto& guardedLists = tlExecScratch.guardedLists;
            {
                guardedLists.reserve(count);
                for (UINT i = 0; i < count; ++i) {
                    const void* vtable = lists[i] ? *static_cast<const void* const*>(lists[i]) : nullptr;
                    if (!IsScarlettCommandListVTable(vtable)) {
                        result = E_NOINTERFACE;
                        break;
                    }
                    auto* const list = static_cast<ScarlettCommandList*>(lists[i]);
                    if (list->titleListType == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
                        result = DXGI_ERROR_INVALID_CALL;
                        break;
                    }
                    guardedLists.push_back(list);
                }
                if (SUCCEEDED(result) && guardedLists.size() > 1u) {
                    // Stable order prevents deadlocks between overlapping concurrent batches.
                    std::sort(guardedLists.begin(), guardedLists.end(), std::less<>{});
                    if (std::adjacent_find(guardedLists.begin(), guardedLists.end()) != guardedLists.end()) {
                        result = E_INVALIDARG;
                    }
                }
                if (SUCCEEDED(result)) {
                    auto& locks = tlExecScratch.listLocks;
                    locks.reserve(guardedLists.size());
                    for (auto* list : guardedLists) {
                        locks.emplace_back(list->translatedSubmitMutex);
                    }
                    HRESULT observedRemoved = S_OK;
                    if (IsDeviceRemovedObserved(&observedRemoved)) {
                        result = observedRemoved;
                    } else {
                        // Replaying the same native object still requires GPU
                        // completion. A distinct recording may use same-queue FIFO;
                        // preserve the older generation's cross-queue dependency.
                        UINT64 reuseWaitStart = 0ull;
                        constexpr UINT64 kRemovedValue = (std::numeric_limits<UINT64>::max)();
                        for (const auto* list : guardedLists) {
                            // Replaying a list can overwrite its staging bytes before the
                            // prior CPU completion callback has consumed them.
                            const auto& spare = list->nativeSpare;
                            ID3D12Fence* olderQueueFence = nullptr;
                            if (spare.fence && spare.value != 0ull) {
                                const UINT64 olderCompleted = spare.fence->GetCompletedValue();
                                if (olderCompleted == kRemovedValue || olderCompleted < spare.value) {
                                    if (spare.fence.Get() != ensureCurrentQueueFence()) {
                                        olderQueueFence = spare.fence.Get();
                                    }
                                }
                            }
                            const std::pair<ID3D12Fence*, UINT64> points[] = {
                                {olderQueueFence, spare.value},
                                {list->translatedSubmitFence.Get(), list->translatedSubmitValue},
                                {list->translatedReadbackFence.Get(), list->translatedReadbackValue},
                            };
                            for (const auto& [fence, target] : points) {
                                if (!fence || target == 0ull) continue;
                                const UINT64 completed = fence->GetCompletedValue();
                                if (completed != kRemovedValue && completed >= target) continue;
                                if (phaseProfileEnabled && reuseWaitStart == 0ull) {
                                    reuseWaitStart = queryNowTicks();
                                }
                                 const auto publicationStatus = fence == list->translatedReadbackFence.Get()
                                     ? QueueWritebackTimeline::Instance().FindPublicationStatus(fence) : nullptr;
                                 result = WaitFenceBoundedOrDeviceRemoved(
                                     fence, target, queueDesktopDevice, 12000u, publicationStatus.get());
                                if (FAILED(result)) break;
                            }
                            if (FAILED(result)) break;
                        }
                        if (reuseWaitStart != 0ull) {
                            const UINT64 reuseWaitEnd = queryNowTicks();
                            if (reuseWaitEnd > reuseWaitStart) {
                                g_execReuseWaitTicks.fetch_add(reuseWaitEnd - reuseWaitStart, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                if (FAILED(result) && IsDeviceRemovedHResult(result)) {
                    if (!g_firstExecDeviceRemovedTrapped.exchange(true, std::memory_order_acq_rel)) {
                        const UINT64 trapStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                        const HRESULT reason = queueDesktopDevice
                            ? queueDesktopDevice->GetDeviceRemovedReason()
                            : result;
                        LogFirstExecuteDeviceRemovedTrap(
                            self, queueDesktopDevice, result, reason, count, lists, frameToken);
                        if (phaseProfileEnabled) {
                            const UINT64 trapEnd = queryNowTicks();
                            if (trapEnd >= trapStart) {
                                trapTicks += (trapEnd - trapStart);
                            }
                        }
                    }
                }
            }
            if (packetPtr && SUCCEEDED(result) &&
                (packetPtr->recordingGenerations.size() != count ||
                 packetPtr->nativeLists.size() != count)) {
                result = E_INVALIDARG;
            }
            const UINT64 retainLoopStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
            auto& submittedLists = tlExecScratch.submittedLists;
            auto& submittedRecGens = tlExecScratch.submittedRecGens;
            auto& listPlacedReadbackMarks = tlExecScratch.listPlacedReadbackMarks;
            auto& accessEnvelope = tlExecScratch.accessEnvelope;
            submittedLists.clear();
            submittedRecGens.clear();
            listPlacedReadbackMarks.clear();
            if (submittedLists.capacity() < count) submittedLists.reserve(count);
            if (submittedRecGens.capacity() < count) submittedRecGens.reserve(count);
            if (listPlacedReadbackMarks.capacity() < count) listPlacedReadbackMarks.reserve(count);
            accessEnvelope.Clear();
            bool anyDescriptorList = false;
            bool needSyncAllHeaps = false;
            std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory> slotMemoryOwner;
            pc_compat::ScarlettTranslatedPageDirectory* slotMemory = nullptr;
            std::vector<pc_compat::ScarlettTranslatedPageDirectory::RecordingReferences*> slotRecordings;
            std::unordered_set<uint64_t> rawWritePages;
            auto& mappedTexWrites = tlExecScratch.mappedTexWrites;
            mappedTexWrites.clear();
            const bool collectMappedTexWrites =
                (queueType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
                 queueType == D3D12_COMMAND_LIST_TYPE_COMPUTE) &&
                pc_compat::MappedTextureReadbackHub::HasEnrolledTextures();
            const bool trackWritableUses = HasTrackedWritableBufferUses();
            auto& layoutObjects = tlExecScratch.layoutObjects;
            auto& physicalLayouts = tlExecScratch.physicalLayouts;
            auto& directHeaps = tlExecScratch.directHeaps;
            auto& consumerWaitResources = tlExecScratch.consumerWaitResources;
            auto& leaseResourcesScratch = tlExecScratch.leaseResourcesScratch;
            consumerWaitResources.clear();
            leaseResourcesScratch.clear();
            bool consumerResourcesProvenComplete = true;
            // Single-pass submission prep: vtables were already validated when building
            // guardedLists, so collect native lists, SubmissionAccessEnvelope, leases,
            // readbacks, sync records, slot memory, mapped textures, layouts, and
            // incomplete UAV scan diagnostics in ONE pass without redundant walks.
            for (UINT i = 0; SUCCEEDED(result) && i < count; ++i) {
                auto* const list = static_cast<ScarlettCommandList*>(lists[i]);
                if (!execDescriptors && list->descriptors) {
                    execDescriptors = list->descriptors.get();
                    RememberExecDescriptorBridge(list->descriptors);
                }
                std::span<const std::uint32_t> packets;
                const bool validStream = list->stream.Recorded(packets);
                const bool accepted = list->closed && SUCCEEDED(list->recordingStatus) &&
                    validStream && packets.empty();
                if (!accepted) {
                    pc_compat::Trace("[pc_compat] Scarlett queue list rejected queue=%p token=%llu flags=%u index=%u "
                        "list=%p native=%p rec=%llu closed=%u status=0x%08lX packets=%zu",
                        self->desktop.Get(), frameToken, flags, i,
                        list, list->desktop.Get(), list->recordingGeneration,
                        list->closed ? 1u : 0u, static_cast<DWORD>(list->recordingStatus), packets.size());
                    result = DXGI_ERROR_INVALID_CALL;
                    break;
                }
                if (queueDesktopDevice != nullptr &&
                    list->cachedDesktopDevice.Get() != nullptr &&
                    list->cachedDesktopDevice.Get() != queueDesktopDevice) {
                    result = E_INVALIDARG;
                    break;
                }
                if (list->cachedDesktopDevice.Get() != queueDesktopDevice) {
                    allListDevicesValidated = false;
                }
                const UINT64 recGen = list->recordingGeneration;
                if (packetPtr && packetPtr->recordingGenerations[i] != recGen) {
                    result = DXGI_ERROR_INVALID_CALL;
                    break;
                }
                // NEW-Q-1: single dynamicTableLeases scan (generation match only).
                // Collect leases with their first-unresolved-UAV snapshot;
                // the retired verdict below must complete before any registration
                // or diagnostic side effect, so transient-lease registration and
                // unresolved-UAV diagnostics consume this scan only after the
                // ERROR_RETRY break and after the provably-empty skip. R148:
                // recording-side AppendDynamicTableLeaseUnique is the sole
                // append entry (rollback/transfer/detach only resize or move
                // the vector), so leases within one list are already unique
                // by object identity and no per-list hash set is needed here.
                // Cross-list dedup remains PushUniqueTransientLease's job.
                auto& leaseScan = tlExecScratch.leaseScan;
                leaseScan.clear();
                bool hasRetiredUmaBacking = false;
                if (list->dynamicTableLeasesGeneration == recGen) {
                    for (const auto& table : list->dynamicTableLeases) {
                        if (!table) {
                            continue;
                        }
                        if (table->HasRetiredUmaBacking()) {
                            hasRetiredUmaBacking = true;
                            break;
                        }
                        leaseScan.push_back(ExecScratch::LeaseScanEntry{
                            table.Get(), table->FirstUnresolvedUavPublication()});
                    }
                }
                if (hasRetiredUmaBacking) {
                    // The recorded table may still be in flight on another queue. Do not
                    // overwrite its descriptor bytes, or replay them against recycled storage.
                    result = HRESULT_FROM_WIN32(ERROR_RETRY);
                    break;
                }
                const auto* const side = cmdlist_core_detail::FindSideState(list);
                const bool sideStateClean = (!side || (
                    side->dirtyFlags == 0u &&
                    side->pendingBarrierCount == 0u &&
                    !side->pendingRegistered &&
                    side->openNativeQueries == 0u &&
                    !side->activeQueryLease &&
                    side->activeQuerySlot == UINT32_MAX &&
                    !side->activeQueryResolved &&
                    !side->predicationBuffer &&
                    !side->hasShadingRate &&
                    side->retainedQueryHeaps.empty() &&
                    side->retainedClearLeases.empty() &&
                    side->placedBufferReadbacks.empty() &&
                    side->recordedValueWaits.empty() &&
                    side->recordedValueWrites.empty() &&
                    side->verifiedResCount == 0u &&
                    side->verifiedHeapCount == 0u &&
                    !side->sealingValuePrefix));
                const bool listNeedsDecayAfter = RecordedCmdListNeedsDecayAfter(list);

                // Provably empty native command list skip (P03):
                // Evaluate BEFORE RetainRecordingObjects, RecordedPlacedBufferReadbacks
                // (which closes deferredOpenToken), and accessEnvelope mutation so a
                // skipped empty list retains zero keep-alive objects and never pollutes
                // accessEnvelope. Skip ONLY when a translated Direct/Compute list has
                // zero commands, barriers, queries, timestamps, sync/readback/deferred
                // side effects, side-state dirty/resource state, or standard/external unwraps.
                bool provablyEmpty =
                    !list->standardView &&
                    (list->titleListType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
                     list->titleListType == D3D12_COMMAND_LIST_TYPE_COMPUTE) &&
                    !list->externalNativeUsedInRecording &&
                    !list->desktopEverUnwrapped &&
                    list->recordingOwner == nullptr &&
                    list->segmentObjects.empty() &&
                    list->recordingPrefixes.empty() &&
                    list->desktopGfxCache.fastDirtyFlagsSet == 0u &&
                    sideStateClean &&
                    !listNeedsDecayAfter &&
                    list->recentOpTotal == 0u &&
                    !list->slotMemoryUsedInList &&
                    !list->hasUnrestoredDefaultWrite &&
                    list->implicitTexReadStageMask == 0u &&
                    list->restoredAttachmentTargetHash == 0ull &&
                    !list->timestamps.HasTimestamps() &&
                    list->deferredCompletionWrites.empty() &&
                    list->writableBufferOwnership.empty() &&
                    list->dynamicTableLeases.empty() &&
                    list->transferResources.empty() &&
                    list->frameMarkerUploads.empty() &&
                    list->clearResources.empty() &&
                    list->scratchArenaBlocks.empty() &&
                    list->mappedTexReadbackWrites.empty() &&
                    list->recordedJoinedLayouts.empty() &&
                    !list->gpuPassProfileLease &&
                    !list->gbufferCaptureLease &&
                    list->gbufferDrawBeforeLeases.empty() &&
                    !list->viewportStateSet &&
                    !list->scissorStateSet &&
                    list->topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED &&
                    !list->lastPipelineWasCompute &&
                    list->graphicsPipelineIdentity == nullptr &&
                    list->lastBoundTitleRoot == nullptr &&
                    list->boundDescriptorHeaps.empty() &&
                    list->activeDesktopDescriptorHeapCount == 0u &&
                    !list->computeRecording.HasRetainedObjects() &&
                    list->vertexBufferStaging.recycledChunks.empty() &&
                    list->clearAttachments.count == 0u &&
                    list->clearAttachments.depth.resource == nullptr &&
                    list->indirectClampScratch == nullptr &&
                    !list->bvhRaytracingActive;
                // NEW-Q-8: probe-as-input. Graphics recording has no equivalent
                // cheap empty predicate reachable here (its append walks retained
                // bindings/overlays and locks overlay slots), so a failed probe
                // keeps its appended objects in tempAppend and RetainRecordingObjects
                // flushes them directly instead of appending a second time. A
                // successful probe appended nothing, preserving the zero-keep-alive
                // skip below.
                bool tempAppendPreloaded = false;
                if (provablyEmpty) {
                    const size_t probeBefore = tlExecScratch.tempAppend.size();
                    list->vertexBufferStaging.AppendSubmissionObjects(tlExecScratch.tempAppend);
                    list->graphicsRecording.AppendSubmissionObjects(tlExecScratch.tempAppend);
                    list->computeRecording.AppendSubmissionObjects(tlExecScratch.tempAppend);
                    AppendRecordedSideSubmissionObjects(list, tlExecScratch.tempAppend);
                    if (tlExecScratch.tempAppend.size() != probeBefore) {
                        GetSubmissionSoundnessCounters().emptyListProbeFailures.fetch_add(
                            1ull, std::memory_order_relaxed);
                        provablyEmpty = false;
                        tempAppendPreloaded = true;
                    }
                }
                if (provablyEmpty) {
                    GetSubmissionSoundnessCounters().emptyListsSkipped.fetch_add(
                        1ull, std::memory_order_relaxed);
                    list->submittedRecordingGeneration = recGen;
                    continue;
                }

                const auto listPlacedReadbacks = RecordedPlacedBufferReadbacks(list);
                const auto listValueWrites = RecordedCmdListValueWrites(list);
                // NEW-Q-10: the former listValueWaits evaluation here had no
                // reader in this file; deleted. Packet/sync value-wait handling
                // reads RecordedCmdListValueWaits at its own sites.
                tlExecScratch.RetainRecordingObjects(*list, tempAppendPreloaded);
                if (list->standardView ||
                    list->externalNativeUsedInRecording ||
                    list->desktopEverUnwrapped ||
                    list->slotMemoryUsedInList ||
                    list->hasUnleasedDirectViewTable ||
                    list->bvhRaytracingActive ||
                    list->indirectClampScratch != nullptr) {
                    consumerResourcesProvenComplete = false;
                }
                if (consumerResourcesProvenComplete && list->recordingOwner != nullptr) {
                    for (const auto& segObj : list->segmentObjects) {
                        if (segObj) leaseResourcesScratch.push_back(segObj.Get());
                    }
                    list->computeRecording.AppendSubmissionObjects(leaseResourcesScratch);
                }

                if (!anyTimestamps && list->timestamps.HasTimestamps()) {
                    anyTimestamps = true;
                    // Preserve the native-list index for timestamps that first appear mid-batch.
                    timestamps.resize(native.size(), nullptr);
                }
                native.push_back(packetPtr ? packetPtr->nativeLists[i] : list->desktop.Get());
                submittedLists.push_back(list);
                anyImportedCopies = anyImportedCopies || !list->recordedUnregisteredCopies.empty();
                submittedRecGens.push_back(packetPtr ? packetPtr->recordingGenerations[i] : recGen);
                listPlacedReadbackMarks.push_back(listPlacedReadbacks.empty() ? 0u : 1u);
                decayAfter.push_back(listNeedsDecayAfter ? 1u : 0u);
                if (anyTimestamps) {
                    timestamps.push_back(&list->timestamps);
                }
                if (!list->boundDescriptorHeaps.empty() ||
                    list->activeDesktopDescriptorHeapCount != 0u ||
                    !list->recordingPrefixes.empty() ||
                    list->externalNativeUsedInRecording) {
                    anyDescriptorList = true;
                    if (!list->recordingPrefixes.empty() || list->externalNativeUsedInRecording) {
                        needSyncAllHeaps = true;
                        accessEnvelope.touchedMirroredHeaps.clear();
                    }
                    // NEW-Q-2: single bound-heap pass registers owners, collects
                    // synchronous-path touched heaps, and collects direct heaps.
                    // The three collections keep distinct conditions and
                    // first-appearance order; only the traversal is merged.
                    // Captured packets supply the per-list snapshot from
                    // CaptureLists; packets not built by CaptureLists fall back
                    // to the live vector. A provably-empty list has no bound or
                    // active heaps, so skipping it above cannot change any set.
                    // Captured packets keep using the touched snapshot copy
                    // after the loop instead of collecting touched heaps here.
                    const std::vector<QueueSubmissionPacket::CapturedBoundHeap>* capturedBoundHeaps =
                        (packetPtr && packetPtr->boundHeapsByList.size() == count)
                            ? &packetPtr->boundHeapsByList[i]
                            : nullptr;
                    const size_t boundHeapCount = capturedBoundHeaps
                        ? capturedBoundHeaps->size()
                        : list->boundDescriptorHeaps.size();
                    const auto addTouchedHeap = [&](ID3D12DescriptorHeap* heap) {
                        if (heap && std::find(accessEnvelope.touchedMirroredHeaps.begin(),
                                    accessEnvelope.touchedMirroredHeaps.end(), heap) ==
                                accessEnvelope.touchedMirroredHeaps.end()) {
                            accessEnvelope.touchedMirroredHeaps.push_back(heap);
                        }
                    };
                    for (size_t boundIndex = 0u; boundIndex < boundHeapCount; ++boundIndex) {
                        ID3D12DescriptorHeap* nativeHeap = nullptr;
                        IUnknown* heapOwner = nullptr;
                        bool directlyIndexed = false;
                        UINT64 textureUavEpoch = 0;
                        if (capturedBoundHeaps) {
                            const auto& capturedHeap = (*capturedBoundHeaps)[boundIndex];
                            nativeHeap = capturedHeap.native;
                            heapOwner = capturedHeap.owner;
                            directlyIndexed = capturedHeap.directlyIndexed;
                            textureUavEpoch = capturedHeap.textureUavEpoch;
                        } else {
                            const auto& retainedHeap = list->boundDescriptorHeaps[boundIndex];
                            nativeHeap = retainedHeap.native;
                            heapOwner = retainedHeap.owner.Get();
                            directlyIndexed = retainedHeap.directlyIndexed;
                            textureUavEpoch = retainedHeap.textureUavEpoch;
                        }
                        // Sealed segments retain only the list itself (RetainRecordingObjects
                        // early return); touched/direct collection below still applies.
                        if (!list->recordingOwner) {
                            tlExecScratch.PushUniqueKeepAlive(heapOwner);
                        }
                        if (!packetPtr && !needSyncAllHeaps) {
                            addTouchedHeap(nativeHeap);
                        }
                        if (list->descriptors && directlyIndexed) {
                            const DirectDescriptorHeapBinding binding{list->descriptors.get(), nativeHeap, textureUavEpoch};
                            if (std::find(directHeaps.begin(), directHeaps.end(), binding) == directHeaps.end()) {
                                directHeaps.push_back(binding);
                            }
                        }
                    }
                    if (!packetPtr && !needSyncAllHeaps) {
                        const UINT activeCount = (std::min)(
                            list->activeDesktopDescriptorHeapCount,
                            static_cast<UINT>(list->activeDesktopDescriptorHeaps.size()));
                        for (UINT hi = 0u; hi < activeCount; ++hi) {
                            addTouchedHeap(list->activeDesktopDescriptorHeaps[hi]);
                        }
                    }
                }
                if (list->slotMemoryUsedInList && list->translatedPageDirectory) {
                    auto* dir = list->translatedPageDirectory.get();
                    if (slotMemory && slotMemory != dir) {
                        result = E_INVALIDARG;
                        break;
                    }
                    slotMemoryOwner = list->translatedPageDirectory;
                    slotMemory = dir;
                    if (list->slotMemoryReferences) slotRecordings.push_back(list->slotMemoryReferences.Get());
                    rawWritePages.insert(list->slotMemoryRawWritePages.begin(), list->slotMemoryRawWritePages.end());
                    accessEnvelope.hasCrossQueueHazard = true;
                }
                if (collectMappedTexWrites && !list->mappedTexReadbackWrites.empty()) {
                    for (ID3D12Resource* tex : list->mappedTexReadbackWrites) {
                        if (!tex) continue;
                        if (std::find(mappedTexWrites.begin(), mappedTexWrites.end(), tex) ==
                            mappedTexWrites.end()) {
                            mappedTexWrites.push_back(tex);
                        }
                    }
                }
                for (const auto& layout : list->recordedJoinedLayouts) {
                    if (std::find(physicalLayouts.begin(), physicalLayouts.end(), layout) == physicalLayouts.end()) {
                        physicalLayouts.push_back(layout);
                    }
                }
                // Direct-heap collection is part of the single bound-heap pass above (NEW-Q-2).
                // NEW-Q-1: consume the single lease scan collected above. The
                // retired verdict has already passed and this list was not
                // provably empty, so registration/diagnostics may now occur.
                // Sealed segments skip transient registration (the former
                // RetainRecordingObjects early return) but keep diagnostics.
                // R148: registration and diagnostics consume the scan in one
                // pass; the three sinks (transient keep-alive, diagnostics,
                // retained-resources layout list) are independent, so no
                // entry ordering between them is observable.
                for (const auto& entry : leaseScan) {
                    auto* table = entry.table;
                    if (!list->recordingOwner) {
                        // Separate lightweight dynamic descriptor leases from heavy COM
                        // resources so fence-completed leases retire immediately without
                        // waiting behind heavy resource destruction on ReleaseWorkerLoop,
                        // while replayable lists keep their own refs until Reset/Release.
                        tlExecScratch.PushUniqueTransientLease(
                            reinterpret_cast<IUnknown*>(table));
                    }
                    // C06: Never silently drop incomplete UAV scan / unresolved UAV
                    // writer diagnostics recorded on a submitted descriptor table lease.
                    // Check FirstUnresolvedUavPublication() strictly (HasUnresolvedSlot()
                    // also tracks ordinary deferred/lazy SRV placeholders).
                    const auto& unresolved = entry.unresolved;
                    if (unresolved.slot != UINT_MAX) {
                        GetSubmissionSoundnessCounters().unscannedUavWritersObserved.fetch_add(
                            1ull, std::memory_order_relaxed);
                        sync_diag::Note(
                            sync_diag::UnscannedUavWriter,
                            sync_diag::Ptr(list),
                            recGen,
                            unresolved.slot,
                            unresolved.tokenKindAndGen,
                            unresolved.slotState,
                            table->BaseIndex(),
                            table->Count());
                        static std::atomic<uint64_t> s_unscannedUavTrace{0ull};
                        if (pc_compat::ShouldSampleHotTrace(s_unscannedUavTrace, true)) {
                            pc_compat::Trace(
                                "[pc_compat][c06_unscanned_uav_writer] list=%p recGen=%llu "
                                "tableBase=%u tableCount=%u unresolvedSlot=%u origin=%s "
                                "tokenKindGen=0x%08X slotState=%u",
                                static_cast<const void*>(list),
                                static_cast<unsigned long long>(recGen),
                                table->BaseIndex(),
                                table->Count(),
                                unresolved.slot,
                                unresolved.origin ? unresolved.origin : "unresolved-slot",
                                unresolved.tokenKindAndGen,
                                unresolved.slotState);
                        }
                    }
                    if (trackWritableUses) {
                        table->AppendRetainedResources(layoutObjects);
                    }
                    if (consumerResourcesProvenComplete) {
                        if (unresolved.slot != UINT_MAX || table->HasUnresolvedSlot()) {
                            consumerResourcesProvenComplete = false;
                        } else {
                            table->AppendRetainedResources(leaseResourcesScratch);
                        }
                    }
                }
                if (trackWritableUses && list->recordingOwner) {
                    for (const auto& object : list->segmentObjects) layoutObjects.push_back(object.Get());
                    list->computeRecording.AppendSubmissionObjects(layoutObjects);
                }
                tlExecScratch.writableBufferOwnership.insert(tlExecScratch.writableBufferOwnership.end(),
                    list->writableBufferOwnership.begin(), list->writableBufferOwnership.end());
                for (const auto& readback : listPlacedReadbacks) {
                    placedBufferReadbacks.push_back(readback);
                    tlExecScratch.PushUniqueKeepAlive(readback.source.Get());
                    tlExecScratch.PushUniqueKeepAlive(readback.destination.Get());
                    tlExecScratch.PushUniqueKeepAlive(readback.readback.Get());
                    if (readback.scratch) {
                        tlExecScratch.PushUniqueKeepAlive(readback.scratch.Get());
                    }
                }
                if (!list->deferredCompletionWrites.empty()) {
                    deferredCompletionWrites.insert(deferredCompletionWrites.end(),
                        list->deferredCompletionWrites.begin(), list->deferredCompletionWrites.end());
                }
                if (!listValueWrites.empty()) {
                    recordedValueWrites.insert(
                        recordedValueWrites.end(), listValueWrites.begin(), listValueWrites.end());
                }
            }
            if (phaseProfileEnabled && retainLoopStart != 0ull) {
                const UINT64 retainLoopEnd = queryNowTicks();
                if (retainLoopEnd > retainLoopStart) {
                    g_execRetainTicks.fetch_add(retainLoopEnd - retainLoopStart, std::memory_order_relaxed);
                }
            }
            if (packetPtr && !needSyncAllHeaps) {
                accessEnvelope.touchedMirroredHeaps = packetPtr->accessEnvelope.touchedMirroredHeaps;
            }
            if (!directHeaps.empty() || slotMemory != nullptr) {
                consumerResourcesProvenComplete = false;
            }
            constexpr size_t kMaxNarrowedConsumerResources = 8192u;
            const auto sortAndDedupConsumerResources = [&]() noexcept {
                if (!consumerResourcesProvenComplete || consumerWaitResources.size() <= 1u) {
                    return;
                }
                std::sort(consumerWaitResources.begin(), consumerWaitResources.end(),
                          std::less<const ID3D12Resource*>{});
                consumerWaitResources.erase(
                    std::unique(consumerWaitResources.begin(), consumerWaitResources.end()),
                    consumerWaitResources.end());
            };
            if (consumerResourcesProvenComplete && SUCCEEDED(result) && !native.empty()) {
                const size_t totalCandidateObjs =
                    tlExecScratch.keepAlive.size() + leaseResourcesScratch.size();
                if (totalCandidateObjs > kMaxNarrowedConsumerResources) {
                    consumerResourcesProvenComplete = false;
                    leaseResourcesScratch.clear();
                } else {
                    consumerWaitResources.reserve(totalCandidateObjs);
                    // ID3D12Resource single-inherits from IUnknown with zero pointer offset;
                    // ConsumerResourceWaitFilter::Contains performs pointer-identity comparisons
                    // only (never dereferencing sortedResources), and producer slots supply
                    // typed live ID3D12Resource* pointers for any matched target.
                    for (IUnknown* obj : tlExecScratch.keepAlive) {
                        if (obj) consumerWaitResources.push_back(reinterpret_cast<const ID3D12Resource*>(obj));
                    }
                    for (IUnknown* obj : leaseResourcesScratch) {
                        if (obj) consumerWaitResources.push_back(reinterpret_cast<const ID3D12Resource*>(obj));
                    }
                    leaseResourcesScratch.clear();
                    sortAndDedupConsumerResources();
                }
            } else {
                leaseResourcesScratch.clear();
            }
            if (SUCCEEDED(result) && native.empty() &&
                deferredCompletionWrites.empty() &&
                placedBufferReadbacks.empty() && recordedValueWrites.empty() && !slotMemory) {
                // Every list in this submission was provably empty with zero side effects.
                HRESULT removedCheck = S_OK;
                if (IsDeviceRemovedObserved(&removedCheck)) {
                    result = removedCheck;
                } else {
                    const UINT64 lastFence = self->submission.LastSignaledValueSnapshot();
                    const UINT64 completedFence = currentQueueFence ? currentQueueFence->GetCompletedValue() : 0ull;
                    RecordAlwaysOnQueueSubmit(
                        self, self->desktop.Get(), queueType, lastFence, completedFence,
                        0u, nullptr, nullptr, frameToken, flags);
                    if (DredDiagnosticsEnabled()) {
                        RecordQueueSubmission(self, queueType, count, lists, frameToken, flags);
                    }
                    tlExecScratch.listLocks.clear();
                    scratchGuard.Finish();
                }
            } else {
            if (SUCCEEDED(result) && submittedLists.size() > 1u && decayAfter.size() == submittedLists.size()) {
                // Pairwise implicit-decay check for read-only translated graphics lists:
                // lists without unrestored DEFAULT writes (decayAfter == 0) that implicitly
                // promoted SRV textures may coalesce with the next list ONLY when the next
                // list neither writes a different RTV/DSV set nor crosses texture read-stage
                // domains (PS vs non-PS) on non-simultaneous-access textures.
                for (size_t i = 0u; i + 1u < submittedLists.size(); ++i) {
                    if (decayAfter[i] != 0u) {
                        continue;
                    }
                    const auto* cur = submittedLists[i];
                    if (cur->implicitTexReadStageMask == 0u) {
                        continue;
                    }
                    const auto* next = submittedLists[i + 1u];
                    const bool nextHasWrite = (decayAfter[i + 1u] != 0u);
                    const bool sameOrNoTargets =
                        (next->restoredAttachmentTargetHash == 0ull) ||
                        (cur->restoredAttachmentTargetHash != 0ull &&
                         cur->restoredAttachmentTargetHash != UINT64_MAX &&
                         cur->restoredAttachmentTargetHash == next->restoredAttachmentTargetHash);
                    const bool compatibleTexStages =
                        (next->implicitTexReadStageMask == 0u) ||
                        (cur->implicitTexReadStageMask == next->implicitTexReadStageMask &&
                         cur->implicitTexReadStageMask != 3u);
                    if (nextHasWrite || !sameOrNoTargets || !compatibleTexStages) {
                        decayAfter[i] = 1u;
                    }
                }
            }
            if (SUCCEEDED(result)) {
                const double msPerTick = phaseProfileEnabled
                    ? (1000.0 / static_cast<double>(QueryPerfFreqCached()))
                    : 0.0;
                UINT64 mirrorSyncTicks = 0ull;
                UINT64 asyncWaitTicks = 0ull;
                double mirrorElapsedMs = 0.0;
                UINT syncedBindlessSlots = 0u;
                const bool batchNeedsMirrorSync =
                    (queueType != D3D12_COMMAND_LIST_TYPE_COPY) && anyDescriptorList;
                if (batchNeedsMirrorSync && execDescriptors && execDescriptors->CpuCopyMirrorEnabled()) {
                    const auto queryWwFn = &BindlessWriteWatchAdapter::QueryWriteWatchCallback;
                    const auto hasWwFn = &BindlessWriteWatchAdapter::HasWriteWatchCallback;
                    auto& cadence = g_mirrorSyncCadence;
                    bool is3dSessionActive = false;
                    bool presentTexCadenceDue = false;
                    bool allowDeferredUmaTex = false;
                    {
                        const UINT64 curPresent = self->activePassShared
                            ? static_cast<UINT64>(self->activePassShared->frameCounter.load(std::memory_order_relaxed))
                            : frameToken;
                        const UINT64 nowMs = cadence.QueryNowMs();
                        bool is3dNow = false;
                        if (const auto* shared = self->activePassShared.get()) {
                            is3dNow =
                                (shared->translatedMeshDrawsThisFrame.load(std::memory_order_relaxed) > 0ull) ||
                                (shared->translated3dDrawsThisFrame.load(std::memory_order_relaxed) >= 8ull);
                        }
                        if (is3dNow) {
                            cadence.last3dActiveMs.store(nowMs, std::memory_order_relaxed);
                        }
                        const UINT64 last3dMs = cadence.last3dActiveMs.load(std::memory_order_relaxed);
                        is3dSessionActive =
                            is3dNow || (last3dMs != 0ull && nowMs >= last3dMs && (nowMs - last3dMs) <= 2000ull);

                        const UINT64 slowBackoff = cadence.slowScanExtraBackoffMs.load(std::memory_order_relaxed);
                        if (cadence.lastDeferredPresent.load(std::memory_order_relaxed) != curPresent) {
                            if (is3dSessionActive) {
                                // During active 3D, allow deferred UMA texture upgrades on every
                                // new PresentX frame (VRAM pressure below remains the backpressure
                                // gate) so streamed road/building albedo textures upgrade promptly.
                                UINT64 prevPresent = cadence.lastDeferredPresent.load(std::memory_order_relaxed);
                                if (prevPresent != curPresent &&
                                    cadence.lastDeferredPresent.compare_exchange_strong(
                                        prevPresent, curPresent,
                                        std::memory_order_acq_rel, std::memory_order_relaxed)) {
                                    cadence.lastDeferredScanMs.store(nowMs, std::memory_order_relaxed);
                                    presentTexCadenceDue = true;
                                }
                            } else {
                                const uint32_t streak = cadence.emptyScanStreak.load(std::memory_order_relaxed);
                                UINT64 minIntervalMs = (streak == 0u) ? 200ull
                                    : ((streak == 1u) ? 400ull
                                    : ((streak == 2u) ? 750ull : 1000ull));
                                if (slowBackoff > 0ull) {
                                    minIntervalMs += slowBackoff;
                                }
                                UINT64 prevMs = cadence.lastDeferredScanMs.load(std::memory_order_relaxed);
                                if (prevMs == 0ull || (nowMs >= prevMs && (nowMs - prevMs) >= minIntervalMs)) {
                                    if (cadence.lastDeferredScanMs.compare_exchange_strong(
                                            prevMs, nowMs,
                                            std::memory_order_acq_rel, std::memory_order_relaxed)) {
                                        cadence.lastDeferredPresent.store(curPresent, std::memory_order_relaxed);
                                        presentTexCadenceDue = true;
                                    }
                                }
                            }
                        }
                        bool deferredTexDue = false;
                        // Drain queued deferred textures across BOTH world-load and 3D on a bounded
                        // cadence, capped per present frame during 3D so slow multi-submit frames
                        // upgrade textures promptly without starving submits.
                        if (!presentTexCadenceDue && execDescriptors->HasAnyShaderVisibleDeferredTexPending()) {
                            UINT64 trackedPresent = cadence.deferredDrainPresent.load(std::memory_order_relaxed);
                            if (trackedPresent != curPresent &&
                                cadence.deferredDrainPresent.compare_exchange_strong(
                                    trackedPresent, curPresent,
                                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                                cadence.deferredDrainsThisPresent.store(0u, std::memory_order_relaxed);
                            }
                            const uint32_t maxDrainsThisPresent = is3dSessionActive ? 4u : 8u;
                            const uint32_t drainsSoFar = cadence.deferredDrainsThisPresent.load(std::memory_order_relaxed);
                            if (drainsSoFar < maxDrainsThisPresent) {
                                const ULONGLONG defIntervalMs = is3dSessionActive
                                    ? 32ull
                                    : (64ull + (std::min)(slowBackoff, UINT64{64ull}));
                                ULONGLONG prevDefMs = cadence.lastDeferredTexSyncMs.load(std::memory_order_relaxed);
                                if ((prevDefMs == 0ull || (nowMs >= prevDefMs && (nowMs - prevDefMs) >= defIntervalMs)) &&
                                    cadence.lastDeferredTexSyncMs.compare_exchange_strong(
                                        prevDefMs, nowMs,
                                        std::memory_order_acq_rel, std::memory_order_relaxed)) {
                                    cadence.deferredDrainsThisPresent.fetch_add(1u, std::memory_order_relaxed);
                                    deferredTexDue = true;
                                }
                            }
                        }
                        allowDeferredUmaTex = presentTexCadenceDue || deferredTexDue;
                        // Never starve deferred texture drains during active 3D via scan-time
                        // cooldown; VRAM pressure below is the sole 3D backpressure gate.
                        if (presentTexCadenceDue && allowDeferredUmaTex && !is3dSessionActive) {
                            uint32_t cooldown = cadence.deferredCooldownScans.load(std::memory_order_relaxed);
                            while (cooldown > 0u) {
                                if (cadence.deferredCooldownScans.compare_exchange_weak(
                                        cooldown, cooldown - 1u,
                                        std::memory_order_acq_rel, std::memory_order_relaxed)) {
                                    allowDeferredUmaTex = false;
                                    break;
                                }
                            }
                        }
                        // No budget-pressure gate: deferred UMA texture upgrades
                        // are not throttled by memory accounting.
                    }

                    // Mirror raw-memcpy'd descriptor slots ONLY in placed shader-visible heaps
                    // collected in the single-pass SubmissionAccessEnvelope (P03), keeping
                    // deferred UMA texture upgrades decoupled and budgeted via allowDeferredUmaTex.
                    pc_compat::ScarlettDescriptorBridge::MirroredHeapSubmissionSyncOptions syncOpts{};
                    syncOpts.queryWriteWatch = queryWwFn;
                    syncOpts.hasWriteWatch = hasWwFn;
                    syncOpts.allowDeferredUmaTex = allowDeferredUmaTex;
                    if (needSyncAllHeaps) {
                        syncOpts.touchedVisibleHeaps = {};
                        syncOpts.syncAllWhenEmpty = true;
                    } else {
                        syncOpts.touchedVisibleHeaps = std::span<ID3D12DescriptorHeap* const>(
                            accessEnvelope.touchedMirroredHeaps.data(),
                            accessEnvelope.touchedMirroredHeaps.size());
                        syncOpts.syncAllWhenEmpty = false;
                    }
                    syncOpts.drainBackgroundTextureUpgrades = allowDeferredUmaTex;
                    const UINT64 mirrorStart = phaseProfileEnabled ? queryNowTicks() : ::GetTickCount64();
                    syncedBindlessSlots = execDescriptors->SyncTouchedMirroredHeapsForSubmission(syncOpts);
                    NoteUnconditionalWorkHeartbeat();
                    const UINT64 mirrorEnd = phaseProfileEnabled ? queryNowTicks() : ::GetTickCount64();
                    if (mirrorEnd >= mirrorStart) {
                        if (phaseProfileEnabled) {
                            mirrorSyncTicks = mirrorEnd - mirrorStart;
                            mirrorElapsedMs = static_cast<double>(mirrorSyncTicks) * msPerTick;
                        } else {
                            mirrorElapsedMs = static_cast<double>(mirrorEnd - mirrorStart);
                        }
                    }
                    if (allowDeferredUmaTex) {
                        if (presentTexCadenceDue) {
                            if (syncedBindlessSlots == 0u) {
                                uint32_t prevStreak = cadence.emptyScanStreak.load(std::memory_order_relaxed);
                                if (prevStreak < 8u) {
                                    cadence.emptyScanStreak.compare_exchange_weak(
                                        prevStreak, prevStreak + 1u,
                                        std::memory_order_relaxed, std::memory_order_relaxed);
                                }
                            } else if (syncedBindlessSlots >= 16u) {
                                cadence.emptyScanStreak.store(0u, std::memory_order_relaxed);
                            } else {
                                uint32_t prevStreak = cadence.emptyScanStreak.load(std::memory_order_relaxed);
                                if (prevStreak > 1u) {
                                    cadence.emptyScanStreak.compare_exchange_weak(
                                        prevStreak, prevStreak - 1u,
                                        std::memory_order_relaxed, std::memory_order_relaxed);
                                }
                            }
                        }
                        const UINT64 maxBackoffMs = is3dSessionActive ? 64ull : 256ull;
                        if (mirrorElapsedMs >= 5.0) {
                            const UINT64 nextBackoff = (std::min)(
                                maxBackoffMs,
                                cadence.slowScanExtraBackoffMs.load(std::memory_order_relaxed) + 16ull);
                            cadence.slowScanExtraBackoffMs.store(nextBackoff, std::memory_order_relaxed);
                            if (!is3dSessionActive && presentTexCadenceDue && mirrorElapsedMs >= 8.0) {
                                cadence.deferredCooldownScans.store(1u, std::memory_order_relaxed);
                            }
                        } else if (mirrorElapsedMs < 2.5) {
                            const UINT64 curBackoff = cadence.slowScanExtraBackoffMs.load(std::memory_order_relaxed);
                            if (curBackoff > 0ull) {
                                cadence.slowScanExtraBackoffMs.store(
                                    curBackoff >= 16ull ? (curBackoff - 16ull) : 0ull,
                                    std::memory_order_relaxed);
                            }
                        }
                    }
                }
                if (SUCCEEDED(result)) {
                    // Tile mappings and translated uploads can be active without an immediate uploader.
                    // Serialize a failed dependency with later title fence publication.
                    pc_compat::uma_upload::ConsumerResourceWaitFilter execPendingFilter{};
                    execPendingFilter.sortedResources =
                        (consumerResourcesProvenComplete && !consumerWaitResources.empty())
                            ? consumerWaitResources.data()
                            : nullptr;
                    execPendingFilter.resourceCount =
                        consumerResourcesProvenComplete ? consumerWaitResources.size() : 0u;
                    execPendingFilter.domainMask = pc_compat::uma_upload::kDomainAll;
                    execPendingFilter.callSite = pc_compat::uma_upload::UploadWaitCallSite::ExecutePending;
                    execPendingFilter.provenComplete = consumerResourcesProvenComplete;
                    execPendingFilter.callerHoldsStrongRefs = consumerResourcesProvenComplete;

                    const auto order = QueueWritebackTimeline::Instance().LockSubmission(self);
                    const UINT64 waitStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                    // R144: this call count is consumed only by the
                    // phase_profile_exec telemetry line, like the
                    // neighbouring tick counters below; do not update it
                    // when the phase profile is disabled.
                    if (phaseProfileEnabled) {
                        g_execPendingUploadWaitCalls.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    result = self->submission.WithActiveQueue(
                        [self, &execPendingFilter](ID3D12CommandQueue* q) noexcept {
                            const HRESULT priorFailure = self->dependencyFailure.load(std::memory_order_acquire);
                            return FAILED(priorFailure)
                                ? priorFailure
                                : pc_compat::uma_upload::WaitPendingAsyncUploadsOnQueue(
                                      q, pc_compat::uma_upload::kDomainAll, &execPendingFilter);
                        });
                    if (FAILED(result)) RecordQueueDependencyFailure(self, result);
                    if (phaseProfileEnabled) {
                        const UINT64 waitEnd = queryNowTicks();
                        if (waitEnd >= waitStart) asyncWaitTicks = waitEnd - waitStart;
                    }
                }
                if (phaseProfileEnabled) {
                    if (mirrorSyncTicks != 0ull) {
                        g_execMirrorSyncTicks.fetch_add(mirrorSyncTicks, std::memory_order_relaxed);
                    }
                    if (asyncWaitTicks != 0ull) {
                        g_execUploadSyncTicks.fetch_add(asyncWaitTicks, std::memory_order_relaxed);
                    }
                }
                pc_compat::SubmissionTimings subTimings{};
                pc_compat::SubmissionTimings* const subTimingsPtr =
                    phaseProfileEnabled ? &subTimings : nullptr;
                // slotMemory, slotRecordings, and rawWritePages were collected in
                // the single-pass prep loop above.
                pc_compat::ScarlettTranslatedPageDirectory::ArenaReadbackBatch rawArenaReadbacks;
                size_t rawArenaReadbackCount = 0u;
                bool batchHasBvhSizeQuery = false;
                for (const auto* rec : slotRecordings) {
                    if (rec && rec->hasBvhSizeQuery) {
                        batchHasBvhSizeQuery = true;
                        break;
                    }
                }
                if (SUCCEEDED(result) && slotMemory && !rawWritePages.empty() && !IsDeviceRemovedObserved()) {
                    const HRESULT rawHr = slotMemory->PrepareArenaReadback(queueType, rawWritePages, rawArenaReadbacks);
                    if (FAILED(rawHr)) result = rawHr;
                    else if (rawHr == S_OK) {
                        rawArenaReadbackCount = rawArenaReadbacks.records.size();
                        for (auto& rb : rawArenaReadbacks.records) {
                            if (batchHasBvhSizeQuery) {
                                rb.urgentSyncPublish = true;
                                rb.notifyUmaDirtyOnPublish = true;
                            }
                            placedBufferReadbacks.push_back(std::move(rb));
                        }
                        rawArenaReadbacks.records.clear();
                    }
                }
                ReadbackCopyRecording selectiveUavAfter{}, predicatedCopyBefore{}, mappedTexAfter{};
                ComPtr<IUnknown> mappedTexAfterKeepAlive;
                if (SUCCEEDED(result) && !placedBufferReadbacks.empty() && !IsDeviceRemovedObserved()) {
                    // Deduplicate identical deferred selective UAV after-copies recorded by multiple
                    // command lists inside the same ExecuteCommandLists batch: RecordSelectiveUavAfterList
                    // runs once AFTER all lists in the batch, so duplicate entries targeting the exact
                    // same (source, destination, offset, size, titleAddress) copy identical final GPU
                    // bytes and inflate ReadbackOrderGuard::Prepare ranges. Preserve the earliest
                    // compareBeforeOffset (from before the first dispatch) and merge flags.
                    if (placedBufferReadbacks.size() > 1u) {
                        size_t writeIdx = 0u;
                        for (size_t ri = 0u; ri < placedBufferReadbacks.size(); ++ri) {
                            auto& cur = placedBufferReadbacks[ri];
                            bool merged = false;
                            if (cur.deferAfterCopyToSubmit && !cur.rawArenaLease &&
                                cur.source && cur.readback && cur.rowBytes > 0u &&
                                cur.hostFootprint.Footprint.Height <= 1u &&
                                cur.hostFootprint.Footprint.Depth <= 1u) {
                                for (size_t prev = 0u; prev < writeIdx; ++prev) {
                                    auto& dst = placedBufferReadbacks[prev];
                                    if (dst.deferAfterCopyToSubmit && !dst.rawArenaLease &&
                                        dst.source.Get() == cur.source.Get() &&
                                        dst.destination.Get() == cur.destination.Get() &&
                                        dst.destinationOffset == cur.destinationOffset &&
                                        dst.SameSelectiveIdentity(cur) &&
                                        dst.sourceBox.left == cur.sourceBox.left &&
                                        dst.sourceBox.right == cur.sourceBox.right &&
                                        dst.rowBytes == cur.rowBytes &&
                                        dst.titleBacking == cur.titleBacking &&
                                        dst.titleBuffer.Get() == cur.titleBuffer.Get() &&
                                        dst.titlePitch == cur.titlePitch &&
                                        dst.hostFootprint.Footprint.Height <= 1u &&
                                        dst.hostFootprint.Footprint.Depth <= 1u) {
                                        if (dst.compareBeforeOffset == UINT64_MAX &&
                                            cur.compareBeforeOffset != UINT64_MAX) {
                                            dst.compareBeforeOffset = cur.compareBeforeOffset;
                                            dst.readback = cur.readback;
                                            dst.hostFootprint = cur.hostFootprint;
                                        }
                                        dst.urgentSyncPublish = dst.urgentSyncPublish || cur.urgentSyncPublish;
                                        dst.notifyUmaDirtyOnPublish =
                                            dst.notifyUmaDirtyOnPublish || cur.notifyUmaDirtyOnPublish;
                                        merged = true;
                                        break;
                                    }
                                }
                            }
                            if (!merged) {
                                if (writeIdx != ri) {
                                    placedBufferReadbacks[writeIdx] = std::move(cur);
                                }
                                ++writeIdx;
                            }
                        }
                        placedBufferReadbacks.resize(writeIdx);
                    }
                    bool anyDeferredSelective = false;
                    for (const auto& rb : placedBufferReadbacks) {
                        anyDeferredSelective |= rb.deferAfterCopyToSubmit;
                    }
                    if (anyDeferredSelective) {
                        const UINT64 selUavStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                        // Each recorded pre-copy needs a matching post-copy to publish GPU writes
                        // to title memory. Fail before native execution if it cannot be recorded.
                        result = RecordSelectiveUavAfterList(
                            self, queueDesktopDevice, queueType, placedBufferReadbacks, selectiveUavAfter);
                        if (FAILED(result)) {
                            pc_compat::Trace("[pc_compat] Scarlett selective UAV after-list recording failed "
                                "queue=%p hr=0x%08lX", static_cast<void*>(self), static_cast<DWORD>(result));
                        }
                        if (phaseProfileEnabled && selUavStart != 0ull) {
                            const UINT64 selUavEnd = queryNowTicks();
                            if (selUavEnd > selUavStart) {
                                g_execSelUavRecTicks.fetch_add(selUavEnd - selUavStart, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                if (SUCCEEDED(result) && !IsDeviceRemovedObserved() && queueDesktopDevice &&
                    collectMappedTexWrites) {
                    auto& mappedTexHub = pc_compat::MappedTextureReadbackHub::Instance();
                    const MappedTextureSourceContext stateContext{submittedLists, queueType};
                    const pc_compat::MappedTextureReadbackHub::SourceStateResolver sourceStates{
                        &stateContext, &ResolveMappedTextureSourceState};
                    if (mappedTexHub.HasPendingWorkForSubmit(
                            queueDesktopDevice, mappedTexWrites, /*includeInitialOrEpochWrites=*/true,
                            sourceStates)) {
                        const HRESULT acqHr = AcquireReadbackCopyList(
                            self, queueDesktopDevice, queueType, mappedTexAfter);
                        if (SUCCEEDED(acqHr)) {
                            UINT recordedCount = 0u;
                            const HRESULT recHr = mappedTexHub.RecordPendingCopies(
                                *mappedTexAfter.list.Get(), queueDesktopDevice, queueType,
                                mappedTexWrites, /*includeInitialOrEpochWrites=*/true, sourceStates,
                                mappedTexAfterKeepAlive, &recordedCount);
                            if (recHr == S_OK && recordedCount > 0u) {
                                const HRESULT closeHr = mappedTexAfter.list->Close();
                                if (SUCCEEDED(closeHr)) {
                                    mappedTexAfter.lease->MarkClosed(true);
                                } else {
                                    pc_compat::Trace(
                                        "[pc_compat] MappedTextureReadbackHub close failed queue=%p hr=0x%08lX",
                                        static_cast<void*>(self), static_cast<DWORD>(closeHr));
                                    mappedTexAfter = {};
                                    mappedTexAfterKeepAlive.Reset();
                                }
                            } else {
                                if (SUCCEEDED(mappedTexAfter.list->Close())) {
                                    mappedTexAfter.lease->MarkClosed(true);
                                }
                                mappedTexAfter = {};
                                mappedTexAfterKeepAlive.Reset();
                            }
                        } else {
                            pc_compat::Trace(
                                "[pc_compat] MappedTextureReadbackHub acquire list failed queue=%p hr=0x%08lX",
                                static_cast<void*>(self), static_cast<DWORD>(acqHr));
                        }
                    }
                }
                std::shared_ptr<std::vector<WritableBufferPredicateExecution>> predicatedCopies;
                if (SUCCEEDED(result) && !IsDeviceRemovedObserved()) {
                    const auto collectPredicate = [&](const auto& predicate, bool tracksOwnership) {
                        if (!predicate) return;
                        if (!predicatedCopies) {
                            predicatedCopies = std::make_shared<std::vector<WritableBufferPredicateExecution>>();
                        }
                        auto& copies = *predicatedCopies;
                        const auto found = std::find_if(copies.begin(), copies.end(), [&](const auto& copy) {
                            return copy.predicate == predicate;
                        });
                        if (found == copies.end()) {
                            copies.push_back({predicate,
                                tracksOwnership ? std::make_shared<WritableBufferPredicateCompletion>() : nullptr});
                        }
                    };
                    // Collect migration records first. A publication for the
                    // same copy shares its marker and needs no second reset.
                    for (const auto& change : tlExecScratch.writableBufferOwnership) {
                        collectPredicate(change.predicate, true);
                    }
                    for (const auto& rb : placedBufferReadbacks) collectPredicate(rb.predicatedCopy, false);
                    if (predicatedCopies) {
                        result = RecordPredicatedCopyResets(
                            self, queueDesktopDevice, queueType, *predicatedCopies, predicatedCopyBefore);
                    }
                }
                bool hasUrgentSyncReadback = false;
                for (const auto& rb : placedBufferReadbacks) {
                    if (rb.urgentSyncPublish) {
                        hasUrgentSyncReadback = true;
                        break;
                    }
                }
                const bool hasRawArenaReadbacks = static_cast<bool>(rawArenaReadbacks.after.list);
                const bool hasSelectiveUavAfter = static_cast<bool>(selectiveUavAfter.list);
                const bool hasMappedTexAfter = static_cast<bool>(mappedTexAfter.list);
                const bool hasAnyAfterSnapshot =
                    hasRawArenaReadbacks || hasSelectiveUavAfter || hasMappedTexAfter;
                ImportedCopyAdmission copyAdmission{};
                const auto importLists = anyImportedCopies ? std::span(submittedLists) : std::span<ScarlettCommandList*>{};
                if (SUCCEEDED(result) && anyImportedCopies) result = copyAdmission.Capture(importLists);
                std::vector<ReadbackPublicationRange> nativeOutputs;
                UINT64 importedCopies = 0ull;
                UINT64 importedCopyBytes = 0ull;
                if (SUCCEEDED(result)) {
                    try {
                        for (const auto& write : recordedValueWrites) {
                            if (write.needsDeferredPublish) continue;
                            const UINT64 bytes = write.is64Bit ? sizeof(UINT64) : sizeof(UINT32);
                            nativeOutputs.push_back({write.resolvedAddress, write.resolvedAddress + bytes});
                        }
                        for (const auto* list : importLists) {
                            for (const auto& copy : list->recordedUnregisteredCopies) {
                                nativeOutputs.push_back({copy.destinationVa, copy.destinationVa + copy.bytes});
                                ++importedCopies;
                                importedCopyBytes += copy.bytes;
                            }
                        }
                    } catch (const std::bad_alloc&) {
                        result = E_OUTOFMEMORY;
                    } catch (const std::length_error&) {
                        result = E_OUTOFMEMORY;
                    }
                }
                const bool hasDeferredWrites = !deferredCompletionWrites.empty();
                const bool hasPlacedReadbacks = !placedBufferReadbacks.empty();
                const bool hasAsyncCompletionWork =
                    hasDeferredWrites || hasPlacedReadbacks || predicatedCopies;
                const UINT deferredWriteCount = static_cast<UINT>(deferredCompletionWrites.size());
                const UINT64 firstDeferredAddr = hasDeferredWrites ? deferredCompletionWrites.front().address : 0ull;
                const UINT64 firstDeferredVal = hasDeferredWrites ? deferredCompletionWrites.front().value : 0ull;
                auto& writebackTimeline = QueueWritebackTimeline::Instance();
                UINT64 umaSyncTicks = 0ull;
                const auto syncDeferredUma = [&] {
                    if (FAILED(result) || !queueDesktopDevice || submittedLists.empty() || IsDeviceRemovedObserved()) return;
                    std::array<UmaSubmittedListKey, 32u> stackUmaLists{};
                    std::vector<UmaSubmittedListKey> heapUmaLists;
                    std::span<const UmaSubmittedListKey> submittedUmaLists;
                    if (submittedLists.size() <= stackUmaLists.size()) {
                        for (size_t li = 0u; li < submittedLists.size(); ++li) {
                            stackUmaLists[li] = UmaSubmittedListKey{
                                submittedLists[li], submittedLists[li]->bindingIdentity,
                                submittedLists[li]->recordingGeneration};
                        }
                        submittedUmaLists = std::span<const UmaSubmittedListKey>(
                            stackUmaLists.data(), submittedLists.size());
                    } else {
                        try {
                            heapUmaLists.reserve(submittedLists.size());
                            for (const auto* list : submittedLists) {
                                heapUmaLists.push_back(UmaSubmittedListKey{
                                    list, list->bindingIdentity, list->recordingGeneration});
                            }
                            submittedUmaLists = heapUmaLists;
                        } catch (...) {
                            result = E_OUTOFMEMORY;
                        }
                    }
                    // P0-R1 + P0-R2: Build ONE unified SubmissionUmaPlan per ExecuteCommandLists
                    // batch (single bucket lock per list collecting BOTH deferred UMA buffer refs
                    // and deferred GPU buffer writes, coalesced & pinned once).
                    if (SUCCEEDED(result)) {
                        thread_local SubmissionUmaPlan tlUmaPlan;
                        struct PlanClearGuard {
                            SubmissionUmaPlan& plan;
                            ~PlanClearGuard() noexcept { plan.Clear(); }
                        } planClearGuard{tlUmaPlan};
                        const bool needReadbackRanges = !slotMemory && writebackTimeline.HasPendingReadbacks();
                        const UINT64 planBuildStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                        result = BuildSubmissionUmaPlan(
                            queueDesktopDevice, submittedUmaLists, needReadbackRanges, tlUmaPlan);
                        const UINT64 planBuildEnd = phaseProfileEnabled ? queryNowTicks() : 0ull;
                        if (phaseProfileEnabled && planBuildEnd >= planBuildStart) {
                            umaSyncTicks += (planBuildEnd - planBuildStart);
                        }
                        if (FAILED(result)) return;
                        bool waitedForReadbacks = false;
                        // For non-slotMemory submissions, wait for any in-flight GPU->CPU readback
                        // publication (same-queue or cross-queue) whose physical/VA ranges overlap
                        // this batch's coalesced deferred UMA buffers BEFORE snapshotting title RAM.
                        if (needReadbackRanges && !tlUmaPlan.readbackWaitRanges.empty()) {
                            const UINT64 waitStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                            const HRESULT waitHr = writebackTimeline.WaitForOverlappingReadbacks(
                                queueDesktopDevice, tlUmaPlan.readbackWaitRanges);
                            waitedForReadbacks = true;
                            if (phaseProfileEnabled && waitStart != 0ull) {
                                const UINT64 waitEnd = queryNowTicks();
                                if (waitEnd > waitStart) {
                                    g_execRbOrderWaitTicks.fetch_add(
                                        waitEnd - waitStart, std::memory_order_relaxed);
                                }
                            }
                            if (FAILED(waitHr)) {
                                result = waitHr;
                            }
                        }
                        if (SUCCEEDED(result)) {
                            const UINT64 umaSyncStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                            result = ExecuteSubmissionUmaPlanChecked(
                                queueDesktopDevice, tlUmaPlan, waitedForReadbacks);
                            // Publish the unified, already-merged GPU write journal (root UAVs,
                            // direct/dynamic table UAVs, shadow post-syncs, alias copies) AFTER
                            // this batch's UMA prologue finishes snapshotting CPU writes.
                            if (SUCCEEDED(result)) {
                                PublishSubmissionGpuWrites(tlUmaPlan);
                            }
                            if (SUCCEEDED(result) && consumerResourcesProvenComplete && !tlUmaPlan.Empty()) {
                                const size_t prevResSize = consumerWaitResources.size();
                                for (const auto& entry : tlUmaPlan.entries) {
                                    if (entry.nativeBuffer &&
                                        !std::binary_search(consumerWaitResources.begin(),
                                                            consumerWaitResources.begin() +
                                                                static_cast<std::ptrdiff_t>(prevResSize),
                                                            static_cast<const ID3D12Resource*>(entry.nativeBuffer),
                                                            std::less<const ID3D12Resource*>{})) {
                                        if (consumerWaitResources.size() >= kMaxNarrowedConsumerResources) {
                                            consumerResourcesProvenComplete = false;
                                            break;
                                        }
                                        consumerWaitResources.push_back(entry.nativeBuffer);
                                    }
                                }
                                for (const auto& gw : tlUmaPlan.gpuWrites) {
                                    if (!consumerResourcesProvenComplete) break;
                                    if (gw.resource &&
                                        !std::binary_search(consumerWaitResources.begin(),
                                                            consumerWaitResources.begin() +
                                                                static_cast<std::ptrdiff_t>(prevResSize),
                                                            static_cast<const ID3D12Resource*>(gw.resource),
                                                            std::less<const ID3D12Resource*>{})) {
                                        if (consumerWaitResources.size() >= kMaxNarrowedConsumerResources) {
                                            consumerResourcesProvenComplete = false;
                                            break;
                                        }
                                        consumerWaitResources.push_back(gw.resource);
                                    }
                                }
                                if (consumerResourcesProvenComplete && consumerWaitResources.size() != prevResSize) {
                                    sortAndDedupConsumerResources();
                                }
                            }
                            if (phaseProfileEnabled) {
                                const UINT64 umaSyncEnd = queryNowTicks();
                                if (umaSyncEnd >= umaSyncStart) {
                                    umaSyncTicks += (umaSyncEnd - umaSyncStart);
                                }
                            }
                            NoteUnconditionalWorkHeartbeat();
                        }
                    }
                };
                if (!slotMemory) syncDeferredUma();
                std::unique_lock<std::mutex> writebackSubmitLock;
                QueueWritebackTimeline::Point writebackPoint{};
                bool writebackReserved = false;
                QueueWritebackTimeline::ReadbackOrderGuard readbackOrder;
                const UINT64 rbOrderStart =
                    (phaseProfileEnabled && (hasAsyncCompletionWork || hasPlacedReadbacks || slotMemory))
                        ? queryNowTicks()
                        : 0ull;
                if (SUCCEEDED(result) && hasAsyncCompletionWork && !IsDeviceRemovedObserved()) {
                    writebackSubmitLock = writebackTimeline.LockSubmission(self);
                    const HRESULT reserveHr = writebackTimeline.Reserve(self, queueDesktopDevice, writebackPoint);
                    if (SUCCEEDED(reserveHr) && writebackPoint.fence) {
                        writebackReserved = true;
                        if (predicatedCopies) {
                            for (auto& copy : *predicatedCopies) {
                                if (copy.completion) {
                                    copy.completion->publication = {
                                        writebackPoint.fence, writebackPoint.value, writebackPoint.status};
                                }
                            }
                        }
                    } else {
                        result = FAILED(reserveHr) ? reserveHr : E_FAIL;
                    }
                }
                if (SUCCEEDED(result) && (hasPlacedReadbacks || hasDeferredWrites || slotMemory || !nativeOutputs.empty()) &&
                    !IsDeviceRemovedObserved()) {
                    result = readbackOrder.Prepare(writebackTimeline, queueDesktopDevice,
                        ensureCurrentQueueFence(), writebackPoint, placedBufferReadbacks, slotMemory != nullptr,
                        copyAdmission.reads, nativeOutputs, deferredCompletionWrites);
                    if (SUCCEEDED(result) && !readbackOrder.nativeWaits.empty()) {
                        result = EnqueueRequiredFenceWaits(self, readbackOrder.nativeWaits);
                    }
                }
                if (phaseProfileEnabled && rbOrderStart != 0ull) {
                    const UINT64 rbOrderEnd = queryNowTicks();
                    if (rbOrderEnd > rbOrderStart) {
                        g_execRbOrderWaitTicks.fetch_add(rbOrderEnd - rbOrderStart, std::memory_order_relaxed);
                    }
                }
                // Slot-memory batches wait for prior CPU publications above.
                // The deferred UMA refresh must snapshot title bytes after that wait.
                if (slotMemory) syncDeferredUma();
                pc_compat::DeferredCompletionOptions completionOpts{};
                if (hasAsyncCompletionWork && SUCCEEDED(result)) {
                    completionOpts.publication = writebackPoint;
                    if (!deferredCompletionWrites.empty()) {
                        completionOpts.writes = deferredCompletionWrites;
                        completionOpts.publishWrite = &TryPublishDeferredCompletionQword;
                        completionOpts.publishDword = phaseProfileEnabled
                            ? &PublishProfiledDeferredCompletionDword : &TryPublishDeferredCompletionDword;
                    }
                    if (hasPlacedReadbacks || predicatedCopies) {
                        // Publish placed-buffer readback bytes on GPU completion BEFORE
                        // any deferred completion marker in the same batch and BEFORE
                        // keepAlive COM references are released.
                        std::vector<pc_compat::PlacedBufferReadback> readbacksToPublish;
                        readbacksToPublish.swap(placedBufferReadbacks);
                        std::vector<uint64_t> arenaWriteEpochs;
                        if (hasRawArenaReadbacks) {
                            arenaWriteEpochs.reserve(readbacksToPublish.size());
                            auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
                            for (const auto& readback : readbacksToPublish) {
                                arenaWriteEpochs.push_back(readback.rawArenaLease
                                    ? tracker.QueryWriteEpoch(readback.source.Get()) : 0ull);
                            }
                        }
                        // Capture per-readback live identity (binding token, active backing VA,
                        // XMem mapping generation, and PFN) at submission time so GPU completion
                        // verifies target validity before writing back into title RAM (C06).
                        std::vector<pc_compat::ReadbackPublicationTargetSnapshot> readbackTargetSnapshots;
                        readbackTargetSnapshots.reserve(readbacksToPublish.size());
                        for (const auto& rb : readbacksToPublish) {
                            pc_compat::ReadbackPublicationTargetSnapshot snap{};
                            if (!rb.rawArenaLease && !rb.IsRegisterFault()) {
                                snap.titleBuffer = rb.titleBuffer.Get();
                                snap.expectedNative = rb.destination.Get();
                                snap.expectedToken = rb.selectiveRegistrationToken;
                                snap.expectedTitleBacking = rb.titleBacking;
                                snap.destinationOffset = rb.destinationOffset;
                                snap.spanBytes =
                                    (rb.hostFootprint.Footprint.Height > 1u && rb.titlePitch > 0u)
                                        ? (static_cast<UINT64>(rb.hostFootprint.Footprint.Height - 1u) *
                                           static_cast<UINT64>(rb.titlePitch) +
                                           static_cast<UINT64>(rb.rowBytes))
                                        : static_cast<UINT64>(rb.rowBytes);
                                // The leased-layout fast path is only valid when this
                                // recording captured the lease; the current backing
                                // may have gained/lost a layout after recording.
                                snap.hasLeasedPhysicalLayout = rb.HasSelectivePhysicalLayout();
                                snap.deferDirectReadOnlyCheckToPublish =
                                    rb.deferAfterCopyToSubmit && rb.selectiveRegistrationToken != 0ull &&
                                    rb.compareBeforeOffset != UINT64_MAX;
                                pc_compat::CaptureReadbackPublicationIdentity(snap);
                            }
                            readbackTargetSnapshots.push_back(snap);
                        }
                        completionOpts.onGpuComplete = pc_compat::CompletionCallback::Create(
                            [readbacks = std::move(readbacksToPublish),
                             readbackSnapshots = std::move(readbackTargetSnapshots),
                             predicatedCopies,
                             writeEpochs = std::move(arenaWriteEpochs),
                             arenaDirectory = std::move(slotMemoryOwner),
                             profEnabled = phaseProfileEnabled](HRESULT status) noexcept -> HRESULT {
                                if (predicatedCopies) {
                                    const HRESULT gpuStatus = status;
                                    for (const auto& copy : *predicatedCopies) {
                                        if (!copy.completion) continue;
                                        const HRESULT executed = FAILED(gpuStatus) ? gpuStatus : copy.predicate->PublicationStatus();
                                        copy.completion->result.store(executed, std::memory_order_release);
                                        if (FAILED(executed) && SUCCEEDED(status)) status = executed;
                                    }
                                }
                                if (FAILED(status)) return status;
                                // A failed wave never publishes an invented register
                                // value. Report the failure before publishing guest RAM.
                                for (const auto& rb:readbacks) {
                                    if (!rb.IsRegisterFault()) continue;
                                    const auto offset=SIZE_T(rb.hostFootprint.Offset);
                                    const D3D12_RANGE range{offset,offset+sizeof(UINT)};
                                    void* mapped=nullptr;
                                    const auto hr=rb.readback->Map(0,&range,&mapped);
                                    if (FAILED(hr)) return hr;
                                    UINT fault=0;
                                    if (mapped) std::memcpy(&fault,static_cast<const std::byte*>(mapped)+offset,sizeof(fault));
                                    constexpr D3D12_RANGE noWrites{};
                                    rb.readback->Unmap(0,&noWrites);
                                    if (!mapped) return E_UNEXPECTED;
                                    if (fault) {
                                        // Values below 0xf0000000 encode (scheduled PC + 1, VGPR).
                                        // Other faults identify a missing lane output, a heap
                                        // slot, or the scheduled PC of a code-table access.
                                        const UINT kind=fault>>24;
                                        if (kind==0xf8) {
                                            pc_compat::Trace("[pc_compat] code table out of bounds shader=%016llx scheduled_pc=%u",
                                                rb.registerFaultShader,fault&0xffffffu);
                                        } else if ((kind>=0xf1 && kind<=0xf4) || kind==0xf6 || kind==0xf7 || kind==0xf9) {
                                            const char* reason=kind==0xf1 ? "uncovered mesh export" :
                                                kind==0xf2 ? "invalid typed UAV" :
                                                kind==0xf3 ? "invalid sampler" :
                                                kind==0xf4 ? "invalid buffer SRV" :
                                                kind==0xf6 ? "invalid texture SRV" :
                                                kind==0xf7 ? "invalid BVH node" : "direct texture UAV descriptor";
                                            pc_compat::Trace("[pc_compat] %s shader=%016llx index=%u",
                                                reason,rb.registerFaultShader,fault&0xffffffu);
                                        } else {
                                            pc_compat::Trace("[pc_compat] undefined VGPR shader=%016llx scheduled_pc=%u v%u",
                                                rb.registerFaultShader,(fault>>8)-1u,fault&255u);
                                        }
                                        return DXGI_ERROR_UNSUPPORTED;
                                    }
                                }
                                const auto qpcNow = []() noexcept -> UINT64 {
                                    LARGE_INTEGER li{};
                                    ::QueryPerformanceCounter(&li);
                                    return static_cast<UINT64>(li.QuadPart);
                                };
                                UINT64 batchPubTicks = 0ull;
                                UINT64 batchNotifyTicks = 0ull;
                                // Reuse one tight-range Map() per shared SmallReadbackStagingPool slab
                                // that is referenced by >= 2 readbacks in this completion batch.
                                // Holds raw non-owning pointers only (preserving IsComExclusivelyOwned
                                // recycling in SmallReadbackStagingPool).
                                struct BatchSlabMapper {
                                    enum : size_t { kMaxOpenSlabs = 8u };
                                    struct OpenSlab {
                                        ID3D12Resource* res = nullptr;
                                        const std::byte* base = nullptr;
                                        SIZE_T minOff = SIZE_MAX;
                                        SIZE_T maxEnd = 0u;
                                        uint32_t useCount = 0u;
                                        bool mapped = false;
                                    };
                                    OpenSlab openSlabs[kMaxOpenSlabs]{};
                                    size_t openCount = 0u;
                                    ~BatchSlabMapper() noexcept {
                                        const D3D12_RANGE noWrites{0u, 0u};
                                        for (size_t k = 0u; k < openCount; ++k) {
                                            if (openSlabs[k].mapped && openSlabs[k].res) {
                                                openSlabs[k].res->Unmap(0u, &noWrites);
                                            }
                                        }
                                    }
                                    void Prepare(const std::vector<pc_compat::PlacedBufferReadback>& rbs) noexcept {
                                        if (rbs.size() < 2u) {
                                            return;
                                        }
                                        for (const auto& rb : rbs) {
                                            if (rb.rawArenaLease || !rb.readback) {
                                                continue;
                                            }
                                            const UINT64 hostSpan = rb.HostSpan();
                                            const UINT64 mapOffset = rb.hostFootprint.Offset;
                                            const bool diff = (rb.compareBeforeOffset != UINT64_MAX);
                                            const UINT64 lo64 = diff ? rb.compareBeforeOffset : mapOffset;
                                            if (hostSpan == 0ull || mapOffset > SIZE_MAX ||
                                                hostSpan > SIZE_MAX - mapOffset || lo64 > mapOffset) {
                                                continue;
                                            }
                                            const SIZE_T lo = static_cast<SIZE_T>(lo64);
                                            const SIZE_T hi = static_cast<SIZE_T>(mapOffset + hostSpan);
                                            ID3D12Resource* const res = rb.readback.Get();
                                            OpenSlab* found = nullptr;
                                            for (size_t k = 0u; k < openCount; ++k) {
                                                if (openSlabs[k].res == res) {
                                                    found = &openSlabs[k];
                                                    break;
                                                }
                                            }
                                            if (!found) {
                                                if (openCount >= kMaxOpenSlabs) {
                                                    continue;
                                                }
                                                found = &openSlabs[openCount++];
                                                found->res = res;
                                                found->minOff = lo;
                                                found->maxEnd = hi;
                                                found->useCount = 1u;
                                            } else {
                                                if (lo < found->minOff) found->minOff = lo;
                                                if (hi > found->maxEnd) found->maxEnd = hi;
                                                ++found->useCount;
                                            }
                                        }
                                    }
                                    const std::byte* GetOrMap(ID3D12Resource* res) noexcept {
                                        if (!res) return nullptr;
                                        for (size_t k = 0u; k < openCount; ++k) {
                                            auto& s = openSlabs[k];
                                            if (s.res != res) continue;
                                            if (s.useCount < 2u || s.maxEnd <= s.minOff) return nullptr;
                                            if (s.mapped) return s.base;
                                            void* ptr = nullptr;
                                            const D3D12_RANGE tightRange{s.minOff, s.maxEnd};
                                            if (FAILED(res->Map(0u, &tightRange, &ptr)) || !ptr) {
                                                s.useCount = 0u;
                                                return nullptr;
                                            }
                                            s.base = static_cast<const std::byte*>(ptr);
                                            s.mapped = true;
                                            return s.base;
                                        }
                                        return nullptr;
                                    }
                                } slabMapper;
                                slabMapper.Prepare(readbacks);
                                // Coalesce consecutive UMA dirty notifications targeting the same
                                // destination buffer within one completion batch to avoid repeated
                                // exclusive rec->syncMutex acquisitions and radix/RO scans.
                                ID3D12Resource* pendingNotifyDest = nullptr;
                                UINT64 pendingNotifyBegin = 0ull;
                                UINT64 pendingNotifyEnd = 0ull;
                                const auto flushUmaNotify = [&]() noexcept {
                                    if (pendingNotifyEnd > pendingNotifyBegin && pendingNotifyBegin >= 0x10000ull) {
                                        const UINT64 ntStart = profEnabled ? qpcNow() : 0ull;
                                        NoteGpuReadbackLandedIntoTitleRange(
                                            pendingNotifyDest, pendingNotifyBegin, pendingNotifyEnd - pendingNotifyBegin);
                                        if (profEnabled) {
                                            batchNotifyTicks += qpcNow() - ntStart;
                                        }
                                    }
                                    pendingNotifyDest = nullptr;
                                    pendingNotifyBegin = 0ull;
                                    pendingNotifyEnd = 0ull;
                                };
                                const bool useBatchSlabMap = (readbacks.size() >= 2u);
                                for (size_t i = 0; i < readbacks.size(); ++i) {
                                    const auto& readback = readbacks[i];
                                    if (readback.IsRegisterFault()) continue;
                                    if (!readback.rawArenaLease && i < readbackSnapshots.size()) {
                                        // C06: Verify generation, binding token, target VA/PFN mapping,
                                        // OS page protection, and alive proxy state BEFORE writeback so
                                        // stale hashes or concurrent remaps never overwrite remapped RAM.
                                        const auto check = pc_compat::ValidateReadbackPublicationTarget(
                                            readbackSnapshots[i]);
                                        if (check.roGuardReconciled) {
                                            BumpWritableCompletionCacheGlobalEpoch();
                                            GetSubmissionSoundnessCounters().roGuardExternalProtectReconciled.fetch_add(
                                                1ull, std::memory_order_relaxed);
                                        }
                                        if (!check.valid) {
                                            GetSubmissionSoundnessCounters().readbackStaleDropped.fetch_add(
                                                1ull, std::memory_order_relaxed);
                                            RecordC06ReadbackDropReason(check.rejectKind);
                                            sync_diag::Note(
                                                sync_diag::ReadbackStaleDrop,
                                                sync_diag::Ptr(readbackSnapshots[i].titleBuffer),
                                                readbackSnapshots[i].expectedToken,
                                                check.observedToken,
                                                readbackSnapshots[i].capturedMappingGen,
                                                check.observedMappingGen,
                                                readbackSnapshots[i].capturedPfn,
                                                check.observedPfn);
                                            static std::atomic<uint64_t> s_staleRbDropTrace{0ull};
                                            if (pc_compat::ShouldSampleHotTrace(s_staleRbDropTrace, true)) {
                                                pc_compat::Trace(
                                                    "[pc_compat][c06_readback_stale_drop] reason=%s titleBuf=%p "
                                                    "tok=%llu->%llu mapGen=%llu->%llu pfn=0x%llX->0x%llX",
                                                    check.rejectReason ? check.rejectReason : "unknown",
                                                    static_cast<const void*>(readbackSnapshots[i].titleBuffer),
                                                    static_cast<unsigned long long>(readbackSnapshots[i].expectedToken),
                                                    static_cast<unsigned long long>(check.observedToken),
                                                    static_cast<unsigned long long>(readbackSnapshots[i].capturedMappingGen),
                                                    static_cast<unsigned long long>(check.observedMappingGen),
                                                    static_cast<unsigned long long>(readbackSnapshots[i].capturedPfn),
                                                    static_cast<unsigned long long>(check.observedPfn));
                                            }
                                            continue;
                                        }
                                    }
                                    bool preDrainedWw = false;
                                    if (!readback.rawArenaLease && readback.notifyUmaDirtyOnPublish &&
                                        readback.destination && readback.titleBacking) {
                                        const UINT64 rawStart =
                                            static_cast<UINT64>(reinterpret_cast<uintptr_t>(readback.titleBacking)) +
                                            readback.destinationOffset;
                                        const UINT64 rawBytes =
                                            (readback.hostFootprint.Footprint.Height > 1u && readback.titlePitch > 0u)
                                                ? (static_cast<UINT64>(readback.hostFootprint.Footprint.Height - 1u) *
                                                   static_cast<UINT64>(readback.titlePitch) +
                                                   static_cast<UINT64>(readback.rowBytes))
                                                : static_cast<UINT64>(readback.rowBytes);
                                        if (pendingNotifyDest == readback.destination.Get() &&
                                            pendingNotifyEnd > pendingNotifyBegin) {
                                            flushUmaNotify();
                                        }
                                        preDrainedWw = PreDrainXmemWriteWatchForReadback(
                                            readback.destination.Get(), rawStart, rawBytes);
                                    }
                                    pc_compat::PlacedBufferPublishInfo pubInfo{};
                                    const UINT64 pubStart = profEnabled ? qpcNow() : 0ull;
                                    const std::byte* preMapped =
                                        (useBatchSlabMap && !readback.rawArenaLease && readback.readback)
                                            ? slabMapper.GetOrMap(readback.readback.Get())
                                            : nullptr;
                                    const HRESULT publishHr = readback.rawArenaLease
                                        ? (arenaDirectory ? arenaDirectory->PublishArenaReadback(readback) : E_UNEXPECTED)
                                        : readback.Publish(nullptr, nullptr, &pubInfo, preMapped);
                                    if (profEnabled) {
                                        batchPubTicks += qpcNow() - pubStart;
                                    }
                                    if (publishHr == S_OK && !readback.selectiveRegistrationToken &&
                                        i < writeEpochs.size() && writeEpochs[i] != 0ull) {
                                        pc_compat::GpuWrittenResourceTracker::Instance().RecordReadbackPublished(
                                            readback.source.Get(), writeEpochs[i]);
                                    }
                                    if (publishHr == S_OK && readback.notifyUmaDirtyOnPublish &&
                                        pubInfo.copiedBytes > 0ull &&
                                        pubInfo.maxChangedRawEnd > pubInfo.minChangedRawVa) {
                                        ID3D12Resource* const dst = readback.destination.Get();
                                        if (preDrainedWw) {
                                            flushUmaNotify();
                                            const UINT64 ntStart = profEnabled ? qpcNow() : 0ull;
                                            NoteGpuReadbackLandedIntoTitleRange(
                                                dst, pubInfo.minChangedRawVa,
                                                pubInfo.maxChangedRawEnd - pubInfo.minChangedRawVa);
                                            if (profEnabled) {
                                                batchNotifyTicks += qpcNow() - ntStart;
                                            }
                                        } else {
                                            const bool canMerge =
                                                (pendingNotifyEnd > pendingNotifyBegin) &&
                                                (pendingNotifyDest == dst) &&
                                                (pubInfo.minChangedRawVa <= pendingNotifyEnd + 65536ull) &&
                                                (pubInfo.maxChangedRawEnd + 65536ull >= pendingNotifyBegin);
                                            if (canMerge) {
                                                pendingNotifyBegin = (std::min)(pendingNotifyBegin, pubInfo.minChangedRawVa);
                                                pendingNotifyEnd = (std::max)(pendingNotifyEnd, pubInfo.maxChangedRawEnd);
                                            } else {
                                                flushUmaNotify();
                                                pendingNotifyDest = dst;
                                                pendingNotifyBegin = pubInfo.minChangedRawVa;
                                                pendingNotifyEnd = pubInfo.maxChangedRawEnd;
                                            }
                                        }
                                    }
                                    static std::atomic<uint64_t> s_placedFootprintReadbackTrace{0};
                                    if (pc_compat::ShouldSampleHotTrace(s_placedFootprintReadbackTrace, FAILED(publishHr))) {
                                        pc_compat::Trace(
                                            "[pc_compat] Scarlett placed-buffer readback width=%u height=%u "
                                            "rowBytes=%u titlePitch=%u offset=0x%llX -> 0x%08lX",
                                            readback.hostFootprint.Footprint.Width, readback.hostFootprint.Footprint.Height,
                                            readback.rowBytes, readback.titlePitch,
                                            static_cast<unsigned long long>(readback.destinationOffset),
                                            static_cast<DWORD>(publishHr));
                                    }
                                    if (FAILED(publishHr) && SUCCEEDED(status)) status = publishHr;
                                }
                                flushUmaNotify();
                                if (profEnabled) {
                                    NoteReadbackCompletionProfileTicks(batchPubTicks, batchNotifyTicks, 0ull);
                                }
                                MemoryBarrier();
                                return status;
                            });
                    }
                }
                if (hasAsyncCompletionWork)
                    sync_diag::Note(sync_diag::SubmitBegin, sync_diag::Ptr(self), count, frameToken,
                        static_cast<UINT64>(queueType), deferredWriteCount, hasAsyncCompletionWork,
                        writebackPoint.value);
                if (DredDiagnosticsEnabled()) {
                    RecordQueueSubmission(self, queueType, count, lists, frameToken, flags);
                }
                const UINT64 submitStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                const UINT64 rawPreSubmitTicks =
                    (phaseProfileEnabled && submitStart >= execStart) ? (submitStart - execStart) : 0ull;
                const UINT64 preSubmitTicks =
                    (rawPreSubmitTicks >= umaSyncTicks) ? (rawPreSubmitTicks - umaSyncTicks) : 0ull;
                UINT64 completionFence = 0;
                UINT64* const completionFenceOut = &completionFence;
                HRESULT preExecRemoved = S_OK;
                bool completionAttached = false;
                UINT64 crossQueueWaitTicks = 0ull;
                UINT64 slotUploadTicks = 0ull;
                UINT64 umaRecordTicks = 0ull;
                if (IsDeviceRemovedObserved(&preExecRemoved)) {
                    result = preExecRemoved;
                } else if (SUCCEEDED(result)) {
                    const UINT64 cqStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                    const bool trySoloFastPath =
                        (queueType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
                         queueType == D3D12_COMMAND_LIST_TYPE_COMPUTE) &&
                        !slotMemory &&
                        !accessEnvelope.hasCrossQueueHazard &&
                        !HasObservedMultiQueueDirectCompute(queueDesktopDevice);
                    bool usedSoloFastPath = false;
                    if (trySoloFastPath) {
                        usedSoloFastPath = TryBeginCrossQueueSoloFastPath(
                            queueDesktopDevice, self->desktop.Get(), queueType);
                        if (usedSoloFastPath) {
                            GetSubmissionSoundnessCounters().crossQueueFastPathSkips.fetch_add(
                                1ull, std::memory_order_relaxed);
                        }
                    }
                    struct SoloFastPathGuard {
                        bool active = false;
                        void Release() noexcept {
                            if (active) {
                                EndCrossQueueSoloFastPath();
                                active = false;
                            }
                        }
                        ~SoloFastPathGuard() noexcept { Release(); }
                    } soloFastPathGuard{usedSoloFastPath};
                    auto crossQueueGuard = usedSoloFastPath
                        ? CrossQueueWriteSerializer::ScopedSubmit{}
                        : CrossQueueWriteSerializer::Instance().BeginSubmit(
                              queueDesktopDevice, self, queueType);
                    if (phaseProfileEnabled) {
                        const UINT64 cqEnd = queryNowTicks();
                        crossQueueWaitTicks = (cqEnd >= cqStart) ? (cqEnd - cqStart) : 0ull;
                        phase.execCrossQueueWaitTicks.fetch_add(
                            crossQueueWaitTicks, std::memory_order_relaxed);
                    }
                    // Consume pending changes in queue order. The upload and
                    // pre-snapshot both finish with their buffers in COMMON.
                    std::unique_lock<std::mutex> umaSubmissionLock;
                    pc_compat::ScarlettTranslatedPageDirectory::SubmissionUpload upload;
                    UmaBufferPrologueUpload umaBufferUpload;
                    struct FinishUmaUploadOnExit {
                        UmaBufferPrologueUpload& upload;
                        const bool& nativeExecuted;
                        ~FinishUmaUploadOnExit() noexcept { FinishUmaBufferPrologueUpload(upload, nativeExecuted); }
                    } finishUmaOnExit{umaBufferUpload, readbackOrder.nativeExecuted};
                    const auto finishUmaHandoff = [&](UINT64 fenceValue) noexcept {
                        if (!umaSubmissionLock.owns_lock()) return;
                        if (readbackOrder.nativeExecuted && fenceValue != 0ull && umaBufferUpload.list) {
                            NoteUmaBufferPrologueSubmitted(queueDesktopDevice, self->desktop.Get(),
                                ensureCurrentQueueFence(), fenceValue, umaBufferUpload.destinations);
                        }
                        FinishUmaBufferPrologueUpload(umaBufferUpload, readbackOrder.nativeExecuted);
                        umaSubmissionLock.unlock();
                    };
                    std::array<ID3D12CommandList*, 4> prologues{};
                    UINT prologueCount = 0;
                    if (FAILED(crossQueueGuard.status)) result = crossQueueGuard.status;
                    if (SUCCEEDED(result) && slotMemory) {
                        if (!crossQueueGuard.lock.owns_lock()) {
                            result = E_FAIL;
                        } else {
                            const UINT64 smStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                            result = slotMemory->PrepareSubmissionUpload(queueType, upload, nullptr,
                                slotRecordings, /*retainNativeBackings=*/true);
                            // ERROR_RETRY reports arena pressure before upload state was
                            // consumed; drain completed GPU batches and retry the same recordings.
                            for (UINT retryAttempt = 0u;
                                 result == HRESULT_FROM_WIN32(ERROR_RETRY) && retryAttempt < 2u;
                                 ++retryAttempt) {
                                upload = {};
                                pc_compat::ScarlettCommandSubmission::DrainAllForDescriptorPoolPressure(250u);
                                result = slotMemory->PrepareSubmissionUpload(queueType, upload, nullptr,
                                    slotRecordings, /*retainNativeBackings=*/true);
                            }
                            if (phaseProfileEnabled) {
                                const UINT64 smEnd = queryNowTicks();
                                slotUploadTicks = (smEnd >= smStart) ? (smEnd - smStart) : 0ull;
                                phase.execSlotMemoryUploadTicks.fetch_add(
                                    slotUploadTicks, std::memory_order_relaxed);
                            }
                            if (result == S_OK) prologues[prologueCount++] = upload.list.Get();
                        }
                    }
                    if (SUCCEEDED(result) && hasRawArenaReadbacks) {
                        prologues[prologueCount++] = rawArenaReadbacks.before.list.Get();
                    }
                    if (SUCCEEDED(result) && predicatedCopyBefore.list) {
                        prologues[prologueCount++] = predicatedCopyBefore.list.Get();
                    }
                    if (SUCCEEDED(result)) {
                        // COPY does not take the Direct/Compute writer lock. Keep
                        // every UMA wait, prepared batch and fence handoff ordered.
                        pc_compat::uma_upload::ConsumerResourceWaitFilter execCrossUmaFilter{};
                        execCrossUmaFilter.sortedResources =
                            (consumerResourcesProvenComplete && !consumerWaitResources.empty())
                                ? consumerWaitResources.data()
                                : nullptr;
                        execCrossUmaFilter.resourceCount =
                            consumerResourcesProvenComplete ? consumerWaitResources.size() : 0u;
                        execCrossUmaFilter.domainMask = pc_compat::uma_upload::kDomainGeometryBuffer;
                        execCrossUmaFilter.callSite = pc_compat::uma_upload::UploadWaitCallSite::ExecuteCrossUma;
                        execCrossUmaFilter.provenComplete = consumerResourcesProvenComplete;
                        execCrossUmaFilter.callerHoldsStrongRefs = consumerResourcesProvenComplete;

                        umaSubmissionLock = LockUmaBufferPrologueSubmission();
                        const UINT64 crossWaitStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                        if (phaseProfileEnabled) {
                            g_execCrossUploadWaitCalls.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        result = WaitForCrossQueueUmaBufferUploads(
                            queueDesktopDevice, self->desktop.Get(), &execCrossUmaFilter);
                        if (phaseProfileEnabled && crossWaitStart != 0ull) {
                            const UINT64 crossWaitEnd = queryNowTicks();
                            if (crossWaitEnd >= crossWaitStart) {
                                g_execCrossUploadWaitTicks.fetch_add(
                                    crossWaitEnd - crossWaitStart, std::memory_order_relaxed);
                            }
                        }
                    }
                    if (SUCCEEDED(result)) {
                        const UINT64 umaRecStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                        const HRESULT umaHr = PrepareUmaBufferPrologueUpload(
                            queueDesktopDevice, queueType, umaBufferUpload);
                        if (phaseProfileEnabled) {
                            const UINT64 umaRecEnd = queryNowTicks();
                            umaRecordTicks = (umaRecEnd >= umaRecStart) ? (umaRecEnd - umaRecStart) : 0ull;
                        }
                        if (FAILED(umaHr)) {
                            result = umaHr;
                        } else if (umaHr == S_OK && umaBufferUpload.list) {
                            prologues[prologueCount++] = umaBufferUpload.list.Get();
                        }
                    }
                    const UINT appendSnapshotCount =
                        static_cast<UINT>(hasRawArenaReadbacks) +
                        static_cast<UINT>(hasSelectiveUavAfter) +
                        static_cast<UINT>(hasMappedTexAfter);
                    if (SUCCEEDED(result) && native.size() > UINT_MAX - prologueCount - appendSnapshotCount) {
                        result = E_OUTOFMEMORY;
                    }
                    if (SUCCEEDED(result) && (prologueCount || upload.nativeLifetime || appendSnapshotCount)) {
                        try {
                            // Native raw UAVs must survive the consumer fence,
                            // including read-only batches with no upload list.
                            tlExecScratch.PushUniqueKeepAlive(upload.nativeLifetime.Get());
                            const auto retain = [&](std::span<IUnknown* const> objects) {
                                for (auto* object : objects) tlExecScratch.PushUniqueKeepAlive(object);
                            };
                            retain(upload.keepAlive);
                            retain(rawArenaReadbacks.before.keepAlive);
                            retain(umaBufferUpload.keepAlive);
                            if (predicatedCopyBefore.list) {
                                // The list itself is in prologues/native and is
                                // retained once by the batch; only allocator/lease
                                // need a separate keepAlive entry.
                                tlExecScratch.PushUniqueKeepAlive(predicatedCopyBefore.allocator.Get());
                                tlExecScratch.PushUniqueKeepAlive(predicatedCopyBefore.lease.Get());
                            }
                            tlExecScratch.writableBufferOwnership.insert(
                                tlExecScratch.writableBufferOwnership.begin(),
                                umaBufferUpload.writableBufferOwnership.begin(),
                                umaBufferUpload.writableBufferOwnership.end());
                            if (prologueCount > 0u) {
                                native.insert(native.begin(), prologues.begin(), prologues.begin() + prologueCount);
                                decayAfter.insert(decayAfter.begin(), prologueCount, 0u);
                                if (anyTimestamps) timestamps.insert(timestamps.begin(), prologueCount, nullptr);
                            }
                            if (appendSnapshotCount) {
                                // Snapshot lists run after the writers decay, under
                                // the same enqueue admission and retirement fence.
                                // Timestamp CPU publication may wait only after
                                // the whole batch has been accepted.
                                if (!decayAfter.empty()) decayAfter.back() = 1u;
                                if (hasRawArenaReadbacks) {
                                    native.push_back(rawArenaReadbacks.after.list.Get());
                                    decayAfter.push_back(1u);
                                    retain(rawArenaReadbacks.after.keepAlive);
                                }
                                if (hasSelectiveUavAfter) {
                                    native.push_back(selectiveUavAfter.list.Get());
                                    decayAfter.push_back(1u);
                                    // List already in native[]; retained once by the batch.
                                    tlExecScratch.PushUniqueKeepAlive(selectiveUavAfter.allocator.Get());
                                    tlExecScratch.PushUniqueKeepAlive(selectiveUavAfter.lease.Get());
                                }
                                if (hasMappedTexAfter) {
                                    native.push_back(mappedTexAfter.list.Get());
                                    decayAfter.push_back(1u);
                                    // List already in native[]; retained once by the batch.
                                    tlExecScratch.PushUniqueKeepAlive(mappedTexAfter.allocator.Get());
                                    tlExecScratch.PushUniqueKeepAlive(mappedTexAfter.lease.Get());
                                    tlExecScratch.PushUniqueKeepAlive(mappedTexAfterKeepAlive.Get());
                                }
                                if (anyTimestamps) timestamps.insert(timestamps.end(), appendSnapshotCount, nullptr);
                            }
                        } catch (const std::bad_alloc&) {
                            result = E_OUTOFMEMORY;
                        } catch (const std::length_error&) {
                            result = E_OUTOFMEMORY;
                        }
                    }
                    if (SUCCEEDED(result)) {
                        try {
                            auto& objects = tlExecScratch.layoutObjects;
                            auto& layouts = tlExecScratch.physicalLayouts;
                            // Per-list recordedJoinedLayouts, directHeaps, and lease-retained
                            // layoutObjects were already collected in the single-pass prep loop.
                            // Append the actual UMA prologue destinations selected above.
                            AppendWritableBufferBackingLayouts(keepAlive, layouts);
                            AppendWritableBufferBackingLayouts(objects, layouts);
                        } catch (const std::bad_alloc&) {
                            result = E_OUTOFMEMORY;
                        } catch (const std::length_error&) {
                            result = E_OUTOFMEMORY;
                        }
                    }
                    const auto& layouts = tlExecScratch.physicalLayouts;
                    DirectHeapAdmission heapAdmission(tlExecScratch.directHeaps);
                    auto admission = heapAdmission.Callbacks();
                    admission.extraWritableBufferUses = tlExecScratch.layoutObjects;
                    admission.writableBufferOwnership = tlExecScratch.writableBufferOwnership;
                    if (predicatedCopies) admission.writableBufferPredicates = *predicatedCopies;
                    if (SUCCEEDED(result) && copyAdmission.registry) {
                        result = copyAdmission.Refresh(importLists);
                        copyAdmission.underlying = admission;
                        admission = copyAdmission.Callbacks();
                    }
                    struct ScopedSuppressAlwaysOnObserver {
                        bool prev = false;
                        ScopedSuppressAlwaysOnObserver() noexcept
                            : prev(g_suppressSubmissionAlwaysOnObserver)
                        {
                            g_suppressSubmissionAlwaysOnObserver = true;
                        }
                        ~ScopedSuppressAlwaysOnObserver() noexcept
                        {
                            g_suppressSubmissionAlwaysOnObserver = prev;
                        }
                    } suppressObserver;
                    if (SUCCEEDED(result) && !anyTimestamps) {
                        result = self->submission.ExecuteWithCompletion(
                            static_cast<UINT>(native.size()), native.data(), std::move(completionOpts),
                            completionFenceOut, keepAlive, allListDevicesValidated,
                            /*keepAliveAlreadyDeduplicated=*/true, subTimingsPtr,
                            &readbackOrder.nativeExecuted, prologueCount, decayAfter, layouts, admission,
                            tlExecScratch.transientLeases);
                        completionAttached = hasAsyncCompletionWork && SUCCEEDED(result) && completionFence != 0ull;
                    } else if (SUCCEEDED(result)) {
                        // Timestamp submissions route through ScarlettTimestampReadback::SubmitAndPublish;
                        // merge transient leases into keepAlive so they remain alive for GPU execution.
                        for (IUnknown* lease : tlExecScratch.transientLeases) {
                            tlExecScratch.PushUniqueKeepAlive(lease);
                        }
                        result = pc_compat::ScarlettTimestampReadback::SubmitAndPublish(
                            self->submission, native, timestamps, keepAlive, allListDevicesValidated,
                            /*keepAliveAlreadyDeduplicated=*/true, subTimingsPtr,
                            completionFenceOut, &readbackOrder.nativeExecuted, prologueCount,
                            [](const void* context, UINT64 fenceValue) noexcept {
                                (*static_cast<decltype(finishUmaHandoff)*>(context))(fenceValue);
                            }, &finishUmaHandoff, layouts, admission, decayAfter);
                        if (completionFence != 0ull && hasAsyncCompletionWork &&
                            (!hasAnyAfterSnapshot || SUCCEEDED(result))) {
                            const HRESULT completionResult = self->submission.AttachDeferredCompletion(
                                completionFence,
                                std::move(completionOpts),
                                subTimingsPtr, layouts);
                            completionAttached = SUCCEEDED(completionResult);
                            if (SUCCEEDED(result)) {
                                result = completionResult;
                            }
                        }
                    }
                    if (readbackOrder.nativeExecuted && completionFence != 0ull) {
                        ensureCurrentQueueFence();
                    }
                    if (readbackOrder.nativeExecuted) {
                        RecordA03SubmitBatchSizes(submittedLists.size(), prologueCount, native.size());
                        if (collectMappedTexWrites) {
                            pc_compat::MappedTextureReadbackHub::Instance().NoteSubmittedCopies(
                                queueDesktopDevice, mappedTexWrites, mappedTexAfterKeepAlive.Get());
                        }
                        const UINT64 reportedFence =
                            completionFence != 0ull ? completionFence : self->submission.LastSignaledValueSnapshot();
                        const UINT64 observedCompleted =
                            currentQueueFence ? currentQueueFence->GetCompletedValue() : 0ull;
                        ID3D12CommandList* const* titleNativePtrs =
                            (native.size() >= static_cast<size_t>(prologueCount) + submittedLists.size() &&
                             !submittedLists.empty())
                                ? (native.data() + prologueCount)
                                : nullptr;
                        RecordAlwaysOnQueueSubmit(
                            self,
                            self->desktop.Get(),
                            queueType,
                            reportedFence,
                            observedCompleted,
                            static_cast<UINT>(submittedLists.size()),
                            titleNativePtrs,
                            submittedRecGens.empty() ? nullptr : submittedRecGens.data(),
                            frameToken,
                            flags);
                    }
                    finishUmaHandoff(completionFence);
                    soloFastPathGuard.Release();
                    if (readbackOrder.nativeExecuted) {
                        HeldQueueHub::Instance().NoteProgress();
                        NotifyGpuKeepAwakeSubmit(queueDesktopDevice);
                    }
                    const HRESULT orderHr = crossQueueGuard.Finish(
                        readbackOrder.nativeExecuted, currentQueueFence, completionFence);
                    if (FAILED(orderHr)) {
                        if (SUCCEEDED(result)) result = orderHr;
                    }
                    // Only poison submissionSyncFailed if upload state was already
                    // consumed (Phase 3), native GPU execution ran, or cross-queue
                    // ordering failed. Pre-execution failures leave directory state intact.
                    if (FAILED(result) && slotMemory &&
                        (upload.list || (hasRawArenaReadbacks && readbackOrder.nativeExecuted) || FAILED(orderHr))) {
                        slotMemory->InvalidateSubmissionSync();
                    }
                }
                const bool submitted = readbackOrder.nativeExecuted;
                if (submitted && importedCopies) {
                    cmdlist_telemetry::NoteSubmittedImportedCopies(importedCopies, importedCopyBytes);
                }
                if (writebackReserved) {
                    if (submitted && completionAttached) {
                        for (size_t r = 0u; r < rawArenaReadbackCount; ++r) {
                            pc_compat::NotePlacedBufferReadbackQueued();
                        }
                        writebackTimeline.Commit(self, writebackPoint, S_OK,
                            currentQueueFence, completionFence);
                        if (sync_diag::ActiveRing()) {
                            // guardedLists is sorted for locking, not execution.
                            // Join the diagnostic GPU marker to the actual native
                            // recording identity, never to the sorted index.
                            for (UINT i = 0; i < count; ++i) {
                                const auto* list = static_cast<const ScarlettCommandList*>(lists[i]);
                                sync_diag::Note(sync_diag::NativeListIdentity,
                                    sync_diag::Ptr(currentQueueFence), completionFence,
                                    sync_diag::Ptr(list->desktop.Get()), sync_diag::Ptr(list),
                                    list->recordingGeneration, i, list->recentOpTotal);
                                const UINT32 retained = (std::min)(list->recentOpTotal,
                                    static_cast<UINT32>(ScarlettCommandList::kRecentOpTraceCapacity));
                                for (UINT32 n = 0; n < retained; ++n) {
                                    const UINT32 seq = list->recentOpTotal - retained + n;
                                    const auto& op = list->recentOps[seq %
                                        ScarlettCommandList::kRecentOpTraceCapacity];
                                    UINT64 sha = 0;
                                    std::memcpy(&sha, op.shaPrefix.data(), sizeof(sha));
                                    sync_diag::Note(sync_diag::NativeListRecentOp,
                                        sync_diag::Ptr(list->desktop.Get()), list->recordingGeneration,
                                        seq, sha, UINT64(op.x) | (UINT64(op.y) << 32),
                                        UINT64(op.z) | (UINT64(op.kind) << 32) |
                                            (UINT64(op.flags) << 40), op.detail);
                                }
                                UINT64 sha = 0, dimensions = 0, tail = 0;
                                if (list->recentOpTotal) {
                                    const auto& op = list->recentOps[(list->recentOpTotal - 1) %
                                        ScarlettCommandList::kRecentOpTraceCapacity];
                                    std::memcpy(&sha, op.shaPrefix.data(), sizeof(sha));
                                    dimensions = UINT64(op.x) | (UINT64(op.y) << 32);
                                    tail = UINT64(op.z) | (UINT64(op.kind) << 32) |
                                        (UINT64(op.flags) << 40);
                                }
                                sync_diag::Note(sync_diag::NativePublicationList,
                                    sync_diag::Ptr(currentQueueFence), completionFence,
                                    sync_diag::Ptr(list), list->recordingGeneration,
                                    sha, dimensions, tail);
                            }
                        }
                        if (hasPlacedReadbacks || predicatedCopies) {
                            // NEW-Q-10: per-list readback marks were saved during
                            // prep parallel to submittedLists; do not re-evaluate
                            // RecordedPlacedBufferReadbacks here. Provably-empty
                            // lists are absent from submittedLists and could never
                            // set this fence (empty readbacks and ownership).
                            for (size_t submittedIndex = 0u;
                                 submittedIndex < submittedLists.size() &&
                                 submittedIndex < listPlacedReadbackMarks.size();
                                 ++submittedIndex) {
                                auto* list = submittedLists[submittedIndex];
                                const auto& ownership = list->writableBufferOwnership;
                                if (listPlacedReadbackMarks[submittedIndex] != 0u ||
                                    (predicatedCopies && std::any_of(ownership.begin(), ownership.end(),
                                        [](const auto& change) { return static_cast<bool>(change.predicate); }))) {
                                    list->translatedReadbackFence = writebackPoint.fence;
                                    list->translatedReadbackValue = writebackPoint.value;
                                }
                            }
                        }
                    } else if (readbackOrder.nativeExecuted) {
                        // ExecuteCommandLists may have run even if Signal or
                        // completion attachment failed. Do not advertise a
                        // successful title fence for unpublished results.
                        writebackTimeline.Commit(self, writebackPoint, FAILED(result) ? result : E_FAIL);
                    }
                    writebackReserved = false;
                }
                readbackOrder.Finish(
                    (!hasAsyncCompletionWork || completionAttached) && submitted && completionFence != 0ull,
                    result, currentQueueFence, completionFence);
                if (writebackSubmitLock.owns_lock()) {
                    writebackSubmitLock.unlock();
                }
                const UINT64 submitEnd = phaseProfileEnabled ? queryNowTicks() : 0ull;

                ID3D12Fence* fallbackCbvFence = nullptr;
                UINT64 fallbackCbvValue = 0ull;
                if (submitted) {
                    ensureCurrentQueueFence();
                    for (auto* list : submittedLists) {
                        // Map only after the native retirement fence and leave title publication alone.
                        if (list->indirectClampScratch &&
                            list->submittedRecordingGeneration != list->recordingGeneration) {
                            const auto generation = list->recordingGeneration;
                            if (auto* probe = completionFence
                                    ? list->indirectClampScratch->BudgetProbe(generation) : nullptr) {
                                const auto nativeList = sync_diag::Ptr(list->desktop.Get());
                                const auto probeKind = list->indirectClampScratch->ProbeKind();
                                pc_compat::DeferredCompletionOptions diag{};
                                diag.onGpuComplete = pc_compat::CompletionCallback::Create(
                                    [probe = ComPtr<ID3D12Resource>(probe), nativeList, generation, frameToken,
                                     completionFence, probeKind]
                                    (HRESULT status) noexcept {
                                        if (SUCCEEDED(status)) {
                                            using Clamp = pc_compat::ScarlettIndirectClampPass;
                                            using ProbeKind = Clamp::ArgumentProbeKind;
                                            const bool hasStatistics = probeKind == ProbeKind::Mesh &&
                                                probe->GetDesc().Width == Clamp::kMeshStatisticsBytes;
                                            const SIZE_T argumentBytes = probeKind == ProbeKind::None
                                                ? Clamp::kBudgetBytes : Clamp::kArgumentProbeBytes;
                                            const D3D12_RANGE read{0u, hasStatistics ? Clamp::kMeshStatisticsBytes : argumentBytes};
                                            if (void* data = nullptr; SUCCEEDED(probe->Map(0u, &read, &data)) && data) {
                                                std::array<UINT32, Clamp::kArgumentProbeBytes / sizeof(UINT32)> words{};
                                                D3D12_QUERY_DATA_PIPELINE_STATISTICS1 statistics{};
                                                std::memcpy(words.data(), data, argumentBytes);
                                                if (hasStatistics) {
                                                    std::memcpy(&statistics,
                                                        static_cast<const std::byte*>(data) + Clamp::kMeshStatisticsOffset,
                                                        sizeof(statistics));
                                                }
                                                const D3D12_RANGE written{};
                                                probe->Unmap(0u, &written);
                                                sync_diag::Note(sync_diag::IndirectBudgetSample,
                                                    nativeList, generation, frameToken, words[0], words[1]);
                                                if (probeKind == ProbeKind::Mesh) {
                                                    sync_diag::Note(sync_diag::IndirectMeshSample,
                                                        nativeList, generation, frameToken, completionFence,
                                                        UINT64(words[2]) | (UINT64(words[5]) << 32), words[6], words[7]);
                                                } else if (probeKind == ProbeKind::Compute) {
                                                    sync_diag::Note(sync_diag::IndirectComputeSample,
                                                        nativeList, generation, frameToken, completionFence,
                                                        UINT64(words[2]) | (UINT64(words[5]) << 32),
                                                        UINT64(words[3]) | (UINT64(words[6]) << 32),
                                                        UINT64(words[4]) | (UINT64(words[7]) << 32));
                                                }
                                                if (hasStatistics) {
                                                    sync_diag::Note(sync_diag::IndirectMeshStatistics,
                                                        nativeList, generation, frameToken, completionFence,
                                                        statistics.MSInvocations, statistics.MSPrimitives,
                                                        statistics.ASInvocations);
                                                    sync_diag::Note(sync_diag::IndirectMeshRasterStatistics,
                                                        nativeList, generation, frameToken, completionFence,
                                                        statistics.CInvocations, statistics.CPrimitives,
                                                        statistics.PSInvocations);
                                                }
                                            }
                                        }
                                        return status;
                                    });
                                if (diag.onGpuComplete) {
                                    (void)self->submission.AttachDeferredCompletion(completionFence, std::move(diag));
                                }
                            }
                        }
                        UINT64 retirementValue = completionFence;
                        if (retirementValue) {
                            if (list->translatedSubmitFence.Get() != currentQueueFence) {
                                list->translatedSubmitFence = currentQueueFence;
                            }
                        } else {
                            // Signal can fail after native execution. The reserved
                            // marker still protects this list and its allocator.
                            list->translatedSubmitFence = self->submission.ReferencePendingListRetirement(
                                list->desktop.Get(), retirementValue);
                            if (list->translatedSubmitFence && retirementValue > fallbackCbvValue) {
                                fallbackCbvFence = list->translatedSubmitFence.Get();
                                fallbackCbvValue = retirementValue;
                            }
                        }
                        list->translatedSubmitValue = retirementValue;
                        list->submittedRecordingGeneration = list->recordingGeneration;
                        if (list->gpuPassProfileLease) {
                            pc_compat::gpu_pass_profiler::NoteQueueTimestampFrequency(
                                list->gpuPassProfileLease.Get(), self->desktop.Get());
                        }
                        TrackRecordedSideSubmission(list, list->translatedSubmitFence.Get(),
                                                    retirementValue, self->desktop.Get(), frameToken);
                        if (list->allocator && list->translatedSubmitFence && retirementValue > 0ull) {
                            pc_compat::ScarlettCommandAllocator::TrackSubmissionFence(
                                list->allocator.Get(), list->translatedSubmitFence.Get(), retirementValue);
                        }
                    }
                    if (pc_compat::ScarlettGbufferCapture::TraceRecordingFrame(self->activePassShared
                            ? self->activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed) + 1u : 0u)) {
                        // Keep the full original batch, including unrelated GBuffer
                        // lists that recorded compute producers or earlier passes.
                        for (UINT i = 0; i < count; ++i) {
                            const auto* list = static_cast<const ScarlettCommandList*>(lists[i]);
                            sync_diag::Note(sync_diag::CaptureListSubmit, sync_diag::Ptr(self->desktop.Get()),
                                frameToken, sync_diag::Ptr(list->desktop.Get()), list->recordingGeneration,
                                sync_diag::Ptr(list->translatedSubmitFence.Get()), list->translatedSubmitValue, i);
                        }
                    }
                }
                const UINT64 trackingEnd = phaseProfileEnabled ? queryNowTicks() : 0ull;
                if (submitted && !recordedValueWrites.empty()) {
                    ensureCurrentQueueFence();
                    GpuValueSyncHub::Instance().RecordBatchWrites(
                        self, currentQueueFence, completionFence,
                        completionAttached ? writebackPoint : pc_compat::DeferredPublicationPoint{},
                        recordedValueWrites);
                    if (HeldQueueHub::Instance().HasAnyHeld()) {
                        shouldReleaseHeldQueues = true;
                    }
                }
                const UINT64 valueEnd = phaseProfileEnabled ? queryNowTicks() : 0ull;
                if (submitted && execDescriptors) {
                    const UINT64 cbvFenceValue = completionFence > 0ull ? completionFence : fallbackCbvValue;
                    ID3D12Fence* const cbvFence =
                        completionFence > 0ull ? ensureCurrentQueueFence() : fallbackCbvFence;
                    if (cbvFence && cbvFenceValue > 0ull) {
                        if (completionFence == 0ull) {
                            GetSubmissionSoundnessCounters().directCbvFallbackFenceTracked.fetch_add(
                                1ull, std::memory_order_relaxed);
                        }
                        execDescriptors->TrackDirectCbvSubmittedFence(cbvFence, cbvFenceValue);
                        execDescriptors->RetireCompletedDirectCbvBounds(/*allowFlip=*/false);
                    }
                }
                const UINT64 descriptorEnd = phaseProfileEnabled ? queryNowTicks() : 0ull;
                static std::atomic<uint64_t> s_execRemovedCheckSeq{0ull};
                if (!g_firstExecDeviceRemovedTrapped.load(std::memory_order_relaxed)) {
                    const bool checkRemovedNow = FAILED(result) ||
                        ((s_execRemovedCheckSeq.fetch_add(1ull, std::memory_order_relaxed) & 31ull) == 0ull);
                    const HRESULT postSubmitRemoved = (checkRemovedNow && queueDesktopDevice)
                        ? queueDesktopDevice->GetDeviceRemovedReason()
                        : S_OK;
                    if (IsDeviceRemovedHResult(result) || FAILED(postSubmitRemoved)) {
                        if (FAILED(postSubmitRemoved)) {
                            MarkDeviceRemovedObserved(postSubmitRemoved);
                        } else if (IsDeviceRemovedHResult(result)) {
                            MarkDeviceRemovedObserved(result);
                        }
                        if (!g_firstExecDeviceRemovedTrapped.exchange(true, std::memory_order_acq_rel)) {
                            const UINT64 trapStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                            LogFirstExecuteDeviceRemovedTrap(
                                self, queueDesktopDevice, result, postSubmitRemoved, count, lists, frameToken);
                            if (phaseProfileEnabled) {
                                const UINT64 trapEnd = queryNowTicks();
                                if (trapEnd >= trapStart) {
                                    trapTicks += (trapEnd - trapStart);
                                }
                            }
                        }
                    }
                }
                phase.execKeepAliveObjectsTotal.fetch_add(
                    static_cast<UINT64>(keepAlive.size()), std::memory_order_relaxed);
                // A closed recording remains replayable after the GPU fence retires.
                // Keep its uploads and descriptor leases until Reset/Release; the
                // submission batch separately retains them for each in-flight execution.
                tlExecScratch.listLocks.clear();
                if (SUCCEEDED(result) && hasDeferredWrites) {
                    static std::atomic<uint64_t> s_deferredCompExecTrace{0};
                    if (pc_compat::ShouldSampleHotTrace(s_deferredCompExecTrace, false)) {
                        pc_compat::Trace("[pc_compat] Scarlett ExecuteCommandListsX deferred completions scheduled "
                                         "count=%u fence=%llu firstAddr=0x%llX firstVal=%llu",
                                         deferredWriteCount,
                                         static_cast<unsigned long long>(completionFence),
                                         static_cast<unsigned long long>(firstDeferredAddr),
                                         static_cast<unsigned long long>(firstDeferredVal));
                    }
                }
                scratchGuard.Finish();
                if (phaseProfileEnabled) {
                    const UINT64 postEnd = queryNowTicks();
                    const UINT64 submitWallTicks = (submitEnd >= submitStart) ? (submitEnd - submitStart) : 0ull;
                    const UINT64 recordedSubTicks =
                        subTimings.prepTicks +
                        subTimings.lockWaitTicks +
                        subTimings.activeStatusTicks +
                        subTimings.collectTicks +
                        subTimings.nativeExecTicks +
                        subTimings.retireHandoffTicks +
                        subTimings.inlineRetireTicks +
                        subTimings.reuseFenceWaitTicks +
                        subTimings.signalTicks +
                        subTimings.timestampPublishTicks +
                        subTimings.deferredCompletionTicks +
                        crossQueueWaitTicks +
                        slotUploadTicks +
                        umaRecordTicks;
                    const UINT64 submitResidualTicks =
                        (submitWallTicks > recordedSubTicks) ? (submitWallTicks - recordedSubTicks) : 0ull;
                    // Unknown submission costs (including cross-queue coordination)
                    // remain residual; never infer per-call waits from process-wide counters.
                    const UINT64 rawPostTicks = (postEnd >= descriptorEnd) ? (postEnd - descriptorEnd) : 0ull;
                    const UINT64 postCleanupTicks =
                        (rawPostTicks >= trapTicks) ? (rawPostTicks - trapTicks) : 0ull;
                    phase.execUmaPrologueTicks.fetch_add(
                        umaSyncTicks + umaRecordTicks, std::memory_order_relaxed);
                    phase.execPrepTicks.fetch_add(
                        preSubmitTicks + subTimings.prepTicks, std::memory_order_relaxed);
                    if (subTimings.prepTicks != 0ull) {
                        g_execSubPrepTicks.fetch_add(subTimings.prepTicks, std::memory_order_relaxed);
                    }
                    phase.execLockWaitTicks.fetch_add(
                        subTimings.lockWaitTicks, std::memory_order_relaxed);
                    phase.execActiveStatusTicks.fetch_add(
                        subTimings.activeStatusTicks, std::memory_order_relaxed);
                    phase.execCollectTicks.fetch_add(
                        subTimings.collectTicks, std::memory_order_relaxed);
                    phase.execNativeDriverTicks.fetch_add(subTimings.nativeExecTicks, std::memory_order_relaxed);
                    phase.execRetireDestroyTicks.fetch_add(subTimings.inlineRetireTicks, std::memory_order_relaxed);
                    phase.execRetireHandoffTicks.fetch_add(subTimings.retireHandoffTicks, std::memory_order_relaxed);
                    phase.execSubmitResidualTicks.fetch_add(submitResidualTicks, std::memory_order_relaxed);
                    phase.execSubmitFenceWaitTicks.fetch_add(subTimings.reuseFenceWaitTicks, std::memory_order_relaxed);
                    phase.execNativeCalls.fetch_add(subTimings.nativeCalls, std::memory_order_relaxed);
                    queue_state_detail::RecordQueueExecution(queueType, subTimings);
                    phase.execPostTrackingTicks.fetch_add(trackingEnd - submitEnd, std::memory_order_relaxed);
                    phase.execPostValueTicks.fetch_add(valueEnd - trackingEnd, std::memory_order_relaxed);
                    phase.execPostDescriptorTicks.fetch_add(descriptorEnd - valueEnd, std::memory_order_relaxed);
                    phase.execPostCleanupTicks.fetch_add(postCleanupTicks, std::memory_order_relaxed);
                    phase.execSignalTicks.fetch_add(
                        subTimings.signalTicks, std::memory_order_relaxed);
                    phase.execTimestampPublishTicks.fetch_add(
                        subTimings.timestampPublishTicks, std::memory_order_relaxed);
                    phase.execDeferredCompletionTicks.fetch_add(
                        subTimings.deferredCompletionTicks, std::memory_order_relaxed);
                    subphasesAccounted = true;
                }
                if (SUCCEEDED(result) && submitted && completionAttached && hasUrgentSyncReadback) {
                    // The submission owns its resources and all retirement markers are
                    // recorded. Do not hold title recording locks during the CPU wait.
                    // A timeout leaves publication pending; never signal past it.
                    const UINT64 urgentWaitStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                    const HRESULT waitHr = WaitFenceBoundedOrDeviceRemoved(
                        writebackPoint.fence.Get(), writebackPoint.value,
                        queueDesktopDevice, 250u, writebackPoint.status.get());
                    if (phaseProfileEnabled) {
                        const UINT64 urgentWaitEnd = queryNowTicks();
                        if (urgentWaitEnd >= urgentWaitStart) {
                            phase.execDeferredCompletionTicks.fetch_add(
                                urgentWaitEnd - urgentWaitStart, std::memory_order_relaxed);
                        }
                    }
                    if (FAILED(waitHr)) {
                        const HRESULT publicationHr = writebackPoint.status->load(std::memory_order_acquire);
                        if (FAILED(publicationHr)) {
                            result = publicationHr;
                        } else if (IsDeviceRemovedHResult(waitHr)) {
                            result = waitHr;
                            MarkDeviceRemovedObserved(waitHr);
                        } else {
                            // A waiter error does not establish a failed publication.
                            static std::atomic<uint64_t> s_urgentReadbackWaitTrace{0u};
                            if (pc_compat::ShouldSampleHotTrace(s_urgentReadbackWaitTrace)) {
                                pc_compat::Trace("[pc_compat] Scarlett urgent readback wait incomplete "
                                    "queue=%p publication=%llu hr=0x%08lX", static_cast<void*>(self),
                                    static_cast<unsigned long long>(writebackPoint.value), static_cast<DWORD>(waitHr));
                            }
                        }
                    }
                }
            }
            }
        } catch (const std::bad_alloc&) {
            result = E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            result = E_OUTOFMEMORY;
        }
    }
    if (FAILED(result)) {
        phase.execListsFailedCount.fetch_add(1ull, std::memory_order_relaxed);
        phase.execListsLastFailedHr.value.store(static_cast<UINT32>(result), std::memory_order_relaxed);
        RecordQueueDependencyFailure(self, result);
        const UINT64 trapStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
        LogDeviceRemovedOnce(self, "ExecuteCommandListsX", result, count, "frameToken", frameToken);
        if (phaseProfileEnabled) {
            const UINT64 trapEnd = queryNowTicks();
            if (trapEnd >= trapStart) {
                trapTicks += (trapEnd - trapStart);
            }
        }
    }
    if (FAILED(result)) sync_diag::Note(sync_diag::SubmitEnd, sync_diag::Ptr(self), count, frameToken, static_cast<UINT32>(result));
    static std::atomic<uint64_t> s_execTotal{0};
    static std::atomic<uint64_t> s_execTrace{0};
    const uint64_t execTotal = s_execTotal.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (pc_compat::ShouldSampleHotTrace(s_execTrace, FAILED(result))) {
        pc_compat::Trace("[pc_compat] Scarlett ExecuteCommandListsX count=%u token=%llu flags=%u total=%llu -> 0x%08lX",
                         count, frameToken, flags, static_cast<unsigned long long>(execTotal),
                         static_cast<DWORD>(result));
    }
    }
    if (shouldReleaseHeldQueues) {
        HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/false);
    }
}

void ExecuteCommandListsImmediate(ScarlettCommandQueue* self, UINT count,
                                  void* const* lists, UINT64 frameToken, UINT flags)
{
    ExecuteCommandListsImmediateImpl(self, count, lists, frameToken, flags, nullptr);
}

} // namespace queue_sync_detail

namespace {

enum class LocalWaitResolution { NoProducer, Ready, SubmitPrefix };

LocalWaitResolution ResolveLocalWait(
    const ScarlettRecordedValueWait& wait,
    const std::vector<ScarlettRecordedValueWrite>& localWrites) noexcept
{
    UINT64 value = 0;
    size_t found = 0;
    const size_t count = wait.is64Bit ? 2u : 1u;
    for (size_t i = 0; i < count; ++i) {
        const UINT64 address = wait.resolvedAddress + i * 4u;
        for (auto it = localWrites.rbegin(); it != localWrites.rend(); ++it) {
            if (it->resolvedAddress != address &&
                !(it->is64Bit && it->resolvedAddress + 4u == address)) continue;
            if (it->needsDeferredPublish) return LocalWaitResolution::SubmitPrefix;
            const UINT32 word = static_cast<UINT32>(it->value >>
                (it->resolvedAddress == address ? 0u : 32u));
            value |= static_cast<UINT64>(word) << (i * 32u);
            ++found;
            break;
        }
    }
    if (!found) return LocalWaitResolution::NoProducer;
    if (found != count || !ValueWaitSatisfiedByValue(wait, value))
        return LocalWaitResolution::SubmitPrefix;
    return LocalWaitResolution::Ready;
}

} // namespace

namespace queue_sync_detail {

static void ExecuteCommandListsSynchronousDispatchImpl(ScarlettCommandQueue* self, UINT count,
                                            void* const* lists, UINT64 frameToken, UINT flags,
                                            const QueueSubmissionPacket* capturedPacket)
{
    if (!self || !lists || count == 0u || (flags & ~3u) != 0u) {
        ExecuteCommandListsImmediate(self, count, lists, frameToken, flags);
        return;
    }
    if (FAILED(self->dependencyFailure.load(std::memory_order_acquire)) || IsDeviceRemovedObserved()) return;
    bool anyWaits = false;
    bool hasScalarPublicationCut = false;
    if (capturedPacket) {
        anyWaits = capturedPacket->hasValueWaits;
        hasScalarPublicationCut = capturedPacket->hasScalarPublicationCut;
    } else {
        bool hasDeferredScalarWrites = false;
        for (UINT i = 0u; i < count; ++i) {
            const void* vtable = lists[i] ? *static_cast<const void* const*>(lists[i]) : nullptr;
            if (IsScarlettCommandListVTable(vtable)) {
                const auto* const list = static_cast<const ScarlettCommandList*>(lists[i]);
                // Check the entire batch before splitting off a runnable prefix.
                // A bundle belongs to a direct list's ExecuteBundle, not a queue.
                if (list->titleListType == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
                    RecordQueueDependencyFailure(self, DXGI_ERROR_INVALID_CALL);
                    return;
                }
                anyWaits = anyWaits || !RecordedCmdListValueWaits(list).empty();
                if (hasDeferredScalarWrites && !hasScalarPublicationCut) {
                    hasScalarPublicationCut = queue_state_detail::NeedsScalarPublicationCut({lists, i}, *list);
                }
                hasDeferredScalarWrites |= !list->deferredCompletionWrites.empty();
            }
        }
    }
    auto& hub = HeldQueueHub::Instance();
    if (!anyWaits && !hasScalarPublicationCut && !hub.HasAnyHeld()) {
        if (capturedPacket) {
            queue_state_detail::ExecuteCommandListsImmediateFromPacket(self, *capturedPacket);
        } else {
            ExecuteCommandListsImmediate(self, count, lists, frameToken, flags);
        }
        return;
    }
    if (hub.HasAnyHeld() && hub.TryEnqueueExecBatch(self, count, lists, frameToken, flags,
        /*requireHeld=*/true)) return;
    if (!anyWaits && !hasScalarPublicationCut) {
        if (capturedPacket) {
            queue_state_detail::ExecuteCommandListsImmediateFromPacket(self, *capturedPacket);
        } else {
            ExecuteCommandListsImmediate(self, count, lists, frameToken, flags);
        }
        return;
    }
    std::vector<ScarlettRecordedValueWrite> prefixWrites;
    std::vector<RequiredCrossQueueFenceWait> fenceWaits;
    std::vector<RequiredCrossQueueFenceWait> listFenceWaits;
    UINT runStart = 0u;
    while (runStart < count) {
        prefixWrites.clear();
        fenceWaits.clear();
        UINT splitIdx = count;
        bool hasDeferredScalarWrites = false;
        for (UINT i = runStart; i < count; ++i) {
            const void* vtable = lists[i] ? *static_cast<const void* const*>(lists[i]) : nullptr;
            if (!IsScarlettCommandListVTable(vtable)) {
                continue;
            }
            const auto* list = static_cast<const ScarlettCommandList*>(lists[i]);
            const auto listWaits = RecordedCmdListValueWaits(list);
            // Native segments have independent submission/publication boundaries.
            if (i > runStart && (list->recordingOwner || !list->recordingPrefixes.empty() ||
                (hasDeferredScalarWrites &&
                 queue_state_detail::NeedsScalarPublicationCut({lists + runStart, i - runStart}, *list)))) {
                splitIdx = i;
                break;
            }
            // A blocked suffix must not add dependencies to the runnable prefix.
            listFenceWaits.clear();
            bool listUnmet = false;
            for (const auto& w : listWaits) {
                const auto local = ResolveLocalWait(w, prefixWrites);
                if (local == LocalWaitResolution::Ready) continue;
                const HRESULT status = local == LocalWaitResolution::SubmitPrefix ? S_FALSE :
                    GpuValueSyncHub::Instance().CheckValueWait(self, w, listFenceWaits);
                if (FAILED(status)) {
                    RecordQueueDependencyFailure(self, status);
                    return;
                }
                if (status == S_FALSE) {
                    listUnmet = true;
                    break;
                }
            }
            if (listUnmet) {
                splitIdx = i;
                break;
            }
            try {
                for (const auto& fw : listFenceWaits) {
                    AddRequiredFenceWait(fenceWaits, fw.fence.Get(), fw.value);
                }
                const auto writes = RecordedCmdListValueWrites(list);
                prefixWrites.insert(prefixWrites.end(), writes.begin(), writes.end());
                hasDeferredScalarWrites |= !list->deferredCompletionWrites.empty();
            } catch (...) {
                RecordQueueDependencyFailure(self, E_OUTOFMEMORY);
                return;
            }
        }
        if (FAILED(self->dependencyFailure.load(std::memory_order_acquire)) || IsDeviceRemovedObserved()) return;
        if (splitIdx > runStart) {
            if (FAILED(EnqueueRequiredFenceWaits(self, fenceWaits))) return;
            // The prefix must not re-capture into a packet: the loop above has
            // just resolved its waits against the current lists, and the
            // synchronous entry reads them directly under the list locks.
            ExecuteCommandListsImmediate(self, splitIdx - runStart, lists + runStart, frameToken, flags);
            runStart = splitIdx;
            if (runStart < count) {
                // Re-check after executing prefix (which may have published writes or woken other queues).
                continue;
            }
            break;
        }
        // Keep later waits separate so a producer in the suffix can run first.
        // This capture is required, not a re-capture to reuse: it creates the
        // new held packets, their wait-boundary partition and their lifetimes.
        // (When this entry arrived without a captured packet it is also the
        // first capture of the suffix.)
        hub.TryEnqueueExecBatch(self, count - runStart, lists + runStart,
            frameToken, flags, /*requireHeld=*/false);
        return;
    }
}

void ExecuteCommandListsSynchronousDispatch(ScarlettCommandQueue* self, UINT count,
                                            void* const* lists, UINT64 frameToken, UINT flags)
{
    ExecuteCommandListsSynchronousDispatchImpl(self, count, lists, frameToken, flags, nullptr);
}

} // namespace queue_sync_detail

namespace queue_state_detail {

OrderedAsyncSubmitTelemetry SnapshotOrderedAsyncSubmitTelemetry() noexcept
{
    if (const auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
        return asyncLane->SnapshotTelemetry();
    }
    return OrderedAsyncSubmitTelemetry{};
}

void ExecuteCommandListsImmediateFromPacket(ScarlettCommandQueue* self, const QueueSubmissionPacket& packet)
{
    queue_sync_detail::ExecuteCommandListsImmediateImpl(
        self, static_cast<UINT>(packet.lists.size()), packet.lists.data(),
        packet.frameToken, packet.flags, &packet);
}

void ExecuteCommandListsSynchronousDispatchFromPacket(ScarlettCommandQueue* self, const QueueSubmissionPacket& packet)
{
    queue_sync_detail::ExecuteCommandListsSynchronousDispatchImpl(
        self, static_cast<UINT>(packet.lists.size()), packet.lists.data(),
        packet.frameToken, packet.flags, &packet);
}

} // namespace queue_state_detail

void STDMETHODCALLTYPE ScarlettCommandQueue::ExecuteCommandListsX(ScarlettCommandQueue* self, UINT count,
                                                                  void* const* lists, UINT64 frameToken, UINT flags)
{
    // Empty batches have no queue dependency and must not flush the async lane.
    if (count == 0u) return;
    RegisterDescriptorPoolPressureDrainOnce();
    // Flatten only at the title boundary, before any asynchronous capture.
    // Every prefix remains owned by its logical recording.
    std::vector<void*> expanded;
    if (lists) {
        bool segmented = false;
        for (UINT i = 0; i < count; ++i) {
            if (lists[i] && IsScarlettCommandListVTable(*static_cast<const void* const*>(lists[i])) &&
                !static_cast<ScarlettCommandList*>(lists[i])->recordingPrefixes.empty()) {
                segmented = true;
                break;
            }
        }
        if (segmented) {
            try {
                for (UINT i = 0; i < count; ++i) {
                    if (lists[i] && IsScarlettCommandListVTable(*static_cast<const void* const*>(lists[i]))) {
                        const auto* list = static_cast<const ScarlettCommandList*>(lists[i]);
                        if (!list->closed || FAILED(list->recordingStatus)) {
                            RecordQueueDependencyFailure(self, DXGI_ERROR_INVALID_CALL);
                            return;
                        }
                        for (const auto& prefix : list->recordingPrefixes)
                            expanded.push_back(prefix.Get());
                    }
                    expanded.push_back(lists[i]);
                }
                if (expanded.size() > UINT_MAX) {
                    RecordQueueDependencyFailure(self, E_OUTOFMEMORY);
                    return;
                }
                lists = expanded.data();
                count = static_cast<UINT>(expanded.size());
            } catch (...) {
                RecordQueueDependencyFailure(self, E_OUTOFMEMORY);
                return;
            }
        }
    }
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
            const bool enabled = OrderedAsyncSubmitEnabled();
            if (enabled && asyncLane->TryEnqueueExec(self, count, lists, frameToken, flags)) {
                return;
            }
            // Inline fallback must preserve global order, including pending work
            // left behind if asynchronous submission was disabled.
            if (enabled || asyncLane->HasPendingOrInFlight()) {
                asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::Fallback);
            }
        }
    }
    ExecuteCommandListsSynchronousDispatch(self, count, lists, frameToken, flags);
}

namespace {

HRESULT STDMETHODCALLTYPE ScarlettCommandQueueGetDevice(
    ScarlettCommandQueue* self, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    if (self->guestDevice) {
        return self->guestDevice->QueryInterface(iid, out);
    }
    return self->desktop->GetDevice(iid, out);
}

void STDMETHODCALLTYPE ScarlettCommandQueueExecuteCommandLists(
    ScarlettCommandQueue* self, UINT count, void* const* lists)
{
    ScarlettCommandQueue::ExecuteCommandListsX(self, count, lists, 0ull, 0u);
}

void STDMETHODCALLTYPE ScarlettCommandQueueSetMarker(
    ScarlettCommandQueue*, UINT, const void*, UINT)
{
}

void STDMETHODCALLTYPE ScarlettCommandQueueBeginEvent(
    ScarlettCommandQueue*, UINT, const void*, UINT)
{
}

void STDMETHODCALLTYPE ScarlettCommandQueueEndEvent(ScarlettCommandQueue*)
{
}

void TraceQueueSyncParams(const char* site, ScarlettCommandQueue* queue, ID3D12Fence* fence,
                          UINT64 value, const ScarlettResourceBarrierSyncParams* params,
                          HRESULT hr)
{
    if (!params || (!params->syncFlags && !params->controlFlags)) return;
    static std::atomic<UINT64> traces{0};
    if (pc_compat::ShouldSampleHotTrace(traces, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] %s queue=%p fence=%p value=%llu flags=0x%X control=0x%X base=0x%llX size=%llu hr=0x%08lX",
                         site, queue, fence, value, params->syncFlags, params->controlFlags,
                         params->baseAddress, static_cast<UINT64>(params->sizeBytes), static_cast<DWORD>(hr));
    }
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueueSignal2X(
    ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value,
    ScarlettResourceBarrierSyncParams* bottom, ScarlettResourceBarrierSyncParams* top)
{
    if (!self || !fence) return E_POINTER;
    const HRESULT bottomHr = ValidateScarlettSyncParams(bottom, false);
    const HRESULT topHr = ValidateScarlettSyncParams(top, true);
    TraceQueueSyncParams("Signal2X.bottom", self, fence, value, bottom, bottomHr);
    TraceQueueSyncParams("Signal2X.top", self, fence, value, top, topHr);
    if (FAILED(bottomHr)) return bottomHr;
    if (FAILED(topHr)) return topHr;
    // The PC signal is a full native queue retirement point, not an Xbox
    // partial-pipeline signal. DispatchTitleFenceOp also gates it on CPU
    // writeback publication. Native resource state transitions still belong
    // to the command lists; a fence does not repair an invalid resource state.
    return ScarlettCommandQueue::Signal(self, fence, value);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueueSignalX(
    ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value, UINT flushFlags)
{
    if (!self || !fence) return E_POINTER;
    const HRESULT hr = (flushFlags & ~kScarlettFlushMask) ? E_INVALIDARG : S_OK;
    static std::atomic<UINT64> traces{0};
    if (flushFlags && pc_compat::ShouldSampleHotTrace(traces, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] SignalX queue=%p fence=%p value=%llu flush=0x%X hr=0x%08lX",
                         self, fence, value, flushFlags, static_cast<DWORD>(hr));
    }
    if (FAILED(hr)) return hr;
    return ScarlettCommandQueue::Signal(self, fence, value);
}

void STDMETHODCALLTYPE ScarlettCommandQueueGetDesc(
    ScarlettCommandQueue* self, D3D12_COMMAND_QUEUE_DESC* outDesc)
{
    if (!outDesc) {
        return;
    }
    *outDesc = {};
    if (self && self->desktop) {
        *outDesc = self->desktop->GetDesc();
        outDesc->Type = self->gdkxQueueType;
        outDesc->Flags = self->gdkxQueueFlags;
    }
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueueGetClockCalibration(
    ScarlettCommandQueue* self, UINT64* gpuTimestamp, UINT64* cpuTimestamp)
{
    if (gpuTimestamp) *gpuTimestamp = 0;
    if (cpuTimestamp) *cpuTimestamp = 0;
    if (!self || !self->desktop || !gpuTimestamp || !cpuTimestamp) {
        return E_POINTER;
    }
    return self->desktop->GetClockCalibration(gpuTimestamp, cpuTimestamp);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueueWaitX(
    ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value,
    ScarlettResourceBarrierSyncParams* top)
{
    if (!self || !fence) return E_POINTER;
    const HRESULT hr = ValidateScarlettSyncParams(top, true);
    TraceQueueSyncParams("WaitX.top", self, fence, value, top, hr);
    if (FAILED(hr)) return hr;
    // The held-queue path gates all subsequent submissions on completion of
    // the producer fence. This is stronger than a top-of-pipe partial wait.
    return ScarlettCommandQueue::Wait(self, fence, value);
}

// These console-only HRESULT slots have no native equivalent. The typed
// thunk preserves the SDK argument count and widths without claiming success.
struct ScarlettLiveDebuggingParameters;

template<UINT Slot, class Result, class... Args>
Result STDMETHODCALLTYPE RejectScarlettQueueSlot(ScarlettCommandQueue* self, Args...)
{
    pc_compat::Trace("[pc_compat] Unsupported GDKX queue slot=0x%X queue=%p", Slot, self);
    if constexpr (std::is_same_v<Result, HRESULT>) {
        return self ? E_NOTIMPL : E_POINTER;
    } else if constexpr (Slot == 0x40 || Slot == 0x48 || Slot == 0xD0) {
        // These void calls change memory mappings/coherency. Do not let
        // later Execute/Signal report successful completion of skipped work.
        queue_sync_detail::RecordQueueDependencyFailure(self, E_NOTIMPL);
    }
    // Xbox profiling markers have no native opcode equivalent and do not
    // affect GPU execution; only report their unsupported instrumentation.
}

void STDMETHODCALLTYPE ScarlettCommandQueueKickoffX(ScarlettCommandQueue* self)
{
    if (!self) return;
    const HRESULT hr = FlushTitleQueueAsyncLane(self);
    if (FAILED(hr)) {
        queue_sync_detail::RecordQueueDependencyFailure(self, hr);
        return;
    }
    // Release work that is already runnable, never force a future producer's wait.
    HeldQueueHub::Instance().ReleaseReadyQueues(false);
}

const auto kScarlettCommandQueueVTable = [] {
    std::array<FARPROC, 38> table{};
    table[0] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::QueryInterface);
    table[1] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::AddRef);
    table[2] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::Release);
    table[0x18 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::GetPrivateData);
    table[0x20 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::SetPrivateData);
    table[0x28 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::SetPrivateDataInterface);
    table[0x30 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::SetName);
    table[0x38 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueGetDevice);
    table[0x50 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueExecuteCommandLists);
    table[0x58 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueSetMarker);
    table[0x60 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueBeginEvent);
    table[0x68 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueEndEvent);
    table[0x80 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::Signal);
    table[0x88 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::Wait);
    // The same slot is GetDesc on desktop and writes a 16-byte structure.
    table[0x90 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::GetTimestampFrequency);
    table[0x98 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueGetClockCalibration);
    table[0xA0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectScarlettQueueSlot<0xA0, HRESULT, UINT, LPCWSTR>);
    table[0xA8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectScarlettQueueSlot<0xA8, HRESULT, UINT, LPCWSTR>);
    table[0xB0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectScarlettQueueSlot<0xB0, HRESULT>);
    table[0xB8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::SuspendX);
    table[0xC0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::ResumeX);
    table[0xC8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueSignalX);
    table[0xE0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueGetDesc);
    table[0xE8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::CopyPageMappingsX);
    table[0xF0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::ClearPageMappingsX);
    table[0xF8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::CopyPageMappingsBatchX);
    table[0x100 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::PresentX);
    table[0x108 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectScarlettQueueSlot<0x108, HRESULT, ID3D12Resource*>);
    table[0x110 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueSignal2X);
    table[0x118 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::ExecuteCommandListsX);
    table[0x120 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(
        &RejectScarlettQueueSlot<0x120, HRESULT, ScarlettLiveDebuggingParameters*>);
    table[0x128 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueWaitX);
    table[0xD8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueKickoffX);
#define SCARLETT_QUEUE_FALLBACK(Slot, SdkTable, Name, ...) \
    if (!table[Slot / sizeof(FARPROC)]) table[Slot / sizeof(FARPROC)] = \
        std::bit_cast<FARPROC>(&RejectScarlettQueueSlot<Slot, __VA_ARGS__>);
#include "../../scarlett_queue_fallback_slots.inl"
#undef SCARLETT_QUEUE_FALLBACK
    for (const auto entry : table) {
        if (!entry) std::terminate();
    }
    return table;
}();

} // namespace

const FARPROC* GetScarlettCommandQueueVTable() noexcept
{
    return kScarlettCommandQueueVTable.data();
}

void AppendExecSubphaseAndVramTelemetryLines(std::string& out, double msPerTick) noexcept
{
    try {
        const auto& phase = GetPhaseProfileCounters();
        const UINT64 execCount = phase.execListsCount.load(std::memory_order_relaxed);
        const UINT64 execFailedCount = phase.execListsFailedCount.load(std::memory_order_relaxed);
        const UINT32 execLastFailedHr = static_cast<UINT32>(
            phase.execListsLastFailedHr.load(std::memory_order_relaxed));
        const double prepMs = static_cast<double>(phase.execPrepTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double lockWaitMs = static_cast<double>(phase.execLockWaitTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double activeStatusMs = static_cast<double>(phase.execActiveStatusTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double collectMs = static_cast<double>(phase.execCollectTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double nativeDriverMs = static_cast<double>(phase.execNativeDriverTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double retireDestroyMs = static_cast<double>(phase.execRetireDestroyTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double signalMs = static_cast<double>(phase.execSignalTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double timestampPublishMs = static_cast<double>(phase.execTimestampPublishTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double deferredCompletionMs = static_cast<double>(phase.execDeferredCompletionTicks.load(std::memory_order_relaxed)) * msPerTick;
        const UINT64 keepAliveTotal = phase.execKeepAliveObjectsTotal.load(std::memory_order_relaxed);
        const double avgKeepAlive = (execCount > 0ull)
            ? static_cast<double>(keepAliveTotal) / static_cast<double>(execCount)
            : 0.0;

        char line[768]{};
        auto appendFmt = [&](int n) {
            if (n > 0) {
                const size_t clamped = (std::min<size_t>)(static_cast<size_t>(n), sizeof(line) - 1u);
                out.append(line, clamped);
            }
        };

        appendFmt(std::snprintf(
            line, sizeof(line),
            "[pc_compat][phase_profile_exec] execLists=%llu failed=%llu lastFailHr=0x%08lX prep=%.2fms lockWait=%.2fms "
            "reuseWait=%.2fms mirrorSync=%.2fms uploadSync=%.2fms rbOrd=%.2fms selUav=%.2fms retain=%.2fms subPrep=%.2fms "
            "activeStatus=%.2fms collect=%.2fms nativeDriver=%.2fms retireDestroy=%.2fms signal=%.2fms "
            "timestampPublish=%.2fms deferredCompletion=%.2fms keepAliveTotal=%llu avgKeepAlive=%.1f "
            "pendingUploadCalls=%llu crossUploadWait=%.2fms crossUploadCalls=%llu\n",
            static_cast<unsigned long long>(execCount),
            static_cast<unsigned long long>(execFailedCount),
            static_cast<unsigned long>(execLastFailedHr),
            prepMs, lockWaitMs,
            static_cast<double>(g_execReuseWaitTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(g_execMirrorSyncTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(g_execUploadSyncTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(g_execRbOrderWaitTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(g_execSelUavRecTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(g_execRetainTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(g_execSubPrepTicks.load(std::memory_order_relaxed)) * msPerTick,
            activeStatusMs, collectMs, nativeDriverMs, retireDestroyMs, signalMs,
            timestampPublishMs, deferredCompletionMs,
            static_cast<unsigned long long>(keepAliveTotal),
            avgKeepAlive,
            static_cast<unsigned long long>(g_execPendingUploadWaitCalls.load(std::memory_order_relaxed)),
            static_cast<double>(g_execCrossUploadWaitTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<unsigned long long>(g_execCrossUploadWaitCalls.load(std::memory_order_relaxed))));

        appendFmt(std::snprintf(line, sizeof(line),
            "[pc_compat][phase_profile_exec_detail] nativeCalls=%llu handoff=%.2fms inlineRetire=%.2fms "
            "submitFenceWait=%.2fms submitResidual=%.2fms crossQueue=%.2fms slotUpload=%.2fms "
            "umaPrologue=%.2fms postTrack=%.2fms postValue=%.2fms "
            "postDescriptor=%.2fms postCleanup=%.2fms\n",
            static_cast<unsigned long long>(phase.execNativeCalls.load(std::memory_order_relaxed)),
            static_cast<double>(phase.execRetireHandoffTicks.load(std::memory_order_relaxed)) * msPerTick,
            retireDestroyMs,
            static_cast<double>(phase.execSubmitFenceWaitTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execSubmitResidualTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execCrossQueueWaitTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execSlotMemoryUploadTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execUmaPrologueTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execPostTrackingTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execPostValueTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execPostDescriptorTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execPostCleanupTicks.load(std::memory_order_relaxed)) * msPerTick));

        appendFmt(std::snprintf(line, sizeof(line),
            "[pc_compat][phase_profile_recording] nativeCreated=%llu nativeReused=%llu busyFallback=%llu\n",
            static_cast<unsigned long long>(phase.nativeRecordingCreated.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(phase.nativeRecordingReused.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(phase.nativeRecordingFallback.load(std::memory_order_relaxed))));

        {
            const auto auxStats = pc_compat::uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance().SnapshotStats();
            std::array<UINT64, kA03SubmitLatencyBucketCount> latSnap{};
            UINT64 latTotal = 0ull;
            for (size_t b = 0u; b < kA03SubmitLatencyBucketCount; ++b) {
                latSnap[b] = g_a03CpuSubmitLatencyBuckets[b].load(std::memory_order_relaxed);
                latTotal += latSnap[b];
            }
            const UINT64 qpcFreq = QueryPerfFreqCached();
            const UINT64 maxSubmitUs = (qpcFreq != 0ull)
                ? ((g_a03CpuSubmitMaxTicks.load(std::memory_order_relaxed) * 1000000ull) / qpcFreq)
                : 0ull;
            const UINT64 p50Us = ComputeA03CpuSubmitPercentileUs(latSnap, latTotal, maxSubmitUs, 500u);
            const UINT64 p95Us = ComputeA03CpuSubmitPercentileUs(latSnap, latTotal, maxSubmitUs, 950u);
            const UINT64 p99Us = ComputeA03CpuSubmitPercentileUs(latSnap, latTotal, maxSubmitUs, 990u);
            const UINT64 titleListsTot = g_a03SubmittedTitleListsTotal.load(std::memory_order_relaxed);
            const UINT64 prologuesTot = g_a03SubmittedProloguesTotal.load(std::memory_order_relaxed);
            const UINT64 nativeListsTot = g_a03SubmittedNativeListsTotal.load(std::memory_order_relaxed);
            const UINT64 b1 = g_a03BatchSizeBuckets[0].load(std::memory_order_relaxed);
            const UINT64 b4 = g_a03BatchSizeBuckets[1].load(std::memory_order_relaxed);
            const UINT64 b16 = g_a03BatchSizeBuckets[2].load(std::memory_order_relaxed);
            const UINT64 b17p = g_a03BatchSizeBuckets[3].load(std::memory_order_relaxed);
            const UINT64 submittedBatches = b1 + b4 + b16 + b17p;
            const double avgTitleBatch = submittedBatches > 0ull
                ? (static_cast<double>(titleListsTot) / static_cast<double>(submittedBatches))
                : 0.0;
            appendFmt(std::snprintf(line, sizeof(line),
                "[pc_compat][a03_submit_metrics] presentWaits(uploadCalls=%llu upload=%.2fms asyncDrain=%llu/%.2fms "
                "held=%llu/%.2fms writeback=%llu/%.2fms) auxWait(issued=%llu dedupSkip=%llu doneSkip=%llu "
                "domainSkip=%llu disjointSkip=%llu subTail=%llu tailFallback=%llu fenceGapSaved=%llu "
                "provenMarked=%llu prefixSplits=%llu) sites(execPend=%llu/%llu/%llu execCross=%llu/%llu/%llu "
                "presPend=%llu/%llu/%llu) batching(submits=%llu titleLists=%llu prologues=%llu nativeLists=%llu "
                "avgBatch=%.2f hist1_4_16_17p=%llu/%llu/%llu/%llu) cpuSubmitUs(samples=%llu p50=%llu p95=%llu "
                "p99=%llu max=%llu)\n",
                static_cast<unsigned long long>(g_presentPendingUploadWaitCalls.load(std::memory_order_relaxed)),
                static_cast<double>(g_presentUploadSyncTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(g_presentAsyncLaneDrainCalls.load(std::memory_order_relaxed)),
                static_cast<double>(g_presentAsyncLaneDrainTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(g_presentHeldQueueWaitCalls.load(std::memory_order_relaxed)),
                static_cast<double>(g_presentHeldQueueWaitTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(g_presentWritebackWaitCalls.load(std::memory_order_relaxed)),
                static_cast<double>(g_presentWritebackWaitTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(auxStats.gpuWaitsIssued),
                static_cast<unsigned long long>(auxStats.gpuWaitsDedupSkipped),
                static_cast<unsigned long long>(auxStats.gpuWaitsCompletedSkipped),
                static_cast<unsigned long long>(auxStats.domainFilteredSkips),
                static_cast<unsigned long long>(auxStats.narrowedDisjointSkips),
                static_cast<unsigned long long>(auxStats.narrowedSubTailWaits),
                static_cast<unsigned long long>(auxStats.tailFallbackWaits),
                static_cast<unsigned long long>(auxStats.narrowedFenceGapTotal),
                static_cast<unsigned long long>(auxStats.provenWaitedTargetsMarked),
                static_cast<unsigned long long>(auxStats.provenWaitedPrefixSplits),
                static_cast<unsigned long long>(auxStats.execPendingCalls),
                static_cast<unsigned long long>(auxStats.execPendingNarrowed),
                static_cast<unsigned long long>(auxStats.execPendingIssued),
                static_cast<unsigned long long>(auxStats.execCrossUmaCalls),
                static_cast<unsigned long long>(auxStats.execCrossUmaNarrowed),
                static_cast<unsigned long long>(auxStats.execCrossUmaIssued),
                static_cast<unsigned long long>(auxStats.presentPendingCalls),
                static_cast<unsigned long long>(auxStats.presentPendingNarrowed),
                static_cast<unsigned long long>(auxStats.presentPendingIssued),
                static_cast<unsigned long long>(submittedBatches),
                static_cast<unsigned long long>(titleListsTot),
                static_cast<unsigned long long>(prologuesTot),
                static_cast<unsigned long long>(nativeListsTot),
                avgTitleBatch,
                static_cast<unsigned long long>(b1),
                static_cast<unsigned long long>(b4),
                static_cast<unsigned long long>(b16),
                static_cast<unsigned long long>(b17p),
                static_cast<unsigned long long>(latTotal),
                static_cast<unsigned long long>(p50Us),
                static_cast<unsigned long long>(p95Us),
                static_cast<unsigned long long>(p99Us),
                static_cast<unsigned long long>(maxSubmitUs)));
        }

        const auto& retire = pc_compat::GetScarlettSubmissionWaitProfile();
        appendFmt(std::snprintf(line, sizeof(line),
            "[pc_compat][phase_profile_retire] workerBatches=%llu workerObjects=%llu peakChunks=%llu "
            "inlineBatches=%llu transientLeasesImmediate=%llu completion=%.2fms comRelease=%.2fms recycle=%.2fms\n",
            static_cast<unsigned long long>(retire.workerRetiredBatches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(retire.workerRetiredObjects.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(retire.workerRetirePeakChunks.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(retire.inlineRetiredBatches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(retire.transientLeasesRetiredImmediate.load(std::memory_order_relaxed)),
            static_cast<double>(retire.workerCompletionTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(retire.workerReleaseTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(retire.workerRecycleTicks.load(std::memory_order_relaxed)) * msPerTick));

        {
            const TdrRegistrySnapshot tdr = QueryTdrRegistrySettings();
            const AlwaysOnSubmitQueueTotals aoTotals = SnapshotAlwaysOnSubmitTotals();
            std::vector<pc_compat::ActiveQueueFenceSnapshot> qSnaps;
            pc_compat::ScarlettCommandSubmission::SnapshotActiveQueueFences(nullptr, qSnaps);
            UINT64 maxLag = 0ull;
            UINT64 directSubmitted = 0ull, directCompleted = 0ull;
            UINT64 computeSubmitted = 0ull, computeCompleted = 0ull;
            UINT64 copySubmitted = 0ull, copyCompleted = 0ull;
            for (const auto& qs : qSnaps) {
                if (!qs.isDeviceRemoved && qs.lastSubmittedFence > qs.completedFence) {
                    maxLag = (std::max)(maxLag, qs.lastSubmittedFence - qs.completedFence);
                }
                if (qs.queueType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                    directSubmitted = (std::max)(directSubmitted, qs.lastSubmittedFence);
                    directCompleted = (std::max)(directCompleted, qs.completedFence);
                } else if (qs.queueType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
                    computeSubmitted = (std::max)(computeSubmitted, qs.lastSubmittedFence);
                    computeCompleted = (std::max)(computeCompleted, qs.completedFence);
                } else if (qs.queueType == D3D12_COMMAND_LIST_TYPE_COPY) {
                    copySubmitted = (std::max)(copySubmitted, qs.lastSubmittedFence);
                    copyCompleted = (std::max)(copyCompleted, qs.completedFence);
                }
            }
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][c01_diag_meta] dred_env=%u dred_settings_active=%u dred_enabled=%u "
                "sync_diag_enabled=%u tdr(q=%u TdrLevel=%s:%lu TdrDelay=%s:%lu TdrDdiDelay=%s:%lu) "
                "alwaysOnSubmits(direct=%llu compute=%llu copy=%llu) liveQueues=%zu "
                "fences(direct=%llu/%llu compute=%llu/%llu copy=%llu/%llu maxLag=%llu)\n",
                DredDiagnosticsEnabled() ? 1u : 0u,
                IsDredSettingsActive() ? 1u : 0u,
                IsEffectiveDredEnabled() ? 1u : 0u,
                IsEffectiveSyncDiagEnabled() ? 1u : 0u,
                tdr.queried ? 1u : 0u,
                tdr.hasTdrLevel ? "reg" : "default", static_cast<unsigned long>(tdr.tdrLevel),
                tdr.hasTdrDelay ? "reg" : "default", static_cast<unsigned long>(tdr.tdrDelay),
                tdr.hasTdrDdiDelay ? "reg" : "default", static_cast<unsigned long>(tdr.tdrDdiDelay),
                static_cast<unsigned long long>(aoTotals.directSubmits),
                static_cast<unsigned long long>(aoTotals.computeSubmits),
                static_cast<unsigned long long>(aoTotals.copySubmits),
                qSnaps.size(),
                static_cast<unsigned long long>(directSubmitted),
                static_cast<unsigned long long>(directCompleted),
                static_cast<unsigned long long>(computeSubmitted),
                static_cast<unsigned long long>(computeCompleted),
                static_cast<unsigned long long>(copySubmitted),
                static_cast<unsigned long long>(copyCompleted),
                static_cast<unsigned long long>(maxLag)));

            const auto& c06 = GetSubmissionSoundnessCounters();
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][c06_p03_queue_stats] staleRbDrop=%llu"
                "(tok=%llu nat=%llu va=%llu pfn=%llu gen=%llu prot=%llu) remapCancelW64=%llu "
                "roGuardReconcile=%llu unscannedUavWriters=%llu emptyListsSkipped=%llu emptyProbeFail=%llu "
                "transientLeasesImmediate=%llu crossQueueFastPath=%llu directCbvFallbackFence=%llu\n",
                static_cast<unsigned long long>(c06.readbackStaleDropped.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_c06RbDropToken.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_c06RbDropNative.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_c06RbDropVa.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_c06RbDropPfn.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_c06RbDropMappingGen.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_c06RbDropProtect.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(c06.deferredWriteCancelledOnRemap.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(c06.roGuardExternalProtectReconciled.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(c06.unscannedUavWritersObserved.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(c06.emptyListsSkipped.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(c06.emptyListProbeFailures.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(retire.transientLeasesRetiredImmediate.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(c06.crossQueueFastPathSkips.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(c06.directCbvFallbackFenceTracked.load(std::memory_order_relaxed))));
        }

        const auto asyncTel = SnapshotOrderedAsyncSubmitTelemetry();
        if (OrderedAsyncSubmitEnabled() ||
            asyncTel.enqueuedExec != 0ull ||
            asyncTel.enqueuedSignal != 0ull ||
            asyncTel.enqueuedWait != 0ull ||
            asyncTel.syncFallback != 0ull ||
            asyncTel.heldExecPreCaptureRejects != 0ull) {
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][async_submit] enabled=%u maxDepth=%u enq(exec=%llu sig=%llu wait=%llu) "
                "syncFallback=%llu drains(list=%llu page=%llu queue=%llu fallback=%llu) "
                "bpWaits=%llu peakDepth=%llu callerEnq=%.2fms callerWait=%.2fms workerBusy=%.2fms "
                "admission(pktCmp=%llu preRej=%llu postRej=%llu heldRej=%llu mutexHold=%.2fms)\n",
                OrderedAsyncSubmitEnabled() ? 1u : 0u,
                OrderedAsyncSubmitMaxDepth(),
                static_cast<unsigned long long>(asyncTel.enqueuedExec),
                static_cast<unsigned long long>(asyncTel.enqueuedSignal),
                static_cast<unsigned long long>(asyncTel.enqueuedWait),
                static_cast<unsigned long long>(asyncTel.syncFallback),
                static_cast<unsigned long long>(asyncTel.drainedByListFlush),
                static_cast<unsigned long long>(asyncTel.drainedByPageFlush),
                static_cast<unsigned long long>(asyncTel.drainedByQueueFlush),
                static_cast<unsigned long long>(asyncTel.drainedByFallback),
                static_cast<unsigned long long>(asyncTel.backpressureWaits),
                static_cast<unsigned long long>(asyncTel.maxObservedDepth),
                static_cast<double>(asyncTel.callerEnqueueTicks) * msPerTick,
                static_cast<double>(asyncTel.callerWaitTicks) * msPerTick,
                static_cast<double>(asyncTel.workerBusyTicks) * msPerTick,
                static_cast<unsigned long long>(asyncTel.packetReferenceComparisons),
                static_cast<unsigned long long>(asyncTel.orderedExecPreCaptureRejects),
                static_cast<unsigned long long>(asyncTel.orderedExecPostCaptureRejects),
                static_cast<unsigned long long>(asyncTel.heldExecPreCaptureRejects),
                static_cast<double>(asyncTel.orderedAdmissionMutexHoldTicks) * msPerTick));
        }

        std::shared_ptr<pc_compat::PhysicalMemoryAccount> budget =
            pc_compat::PhysicalMemoryAccount::GetPrimaryAccount();
        if (!budget) {
            budget = LookupPhysicalAccountForSharedState(nullptr);
        }
        if (budget) {
            const auto vs = budget->SnapshotStats();
            constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
            const char* umaMode = vs.isUma ? (vs.isCacheCoherentUma ? "ccUMA" : "UMA") : "discrete";
            // Keep the legacy process-wide active pool gauge distinct from the
            // native heaps still charged to this account.
            const UINT64 processActivePlacedTexHeapBytes =
                pc_compat::srv_backing::PlacedUmaTextureHeapPool::Instance().LiveHeapCapacityBytes();
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][vram_snapshot] mode=%s gpuUploadHeap=%u cardTrackedMB=%.1f pcTrackedMB=%.1f "
                "srvTexMB=%.1f umaL1MB=%.1f internalL1MB=%.1f "
                "stagingMB=%.1f gpuUploadPoolsMB=%.1f placedTexHeapMB=%.1f inPlaceHeapMB=%.1f "
                "avgKeepAlivePerExec=%.1f accountPlacedTexHeapMB=%.1f\n",
                umaMode,
                vs.gpuUploadHeapSupported ? 1u : 0u,
                static_cast<double>(vs.totalCardTrackedBytes) * kInvMiB,
                static_cast<double>(vs.totalPcTrackedBytes) * kInvMiB,
                static_cast<double>(vs.liveSrvTexL1Bytes) * kInvMiB,
                static_cast<double>(vs.liveUmaL1Bytes) * kInvMiB,
                static_cast<double>(vs.liveInternalL1Bytes) * kInvMiB,
                static_cast<double>(vs.liveStagingL0Bytes) * kInvMiB,
                static_cast<double>(vs.livePooledGpuUploadBytes) * kInvMiB,
                static_cast<double>(processActivePlacedTexHeapBytes) * kInvMiB,
                static_cast<double>(vs.liveInPlaceHeapBytes) * kInvMiB,
                avgKeepAlive,
                static_cast<double>(budget->StreamedHeapTotalBytes()) * kInvMiB));
        } else {
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][vram_snapshot] mode=unavailable avgKeepAlivePerExec=%.1f\n",
                avgKeepAlive));
        }

        const auto inPlaceSnap = pc_compat::ScarlettInPlaceHeapTelemetry::Instance().Snapshot();
        if (inPlaceSnap.inPlaceHeapCreated > 0ull || inPlaceSnap.inPlaceHeapFallback > 0ull) {
            constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
            char inPlaceLine[2048]{};
            size_t pos = 0u;
            auto appendChunk = [&](int written) noexcept {
                if (written > 0 && pos < sizeof(inPlaceLine) - 1u) {
                    const size_t avail = (sizeof(inPlaceLine) - 1u) - pos;
                    pos += (std::min<size_t>)(static_cast<size_t>(written), avail);
                }
            };
            appendChunk(std::snprintf(
                inPlaceLine + pos, sizeof(inPlaceLine) - pos,
                "[pc_compat][inplace_heap] created=%llu live=%llu liveMB=%.1f peakMB=%.1f "
                "importedBytes=%llu liveImportedBytes=%llu peakImportedBytes=%llu "
                "addr1=%llu addr0=%llu fileMap=%llu wc=%llu rbSafe=%llu uav=%llu "
                "fallback=%llu lastReason=%s lastHr=0x%08lX",
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapCreated),
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapLiveCount),
                static_cast<double>(inPlaceSnap.inPlaceHeapLiveBytes) * kInvMiB,
                static_cast<double>(inPlaceSnap.inPlaceHeapPeakBytes) * kInvMiB,
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapBytes),
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapLiveBytes),
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapPeakBytes),
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapAddress1Count),
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapAddress0Count),
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapFileMappingCount),
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapWriteCombinedCount),
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapReadbackSafeCount),
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapWithUavCount),
                static_cast<unsigned long long>(inPlaceSnap.inPlaceHeapFallback),
                pc_compat::ScarlettInPlaceHeapFailureReasonName(inPlaceSnap.lastFailureReason),
                static_cast<unsigned long>(inPlaceSnap.lastFailureHr)));
            bool emittedReasons = false;
            for (size_t i = 1u; i < pc_compat::ScarlettInPlaceHeapTelemetrySnapshot::kFailureReasonCount; ++i) {
                const uint64_t cnt = inPlaceSnap.fallbackByReason[i];
                if (cnt == 0ull) {
                    continue;
                }
                const auto reason = static_cast<pc_compat::ScarlettInPlaceHeapFailureReason>(i);
                if (!emittedReasons) {
                    emittedReasons = true;
                    appendChunk(std::snprintf(inPlaceLine + pos, sizeof(inPlaceLine) - pos, " reasons("));
                } else {
                    appendChunk(std::snprintf(inPlaceLine + pos, sizeof(inPlaceLine) - pos, " "));
                }
                appendChunk(std::snprintf(
                    inPlaceLine + pos, sizeof(inPlaceLine) - pos, "%s=%llu",
                    pc_compat::ScarlettInPlaceHeapFailureReasonName(reason),
                    static_cast<unsigned long long>(cnt)));
                if (pos >= sizeof(inPlaceLine) - 4u) {
                    break;
                }
            }
            if (emittedReasons && pos < sizeof(inPlaceLine) - 2u) {
                inPlaceLine[pos++] = ')';
            }
            if (pos < sizeof(inPlaceLine) - 1u) {
                inPlaceLine[pos++] = '\n';
            } else {
                inPlaceLine[sizeof(inPlaceLine) - 2u] = '\n';
                pos = sizeof(inPlaceLine) - 1u;
            }
            inPlaceLine[pos] = '\0';
            out.append(inPlaceLine, pos);
        }

        {
            const auto tm = pc_compat::ScarlettResource::SnapshotTexMapStats();
            const auto rb = pc_compat::MappedTextureReadbackHub::Instance().SnapshotStats();
            char tmLine[2048]{};
            size_t pos = 0u;
            auto appendTm = [&](int written) noexcept {
                if (written > 0 && pos < sizeof(tmLine) - 1u) {
                    const size_t avail = (sizeof(tmLine) - 1u) - pos;
                    pos += (std::min<size_t>)(static_cast<size_t>(written), avail);
                }
            };
            appendTm(std::snprintf(
                tmLine + pos, sizeof(tmLine) - pos,
                "[pc_compat][tex_map] total=%llu def=%llu gpuTgt=%llu gpuTgtRd=%llu samples=%u "
                "rbHub(enr=%llu live=%llu/%lluKB cp=%llu/%lluKB nz=%llu/%llu sk=%llu/%llu/%llu/%llu/%llu/%llu/%llu f0=%.3f)",
                static_cast<unsigned long long>(tm.totalCalls),
                static_cast<unsigned long long>(tm.defaultHeapCalls),
                static_cast<unsigned long long>(tm.gpuTargetCalls),
                static_cast<unsigned long long>(tm.gpuTargetReadHintCalls),
                static_cast<unsigned>(tm.sampleCount),
                static_cast<unsigned long long>(rb.enrolledTotal),
                static_cast<unsigned long long>(rb.liveCount),
                static_cast<unsigned long long>(rb.liveBytes / 1024ull),
                static_cast<unsigned long long>(rb.copiesRecorded),
                static_cast<unsigned long long>(rb.copiedBytes / 1024ull),
                static_cast<unsigned long long>(rb.nonZeroMapReads),
                static_cast<unsigned long long>(rb.mapHits),
                static_cast<unsigned long long>(rb.skippedWriteOnly),
                static_cast<unsigned long long>(rb.skippedOffset),
                static_cast<unsigned long long>(rb.skippedSubresource),
                static_cast<unsigned long long>(rb.skippedNotTitleTarget),
                static_cast<unsigned long long>(rb.skippedTooLarge),
                static_cast<unsigned long long>(rb.skippedCap),
                static_cast<unsigned long long>(rb.skippedFormat),
                static_cast<double>(rb.lastTinyF32[0])));
            for (UINT32 si = 0u; si < tm.sampleCount && si < 8u && pos + 96u < sizeof(tmLine); ++si) {
                const auto& s = tm.samples[si];
                appendTm(std::snprintf(
                    tmLine + pos, sizeof(tmLine) - pos,
                    " [%llux%ux%u D=%u mip=%u f=%u fl=0x%X d=%u m=%u r=%u s=%u p=%u o=%u n=%llu]",
                    static_cast<unsigned long long>(s.width),
                    static_cast<unsigned>(s.height),
                    static_cast<unsigned>(s.depthOrArray),
                    static_cast<unsigned>(s.dimension),
                    static_cast<unsigned>(s.mipLevels),
                    static_cast<unsigned>(s.format),
                    static_cast<unsigned>(s.flags),
                    static_cast<unsigned>(s.isDefault),
                    static_cast<unsigned>(s.materialized),
                    static_cast<unsigned>(s.readHint),
                    static_cast<unsigned>(s.subresource),
                    static_cast<unsigned>(s.hasDataPtr),
                    static_cast<unsigned>(s.offsetNonZero),
                    static_cast<unsigned long long>(s.hits)));
            }
            if (pos < sizeof(tmLine) - 1u) {
                tmLine[pos++] = '\n';
            } else {
                tmLine[sizeof(tmLine) - 2u] = '\n';
                pos = sizeof(tmLine) - 1u;
            }
            tmLine[pos] = '\0';
            out.append(tmLine, pos);
        }

        const auto& pt = pc_compat::GetScarlettPresentPlaneTelemetry();
        const uint64_t presCalls = pt.presentCalls.load(std::memory_order_relaxed);
        const uint64_t pres3dCalls = pt.present3dCalls.load(std::memory_order_relaxed);
        if (presCalls > 0ull) {
            const uint32_t latestMode = pt.latestComposeMode.load(std::memory_order_relaxed);
            const uint32_t last3dMode = pt.last3dComposeMode.load(std::memory_order_relaxed);
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][present_planes_telemetry] prepared=%llu prepared3d=%llu "
                "latestPrepared(planes=%u mode=%s compose=%u p0=%ux%u(fmt=%u,cs=%u,st=0x%X) p1Fmt=%u bb=%ux%u(fmt=%u,cs=%u,hdr=%u) sub=%u) "
                "lastPrepared3d(planes=%u mode=%s compose=%u p0=%ux%u(fmt=%u,cs=%u,st=0x%X) p1Fmt=%u bbFmt=%u bbCs=%u sub=%u) "
                "preparedModes(copy1=%llu blit1=%llu compose2=%llu clear=%llu twoPlane=%llu) "
                "dxgiResults=%llu dxgiAccepted=%llu dxgiAccepted3d=%llu lastDxgiHr=0x%08lX\n",
                static_cast<unsigned long long>(presCalls),
                static_cast<unsigned long long>(pres3dCalls),
                pt.latestPlaneCount.load(std::memory_order_relaxed),
                pc_compat::ScarlettPresentPlaneTelemetry::ComposeModeName(latestMode),
                pt.latestUseCompose.load(std::memory_order_relaxed),
                pt.latestPlane0Width.load(std::memory_order_relaxed),
                pt.latestPlane0Height.load(std::memory_order_relaxed),
                pt.latestPlane0Format.load(std::memory_order_relaxed),
                pt.latestPlane0ColorSpace.load(std::memory_order_relaxed),
                pt.latestPlane0InitialState.load(std::memory_order_relaxed),
                pt.latestPlane1Format.load(std::memory_order_relaxed),
                pt.latestSwapchainWidth.load(std::memory_order_relaxed),
                pt.latestSwapchainHeight.load(std::memory_order_relaxed),
                pt.latestSwapchainFormat.load(std::memory_order_relaxed),
                pt.latestSwapchainColorSpace.load(std::memory_order_relaxed),
                pt.latestSwapchainHdrActive.load(std::memory_order_relaxed),
                pt.latestSubRectFlags.load(std::memory_order_relaxed),
                pt.last3dPlaneCount.load(std::memory_order_relaxed),
                pc_compat::ScarlettPresentPlaneTelemetry::ComposeModeName(last3dMode),
                pt.last3dUseCompose.load(std::memory_order_relaxed),
                pt.last3dPlane0Width.load(std::memory_order_relaxed),
                pt.last3dPlane0Height.load(std::memory_order_relaxed),
                pt.last3dPlane0Format.load(std::memory_order_relaxed),
                pt.last3dPlane0ColorSpace.load(std::memory_order_relaxed),
                pt.last3dPlane0InitialState.load(std::memory_order_relaxed),
                pt.last3dPlane1Format.load(std::memory_order_relaxed),
                pt.last3dSwapchainFormat.load(std::memory_order_relaxed),
                pt.last3dSwapchainColorSpace.load(std::memory_order_relaxed),
                pt.last3dSubRectFlags.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(pt.copy1Count.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.blit1Count.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.compose2Count.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.clearCount.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.twoPlaneCount.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.dxgiResults.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.dxgiAccepted.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.dxgiAccepted3d.load(std::memory_order_relaxed)),
                static_cast<unsigned long>(pt.latestDxgiResult.load(std::memory_order_relaxed))));

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][present_view_rect] nonNull=%llu valid=%llu rejected=%llu\n",
                static_cast<unsigned long long>(pt.dstViewRectNonNullCount.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.dstViewRectValidCount.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.dstViewRectRejectedCount.load(std::memory_order_relaxed))));
        }

        // A09 view-path counters, on their own line so the existing
        // present_planes_telemetry and present_view_rect prefixes and
        // formats stay unchanged. Gated on attempts so headless and
        // pre-submit-only runs still report after presentCalls stays 0.
        if (pt.presentAttempts.load(std::memory_order_relaxed) > 0ull) {
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][present_view_path] attempts=%llu ordinary=%llu hdrOverlay=%llu "
                "hdrAlloc=%llu hdrRelease=%llu preSubmit=%llu headless=%llu "
                "waitCalls=%llu waitBlocked=%llu firstSrv=%llu "
                "hdrSrv=%llu hdrHit=%llu hdrFallback=%llu planeDescReads=%llu\n",
                static_cast<unsigned long long>(pt.presentAttempts.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.ordinaryPresentFrames.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.hdrOverlayFrames.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.hdrOverlayAllocations.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.hdrOverlayReleases.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.preSubmitFailures.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.headlessNoOps.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.presentSlotWaitCalls.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.presentSlotWaitBlocked.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.firstPassSrvCreations.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.hdrOverlaySrvCreations.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.hdrOverlaySrvCacheHits.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.hdrSingleSourceFallbackCreations.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.planeDescReads.load(std::memory_order_relaxed))));
        }
    } catch (...) {
    }
}

void ActivePassSharedState::InvalidateUmaTextureRange(UINT64 startVa, UINT64 endVa) noexcept
{
    if (startVa >= endVa) {
        return;
    }
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::PageTable);
        }
    }
    const bool isFullFallback =
        (startVa == 0ull && endVa == (std::numeric_limits<UINT64>::max)());
    BumpWritableCompletionCacheGlobalEpoch();
    const UmaTextureRange titleRange{startVa, endVa};
    const auto cpuRange = TranslateUmaTextureRange(titleRange);
    if (!isFullFallback) {
        pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(startVa, endVa - startVa);
        InvalidateUmaBufferPoolRanges(&titleRange, 1u);
        pc_compat::hwrt::NotifyHwRtRangeUnmapped(startVa, endVa - startVa);
    } else {
        InvalidateUmaBufferPoolRanges(nullptr, 1u);
        pc_compat::hwrt::NotifyHwRtRangeUnmapped(0ull, (std::numeric_limits<UINT64>::max)());
    }
    InvalidateRecordedValueProducers(startVa, endVa);
    uint64_t cancelled = pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(startVa, endVa);
    if (cpuRange.first < cpuRange.second && (cpuRange.first != startVa || cpuRange.second != endVa)) {
        InvalidateRecordedValueProducers(cpuRange.first, cpuRange.second);
        cancelled += pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(
            cpuRange.first, cpuRange.second);
    }
    if (cancelled != 0ull) {
        GetSubmissionSoundnessCounters().deferredWriteCancelledOnRemap.fetch_add(
            cancelled, std::memory_order_relaxed);
    }
}

namespace queue_state_detail {

using MirrorSyncClockMsFn = UINT64 (*)() noexcept;

MirrorSyncClockMsFn SetMirrorSyncClockMsProvider(MirrorSyncClockMsFn fn) noexcept
{
    AcquireSRWLockExclusive(&g_mirrorSyncCadence.providerLock);
    const auto prev = g_mirrorSyncCadence.clockMsProvider.exchange(fn, std::memory_order_acq_rel);
    ReleaseSRWLockExclusive(&g_mirrorSyncCadence.providerLock);
    return prev;
}

void ResetMirrorSyncCadenceState() noexcept
{
    g_mirrorSyncCadence.Reset();
}

} // namespace queue_state_detail

} // namespace pc_compat::d3d12_internal
