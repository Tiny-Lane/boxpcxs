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
    bool hasConditionalWrites = false;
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
    if (found->state->hasConditionalWrites) return DXGI_ERROR_UNSUPPORTED;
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
    std::span<IUnknown* const> extraObjects, std::span<const WritableBufferWrite> writes,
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
    for (const auto& write : writes) add(write.native);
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
        bool conditional;
    };
    std::vector<PendingOwnership> pending;
    for (const auto& write : writes) {
        const auto found = index.states.find(write.native);
        if (found == index.states.end()) continue;
        auto& state = *found->second;
        if (write.conditional) {
            if (state.hasConditionalWrites) continue;
        } else {
            const auto cover = std::upper_bound(state.admittedWrites.begin(), state.admittedWrites.end(),
                write.range.begin, [](UINT64 begin, const auto& range) noexcept { return begin < range.end; });
            if (cover != state.admittedWrites.end() && cover->begin <= write.range.begin &&
                write.range.end <= cover->end) continue;
        }
        auto group = std::find_if(pending.begin(), pending.end(),
            [&](const auto& item) { return &item.state == &state; });
        if (group == pending.end()) {
            pending.push_back({state, state.admittedWrites, state.hasConditionalWrites});
            group = std::prev(pending.end());
        }
        if (write.conditional) group->conditional = true;
        else group->ranges.push_back(write.range);
    }
    for (auto& group : pending) {
        auto& ranges = group.ranges;
        std::sort(ranges.begin(), ranges.end(),
            [](const auto& a, const auto& b) noexcept { return a.begin < b.begin; });
        size_t count = 0u;
        for (const auto range : ranges) {
            if (count && range.begin <= ranges[count - 1u].end) {
                auto& previous = ranges[count - 1u];
                previous.end = (std::max)(previous.end, range.end);
            } else {
                ranges[count++] = range;
            }
        }
        ranges.resize(count);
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
        group.state.hasConditionalWrites = group.conditional;
    }
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

} // namespace pc_compat
