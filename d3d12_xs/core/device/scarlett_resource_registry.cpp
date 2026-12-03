#include "../../scarlett_resource_registry.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat {

namespace {

UINT64 HashU64(UINT64 x) noexcept
{
    x ^= x >> 30u;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27u;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31u;
    return x;
}

void BumpStripeCounter(std::atomic<UINT64>& counter) noexcept
{
    // Per-thread isolated cache line; relaxed load+store avoids x86 LOCK XADD stall.
    counter.store(counter.load(std::memory_order_relaxed) + 1ull, std::memory_order_relaxed);
}

UINT32 NextStripeIndex() noexcept
{
    static std::atomic<UINT32> s_nextStripe{0u};
    return s_nextStripe.fetch_add(1u, std::memory_order_relaxed);
}

UINT64 NextRegistryId() noexcept
{
    static std::atomic<UINT64> s_nextId{1ull};
    return s_nextId.fetch_add(1ull, std::memory_order_relaxed);
}

UINT64 ComputeClampedEnd(UINT64 baseAddress, UINT64 backingBytes) noexcept
{
    const UINT64 maxRem = (std::numeric_limits<UINT64>::max)() - baseAddress;
    return baseAddress + (backingBytes <= maxRem ? backingBytes : maxRem);
}

std::pair<UINT64, UINT64> BucketRangeFor(UINT64 baseAddress, UINT64 backingBytes) noexcept
{
    const UINT64 maxOffset = (std::numeric_limits<UINT64>::max)() - baseAddress;
    const UINT64 lastOffset = (backingBytes > 0ull) ? (backingBytes - 1ull) : 0ull;
    const UINT64 lastAddress = baseAddress + (lastOffset <= maxOffset ? lastOffset : maxOffset);
    return {
        baseAddress >> ScarlettResourceAddressRegistry::kBucketShift,
        lastAddress >> ScarlettResourceAddressRegistry::kBucketShift,
    };
}

UINT64 ComputeEffectiveSpan(const D3D12_RESOURCE_DESC& desc, UINT64 backingBytes) noexcept
{
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc.Width > backingBytes) {
        return desc.Width;
    }
    return backingBytes;
}

} // namespace

// ---------------------------------------------------------------------------
// Internal lock guards, thread-local POD caches, and tier winner tracking
// ---------------------------------------------------------------------------

class ScarlettResourceAddressRegistry::ScopedReadLock {
public:
    explicit ScopedReadLock(ReadStripe& stripe) noexcept : stripe_(stripe)
    {
        if ((stripe_.state.load(std::memory_order_relaxed) & kStripeWriterBit) == 0u) [[likely]] {
            const UINT32 prev = stripe_.state.fetch_add(1u, std::memory_order_acquire);
            if ((prev & kStripeWriterBit) == 0u) [[likely]] {
                return;
            }
            stripe_.state.fetch_sub(1u, std::memory_order_release);
        }
        AcquireSRWLockShared(&stripe_.lock);
        usedSrw_ = true;
    }

    ~ScopedReadLock() noexcept
    {
        if (!usedSrw_) [[likely]] {
            stripe_.state.fetch_sub(1u, std::memory_order_release);
        } else {
            ReleaseSRWLockShared(&stripe_.lock);
        }
    }

    ScopedReadLock(const ScopedReadLock&) = delete;
    ScopedReadLock& operator=(const ScopedReadLock&) = delete;

private:
    ReadStripe& stripe_;
    bool usedSrw_ = false;
};

class ScarlettResourceAddressRegistry::ScopedWriteLock {
public:
    explicit ScopedWriteLock(ScarlettResourceAddressRegistry& reg, bool affectsBuffers = false) noexcept
        : block_(*reg.sync_)
        , buffersMutated_(affectsBuffers)
    {
        AcquireSRWLockExclusive(&block_.writerLock);
        for (UINT32 i = 0u; i < kReadLockStripes; ++i) {
            ReadStripe& s = block_.stripes[i];
            AcquireSRWLockExclusive(&s.lock);
            s.state.fetch_or(kStripeWriterBit, std::memory_order_acq_rel);
            while ((s.state.load(std::memory_order_acquire) & ~kStripeWriterBit) != 0u) {
                YieldProcessor();
            }
        }
        block_.mutationEpoch.fetch_add(1ull, std::memory_order_release);
        if (buffersMutated_) {
            block_.bufferMutationEpoch.fetch_add(1ull, std::memory_order_release);
        }
    }

    void MarkBuffersMutated() noexcept
    {
        if (!buffersMutated_) {
            buffersMutated_ = true;
            block_.bufferMutationEpoch.fetch_add(1ull, std::memory_order_release);
        }
    }

    ~ScopedWriteLock() noexcept
    {
        if (buffersMutated_) {
            block_.bufferMutationEpoch.fetch_add(1ull, std::memory_order_release);
        }
        block_.mutationEpoch.fetch_add(1ull, std::memory_order_release);
        for (UINT32 i = kReadLockStripes; i > 0u; --i) {
            ReadStripe& s = block_.stripes[i - 1u];
            s.state.fetch_and(~kStripeWriterBit, std::memory_order_release);
            ReleaseSRWLockExclusive(&s.lock);
        }
        ReleaseSRWLockExclusive(&block_.writerLock);
    }

    ScopedWriteLock(const ScopedWriteLock&) = delete;
    ScopedWriteLock& operator=(const ScopedWriteLock&) = delete;

private:
    StripeBlock& block_;
    bool buffersMutated_ = false;
};

// Unified thread-local POD cache (2-way set-associative, trivially destructible, zero COM refs).
struct ScarlettResourceAddressRegistry::ThreadLocalCache {
    static constexpr size_t kTlAddrSets = 128u;
    static constexpr size_t kTlAddrSetMask = kTlAddrSets - 1u;
    struct TlAddrSlot {
        UINT64 registryId = 0ull;
        UINT64 epoch = 0ull;
        UINT64 address = 0ull;
        UINT64 offset = 0ull;
        const Entry* entry = nullptr;
        D3D12_RESOURCE_DIMENSION preferredDimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
        bool exactBase = false;
    };
    struct TlAddrSet {
        TlAddrSlot ways[2]{};
        UINT8 nextVictim = 0u;
    };

    static constexpr size_t kTlNativeSets = 128u;
    static constexpr size_t kTlNativeSetMask = kTlNativeSets - 1u;
    struct TlNativeSlot {
        UINT64 registryId = 0ull;
        UINT64 epoch = 0ull;
        const ID3D12Resource* native = nullptr;
        const Entry* entry = nullptr;
    };
    struct TlNativeSet {
        TlNativeSlot ways[2]{};
        UINT8 nextVictim = 0u;
    };

    static constexpr size_t kTlMetaSets = 128u;
    static constexpr size_t kTlMetaSetMask = kTlMetaSets - 1u;
    struct TlMetaTag {
        UINT64 registryId = 0ull;
        UINT64 epoch = 0ull;
        UINT64 address = 0ull;
        UINT32 preferredDimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
        bool found = false;
        UINT8 nextVictim = 0u;
        UINT8 pad[2]{};
    };
    static_assert(sizeof(TlMetaTag) == 32u,
                  "TlMetaTag must be 32 bytes so 2 ways fill one 64-byte cache line");
    struct TlMetaTagSet {
        TlMetaTag ways[2]{};
    };
    static_assert(sizeof(TlMetaTagSet) == 64u,
                  "TlMetaTagSet must be exactly one 64-byte cache line");
    struct TlMetaPayloadSet {
        SpanMetadata metas[2]{};
    };

    static constexpr size_t kTlNativeMetaSets = 128u;
    static constexpr size_t kTlNativeMetaSetMask = kTlNativeMetaSets - 1u;
    struct TlNativeMetaTag {
        UINT64 registryId = 0ull;
        UINT64 epoch = 0ull;
        const ID3D12Resource* native = nullptr;
        bool found = false;
        UINT8 nextVictim = 0u;
        UINT8 pad[6]{};
    };
    static_assert(sizeof(TlNativeMetaTag) == 32u,
                  "TlNativeMetaTag must be 32 bytes so 2 ways fill one 64-byte cache line");
    struct TlNativeMetaTagSet {
        TlNativeMetaTag ways[2]{};
    };
    static_assert(sizeof(TlNativeMetaTagSet) == 64u,
                  "TlNativeMetaTagSet must be exactly one 64-byte cache line");
    struct TlNativeMetaPayloadSet {
        SpanMetadata metas[2]{};
    };

    std::array<TlMetaTagSet, kTlMetaSets> metaTags{};
    std::array<TlNativeMetaTagSet, kTlNativeMetaSets> nativeMetaTags{};
    std::array<TlAddrSet, kTlAddrSets> addrSets{};
    std::array<TlNativeSet, kTlNativeSets> nativeSets{};
    std::array<TlMetaPayloadSet, kTlMetaSets> metaPayloads{};
    std::array<TlNativeMetaPayloadSet, kTlNativeMetaSets> nativeMetaPayloads{};
    UINT32 stripeIdxPlusOne = 0u;

    static ThreadLocalCache& Get() noexcept
    {
        static_assert(std::is_trivially_destructible_v<ThreadLocalCache>,
                      "ThreadLocalCache must remain trivially destructible");
        thread_local ThreadLocalCache tl{};
        return tl;
    }

    static UINT32 GetStripeIndex(ThreadLocalCache& tl) noexcept
    {
        if (tl.stripeIdxPlusOne == 0u) [[unlikely]] {
            tl.stripeIdxPlusOne = (NextStripeIndex() & kReadLockStripeMask) + 1u;
        }
        return tl.stripeIdxPlusOne - 1u;
    }

    static UINT32 ThreadStripeIndex() noexcept
    {
        return GetStripeIndex(Get());
    }

    static size_t TlAddrSetIndex(UINT64 address, D3D12_RESOURCE_DIMENSION prefDim) noexcept
    {
        return static_cast<size_t>(HashU64(address ^ (static_cast<UINT64>(prefDim) << 48u))) & kTlAddrSetMask;
    }

    static TlAddrSlot* LookupTlAddrInSet(TlAddrSet& set, UINT64 registryId, UINT64 epoch,
                                         UINT64 address, D3D12_RESOURCE_DIMENSION prefDim) noexcept
    {
        for (size_t w = 0u; w < 2u; ++w) {
            TlAddrSlot& s = set.ways[w];
            if (s.epoch == epoch && s.registryId == registryId &&
                s.address == address && s.preferredDimension == prefDim) {
                return &s;
            }
        }
        return nullptr;
    }

    static void StoreTlAddrInSet(TlAddrSet& set, UINT64 registryId, UINT64 epoch,
                                 UINT64 address, D3D12_RESOURCE_DIMENSION prefDim,
                                 const Entry* entry, UINT64 offset, bool exactBase) noexcept
    {
        size_t victim = set.nextVictim & 1u;
        for (size_t w = 0u; w < 2u; ++w) {
            if (set.ways[w].epoch != epoch || set.ways[w].registryId != registryId) {
                victim = w;
                break;
            }
        }
        set.nextVictim = static_cast<UINT8>(victim ^ 1u);
        TlAddrSlot& s = set.ways[victim];
        s.registryId = registryId;
        s.epoch = epoch;
        s.address = address;
        s.offset = offset;
        s.entry = entry;
        s.preferredDimension = prefDim;
        s.exactBase = exactBase;
    }

    static size_t TlNativeSetIndex(const ID3D12Resource* native) noexcept
    {
        const UINT64 key = static_cast<UINT64>(reinterpret_cast<uintptr_t>(native));
        return static_cast<size_t>(HashU64(key)) & kTlNativeSetMask;
    }

    static TlNativeSlot* LookupTlNativeInSet(TlNativeSet& set, UINT64 registryId, UINT64 epoch,
                                             const ID3D12Resource* native) noexcept
    {
        for (size_t w = 0u; w < 2u; ++w) {
            TlNativeSlot& s = set.ways[w];
            if (s.epoch == epoch && s.registryId == registryId && s.native == native) {
                return &s;
            }
        }
        return nullptr;
    }

    static void StoreTlNativeInSet(TlNativeSet& set, UINT64 registryId, UINT64 epoch,
                                   const ID3D12Resource* native, const Entry* entry) noexcept
    {
        size_t victim = set.nextVictim & 1u;
        for (size_t w = 0u; w < 2u; ++w) {
            if (set.ways[w].epoch != epoch || set.ways[w].registryId != registryId) {
                victim = w;
                break;
            }
        }
        set.nextVictim = static_cast<UINT8>(victim ^ 1u);
        TlNativeSlot& s = set.ways[victim];
        s.registryId = registryId;
        s.epoch = epoch;
        s.native = native;
        s.entry = entry;
    }

    static size_t TlMetaSetIndex(UINT64 address, D3D12_RESOURCE_DIMENSION prefDim) noexcept
    {
        return static_cast<size_t>(HashU64(address ^ (static_cast<UINT64>(prefDim) << 48u))) & kTlMetaSetMask;
    }

    static int LookupTlMetaWay(const TlMetaTagSet& tagSet, UINT64 registryId, UINT64 epoch,
                               UINT64 address, D3D12_RESOURCE_DIMENSION prefDim) noexcept
    {
        const UINT32 dim = static_cast<UINT32>(prefDim);
        for (size_t w = 0u; w < 2u; ++w) {
            const TlMetaTag& s = tagSet.ways[w];
            if (s.epoch == epoch && s.registryId == registryId &&
                s.address == address && s.preferredDimension == dim) {
                return static_cast<int>(w);
            }
        }
        return -1;
    }

    static size_t PickTlMetaVictim(TlMetaTagSet& tagSet, UINT64 registryId, UINT64 epoch) noexcept
    {
        size_t victim = tagSet.ways[0].nextVictim & 1u;
        for (size_t w = 0u; w < 2u; ++w) {
            if (tagSet.ways[w].epoch != epoch || tagSet.ways[w].registryId != registryId) {
                victim = w;
                break;
            }
        }
        tagSet.ways[0].nextVictim = static_cast<UINT8>(victim ^ 1u);
        return victim;
    }

    static void StoreTlMetaMiss(TlMetaTagSet& tagSet, UINT64 registryId, UINT64 epoch,
                                UINT64 address, D3D12_RESOURCE_DIMENSION prefDim) noexcept
    {
        const size_t victim = PickTlMetaVictim(tagSet, registryId, epoch);
        TlMetaTag& s = tagSet.ways[victim];
        s.registryId = registryId;
        s.epoch = epoch;
        s.address = address;
        s.preferredDimension = static_cast<UINT32>(prefDim);
        s.found = false;
    }

    static void StoreTlMetaHit(TlMetaTagSet& tagSet, TlMetaPayloadSet& payloadSet,
                               UINT64 registryId, UINT64 epoch, UINT64 address,
                               D3D12_RESOURCE_DIMENSION prefDim, const SpanMetadata& meta) noexcept
    {
        const size_t victim = PickTlMetaVictim(tagSet, registryId, epoch);
        TlMetaTag& s = tagSet.ways[victim];
        s.registryId = registryId;
        s.epoch = epoch;
        s.address = address;
        s.preferredDimension = static_cast<UINT32>(prefDim);
        s.found = true;
        payloadSet.metas[victim] = meta;
    }

    static size_t TlNativeMetaSetIndex(const ID3D12Resource* native) noexcept
    {
        const UINT64 key = static_cast<UINT64>(reinterpret_cast<uintptr_t>(native));
        return static_cast<size_t>(HashU64(key)) & kTlNativeMetaSetMask;
    }

    static int LookupTlNativeMetaWay(const TlNativeMetaTagSet& tagSet, UINT64 registryId,
                                     UINT64 epoch, const ID3D12Resource* native) noexcept
    {
        for (size_t w = 0u; w < 2u; ++w) {
            const TlNativeMetaTag& s = tagSet.ways[w];
            if (s.epoch == epoch && s.registryId == registryId && s.native == native) {
                return static_cast<int>(w);
            }
        }
        return -1;
    }

    static size_t PickTlNativeMetaVictim(TlNativeMetaTagSet& tagSet, UINT64 registryId, UINT64 epoch) noexcept
    {
        size_t victim = tagSet.ways[0].nextVictim & 1u;
        for (size_t w = 0u; w < 2u; ++w) {
            if (tagSet.ways[w].epoch != epoch || tagSet.ways[w].registryId != registryId) {
                victim = w;
                break;
            }
        }
        tagSet.ways[0].nextVictim = static_cast<UINT8>(victim ^ 1u);
        return victim;
    }

    static void StoreTlNativeMetaMiss(TlNativeMetaTagSet& tagSet, UINT64 registryId,
                                      UINT64 epoch, const ID3D12Resource* native) noexcept
    {
        const size_t victim = PickTlNativeMetaVictim(tagSet, registryId, epoch);
        TlNativeMetaTag& s = tagSet.ways[victim];
        s.registryId = registryId;
        s.epoch = epoch;
        s.native = native;
        s.found = false;
    }

    static void StoreTlNativeMetaHit(TlNativeMetaTagSet& tagSet, TlNativeMetaPayloadSet& payloadSet,
                                     UINT64 registryId, UINT64 epoch, const ID3D12Resource* native,
                                     const SpanMetadata& meta) noexcept
    {
        const size_t victim = PickTlNativeMetaVictim(tagSet, registryId, epoch);
        TlNativeMetaTag& s = tagSet.ways[victim];
        s.registryId = registryId;
        s.epoch = epoch;
        s.native = native;
        s.found = true;
        payloadSet.metas[victim] = meta;
    }
};

struct ScarlettResourceAddressRegistry::TierWinners {
    const SpanItem* exactPref = nullptr;
    const SpanItem* exactFall = nullptr;
    const SpanItem* intPref = nullptr;
    UINT64 intPrefOffset = (std::numeric_limits<UINT64>::max)();
    const SpanItem* intFall = nullptr;
    UINT64 intFallOffset = (std::numeric_limits<UINT64>::max)();

    [[nodiscard]] bool AnyFound() const noexcept
    {
        return exactPref != nullptr || exactFall != nullptr || intPref != nullptr || intFall != nullptr;
    }
};

// ---------------------------------------------------------------------------
// FlatBucketTable
// ---------------------------------------------------------------------------

void ScarlettResourceAddressRegistry::FlatBucketTable::Clear() noexcept
{
    for (Slot& s : slots_) {
        if (s.items != nullptr) {
            delete[] s.items;
            s.items = nullptr;
        }
        s.count = 0u;
        s.capacity = 0u;
        s.key = kEmptyKey;
    }
    activeCount_ = 0u;
    tombstoneCount_ = 0u;
}

ScarlettResourceAddressRegistry::FlatBucketTable::~FlatBucketTable() noexcept
{
    Clear();
}

ScarlettResourceAddressRegistry::BucketView
ScarlettResourceAddressRegistry::FlatBucketTable::Find(UINT64 key) const noexcept
{
    const size_t mask = slotMask_;
    if (mask == 0u) {
        return {};
    }
    size_t idx = static_cast<size_t>(HashU64(key)) & mask;
    for (;;) {
        const Slot& s = slots_[idx];
        if (s.key == key) {
            return {s.items, s.count};
        }
        if (s.key == kEmptyKey) {
            return {};
        }
        idx = (idx + 1u) & mask;
    }
}

void ScarlettResourceAddressRegistry::FlatBucketTable::AppendToSlot(Slot& s, const SpanItem& item)
{
    if (s.count == s.capacity) {
        const UINT32 newCap = (s.capacity < 4u) ? 4u : (s.capacity * 2u);
        auto* next = new SpanItem[newCap];
        for (UINT32 i = 0u; i < s.count; ++i) {
            next[i] = s.items[i];
        }
        delete[] s.items;
        s.items = next;
        s.capacity = newCap;
    }
    s.items[s.count++] = item;
}

void ScarlettResourceAddressRegistry::FlatBucketTable::Rehash(size_t newCap)
{
    std::vector<Slot> next(newCap);
    const size_t mask = newCap - 1u;
    for (const Slot& s : slots_) {
        if (s.key != kEmptyKey && s.key != kTombstoneKey) {
            size_t idx = static_cast<size_t>(HashU64(s.key)) & mask;
            while (next[idx].key != kEmptyKey) {
                idx = (idx + 1u) & mask;
            }
            next[idx] = s;
        }
    }
    slots_.swap(next);
    slotMask_ = newCap - 1u;
    tombstoneCount_ = 0u;
}

void ScarlettResourceAddressRegistry::FlatBucketTable::PushItem(UINT64 key, const SpanItem& item)
{
    if (slots_.empty() || (activeCount_ + tombstoneCount_ + 1u) * 2u > slots_.size()) {
        size_t newCap = slots_.empty() ? 64u : slots_.size();
        if (activeCount_ * 2u >= newCap) {
            newCap *= 2u;
        }
        Rehash(newCap);
    }
    const size_t mask = slotMask_;
    size_t idx = static_cast<size_t>(HashU64(key)) & mask;
    size_t firstTombstone = static_cast<size_t>(-1);
    for (;;) {
        Slot& s = slots_[idx];
        if (s.key == key) {
            AppendToSlot(s, item);
            return;
        }
        if (s.key == kTombstoneKey) {
            if (firstTombstone == static_cast<size_t>(-1)) {
                firstTombstone = idx;
            }
        } else if (s.key == kEmptyKey) {
            const size_t targetIdx = (firstTombstone != static_cast<size_t>(-1)) ? firstTombstone : idx;
            auto* buf = new SpanItem[2u];
            buf[0] = item;
            if (slots_[targetIdx].key == kTombstoneKey && tombstoneCount_ > 0u) {
                --tombstoneCount_;
            }
            slots_[targetIdx].key = key;
            slots_[targetIdx].items = buf;
            slots_[targetIdx].count = 1u;
            slots_[targetIdx].capacity = 2u;
            ++activeCount_;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

void ScarlettResourceAddressRegistry::FlatBucketTable::EraseEntry(UINT64 key, const Entry* entryPtr) noexcept
{
    const size_t mask = slotMask_;
    if (mask == 0u) {
        return;
    }
    size_t idx = static_cast<size_t>(HashU64(key)) & mask;
    for (;;) {
        Slot& s = slots_[idx];
        if (s.key == key) {
            for (UINT32 i = 0u; i < s.count; ++i) {
                if (s.items[i].entry == entryPtr) {
                    s.items[i] = s.items[s.count - 1u];
                    --s.count;
                    break;
                }
            }
            if (s.count == 0u) {
                delete[] s.items;
                s.items = nullptr;
                s.capacity = 0u;
                s.key = kTombstoneKey;
                if (activeCount_ > 0u) {
                    --activeCount_;
                }
                ++tombstoneCount_;
            }
            return;
        }
        if (s.key == kEmptyKey) {
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

void ScarlettResourceAddressRegistry::FlatBucketTable::UpdateEntryTokenAndDim(
    UINT64 key, const Entry* entryPtr, UINT64 newTokenAndDim) noexcept
{
    const size_t mask = slotMask_;
    if (mask == 0u) {
        return;
    }
    size_t idx = static_cast<size_t>(HashU64(key)) & mask;
    for (;;) {
        Slot& s = slots_[idx];
        if (s.key == key) {
            for (UINT32 i = 0u; i < s.count; ++i) {
                if (s.items[i].entry == entryPtr) {
                    s.items[i].tokenAndDim = newTokenAndDim;
                    return;
                }
            }
            return;
        }
        if (s.key == kEmptyKey) {
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

// ---------------------------------------------------------------------------
// FlatNativeTable
// ---------------------------------------------------------------------------

const ScarlettResourceAddressRegistry::Entry*
ScarlettResourceAddressRegistry::FlatNativeTable::Find(const ID3D12Resource* native) const noexcept
{
    const size_t mask = slotMask_;
    if (mask == 0u || !native) {
        return nullptr;
    }
    const UINT64 key = static_cast<UINT64>(reinterpret_cast<uintptr_t>(native));
    size_t idx = static_cast<size_t>(HashU64(key)) & mask;
    for (;;) {
        const Slot& s = slots_[idx];
        if (s.key == key) {
            return s.latest;
        }
        if (s.key == kEmptyKey) {
            return nullptr;
        }
        idx = (idx + 1u) & mask;
    }
}

void ScarlettResourceAddressRegistry::FlatNativeTable::Rehash(size_t newCap)
{
    std::vector<Slot> next(newCap);
    const size_t mask = newCap - 1u;
    for (const Slot& s : slots_) {
        if (s.key != kEmptyKey && s.key != kTombstoneKey) {
            size_t idx = static_cast<size_t>(HashU64(s.key)) & mask;
            while (next[idx].key != kEmptyKey) {
                idx = (idx + 1u) & mask;
            }
            next[idx] = s;
        }
    }
    slots_.swap(next);
    slotMask_ = newCap - 1u;
    tombstoneCount_ = 0u;
}

void ScarlettResourceAddressRegistry::FlatNativeTable::Upsert(const ID3D12Resource* native, const Entry* latest)
{
    const UINT64 key = static_cast<UINT64>(reinterpret_cast<uintptr_t>(native));
    if (slots_.empty() || (activeCount_ + tombstoneCount_ + 1u) * 2u > slots_.size()) {
        size_t newCap = slots_.empty() ? 64u : slots_.size();
        if (activeCount_ * 2u >= newCap) {
            newCap *= 2u;
        }
        Rehash(newCap);
    }
    const size_t mask = slotMask_;
    size_t idx = static_cast<size_t>(HashU64(key)) & mask;
    size_t firstTombstone = static_cast<size_t>(-1);
    for (;;) {
        Slot& s = slots_[idx];
        if (s.key == key) {
            s.latest = latest;
            return;
        }
        if (s.key == kTombstoneKey) {
            if (firstTombstone == static_cast<size_t>(-1)) {
                firstTombstone = idx;
            }
        } else if (s.key == kEmptyKey) {
            const size_t targetIdx = (firstTombstone != static_cast<size_t>(-1)) ? firstTombstone : idx;
            if (slots_[targetIdx].key == kTombstoneKey && tombstoneCount_ > 0u) {
                --tombstoneCount_;
            }
            slots_[targetIdx].key = key;
            slots_[targetIdx].latest = latest;
            ++activeCount_;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

void ScarlettResourceAddressRegistry::FlatNativeTable::UpdateExisting(
    const ID3D12Resource* native, const Entry* latest) noexcept
{
    const size_t mask = slotMask_;
    if (mask == 0u || !native) {
        return;
    }
    const UINT64 key = static_cast<UINT64>(reinterpret_cast<uintptr_t>(native));
    size_t idx = static_cast<size_t>(HashU64(key)) & mask;
    for (;;) {
        Slot& s = slots_[idx];
        if (s.key == key) {
            s.latest = latest;
            return;
        }
        if (s.key == kEmptyKey) {
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

void ScarlettResourceAddressRegistry::FlatNativeTable::Erase(const ID3D12Resource* native) noexcept
{
    const size_t mask = slotMask_;
    if (mask == 0u || !native) {
        return;
    }
    const UINT64 key = static_cast<UINT64>(reinterpret_cast<uintptr_t>(native));
    size_t idx = static_cast<size_t>(HashU64(key)) & mask;
    for (;;) {
        Slot& s = slots_[idx];
        if (s.key == key) {
            s.key = kTombstoneKey;
            s.latest = nullptr;
            if (activeCount_ > 0u) {
                --activeCount_;
            }
            ++tombstoneCount_;
            return;
        }
        if (s.key == kEmptyKey) {
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

void ScarlettResourceAddressRegistry::FlatNativeTable::Clear() noexcept
{
    for (Slot& s : slots_) {
        s.key = kEmptyKey;
        s.latest = nullptr;
    }
    activeCount_ = 0u;
    tombstoneCount_ = 0u;
}

// ---------------------------------------------------------------------------
// ScarlettResourceAddressRegistry private helpers
// ---------------------------------------------------------------------------

ScarlettResourceAddressRegistry::StripeBlock* ScarlettResourceAddressRegistry::AllocateStripeBlock()
{
    void* mem = ::operator new(sizeof(StripeBlock), std::align_val_t{64u});
    return ::new (mem) StripeBlock{};
}

ScarlettResourceAddressRegistry::ScarlettResourceAddressRegistry()
    : registryId_(NextRegistryId()),
      sync_(AllocateStripeBlock())
{
}

ScarlettResourceAddressRegistry::SpanItem ScarlettResourceAddressRegistry::MakeSpanItem(const Entry& e) noexcept
{
    return SpanItem{
        e.baseAddress,
        e.backingBytes,
        (e.token << 8u) | (static_cast<UINT64>(e.desc.Dimension) & 0xFFull),
        &e,
    };
}

void ScarlettResourceAddressRegistry::UpdateLargeBoundsOnInsertLocked(const SpanItem& item) noexcept
{
    if (item.baseAddress < largeMinBase_) {
        largeMinBase_ = item.baseAddress;
    }
    const UINT64 end = ComputeClampedEnd(item.baseAddress, item.backingBytes);
    if (end > largeMaxEnd_) {
        largeMaxEnd_ = end;
    }
}

void ScarlettResourceAddressRegistry::RecomputeLargeBoundsLocked() noexcept
{
    largeMinBase_ = (std::numeric_limits<UINT64>::max)();
    largeMaxEnd_ = 0ull;
    for (const SpanItem& item : largeSpans_) {
        UpdateLargeBoundsOnInsertLocked(item);
    }
}

void ScarlettResourceAddressRegistry::EraseFromSingleBucketLocked(UINT64 bucketKey, const Entry* entryPtr) noexcept
{
    bucketTable_.EraseEntry(bucketKey, entryPtr);
}

void ScarlettResourceAddressRegistry::InsertIntoBucketsLocked(const SpanItem& item)
{
    const auto [firstBucket, lastBucket] = BucketRangeFor(item.baseAddress, item.backingBytes);
    UINT64 currentBucket = firstBucket;
    try {
        for (;; ++currentBucket) {
            bucketTable_.PushItem(currentBucket, item);
            if (currentBucket == lastBucket) {
                break;
            }
        }
    } catch (...) {
        for (UINT64 b = firstBucket;; ++b) {
            EraseFromSingleBucketLocked(b, item.entry);
            if (b == currentBucket) {
                break;
            }
        }
        throw;
    }
}

void ScarlettResourceAddressRegistry::RemoveFromBucketsLocked(const Entry* entryPtr) noexcept
{
    const auto [firstBucket, lastBucket] = BucketRangeFor(entryPtr->baseAddress, entryPtr->backingBytes);
    for (UINT64 b = firstBucket;; ++b) {
        EraseFromSingleBucketLocked(b, entryPtr);
        if (b == lastBucket) {
            break;
        }
    }
}

void ScarlettResourceAddressRegistry::UpdateEntryDimensionLocked(const Entry& entry) noexcept
{
    const UINT64 newTokenAndDim =
        (entry.token << 8u) | (static_cast<UINT64>(entry.desc.Dimension) & 0xFFull);
    if (entry.backingBytes > kLargeEntryThresholdBytes) {
        for (SpanItem& item : largeSpans_) {
            if (item.entry == &entry) {
                item.tokenAndDim = newTokenAndDim;
                break;
            }
        }
        return;
    }
    const auto [firstBucket, lastBucket] = BucketRangeFor(entry.baseAddress, entry.backingBytes);
    for (UINT64 b = firstBucket;; ++b) {
        bucketTable_.UpdateEntryTokenAndDim(b, &entry, newTokenAndDim);
        if (b == lastBucket) {
            break;
        }
    }
}

void ScarlettResourceAddressRegistry::FillSpanMetadata(
    const Entry& entry, UINT64 offset, bool exactBase, SpanMetadata& out) noexcept
{
    out.baseAddress = entry.baseAddress;
    out.backingBytes = entry.backingBytes;
    out.offset = offset;
    out.token = entry.token;
    out.nativeIdentity = static_cast<UINT64>(reinterpret_cast<uintptr_t>(entry.native));
    out.proxyIdentity = static_cast<UINT64>(reinterpret_cast<uintptr_t>(entry.proxy));
    out.desc = entry.desc;
    out.scarlettDesc = entry.scarlettDesc;
    out.exactBase = exactBase;
    out.hasNative = (entry.native != nullptr);
    out.hasProxy = (entry.proxy != nullptr);
}

bool ScarlettResourceAddressRegistry::TryFillResolved(
    const Entry& entry, UINT64 offset, bool exactBase,
    const ResolveOptions& options, ResolvedEntry& out) noexcept
{
    if (options.includeProxy && entry.proxy != nullptr) {
        if (entry.tryAddRefProxy != nullptr) {
            Microsoft::WRL::ComPtr<ID3D12Resource> proxyRef;
            if (entry.tryAddRefProxy(entry.proxy)) {
                proxyRef.Attach(entry.proxy);
                out.proxy = std::move(proxyRef);
            } else {
                // Proxy refcount already reached 0 and ~ScarlettResource() is
                // waiting on the write lock to unregister and purge caches.
                // Never hand back a dying native resource or suppress fallback
                // to a live overlapping resource at the same VA.
                out.proxy.Reset();
                out.native.Reset();
                return false;
            }
        } else {
            out.proxy = entry.proxy;
        }
    } else {
        out.proxy.Reset();
    }
    if (options.includeNative) {
        out.native = entry.native;
    } else {
        out.native.Reset();
    }
    out.baseAddress = entry.baseAddress;
    out.backingBytes = entry.backingBytes;
    out.offset = offset;
    out.desc = entry.desc;
    out.exactBase = exactBase;
    out.scarlettDesc = entry.scarlettDesc;
    return true;
}

void ScarlettResourceAddressRegistry::ScanTiersLocked(
    UINT64 address,
    D3D12_RESOURCE_DIMENSION preferredDimension,
    const BucketView& smallBucket,
    bool checkLarge,
    TierWinners& w) const noexcept
{
    auto consider = [&](const SpanItem& item) noexcept {
        if (address < item.baseAddress) {
            return;
        }
        const UINT64 offset = address - item.baseAddress;
        if (offset >= item.backingBytes) {
            return;
        }
        const bool isPreferred =
            (preferredDimension == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
             item.Dimension() == preferredDimension);
        if (offset == 0ull) {
            if (isPreferred) {
                if (w.exactPref == nullptr || item.tokenAndDim > w.exactPref->tokenAndDim) {
                    w.exactPref = &item;
                }
            } else if (w.exactFall == nullptr || item.tokenAndDim > w.exactFall->tokenAndDim) {
                w.exactFall = &item;
            }
        } else if (isPreferred) {
            if (w.intPref == nullptr ||
                offset < w.intPrefOffset ||
                (offset == w.intPrefOffset && item.tokenAndDim > w.intPref->tokenAndDim)) {
                w.intPref = &item;
                w.intPrefOffset = offset;
            }
        } else if (w.intFall == nullptr ||
                   offset < w.intFallOffset ||
                   (offset == w.intFallOffset && item.tokenAndDim > w.intFall->tokenAndDim)) {
            w.intFall = &item;
            w.intFallOffset = offset;
        }
    };

    if (smallBucket.count != 0u) {
        const SpanItem* items = smallBucket.items;
        const size_t count = smallBucket.count;
        for (size_t i = 0u; i < count; ++i) {
            consider(items[i]);
        }
    }
    if (checkLarge) {
        for (const SpanItem& item : largeSpans_) {
            consider(item);
        }
    }
}

bool ScarlettResourceAddressRegistry::TryNextLiveInTierLocked(
    UINT64 address,
    D3D12_RESOURCE_DIMENSION preferredDimension,
    bool wantExact,
    bool wantPreferred,
    UINT64 prevOffset,
    UINT64 prevToken,
    const BucketView& smallBucket,
    bool checkLarge,
    const ResolveOptions& options,
    ResolvedEntry& out) const noexcept
{
    for (;;) {
        const SpanItem* nextBest = nullptr;
        UINT64 nextBestOffset = (std::numeric_limits<UINT64>::max)();

        auto consider = [&](const SpanItem& item) noexcept {
            if (address < item.baseAddress) {
                return;
            }
            const UINT64 offset = address - item.baseAddress;
            if (offset >= item.backingBytes) {
                return;
            }
            if (wantExact ? (offset != 0ull) : (offset == 0ull)) {
                return;
            }
            const bool isPreferred =
                (preferredDimension == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
                 item.Dimension() == preferredDimension);
            if (isPreferred != wantPreferred) {
                return;
            }
            const UINT64 tok = item.Token();
            if (offset < prevOffset || (offset == prevOffset && tok >= prevToken)) {
                return;
            }
            if (nextBest == nullptr ||
                offset < nextBestOffset ||
                (offset == nextBestOffset && item.tokenAndDim > nextBest->tokenAndDim)) {
                nextBest = &item;
                nextBestOffset = offset;
            }
        };

        if (smallBucket.count != 0u) {
            const SpanItem* items = smallBucket.items;
            const size_t count = smallBucket.count;
            for (size_t i = 0u; i < count; ++i) {
                consider(items[i]);
            }
        }
        if (checkLarge) {
            for (const SpanItem& item : largeSpans_) {
                consider(item);
            }
        }

        if (!nextBest) {
            return false;
        }
        if (TryFillResolved(*nextBest->entry, nextBestOffset, wantExact, options, out)) {
            return true;
        }
        prevOffset = nextBestOffset;
        prevToken = nextBest->Token();
    }
}

ScarlettResourceAddressRegistry::BindingRemoval
ScarlettResourceAddressRegistry::Unregister(UINT64 baseAddress, UINT64 token,
    const std::shared_ptr<ScarlettResourceAddressRegistry>& owner) noexcept
{
    ScopedWriteLock lock(*this);
    const auto tokenIt = entriesByToken_.find(token);
    if (tokenIt == entriesByToken_.end() || tokenIt->second.baseAddress != baseAddress) {
        return {};
    }
    const Entry* entryPtr = &tokenIt->second;
    if (entryPtr->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        entryPtr->scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        lock.MarkBuffersMutated();
    }
    ID3D12Resource* removedNative = entryPtr->native;
    BindingRemoval result{};
    result.native = removedNative;
    result.baseAddress = baseAddress;
    const UINT64 removedBytes = entryPtr->backingBytes;

    if (removedBytes > kLargeEntryThresholdBytes) {
        for (size_t i = 0; i < largeSpans_.size(); ++i) {
            if (largeSpans_[i].entry == entryPtr) {
                largeSpans_[i] = largeSpans_.back();
                largeSpans_.pop_back();
                break;
            }
        }
        RecomputeLargeBoundsLocked();
    } else {
        RemoveFromBucketsLocked(entryPtr);
    }
    if (removedNative) {
        const auto nit = entriesByNative_.find(removedNative);
        // The native record is allocated by Register/AttachNative. Keep it
        // alive across callbacks, including when the last entry is removed.
        if (nit != entriesByNative_.end()) {
            ++nit->second.pendingRetirements;
            result.remainingNativeOwners = nit->second.proxyOwners;
            result.retirement = decltype(result.retirement)(
                removedNative, NativeRetirementDeleter{owner});
        }
        EraseEntryPtrPreserveOrderLocked(entriesByNative_, removedNative, entryPtr);
        if (nit != entriesByNative_.end() && !nit->second.entries.empty()) {
            const auto& entries = nit->second.entries;
            nativeTable_.UpdateExisting(removedNative, entries.back());
            result.remainingNativeBindings = entries.size();
            result.sameBaseStillBound = std::any_of(entries.begin(), entries.end(),
                [baseAddress](const Entry* entry) { return entry->baseAddress == baseAddress; });
        } else {
            nativeTable_.Erase(removedNative);
            result.lastTextureBinding = !result.remainingNativeOwners &&
                (entryPtr->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                 entryPtr->scarlettDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER);
        }
    }
    entriesByToken_.erase(tokenIt);
    if (activeEntries_ > 0ull) {
        --activeEntries_;
    }
    ++totalUnregistered_;
    NotifyVaMutationLocked(baseAddress, removedBytes, false);
    return result;
}

void ScarlettResourceAddressRegistry::CompleteNativeRetirement(ID3D12Resource* native) noexcept
{
    ScopedWriteLock lock(*this);
    const auto it = entriesByNative_.find(native);
    if (it == entriesByNative_.end() || !it->second.pendingRetirements) return;
    --it->second.pendingRetirements;
    EraseIfEmptyLocked(entriesByNative_, native);
}

void ScarlettResourceAddressRegistry::NotifyVaMutationLocked(
    UINT64 baseAddress, UINT64 spanBytes, bool isClear) const noexcept
{
    if (vaMutationCallback_) {
        vaMutationCallback_(vaMutationCtx_, baseAddress, spanBytes, isClear);
    }
}

// ---------------------------------------------------------------------------
// ScarlettResourceAddressRegistry public methods
// ---------------------------------------------------------------------------

std::shared_ptr<ScarlettResourceAddressRegistry> ScarlettResourceAddressRegistry::Create() noexcept
{
    try {
        return std::shared_ptr<ScarlettResourceAddressRegistry>(new ScarlettResourceAddressRegistry());
    } catch (...) {
        return nullptr;
    }
}

ScarlettResourceAddressRegistry::~ScarlettResourceAddressRegistry() noexcept
{
    if (sync_) {
        sync_->~StripeBlock();
        ::operator delete(sync_, std::align_val_t{64u});
        sync_ = nullptr;
    }
}

ScarlettResourceAddressRegistry::Registration ScarlettResourceAddressRegistry::Register(
    UINT64 baseAddress, UINT64 backingBytes, ID3D12Resource* native,
    const D3D12_RESOURCE_DESC* scarlettDesc,
    ID3D12Resource* proxy,
    TryAddRefProxyFn tryAddRefProxy, bool retainProxyOwner) noexcept
{
    if (!baseAddress || !backingBytes || !native) {
        return {};
    }
    const D3D12_RESOURCE_DESC desc = native->GetDesc();
    const UINT64 effectiveBytes = ComputeEffectiveSpan(desc, backingBytes);
    try {
        std::shared_ptr<ScarlettResourceAddressRegistry> self = shared_from_this();
        const bool isBuffer = (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ||
            (scarlettDesc != nullptr && scarlettDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
        ScopedWriteLock lock(*this, isBuffer);
        // Never wait for a cleanup callback while holding an outer device
        // lock. A reuse candidate can instead fall back to a fresh backing.
        if (const auto it = entriesByNative_.find(native);
            it != entriesByNative_.end() && it->second.pendingRetirements) return {};
        const UINT64 token = ++nextToken_;
        auto [tokenIt, inserted] = entriesByToken_.emplace(
            token,
            Entry{token, baseAddress, effectiveBytes, native, proxy, tryAddRefProxy,
                  desc, scarlettDesc ? *scarlettDesc : desc});
        if (!inserted) {
            return {};
        }
        Entry* entryPtr = &tokenIt->second;
        const SpanItem spanItem = MakeSpanItem(*entryPtr);
        bool addedNative = false;
        bool addedNativeTable = false;
        try {
            entriesByNative_[native].entries.push_back(entryPtr);
            addedNative = true;
            nativeTable_.Upsert(native, entryPtr);
            addedNativeTable = true;
            if (effectiveBytes > kLargeEntryThresholdBytes) {
                largeSpans_.push_back(spanItem);
                UpdateLargeBoundsOnInsertLocked(spanItem);
            } else {
                InsertIntoBucketsLocked(spanItem);
            }
        } catch (...) {
            if (addedNative) {
                EraseEntryPtrPreserveOrderLocked(entriesByNative_, native, entryPtr);
            } else {
                EraseIfEmptyLocked(entriesByNative_, native);
            }
            if (addedNativeTable) {
                const auto nit = entriesByNative_.find(native);
                if (nit != entriesByNative_.end() && !nit->second.entries.empty()) {
                    nativeTable_.UpdateExisting(native, nit->second.entries.back());
                } else {
                    nativeTable_.Erase(native);
                }
            }
            entriesByToken_.erase(tokenIt);
            throw;
        }
        if (retainProxyOwner) ++entriesByNative_.find(native)->second.proxyOwners;
        ++activeEntries_;
        ++totalRegistered_;
        NotifyVaMutationLocked(baseAddress, effectiveBytes, false);
        return Registration(std::move(self), baseAddress, token);
    } catch (...) {
        return {};
    }
}

ScarlettResourceAddressRegistry::Registration ScarlettResourceAddressRegistry::RegisterLazy(
    UINT64 baseAddress, UINT64 backingBytes, ID3D12Resource* proxy,
    const D3D12_RESOURCE_DESC& nativeDesc,
    const D3D12_RESOURCE_DESC* scarlettDesc,
    TryAddRefProxyFn tryAddRefProxy) noexcept
{
    if (!baseAddress || !backingBytes || !proxy) {
        return {};
    }
    const UINT64 effectiveBytes = ComputeEffectiveSpan(nativeDesc, backingBytes);
    try {
        std::shared_ptr<ScarlettResourceAddressRegistry> self = shared_from_this();
        const bool isBuffer = (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ||
            (scarlettDesc != nullptr && scarlettDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
        ScopedWriteLock lock(*this, isBuffer);
        const UINT64 token = ++nextToken_;
        auto [tokenIt, inserted] = entriesByToken_.emplace(
            token,
            Entry{token, baseAddress, effectiveBytes, nullptr, proxy, tryAddRefProxy,
                  nativeDesc, scarlettDesc ? *scarlettDesc : nativeDesc});
        if (!inserted) {
            return {};
        }
        Entry* entryPtr = &tokenIt->second;
        const SpanItem spanItem = MakeSpanItem(*entryPtr);
        try {
            if (effectiveBytes > kLargeEntryThresholdBytes) {
                largeSpans_.push_back(spanItem);
                UpdateLargeBoundsOnInsertLocked(spanItem);
            } else {
                InsertIntoBucketsLocked(spanItem);
            }
        } catch (...) {
            entriesByToken_.erase(tokenIt);
            throw;
        }
        ++activeEntries_;
        ++totalRegistered_;
        NotifyVaMutationLocked(baseAddress, effectiveBytes, false);
        return Registration(std::move(self), baseAddress, token);
    } catch (...) {
        return {};
    }
}

bool ScarlettResourceAddressRegistry::AttachNativeBindings(
    const Registration& primary, const Registration* secondary,
    ID3D12Resource* native, const D3D12_RESOURCE_DESC* actualDesc,
    bool retainProxyOwner) noexcept
{
    if (!native) return false;
    try {
        ScopedWriteLock lock(*this);
        Entry* targets[2]{};
        size_t count = 0;
        for (const Registration* binding : {&primary, secondary}) {
            if (!binding || !binding->Valid()) continue;
            if (binding->owner_.get() != this) return false;
            const auto it = entriesByToken_.find(binding->token_);
            if (it == entriesByToken_.end() ||
                it->second.baseAddress != binding->baseAddress_) return false;
            auto* target = &it->second;
            if (target->native) {
                if (target->native != native) return false;
                continue;
            }
            if (count && targets[0] == target) continue;
            targets[count++] = target;
        }
        if (!count && !retainProxyOwner) return true;
        if (const auto it = entriesByNative_.find(native);
            it != entriesByNative_.end() && it->second.pendingRetirements) return false;

        // Finish all potentially allocating operations before publishing any
        // entry. Readers are excluded by the same registry write transaction.
        try {
            auto& record = entriesByNative_[native];
            auto& entries = record.entries;
            if (count) {
                entries.reserve(entries.size() + count);
                nativeTable_.Upsert(native, targets[count - 1]);
                for (size_t i = 0; i < count; ++i) entries.push_back(targets[i]);
            }
            if (retainProxyOwner) ++record.proxyOwners;
        } catch (...) {
            EraseIfEmptyLocked(entriesByNative_, native);
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            auto& target = *targets[i];
            if (target.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
                target.scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
                (actualDesc && actualDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
                lock.MarkBuffersMutated();
            }
            const auto prevDimension = target.desc.Dimension;
            target.native = native;
            if (actualDesc) target.desc = *actualDesc;
            if (target.desc.Dimension != prevDimension) UpdateEntryDimensionLocked(target);
        }
        for (size_t i = 0; i < count; ++i) {
            NotifyVaMutationLocked(targets[i]->baseAddress, targets[i]->backingBytes, false);
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool ScarlettResourceAddressRegistry::AcquireNativeOwner(ID3D12Resource* native) noexcept
{
    if (!native) return false;
    try {
        ScopedWriteLock lock(*this);
        auto& record = entriesByNative_[native];
        if (record.pendingRetirements) return false;
        ++record.proxyOwners;
        return true;
    } catch (...) {
        return false;
    }
}

ScarlettResourceAddressRegistry::BindingRemoval
ScarlettResourceAddressRegistry::ReleaseNativeOwner(ID3D12Resource* native, bool texture) noexcept
{
    BindingRemoval result{};
    {
        ScopedWriteLock lock(*this);
        const auto it = entriesByNative_.find(native);
        if (it == entriesByNative_.end() || !it->second.proxyOwners) return result;
        auto& record = it->second;
        result.native = native;
        result.remainingNativeOwners = --record.proxyOwners;
        result.remainingNativeBindings = record.entries.size();
        ++record.pendingRetirements;
        result.retirement = decltype(result.retirement)(
            native, NativeRetirementDeleter{weak_from_this().lock()});
        result.lastTextureBinding = texture && !result.remainingNativeOwners &&
            !result.remainingNativeBindings;
    }
    const auto hook = GetNativeUnregisterHook();
    if (hook && result.lastTextureBinding) hook(native);
    return result;
}

HRESULT ScarlettResourceAddressRegistry::ResolveBuffer(
    UINT64 address, UINT64 requiredBytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    out.Reset();
    if (!address || !requiredBytes) {
        return E_INVALIDARG;
    }
    const UINT32 stripeIdx = ThreadLocalCache::ThreadStripeIndex();
    ReadStripe& stripe = sync_->stripes[stripeIdx];
    ScopedReadLock lock(stripe);

    const Entry* best = nullptr;
    UINT64 bestToken = 0ull;

    auto consider = [&](const SpanItem& item) noexcept {
        if (item.baseAddress != address) {
            return;
        }
        const UINT64 tok = item.Token();
        if (tok > bestToken) {
            const Entry* entry = item.entry;
            if (entry->native != nullptr &&
                entry->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                !(entry->desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                entry->desc.Width >= requiredBytes) {
                best = entry;
                bestToken = tok;
            }
        }
    };

    if (const BucketView bucket = bucketTable_.Find(address >> kBucketShift); bucket.count != 0u) {
        const SpanItem* items = bucket.items;
        const size_t count = bucket.count;
        for (size_t i = 0u; i < count; ++i) {
            consider(items[i]);
        }
    }
    if (!largeSpans_.empty() && address >= largeMinBase_ && address < largeMaxEnd_) {
        for (const SpanItem& item : largeSpans_) {
            consider(item);
        }
    }
    if (best != nullptr) {
        out = best->native;
        BumpStripeCounter(stripe.exactHits);
        return S_OK;
    }
    BumpStripeCounter(stripe.misses);
    return E_NOTIMPL;
}

bool ScarlettResourceAddressRegistry::ResolveAny(
    UINT64 address, ResolvedEntry& out,
    D3D12_RESOURCE_DIMENSION preferredDimension) noexcept
{
    ResolveOptions options{};
    options.preferredDimension = preferredDimension;
    return ResolveAny(address, out, options);
}

bool ScarlettResourceAddressRegistry::ResolveAny(
    UINT64 address, ResolvedEntry& out, const ResolveOptions& options) noexcept
{
    if (!address) {
        out = {};
        return false;
    }
    ThreadLocalCache& tl = ThreadLocalCache::Get();
    const UINT32 stripeIdx = ThreadLocalCache::GetStripeIndex(tl);
    ReadStripe& stripe = sync_->stripes[stripeIdx];
    const D3D12_RESOURCE_DIMENSION preferredDimension = options.preferredDimension;
    const UINT64 preEpoch = sync_->mutationEpoch.load(std::memory_order_acquire);

    // Single unified TLS lookup:
    //   - Cached negative hit (entry == nullptr): return false LOCK-FREE.
    //   - Cached positive hit (entry != nullptr): acquire own-stripe lock,
    //     verify epoch unchanged, and directly TryFillResolved with zero table probes.
    const size_t addrSetIdx = ThreadLocalCache::TlAddrSetIndex(address, preferredDimension);
    ThreadLocalCache::TlAddrSlot* preCached = ((preEpoch & 1ull) == 0ull)
        ? ThreadLocalCache::LookupTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, preEpoch,
                                              address, preferredDimension)
        : nullptr;
    if (preCached != nullptr) {
        if (preCached->entry == nullptr) {
            out = {};
            BumpStripeCounter(stripe.misses);
            return false;
        }
        ScopedReadLock lock(stripe);
        const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_relaxed);
        if (curEpoch == preEpoch) {
            if (TryFillResolved(*preCached->entry, preCached->offset, preCached->exactBase, options, out)) {
                BumpStripeCounter(preCached->exactBase ? stripe.exactHits : stripe.intervalHits);
                return true;
            }
            // Cached lazy proxy died concurrently; invalidate slot and fall through.
            preCached->epoch = 0ull;
        }
    }

    ScopedReadLock lock(stripe);
    const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_relaxed);

    const BucketView smallBucket = bucketTable_.Find(address >> kBucketShift);
    const bool checkLarge = !largeSpans_.empty() && address >= largeMinBase_ && address < largeMaxEnd_;
    if (smallBucket.count == 0u && !checkLarge) {
        ThreadLocalCache::StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
                                           address, preferredDimension, nullptr, 0ull, false);
        out = {};
        BumpStripeCounter(stripe.misses);
        return false;
    }

    TierWinners winners{};
    ScanTiersLocked(address, preferredDimension, smallBucket, checkLarge, winners);

    // 1) Exact base preferred -> 2) Exact base fallback.
    if (winners.exactPref != nullptr) {
        if (TryFillResolved(*winners.exactPref->entry, 0ull, true, options, out)) {
            ThreadLocalCache::StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
                                               address, preferredDimension, winners.exactPref->entry, 0ull, true);
            BumpStripeCounter(stripe.exactHits);
            return true;
        }
        if (TryNextLiveInTierLocked(address, preferredDimension, true, true,
                                    0ull, winners.exactPref->Token(), smallBucket, checkLarge, options, out)) {
            BumpStripeCounter(stripe.exactHits);
            return true;
        }
    }
    if (winners.exactFall != nullptr) {
        if (TryFillResolved(*winners.exactFall->entry, 0ull, true, options, out)) {
            ThreadLocalCache::StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
                                               address, preferredDimension, winners.exactFall->entry, 0ull, true);
            BumpStripeCounter(stripe.exactHits);
            return true;
        }
        if (TryNextLiveInTierLocked(address, preferredDimension, true, false,
                                    0ull, winners.exactFall->Token(), smallBucket, checkLarge, options, out)) {
            BumpStripeCounter(stripe.exactHits);
            return true;
        }
    }

    // 3) Interval preferred -> 4) Interval fallback.
    if (winners.intPref != nullptr) {
        if (TryFillResolved(*winners.intPref->entry, winners.intPrefOffset, false, options, out)) {
            ThreadLocalCache::StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
                                               address, preferredDimension,
                                               winners.intPref->entry, winners.intPrefOffset, false);
            BumpStripeCounter(stripe.intervalHits);
            return true;
        }
        if (TryNextLiveInTierLocked(address, preferredDimension, false, true,
                                    winners.intPrefOffset, winners.intPref->Token(),
                                    smallBucket, checkLarge, options, out)) {
            BumpStripeCounter(stripe.intervalHits);
            return true;
        }
    }
    if (winners.intFall != nullptr) {
        if (TryFillResolved(*winners.intFall->entry, winners.intFallOffset, false, options, out)) {
            ThreadLocalCache::StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
                                               address, preferredDimension,
                                               winners.intFall->entry, winners.intFallOffset, false);
            BumpStripeCounter(stripe.intervalHits);
            return true;
        }
        if (TryNextLiveInTierLocked(address, preferredDimension, false, false,
                                    winners.intFallOffset, winners.intFall->Token(),
                                    smallBucket, checkLarge, options, out)) {
            BumpStripeCounter(stripe.intervalHits);
            return true;
        }
    }

    // Only cache negative hits when no dying candidate existed at this address.
    if (!winners.AnyFound()) {
        ThreadLocalCache::StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
                                           address, preferredDimension, nullptr, 0ull, false);
    }
    out = {};
    BumpStripeCounter(stripe.misses);
    return false;
}

bool ScarlettResourceAddressRegistry::ResolveExactBaseGpuTarget(
    UINT64 address,
    D3D12_RESOURCE_DIMENSION dim,
    UINT64 reqWidth,
    UINT reqHeight,
    UINT16 reqDepthOrArray,
    UINT16 reqMips,
    ResolvedEntry& out) noexcept
{
    out = {};
    if (!address || dim == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
        dim == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    ThreadLocalCache& tl = ThreadLocalCache::Get();
    const UINT32 stripeIdx = ThreadLocalCache::GetStripeIndex(tl);
    ScopedReadLock lock(sync_->stripes[stripeIdx]);

    const BucketView smallBucket = bucketTable_.Find(address >> kBucketShift);
    const bool checkLarge = !largeSpans_.empty() && address >= largeMinBase_ && address < largeMaxEnd_;
    if (smallBucket.count == 0u && !checkLarge) {
        return false;
    }

    constexpr D3D12_RESOURCE_FLAGS kGpuColorWriteFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    UINT64 prevToken = (std::numeric_limits<UINT64>::max)();
    for (;;) {
        const SpanItem* best = nullptr;
        auto consider = [&](const SpanItem& item) noexcept {
            if (item.baseAddress != address || item.Dimension() != dim || !item.entry) {
                return;
            }
            if (item.Token() >= prevToken) {
                return;
            }
            const Entry& e = *item.entry;
            if ((e.scarlettDesc.Flags & kGpuColorWriteFlags) == 0 ||
                (e.scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                (e.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                e.desc.SampleDesc.Count > 1u) {
                return;
            }
            if (reqWidth != 0ull && e.desc.Width != reqWidth) {
                return;
            }
            if (reqHeight != 0u && e.desc.Height != reqHeight) {
                return;
            }
            if (reqDepthOrArray != 0u && e.desc.DepthOrArraySize != reqDepthOrArray) {
                return;
            }
            if (reqMips != 0u && e.desc.MipLevels != reqMips) {
                return;
            }
            if (best == nullptr || item.tokenAndDim > best->tokenAndDim) {
                best = &item;
            }
        };
        for (size_t i = 0u; i < smallBucket.count; ++i) {
            consider(smallBucket.items[i]);
        }
        if (checkLarge) {
            for (const SpanItem& item : largeSpans_) {
                consider(item);
            }
        }
        if (!best || !best->entry) {
            return false;
        }
        ResolveOptions opts{};
        opts.preferredDimension = dim;
        opts.includeNative = true;
        opts.includeProxy = (best->entry->native == nullptr);
        if (TryFillResolved(*best->entry, 0ull, true, opts, out)) {
            return true;
        }
        prevToken = best->Token();
    }
}

bool ScarlettResourceAddressRegistry::TryPeekAnyMetadata(
    UINT64 address, SpanMetadata& out,
    D3D12_RESOURCE_DIMENSION preferredDimension) const noexcept
{
    if (!address) {
        out = {};
        return false;
    }
    ThreadLocalCache& tl = ThreadLocalCache::Get();
    const size_t metaSetIdx = ThreadLocalCache::TlMetaSetIndex(address, preferredDimension);
    {
        const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_acquire);
        if ((curEpoch & 1ull) == 0ull) {
            const int way = ThreadLocalCache::LookupTlMetaWay(tl.metaTags[metaSetIdx], registryId_, curEpoch,
                                                              address, preferredDimension);
            if (way >= 0) {
                if (tl.metaTags[metaSetIdx].ways[way].found) {
                    out = tl.metaPayloads[metaSetIdx].metas[way];
                    return true;
                }
                out = {};
                return false;
            }
        }
    }

    const UINT32 stripeIdx = ThreadLocalCache::GetStripeIndex(tl);
    ScopedReadLock lock(sync_->stripes[stripeIdx]);
    const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_relaxed);

    const BucketView smallBucket = bucketTable_.Find(address >> kBucketShift);
    const bool checkLarge = !largeSpans_.empty() && address >= largeMinBase_ && address < largeMaxEnd_;
    if (smallBucket.count == 0u && !checkLarge) {
        out = {};
        ThreadLocalCache::StoreTlMetaMiss(tl.metaTags[metaSetIdx], registryId_, curEpoch,
                                          address, preferredDimension);
        return false;
    }

    TierWinners winners{};
    ScanTiersLocked(address, preferredDimension, smallBucket, checkLarge, winners);
    const SpanItem* chosen = nullptr;
    UINT64 chosenOffset = 0ull;
    bool chosenExact = false;
    if (winners.exactPref != nullptr) {
        chosen = winners.exactPref;
        chosenOffset = 0ull;
        chosenExact = true;
    } else if (winners.exactFall != nullptr) {
        chosen = winners.exactFall;
        chosenOffset = 0ull;
        chosenExact = true;
    } else if (winners.intPref != nullptr) {
        chosen = winners.intPref;
        chosenOffset = winners.intPrefOffset;
        chosenExact = false;
    } else if (winners.intFall != nullptr) {
        chosen = winners.intFall;
        chosenOffset = winners.intFallOffset;
        chosenExact = false;
    }

    if (chosen != nullptr) {
        FillSpanMetadata(*chosen->entry, chosenOffset, chosenExact, out);
        ThreadLocalCache::StoreTlMetaHit(tl.metaTags[metaSetIdx], tl.metaPayloads[metaSetIdx],
                                         registryId_, curEpoch, address, preferredDimension, out);
        ThreadLocalCache::StoreTlAddrInSet(
            tl.addrSets[ThreadLocalCache::TlAddrSetIndex(address, preferredDimension)],
            registryId_, curEpoch, address, preferredDimension,
            chosen->entry, chosenOffset, chosenExact);
        return true;
    }
    out = {};
    ThreadLocalCache::StoreTlMetaMiss(tl.metaTags[metaSetIdx], registryId_, curEpoch,
                                      address, preferredDimension);
    return false;
}

bool ScarlettResourceAddressRegistry::TryPeekByNativeMetadata(
    const ID3D12Resource* native, SpanMetadata& out) const noexcept
{
    if (!native) {
        out = {};
        return false;
    }
    ThreadLocalCache& tl = ThreadLocalCache::Get();
    const size_t setIdx = ThreadLocalCache::TlNativeMetaSetIndex(native);
    {
        const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_acquire);
        if ((curEpoch & 1ull) == 0ull) {
            const int way = ThreadLocalCache::LookupTlNativeMetaWay(
                tl.nativeMetaTags[setIdx], registryId_, curEpoch, native);
            if (way >= 0) {
                if (tl.nativeMetaTags[setIdx].ways[way].found) {
                    out = tl.nativeMetaPayloads[setIdx].metas[way];
                    return true;
                }
                out = {};
                return false;
            }
        }
    }
    const UINT32 stripeIdx = ThreadLocalCache::GetStripeIndex(tl);
    ScopedReadLock lock(sync_->stripes[stripeIdx]);
    const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_relaxed);
    const Entry* latest = nativeTable_.Find(native);
    if (latest == nullptr) {
        out = {};
        ThreadLocalCache::StoreTlNativeMetaMiss(tl.nativeMetaTags[setIdx], registryId_, curEpoch, native);
        return false;
    }
    FillSpanMetadata(*latest, 0ull, true, out);
    ThreadLocalCache::StoreTlNativeMetaHit(tl.nativeMetaTags[setIdx], tl.nativeMetaPayloads[setIdx],
                                           registryId_, curEpoch, native, out);
    ThreadLocalCache::StoreTlNativeInSet(
        tl.nativeSets[ThreadLocalCache::TlNativeSetIndex(native)],
        registryId_, curEpoch, native, latest);
    return true;
}

bool ScarlettResourceAddressRegistry::ResolveByNative(ID3D12Resource* native, ResolvedEntry& out) noexcept
{
    ResolveOptions options{};
    return ResolveByNative(native, out, options);
}

bool ScarlettResourceAddressRegistry::ResolveByNative(
    ID3D12Resource* native, ResolvedEntry& out, const ResolveOptions& options) noexcept
{
    if (!native) {
        out = {};
        return false;
    }
    ThreadLocalCache& tl = ThreadLocalCache::Get();
    const UINT32 stripeIdx = ThreadLocalCache::GetStripeIndex(tl);
    ReadStripe& stripe = sync_->stripes[stripeIdx];
    const UINT64 preEpoch = sync_->mutationEpoch.load(std::memory_order_acquire);
    const size_t natSetIdx = ThreadLocalCache::TlNativeSetIndex(native);
    ThreadLocalCache::TlNativeSlot* preCached = ((preEpoch & 1ull) == 0ull)
        ? ThreadLocalCache::LookupTlNativeInSet(tl.nativeSets[natSetIdx], registryId_, preEpoch, native)
        : nullptr;
    if (preCached != nullptr) {
        if (preCached->entry == nullptr) {
            out = {};
            return false;
        }
        ScopedReadLock lock(stripe);
        const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_relaxed);
        if (curEpoch == preEpoch) {
            if (TryFillResolved(*preCached->entry, 0ull, true, options, out)) {
                return true;
            }
            preCached->epoch = 0ull;
        }
    }

    ScopedReadLock lock(stripe);
    const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_relaxed);

    const Entry* latest = nativeTable_.Find(native);
    if (latest == nullptr) {
        ThreadLocalCache::StoreTlNativeInSet(tl.nativeSets[natSetIdx], registryId_, curEpoch, native, nullptr);
        out = {};
        return false;
    }
    if (TryFillResolved(*latest, 0ull, true, options, out)) {
        ThreadLocalCache::StoreTlNativeInSet(tl.nativeSets[natSetIdx], registryId_, curEpoch, native, latest);
        return true;
    }
    // Newest entry for this native resource is concurrently dying; fall back to
    // any older live registration sharing the same native resource pointer.
    const auto nit = entriesByNative_.find(native);
    if (nit != entriesByNative_.end()) {
        const auto& vec = nit->second.entries;
        for (size_t i = vec.size(); i > 0u; --i) {
            const Entry* cand = vec[i - 1u];
            if (cand && cand != latest && TryFillResolved(*cand, 0ull, true, options, out)) {
                ThreadLocalCache::StoreTlNativeInSet(tl.nativeSets[natSetIdx], registryId_, curEpoch, native, cand);
                return true;
            }
        }
    }
    out = {};
    return false;
}

ScarlettResourceAddressRegistry::Stats ScarlettResourceAddressRegistry::SnapshotStats() const noexcept
{
    const UINT32 stripeIdx = ThreadLocalCache::ThreadStripeIndex();
    ScopedReadLock lock(sync_->stripes[stripeIdx]);
    UINT64 totalExact = 0ull;
    UINT64 totalInterval = 0ull;
    UINT64 totalMisses = 0ull;
    for (UINT32 i = 0u; i < kReadLockStripes; ++i) {
        totalExact += sync_->stripes[i].exactHits.load(std::memory_order_relaxed);
        totalInterval += sync_->stripes[i].intervalHits.load(std::memory_order_relaxed);
        totalMisses += sync_->stripes[i].misses.load(std::memory_order_relaxed);
    }
    return Stats{
        activeEntries_,
        totalRegistered_,
        totalUnregistered_,
        totalExact,
        totalInterval,
        totalMisses,
    };
}

void ScarlettResourceAddressRegistry::SetVaMutationCallback(
    VaMutationCallbackFn fn, void* ctx) noexcept
{
    ScopedWriteLock lock(*this);
    vaMutationCallback_ = fn;
    vaMutationCtx_ = fn ? ctx : nullptr;
}

void ScarlettResourceAddressRegistry::Clear() noexcept
{
    ScopedWriteLock lock(*this, true);
    totalUnregistered_ += activeEntries_;
    activeEntries_ = 0ull;
    largeSpans_.clear();
    largeMinBase_ = (std::numeric_limits<UINT64>::max)();
    largeMaxEnd_ = 0ull;
    bucketTable_.Clear();
    nativeTable_.Clear();
    // Clear is normally teardown, but a cleanup token may still be alive.
    // Retain those gates until their callbacks return.
    for (auto it = entriesByNative_.begin(); it != entriesByNative_.end();) {
        it->second.entries.clear();
        if (it->second.pendingRetirements || it->second.proxyOwners) ++it;
        else it = entriesByNative_.erase(it);
    }
    entriesByToken_.clear();
    NotifyVaMutationLocked(0ull, 0ull, true);
}

} // namespace pc_compat
