#include "scarlett_writable_buffer_use.h"
#include "scarlett_writable_buffer_tiles.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../../common/srw_lock.h"

#include <algorithm>
#include <functional>
#include <iterator>
#include <new>
#include <stdexcept>
#include <unordered_map>

namespace pc_compat {

struct DeferredWritableBufferOwnership {
    WritableBufferRange range;
    WritableBufferOwner owner;
    std::shared_ptr<const WritableBufferPredicateCompletion> completion;
};

struct WritableBufferUseState {
    struct QueueUse {
        std::shared_ptr<WritableBufferQueueFence> queueFence;
        UINT64 value;
    };
    const WritableBufferMigrationReservation* owner = nullptr;
    bool retired = false;
    std::shared_ptr<XMemCompatPhysicalLayoutLease> standaloneLayout;
    std::shared_ptr<const WritableBufferTileLayout> tiles;
    std::vector<QueueUse> uses;
    std::vector<WritableBufferRange> admittedWrites;
    // Keep all later changes ordered behind the first unresolved predicate.
    std::vector<DeferredWritableBufferOwnership> deferredOwnership;
    HRESULT ownershipStatus = S_OK;
};

namespace {

struct WritableBufferUseIndex {
    SrwLock lock;
    std::unordered_map<const IUnknown*, std::shared_ptr<WritableBufferUseState>> states;
};

WritableBufferUseIndex& UseIndex()
{
    // Native private-data callbacks can run during process teardown.
    static auto* const index = new WritableBufferUseIndex();
    return *index;
}

std::atomic<size_t> gTrackedBufferCount{0u};
std::atomic<size_t> gTrackedTiledBufferCount{0u};
constexpr GUID kWritableBufferUseGuid{0x11d13e7du, 0x4e1bu, 0x4b7cu,
    {0x86, 0x37, 0xd1, 0x75, 0xe6, 0x17, 0x91, 0xf3}};

class WritableBufferUseTag final : public IUnknown {
public:
    explicit WritableBufferUseTag(ID3D12Resource& buffer) noexcept : buffer_(&buffer) {}

    HRESULT Index(std::shared_ptr<XMemCompatPhysicalLayoutLease> standaloneLayout,
        std::shared_ptr<const WritableBufferTileLayout> tiles)
    {
        auto state = std::make_shared<WritableBufferUseState>();
        state->standaloneLayout = std::move(standaloneLayout);
        state->tiles = std::move(tiles);
        auto& index = UseIndex();
        SrwExclusiveGuard lock(index.lock);
        const bool tiled = state->tiles != nullptr;
        if (!index.states.try_emplace(buffer_, std::move(state)).second) return S_FALSE;
        index_ = &index;
        gTrackedBufferCount.fetch_add(1u, std::memory_order_release);
        if (tiled) gTrackedTiledBufferCount.fetch_add(1u, std::memory_order_release);
        return S_OK;
    }

    HRESULT Attach() noexcept
    {
        const HRESULT hr = buffer_->SetPrivateDataInterface(kWritableBufferUseGuid, this);
        attached_ = SUCCEEDED(hr);
        return hr;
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

private:
    ~WritableBufferUseTag() noexcept
    {
        if (!index_) return;
        // Drop fence COM references without holding the index lock.
        decltype(WritableBufferUseIndex::states)::node_type retired;
        {
            SrwExclusiveGuard lock(index_->lock);
            retired = index_->states.extract(buffer_);
            gTrackedBufferCount.fetch_sub(1u, std::memory_order_release);
            if (!retired.empty() && retired.mapped()->tiles) gTrackedTiledBufferCount.fetch_sub(1u, std::memory_order_release);
        }
        // A prepared replacement can be dropped before registry publication.
        if (attached_) GpuWrittenResourceTracker::Instance().RetireNativeResource(buffer_);
    }

    std::atomic<ULONG> refs_{1u};
    ID3D12Resource* const buffer_;
    WritableBufferUseIndex* index_ = nullptr;
    bool attached_ = false;
};

void MergeGpuOwnership(std::vector<WritableBufferRange>& ranges, WritableBufferRange write)
{
    const auto first = std::lower_bound(ranges.begin(), ranges.end(), write.begin,
        [](const auto& range, UINT64 begin) noexcept { return range.end < begin; });
    if (first == ranges.end() || first->begin > write.end) {
        ranges.insert(first, write);
        return;
    }
    first->begin = (std::min)(first->begin, write.begin);
    first->end = (std::max)(first->end, write.end);
    const auto next = std::next(first);
    const auto past = std::upper_bound(next, ranges.end(), first->end,
        [](UINT64 end, const auto& range) noexcept { return end < range.begin; });
    if (next != past) {
        first->end = (std::max)(first->end, std::prev(past)->end);
        ranges.erase(next, past);
    }
}

void RemoveGpuOwnership(std::vector<WritableBufferRange>& ranges, WritableBufferRange upload)
{
    auto first = std::upper_bound(ranges.begin(), ranges.end(), upload.begin,
        [](UINT64 begin, const auto& range) noexcept { return begin < range.end; });
    auto past = std::lower_bound(first, ranges.end(), upload.end,
        [](const auto& range, UINT64 end) noexcept { return range.begin < end; });
    if (first == past) return;
    if (std::next(first) == past && first->begin < upload.begin && upload.end < first->end) {
        const auto index = static_cast<size_t>(first - ranges.begin());
        ranges.insert(past, WritableBufferRange{upload.end, first->end});
        ranges[index].end = upload.begin;
        return;
    }
    if (first->begin < upload.begin) {
        first->end = upload.begin;
        ++first;
    }
    if (first != past && std::prev(past)->end > upload.end) {
        --past;
        past->begin = upload.end;
    }
    ranges.erase(first, past);
}

bool WouldChangeOwnership(std::span<const WritableBufferRange> ranges, WritableBufferRange range,
    WritableBufferOwner owner) noexcept
{
    const auto first = std::upper_bound(ranges.begin(), ranges.end(), range.begin,
        [](UINT64 begin, const auto& existing) noexcept { return begin < existing.end; });
    const bool overlaps = first != ranges.end() && first->begin < range.end;
    return owner == WritableBufferOwner::CpuUpload ? overlaps :
        !overlaps || first->begin > range.begin || range.end > first->end;
}

void ApplyOwnership(std::vector<WritableBufferRange>& ranges, WritableBufferRange range, WritableBufferOwner owner)
{
    if (owner == WritableBufferOwner::CpuUpload) RemoveGpuOwnership(ranges, range);
    else MergeGpuOwnership(ranges, range);
}

HRESULT ReadPredicateCompletion(const WritableBufferPredicateCompletion& completion) noexcept
{
    const auto& point = completion.publication;
    const UINT64 completed = point.fence->GetCompletedValue();
    if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if (completed < point.value) {
        const HRESULT status = point.publicationStatus->load(std::memory_order_acquire);
        return FAILED(status) ? status : E_PENDING;
    }
    const HRESULT result = completion.result.load(std::memory_order_acquire);
    return result == E_PENDING ? E_UNEXPECTED : result;
}

HRESULT FoldCompletedOwnership(std::vector<WritableBufferRange>& ranges,
    std::span<const DeferredWritableBufferOwnership> deferred, size_t& folded)
{
    folded = 0u;
    for (const auto& entry : deferred) {
        const HRESULT executed = entry.completion ? ReadPredicateCompletion(*entry.completion) : S_OK;
        if (FAILED(executed)) return executed;
        if (executed == S_OK) ApplyOwnership(ranges, entry.range, entry.owner);
        ++folded;
    }
    return S_OK;
}

} // namespace

HRESULT TrackWritableBufferUses(ID3D12Resource& buffer,
    std::shared_ptr<XMemCompatPhysicalLayoutLease> standaloneLayout,
    std::shared_ptr<const WritableBufferTileLayout> tiles) noexcept
try
{
    Microsoft::WRL::ComPtr<WritableBufferUseTag> tag;
    tag.Attach(new (std::nothrow) WritableBufferUseTag(buffer));
    if (!tag) return E_OUTOFMEMORY;
    const HRESULT hr = tag->Index(std::move(standaloneLayout), std::move(tiles));
    return hr == S_OK ? tag->Attach() : hr;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

bool HasTrackedWritableBufferUses() noexcept
{
    return gTrackedBufferCount.load(std::memory_order_acquire) != 0u;
}

bool IsWritableBufferUseTracked(const ID3D12Resource* buffer) noexcept
{
    if (!buffer || !HasTrackedWritableBufferUses()) return false;
    auto& index = UseIndex();
    SrwSharedGuard lock(index.lock);
    return index.states.contains(buffer);
}

std::shared_ptr<XMemCompatPhysicalLayoutLease> GetStandaloneWritableBufferLayout(const ID3D12Resource& buffer) noexcept
{
    if (!HasTrackedWritableBufferUses()) return {};
    auto& index = UseIndex();
    SrwSharedGuard lock(index.lock);
    const auto found = index.states.find(&buffer);
    return found == index.states.end() ? nullptr : found->second->standaloneLayout;
}

std::shared_ptr<const WritableBufferTileLayout> GetWritableBufferTileLayout(const ID3D12Resource& buffer) noexcept
{
    if (!gTrackedTiledBufferCount.load(std::memory_order_acquire)) return {};
    auto& index = UseIndex();
    SrwSharedGuard lock(index.lock);
    const auto found = index.states.find(&buffer);
    return found == index.states.end() ? nullptr : found->second->tiles;
}

std::shared_lock<SrwLock> LockWithoutWritableBufferUses()
{
    auto& index = UseIndex();
    std::shared_lock lock(index.lock);
    if (!index.states.empty()) lock.unlock();
    return lock;
}

HRESULT WritableBufferMigrationReservation::Acquire(std::span<ID3D12Resource* const> buffers) noexcept
try
{
    if (!states_.empty() || buffers.empty()) return E_INVALIDARG;
    std::vector<ReservedUse> states;
    std::vector<WritableBufferFencePoint> lastUses;
    const auto addFencePoint = [&](const WritableBufferFencePoint& next) {
        const auto point = std::find_if(lastUses.begin(), lastUses.end(), [&](const auto& candidate) {
            return candidate.fence.Get() == next.fence.Get();
        });
        if (point == lastUses.end()) lastUses.push_back(next);
        else if (point->value < next.value) *point = next;
    };
    states.reserve(buffers.size());
    auto& index = UseIndex();
    SrwExclusiveGuard lock(index.lock);
    for (auto* buffer : buffers) {
        const auto found = index.states.find(buffer);
        if (found == index.states.end()) return DXGI_ERROR_UNSUPPORTED;
        const auto& state = found->second;
        if (std::any_of(states.begin(), states.end(), [&](const auto& use) {
                return use.buffer.Get() == buffer;
            })) continue;
        if (state->retired) return HRESULT_FROM_WIN32(ERROR_RETRY);
        if (state->owner) return HRESULT_FROM_WIN32(ERROR_BUSY);
        states.push_back({state, buffer});
        for (const auto& use : state->uses) {
            if (use.queueFence->lastSignalEnqueued.load(std::memory_order_acquire) < use.value) {
                // Execute may already have run, but no queued Signal covers it yet.
                return HRESULT_FROM_WIN32(ERROR_BUSY);
            }
            addFencePoint({use.queueFence->fence, use.value, {}});
        }
        for (const auto& entry : state->deferredOwnership) {
            if (entry.completion) addFencePoint(entry.completion->publication);
        }
    }
    for (const auto& use : states) use.state->owner = this;
    states_ = std::move(states);
    lastUses_ = std::move(lastUses);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

WritableBufferMigrationReservation::~WritableBufferMigrationReservation() noexcept { Release(); }

HRESULT WritableBufferMigrationReservation::GetAdmittedWrites(
    const ID3D12Resource& buffer, std::vector<WritableBufferRange>& out) const noexcept
try
{
    const auto found = std::find_if(states_.begin(), states_.end(),
        [&](const auto& item) { return item.buffer.Get() == &buffer; });
    if (found == states_.end()) return E_INVALIDARG;
    SrwSharedGuard lock(UseIndex().lock);
    const auto& state = *found->state;
    if (FAILED(state.ownershipStatus)) return state.ownershipStatus;
    auto ranges = state.admittedWrites;
    size_t folded = 0u;
    const HRESULT hr = FoldCompletedOwnership(ranges, state.deferredOwnership, folded);
    if (FAILED(hr)) return hr == E_PENDING ? HRESULT_FROM_WIN32(ERROR_BUSY) : hr;
    out = std::move(ranges);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

void WritableBufferMigrationReservation::Release() noexcept { Finish(false); }

void WritableBufferMigrationReservation::Retire() noexcept { Finish(true); }

void WritableBufferMigrationReservation::Finish(bool retire) noexcept
{
    if (states_.empty()) return;
    {
        SrwExclusiveGuard lock(UseIndex().lock);
        for (const auto& use : states_) {
            use.state->retired = retire;
            use.state->owner = nullptr;
        }
    }
    states_.clear();
    lastUses_.clear();
}

HRESULT AdmitWritableBufferUses(std::span<const Microsoft::WRL::ComPtr<IUnknown>> objects,
    std::span<IUnknown* const> extraObjects, std::span<const WritableBufferOwnershipChange> changes,
    ID3D12Fence& fence, UINT64 value,
    std::shared_ptr<WritableBufferQueueFence>& queueFence, const WritableBufferMigrationReservation* owner,
    std::span<const WritableBufferPredicateExecution> predicates) noexcept
try
{
    if (!HasTrackedWritableBufferUses()) return S_OK;
    static thread_local std::vector<WritableBufferUseState*> states;
    states.clear();
    auto& index = UseIndex();
    SrwExclusiveGuard lock(index.lock);
    const auto add = [&](const IUnknown* object) {
        const auto found = index.states.find(object);
        if (found != index.states.end()) states.push_back(found->second.get());
    };
    for (const auto& object : objects) add(object.Get());
    for (const auto* object : extraObjects) add(object);
    for (const auto& change : changes) add(change.native);
    if (states.empty()) return S_OK;
    std::sort(states.begin(), states.end(), std::less<>{});
    states.erase(std::unique(states.begin(), states.end()), states.end());
    for (const auto* state : states) {
        if (state->retired) return HRESULT_FROM_WIN32(ERROR_RETRY);
        if (state->owner && state->owner != owner) return HRESULT_FROM_WIN32(ERROR_BUSY);
    }
    if (!queueFence) {
        queueFence = std::make_shared<WritableBufferQueueFence>();
        queueFence->fence = &fence;
    }
    const auto isThisQueue = [&](const auto& use) { return use.queueFence == queueFence; };
    for (auto* state : states) {
        if (std::none_of(state->uses.begin(), state->uses.end(), isThisQueue)) {
            state->uses.reserve(state->uses.size() + 1u);
        }
    }
    struct PendingOwnership {
        WritableBufferUseState& state;
        std::vector<WritableBufferRange> ranges;
        std::vector<DeferredWritableBufferOwnership> deferred;
        HRESULT status;
    };
    std::vector<PendingOwnership> pending;
    for (const auto& change : changes) {
        const auto found = index.states.find(change.native);
        if (found == index.states.end() || change.range.begin >= change.range.end) continue;
        auto& state = *found->second;
        std::shared_ptr<const WritableBufferPredicateCompletion> completion;
        if (change.owner == WritableBufferOwner::PredicatedGpu) {
            if (!change.predicate) return E_INVALIDARG;
            const auto execution = std::find_if(predicates.begin(), predicates.end(), [&](const auto& item) {
                return item.predicate == change.predicate;
            });
            if (execution == predicates.end() || !execution->completion || !execution->completion->publication.fence ||
                !execution->completion->publication.value || !execution->completion->publication.publicationStatus) {
                return E_INVALIDARG;
            }
            completion = execution->completion;
        }
        const auto apply = [&](WritableBufferRange range) {
            auto group = std::find_if(pending.begin(), pending.end(),
                [&](const auto& item) { return &item.state == &state; });
            if (group == pending.end()) {
                if (FAILED(state.ownershipStatus)) return;
                if (state.deferredOwnership.empty() && !completion &&
                    !WouldChangeOwnership(state.admittedWrites, range, change.owner)) return;
                pending.push_back({state, state.admittedWrites, state.deferredOwnership, S_OK});
                group = std::prev(pending.end());
                size_t folded = 0u;
                const HRESULT hr = FoldCompletedOwnership(group->ranges, group->deferred, folded);
                if (FAILED(hr) && hr != E_PENDING) {
                    group->status = hr;
                    group->deferred.clear();
                    return;
                }
                group->deferred.erase(group->deferred.begin(), group->deferred.begin() + folded);
            }
            if (FAILED(group->status)) return;
            if (completion || !group->deferred.empty()) {
                group->deferred.push_back({range, change.owner, completion});
            } else {
                ApplyOwnership(group->ranges, range, change.owner);
            }
        };
        if (state.tiles) {
            state.tiles->VisitStorageRanges(change.range.begin, change.range.end,
                [&](UINT64, UINT64 storage, UINT64 bytes) { apply({storage, storage + bytes}); });
        } else {
            apply(change.range);
        }
    }
    // Allocation and validation are complete. From here until Execute, no
    // migration can reserve any of these buffers ahead of this queue use.
    for (auto* state : states) {
        const auto use = std::find_if(state->uses.begin(), state->uses.end(), isThisQueue);
        if (use == state->uses.end()) state->uses.push_back({queueFence, value});
        else use->value = value;
    }
    for (auto& group : pending) {
        group.state.admittedWrites.swap(group.ranges);
        group.state.deferredOwnership.swap(group.deferred);
        group.state.ownershipStatus = group.status;
    }
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

} // namespace pc_compat
