#include "scarlett_writable_buffer_use.h"
#include "../../common/srw_lock.h"

#include <algorithm>
#include <functional>
#include <iterator>
#include <new>
#include <stdexcept>
#include <unordered_map>

namespace pc_compat {

struct WritableBufferUseState {
    struct QueueUse {
        std::shared_ptr<WritableBufferQueueFence> queueFence;
        UINT64 value;
    };
    const WritableBufferMigrationReservation* owner = nullptr;
    bool retired = false;
    std::shared_ptr<XMemCompatPhysicalLayoutLease> standaloneLayout;
    std::vector<QueueUse> uses;
    std::vector<WritableBufferRange> admittedWrites;
    bool hasUncertainWrites = false;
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
constexpr GUID kWritableBufferUseGuid{0x11d13e7du, 0x4e1bu, 0x4b7cu,
    {0x86, 0x37, 0xd1, 0x75, 0xe6, 0x17, 0x91, 0xf3}};

class WritableBufferUseTag final : public IUnknown {
public:
    explicit WritableBufferUseTag(ID3D12Resource& buffer) noexcept : buffer_(&buffer) {}

    HRESULT Index(std::shared_ptr<XMemCompatPhysicalLayoutLease> standaloneLayout)
    {
        auto state = std::make_shared<WritableBufferUseState>();
        state->standaloneLayout = std::move(standaloneLayout);
        auto& index = UseIndex();
        SrwExclusiveGuard lock(index.lock);
        if (!index.states.try_emplace(buffer_, std::move(state)).second) return S_FALSE;
        index_ = &index;
        gTrackedBufferCount.fetch_add(1u, std::memory_order_release);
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
        }
    }

    std::atomic<ULONG> refs_{1u};
    const ID3D12Resource* buffer_;
    WritableBufferUseIndex* index_ = nullptr;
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

} // namespace

HRESULT TrackWritableBufferUses(ID3D12Resource& buffer,
    std::shared_ptr<XMemCompatPhysicalLayoutLease> standaloneLayout) noexcept
try
{
    Microsoft::WRL::ComPtr<WritableBufferUseTag> tag;
    tag.Attach(new (std::nothrow) WritableBufferUseTag(buffer));
    if (!tag) return E_OUTOFMEMORY;
    const HRESULT hr = tag->Index(std::move(standaloneLayout));
    return hr == S_OK ? buffer.SetPrivateDataInterface(kWritableBufferUseGuid, tag.Get()) : hr;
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
            const auto point = std::find_if(lastUses.begin(), lastUses.end(), [&](const auto& candidate) {
                return candidate.fence.Get() == use.queueFence->fence.Get();
            });
            if (point == lastUses.end()) lastUses.push_back({use.queueFence->fence, use.value});
            else point->value = (std::max)(point->value, use.value);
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
    if (found->state->hasUncertainWrites) return DXGI_ERROR_UNSUPPORTED;
    out = found->state->admittedWrites;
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
    std::shared_ptr<WritableBufferQueueFence>& queueFence, const WritableBufferMigrationReservation* owner) noexcept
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
        bool uncertain;
    };
    std::vector<PendingOwnership> pending;
    for (const auto& change : changes) {
        const auto found = index.states.find(change.native);
        if (found == index.states.end()) continue;
        auto& state = *found->second;
        auto group = std::find_if(pending.begin(), pending.end(),
            [&](const auto& item) { return &item.state == &state; });
        const auto& ranges = group == pending.end() ? state.admittedWrites : group->ranges;
        const bool uncertain = group == pending.end() ? state.hasUncertainWrites : group->uncertain;
        if (uncertain) continue;
        if (change.owner != WritableBufferOwner::Uncertain) {
            if (change.range.begin >= change.range.end) continue;
            const auto first = std::upper_bound(ranges.begin(), ranges.end(), change.range.begin,
                [](UINT64 begin, const auto& range) noexcept { return begin < range.end; });
            const bool overlaps = first != ranges.end() && first->begin < change.range.end;
            if (change.owner == WritableBufferOwner::CpuUpload ? !overlaps :
                overlaps && first->begin <= change.range.begin && change.range.end <= first->end) continue;
        }
        if (group == pending.end()) {
            pending.push_back({state, state.admittedWrites, false});
            group = std::prev(pending.end());
        }
        // The spans arrive in native-list order, including the upload prologue.
        switch (change.owner) {
        case WritableBufferOwner::Gpu:
            MergeGpuOwnership(group->ranges, change.range);
            break;
        case WritableBufferOwner::CpuUpload:
            RemoveGpuOwnership(group->ranges, change.range);
            break;
        case WritableBufferOwner::Uncertain:
            group->uncertain = true;
            break;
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
        group.state.hasUncertainWrites = group.uncertain;
    }
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

} // namespace pc_compat
