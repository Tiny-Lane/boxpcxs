#include "../../scarlett_resource_registry.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_writable_buffer_tiles.h"
#include "../../memory/scarlett_writable_buffer_use.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../uma_upload/uma_upload_layout.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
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

constexpr bool IsTextureDimension(D3D12_RESOURCE_DIMENSION dim) noexcept
{
    return dim != D3D12_RESOURCE_DIMENSION_UNKNOWN &&
           dim != D3D12_RESOURCE_DIMENSION_BUFFER;
}

// A 3D exact-base redirect reinterprets the source payload through the
// target's logical layout. Without tracked GPU writes proving the target
// native already holds texels written under its own layout, the layouts
// must be explicitly equal. D3D12_TEXTURE_LAYOUT_UNKNOWN on either side is
// treated as different: ResolveScarlettSwizzleMode only infers a mode for
// UNKNOWN descriptors (a policy for new UAV writes, a 4KB_S fallback for
// read-only volumes), so inferred equality is not proof of a shared address
// equation. Non-3D dimensions are unaffected.
bool Is3dLayoutRedirectAdmissible(const D3D12_RESOURCE_DESC& srcDesc,
                                  const D3D12_RESOURCE_DESC& dstDesc,
                                  bool dstGpuWritten) noexcept
{
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) return true;
    if (dstGpuWritten) return true;
    if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) return false;
    if (srcDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN ||
        dstDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        return false;
    }
    const XG_SWIZZLE_MODE srcMode = ResolveScarlettSwizzleMode(srcDesc);
    return srcMode != XG_SWIZZLE_MODE_INVALID &&
        srcMode == ResolveScarlettSwizzleMode(dstDesc);
}

template <typename SlotT>
SlotT* FindFlatSlot(std::vector<SlotT>& slots, size_t mask, UINT64 key, UINT64 emptyKey) noexcept
{
    if (mask == 0u) return nullptr;
    size_t idx = static_cast<size_t>(HashU64(key)) & mask;
    for (;;) {
        SlotT& s = slots[idx];
        if (s.key == key) return &s;
        if (s.key == emptyKey) return nullptr;
        idx = (idx + 1u) & mask;
    }
}

template <typename SlotT>
const SlotT* FindFlatSlot(const std::vector<SlotT>& slots, size_t mask, UINT64 key, UINT64 emptyKey) noexcept
{
    return FindFlatSlot(const_cast<std::vector<SlotT>&>(slots), mask, key, emptyKey);
}

template <typename SlotT>
void RehashFlatTable(
    std::vector<SlotT>& slots, size_t& slotMask, size_t& tombstoneCount,
    size_t newCap, UINT64 emptyKey, UINT64 tombstoneKey)
{
    std::vector<SlotT> next(newCap);
    const size_t mask = newCap - 1u;
    for (const SlotT& s : slots) {
        if (s.key != emptyKey && s.key != tombstoneKey) {
            size_t idx = static_cast<size_t>(HashU64(s.key)) & mask;
            while (next[idx].key != emptyKey) idx = (idx + 1u) & mask;
            next[idx] = s;
        }
    }
    slots.swap(next);
    slotMask = mask;
    tombstoneCount = 0u;
}

template <typename SlotT>
SlotT& ProbeFlatInsertSlot(
    std::vector<SlotT>& slots, size_t& slotMask, size_t activeCount, size_t& tombstoneCount,
    UINT64 key, UINT64 emptyKey, UINT64 tombstoneKey, bool& outFound)
{
    if (slots.empty() || (activeCount + tombstoneCount + 1u) * 2u > slots.size()) {
        size_t newCap = slots.empty() ? 64u : slots.size();
        if (activeCount * 2u >= newCap) newCap *= 2u;
        RehashFlatTable(slots, slotMask, tombstoneCount, newCap, emptyKey, tombstoneKey);
    }
    const size_t mask = slotMask;
    size_t idx = static_cast<size_t>(HashU64(key)) & mask;
    size_t firstTombstone = static_cast<size_t>(-1);
    for (;;) {
        SlotT& s = slots[idx];
        if (s.key == key) {
            outFound = true;
            return s;
        }
        if (s.key == tombstoneKey) {
            if (firstTombstone == static_cast<size_t>(-1)) firstTombstone = idx;
        } else if (s.key == emptyKey) {
            outFound = false;
            return slots[(firstTombstone != static_cast<size_t>(-1)) ? firstTombstone : idx];
        }
        idx = (idx + 1u) & mask;
    }
}

template <typename BucketT, typename VecT, typename Fn>
void ForEachSpanCandidate(const BucketT& smallBucket, const VecT& largeSpans, bool checkLarge, Fn&& fn) noexcept
{
    for (size_t i = 0u; i < smallBucket.count; ++i) fn(smallBucket.items[i]);
    if (checkLarge) {
        for (const auto& item : largeSpans) fn(item);
    }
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
    explicit ScopedWriteLock(
        ScarlettResourceAddressRegistry& reg,
        bool affectsBuffers = false,
        bool affectsTextures = false) noexcept
        : block_(*reg.sync_)
        , buffersMutated_(affectsBuffers)
        , texturesMutated_(affectsTextures)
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
        if (texturesMutated_) {
            block_.textureMutationEpoch.fetch_add(1ull, std::memory_order_release);
        }
    }

    void MarkBuffersMutated() noexcept
    {
        if (!buffersMutated_) {
            buffersMutated_ = true;
            block_.bufferMutationEpoch.fetch_add(1ull, std::memory_order_release);
        }
    }

    void MarkTexturesMutated() noexcept
    {
        if (!texturesMutated_) {
            texturesMutated_ = true;
            block_.textureMutationEpoch.fetch_add(1ull, std::memory_order_release);
        }
    }

    ~ScopedWriteLock() noexcept
    {
        if (texturesMutated_) {
            block_.textureMutationEpoch.fetch_add(1ull, std::memory_order_release);
        }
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
    bool texturesMutated_ = false;
};

// Unified thread-local POD cache (2-way set-associative, trivially destructible, zero COM refs).
struct ScarlettResourceAddressRegistry::ThreadLocalCache {
    static constexpr size_t kTlSetCount = 128u;
    static constexpr size_t kTlSetMask = kTlSetCount - 1u;
    static constexpr size_t kTlTokenSetCount = 64u;
    static constexpr size_t kTlTokenSetMask = kTlTokenSetCount - 1u;

    static constexpr UINT8 kEpochGlobal = 0u;
    static constexpr UINT8 kEpochBuffer = 1u;
    static constexpr UINT8 kEpochTexture = 2u;

    struct EpochTriplet {
        UINT64 global = 0ull;
        UINT64 buffer = 0ull;
        UINT64 texture = 0ull;

        [[nodiscard]] static EpochTriplet Load(const StripeBlock& block, std::memory_order order) noexcept
        {
            return EpochTriplet{
                block.mutationEpoch.load(order),
                block.bufferMutationEpoch.load(order),
                block.textureMutationEpoch.load(order),
            };
        }

        [[nodiscard]] UINT64 ForKind(UINT8 kind) const noexcept
        {
            switch (kind) {
            case kEpochBuffer: return buffer;
            case kEpochTexture: return texture;
            default: return global;
            }
        }

        [[nodiscard]] bool Matches(UINT8 kind, UINT64 cachedEpoch) const noexcept
        {
            const UINT64 cur = ForKind(kind);
            return (cur & 1ull) == 0ull && cachedEpoch == cur;
        }
    };

    [[nodiscard]] static UINT8 AddrEpochKind(
        D3D12_RESOURCE_DIMENSION preferredDimension,
        const Entry* entry,
        bool exactBase) noexcept
    {
        // Only an exact-base match of the requested dimension is immune to
        // cross-dimension registrations (interval/fallback/negative hits could be
        // superseded by a new exact-base registration in the other dimension).
        if (!entry || !exactBase) {
            return kEpochGlobal;
        }
        if (preferredDimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            entry->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            entry->scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            return kEpochBuffer;
        }
        if (IsTextureDimension(preferredDimension) &&
            entry->desc.Dimension == preferredDimension &&
            IsTextureDimension(entry->scarlettDesc.Dimension)) {
            return kEpochTexture;
        }
        return kEpochGlobal;
    }

    [[nodiscard]] static UINT8 NativeEpochKind(const Entry* entry) noexcept
    {
        if (!entry) {
            return kEpochGlobal;
        }
        if (entry->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            entry->scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            return kEpochBuffer;
        }
        if (IsTextureDimension(entry->desc.Dimension) &&
            IsTextureDimension(entry->scarlettDesc.Dimension)) {
            return kEpochTexture;
        }
        return kEpochGlobal;
    }

    struct TlAddrSlot {
        UINT64 registryId = 0ull;
        UINT64 epoch = 0ull;
        UINT64 address = 0ull;
        UINT64 offset = 0ull;
        const Entry* entry = nullptr;
        D3D12_RESOURCE_DIMENSION preferredDimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
        bool exactBase = false;
        UINT8 referenceFlags = 0u;
        UINT8 epochKind = kEpochGlobal;
    };
    struct TlAddrSet {
        TlAddrSlot ways[2]{};
        UINT8 nextVictim = 0u;
    };

    struct TlNativeSlot {
        UINT64 registryId = 0ull;
        UINT64 epoch = 0ull;
        const ID3D12Resource* native = nullptr;
        const Entry* entry = nullptr;
        UINT8 epochKind = kEpochGlobal;
    };
    struct TlNativeSet {
        TlNativeSlot ways[2]{};
        UINT8 nextVictim = 0u;
    };

    struct TlMetaTag {
        UINT64 registryId = 0ull;
        UINT64 epoch = 0ull;
        UINT64 address = 0ull;
        UINT32 preferredDimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
        bool found = false;
        UINT8 nextVictim = 0u;
        UINT8 epochKind = kEpochGlobal;
        UINT8 pad = 0u;
    };
    static_assert(sizeof(TlMetaTag) == 32u,
                  "TlMetaTag must be 32 bytes so 2 ways fill one 64-byte cache line");
    struct TlMetaTagSet {
        TlMetaTag ways[2]{};
    };
    static_assert(sizeof(TlMetaTagSet) == 64u,
                  "TlMetaTagSet must be exactly one 64-byte cache line");

    struct TlNativeMetaTag {
        UINT64 registryId = 0ull;
        UINT64 epoch = 0ull;
        const ID3D12Resource* native = nullptr;
        bool found = false;
        UINT8 nextVictim = 0u;
        UINT8 epochKind = kEpochGlobal;
        UINT8 pad[5]{};
    };
    static_assert(sizeof(TlNativeMetaTag) == 32u,
                  "TlNativeMetaTag must be 32 bytes so 2 ways fill one 64-byte cache line");
    struct TlNativeMetaTagSet {
        TlNativeMetaTag ways[2]{};
    };
    static_assert(sizeof(TlNativeMetaTagSet) == 64u,
                  "TlNativeMetaTagSet must be exactly one 64-byte cache line");

    // Multi-binding (native, token) positive TLS cache for projected WritableBufferFamily lookups.
    struct TlTokenTag {
        UINT64 registryId = 0ull;
        UINT64 epoch = 0ull;
        const ID3D12Resource* native = nullptr;
        UINT64 token = 0ull;
        UINT8 epochKind = kEpochGlobal;
        UINT8 nextVictim = 0u;
        UINT8 pad[6]{};
    };
    struct TlTokenTagSet {
        TlTokenTag ways[2]{};
    };
    struct TlMetaPayloadSet {
        SpanMetadata metas[2]{};
    };

    std::array<TlMetaTagSet, kTlSetCount> metaTags{};
    std::array<TlNativeMetaTagSet, kTlSetCount> nativeMetaTags{};
    std::array<TlTokenTagSet, kTlTokenSetCount> tokenTags{};
    std::array<TlAddrSet, kTlSetCount> addrSets{};
    std::array<TlNativeSet, kTlSetCount> nativeSets{};
    std::array<TlMetaPayloadSet, kTlSetCount> metaPayloads{};
    std::array<TlMetaPayloadSet, kTlSetCount> nativeMetaPayloads{};
    std::array<TlMetaPayloadSet, kTlTokenSetCount> tokenPayloads{};
    UINT32 stripeIdxPlusOne = 0u;

    static ThreadLocalCache* TryGet() noexcept
    {
        static_assert(std::is_trivially_destructible_v<ThreadLocalCache>,
                      "ThreadLocalCache must remain trivially destructible");
        // Allocate lazily on heap (8 B in .tls$ instead of ~145 KiB/thread) so
        // non-recording OS/driver/worker threads pay zero .tls$ commit overhead.
        static thread_local std::unique_ptr<ThreadLocalCache> s_tl;
        if (!s_tl) [[unlikely]] {
            s_tl.reset(new (std::nothrow) ThreadLocalCache{});
        }
        return s_tl.get();
    }

    static UINT32 ThreadStripeIndex() noexcept
    {
        static thread_local UINT32 s_stripeIdxPlusOne = 0u;
        if (s_stripeIdxPlusOne == 0u) [[unlikely]] {
            s_stripeIdxPlusOne = (NextStripeIndex() & kReadLockStripeMask) + 1u;
        }
        return s_stripeIdxPlusOne - 1u;
    }

    static UINT32 GetStripeIndex(ThreadLocalCache* tl) noexcept
    {
        if (tl) {
            if (tl->stripeIdxPlusOne == 0u) [[unlikely]] tl->stripeIdxPlusOne = ThreadStripeIndex() + 1u;
            return tl->stripeIdxPlusOne - 1u;
        }
        return ThreadStripeIndex();
    }

    template <typename WayT>
    static size_t PickTwoWayVictim(
        WayT (&ways)[2], UINT8& nextVictim, UINT64 registryId, const EpochTriplet& epochs) noexcept
    {
        size_t victim = nextVictim & 1u;
        for (size_t w = 0u; w < 2u; ++w) {
            if (ways[w].registryId != registryId || !epochs.Matches(ways[w].epochKind, ways[w].epoch)) {
                victim = w;
                break;
            }
        }
        nextVictim = static_cast<UINT8>(victim ^ 1u);
        return victim;
    }

    static size_t AddrSetIndex(UINT64 address, D3D12_RESOURCE_DIMENSION prefDim) noexcept
    {
        return static_cast<size_t>(HashU64(address ^ (static_cast<UINT64>(prefDim) << 48u))) & kTlSetMask;
    }

    static size_t NativeSetIndex(const ID3D12Resource* native) noexcept
    {
        return static_cast<size_t>(HashU64(static_cast<UINT64>(reinterpret_cast<uintptr_t>(native)))) & kTlSetMask;
    }

    static size_t TokenSetIndex(const ID3D12Resource* native, UINT64 token) noexcept
    {
        const UINT64 key =
            static_cast<UINT64>(reinterpret_cast<uintptr_t>(native)) ^ (token * 0x9E3779B97F4A7C15ull);
        return static_cast<size_t>(HashU64(key)) & kTlTokenSetMask;
    }

    static UINT8 ResolveReferenceFlags(const ResolveOptions& options) noexcept
    {
        return static_cast<UINT8>((options.includeProxy ? 1u : 0u) | (options.includeNative ? 2u : 0u));
    }

    static TlAddrSlot* LookupTlAddrInSet(
        TlAddrSet& set, UINT64 registryId, const EpochTriplet& epochs,
        UINT64 address, const ResolveOptions& options) noexcept
    {
        const UINT8 referenceFlags = ResolveReferenceFlags(options);
        for (auto& s : set.ways) {
            if (s.registryId == registryId && epochs.Matches(s.epochKind, s.epoch) &&
                s.address == address && s.preferredDimension == options.preferredDimension &&
                s.referenceFlags == referenceFlags) return &s;
        }
        return nullptr;
    }

    static void StoreTlAddrInSet(
        TlAddrSet& set, UINT64 registryId, const EpochTriplet& epochs, UINT8 epochKind,
        UINT64 address, const ResolveOptions& options,
        const Entry* entry, UINT64 offset, bool exactBase) noexcept
    {
        const size_t victim = PickTwoWayVictim(set.ways, set.nextVictim, registryId, epochs);
        set.ways[victim] = {registryId, epochs.ForKind(epochKind), address, offset, entry,
                           options.preferredDimension, exactBase, ResolveReferenceFlags(options), epochKind};
    }

    static TlNativeSlot* LookupTlNativeInSet(
        TlNativeSet& set, UINT64 registryId, const EpochTriplet& epochs,
        const ID3D12Resource* native) noexcept
    {
        for (auto& s : set.ways) {
            if (s.registryId == registryId && epochs.Matches(s.epochKind, s.epoch) &&
                s.native == native) return &s;
        }
        return nullptr;
    }

    static void StoreTlNativeInSet(
        TlNativeSet& set, UINT64 registryId, const EpochTriplet& epochs, UINT8 epochKind,
        const ID3D12Resource* native, const Entry* entry) noexcept
    {
        const size_t victim = PickTwoWayVictim(set.ways, set.nextVictim, registryId, epochs);
        set.ways[victim] = {registryId, epochs.ForKind(epochKind), native, entry, epochKind};
    }

    static int LookupTlMetaWay(
        const TlMetaTagSet& tagSet, UINT64 registryId, const EpochTriplet& epochs,
        UINT64 address, D3D12_RESOURCE_DIMENSION prefDim) noexcept
    {
        const UINT32 dim = static_cast<UINT32>(prefDim);
        for (size_t w = 0u; w < 2u; ++w) {
            const TlMetaTag& s = tagSet.ways[w];
            if (s.registryId == registryId && epochs.Matches(s.epochKind, s.epoch) &&
                s.address == address && s.preferredDimension == dim) return static_cast<int>(w);
        }
        return -1;
    }

    static void StoreTlMeta(
        TlMetaTagSet& tagSet, TlMetaPayloadSet& payloadSet,
        UINT64 registryId, const EpochTriplet& epochs, UINT8 epochKind, UINT64 address,
        D3D12_RESOURCE_DIMENSION prefDim, const SpanMetadata* meta) noexcept
    {
        const size_t victim = PickTwoWayVictim(tagSet.ways, tagSet.ways[0].nextVictim, registryId, epochs);
        TlMetaTag& s = tagSet.ways[victim];
        s.registryId = registryId;
        s.epoch = epochs.ForKind(epochKind);
        s.address = address;
        s.preferredDimension = static_cast<UINT32>(prefDim);
        s.found = (meta != nullptr);
        s.epochKind = epochKind;
        if (meta) payloadSet.metas[victim] = *meta;
    }

    static int LookupTlNativeMetaWay(
        const TlNativeMetaTagSet& tagSet, UINT64 registryId,
        const EpochTriplet& epochs, const ID3D12Resource* native) noexcept
    {
        for (size_t w = 0u; w < 2u; ++w) {
            const TlNativeMetaTag& s = tagSet.ways[w];
            if (s.registryId == registryId && epochs.Matches(s.epochKind, s.epoch) &&
                s.native == native) return static_cast<int>(w);
        }
        return -1;
    }

    static void StoreTlNativeMeta(
        TlNativeMetaTagSet& tagSet, TlMetaPayloadSet& payloadSet,
        UINT64 registryId, const EpochTriplet& epochs, UINT8 epochKind, const ID3D12Resource* native,
        const SpanMetadata* meta) noexcept
    {
        const size_t victim = PickTwoWayVictim(tagSet.ways, tagSet.ways[0].nextVictim, registryId, epochs);
        TlNativeMetaTag& s = tagSet.ways[victim];
        s.registryId = registryId;
        s.epoch = epochs.ForKind(epochKind);
        s.native = native;
        s.found = (meta != nullptr);
        s.epochKind = epochKind;
        if (meta) payloadSet.metas[victim] = *meta;
    }

    static int LookupTlTokenWay(
        const TlTokenTagSet& tagSet, UINT64 registryId, const EpochTriplet& epochs,
        const ID3D12Resource* native, UINT64 token) noexcept
    {
        for (size_t w = 0u; w < 2u; ++w) {
            const TlTokenTag& s = tagSet.ways[w];
            if (s.registryId == registryId && epochs.Matches(s.epochKind, s.epoch) &&
                s.native == native && s.token == token) return static_cast<int>(w);
        }
        return -1;
    }

    static void StoreTlToken(
        TlTokenTagSet& tagSet, TlMetaPayloadSet& payloadSet,
        UINT64 registryId, const EpochTriplet& epochs, UINT8 epochKind,
        const ID3D12Resource* native, UINT64 token, const SpanMetadata& meta) noexcept
    {
        const size_t victim = PickTwoWayVictim(tagSet.ways, tagSet.ways[0].nextVictim, registryId, epochs);
        TlTokenTag& s = tagSet.ways[victim];
        s.registryId = registryId;
        s.epoch = epochs.ForKind(epochKind);
        s.native = native;
        s.token = token;
        s.epochKind = epochKind;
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

    [[nodiscard]] const SpanItem* PickBest(UINT64& outOffset, bool& outExact) const noexcept
    {
        if (exactPref) { outOffset = 0ull; outExact = true; return exactPref; }
        if (exactFall) { outOffset = 0ull; outExact = true; return exactFall; }
        if (intPref) { outOffset = intPrefOffset; outExact = false; return intPref; }
        if (intFall) { outOffset = intFallOffset; outExact = false; return intFall; }
        return nullptr;
    }

    static Registration RegisterCommon(
        ScarlettResourceAddressRegistry& reg,
        UINT64 baseAddress, UINT64 backingBytes, ID3D12Resource* native,
        const D3D12_RESOURCE_DESC& desc, const D3D12_RESOURCE_DESC* scarlettDesc,
        ID3D12Resource* proxy, TryAddRefProxyFn tryAddRefProxy, bool retainProxyOwner,
        std::optional<UINT64> projectedBase = std::nullopt) noexcept
    {
        // Explicit projections preserve their logical interval even at native offset zero.
        const UINT64 effectiveBytes = projectedBase ? backingBytes : ComputeEffectiveSpan(desc, backingBytes);
        try {
            std::shared_ptr<ScarlettResourceAddressRegistry> self = reg.shared_from_this();
            const bool isBuffer = (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ||
                (scarlettDesc != nullptr && scarlettDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
            const bool isTexture = IsTextureDimension(desc.Dimension);
            ScopedWriteLock lock(reg, isBuffer, isTexture || !isBuffer);
            // Never wait for a cleanup callback while holding an outer device lock.
            if (native) {
                if (const auto it = reg.entriesByNative_.find(native);
                    it != reg.entriesByNative_.end() && it->second.pendingRetirements) return {};
            }
            const UINT64 token = ++reg.nextToken_;
            auto [tokenIt, inserted] = reg.entriesByToken_.emplace(
                token,
                Entry{token, baseAddress, effectiveBytes, native, proxy, tryAddRefProxy,
                      desc, scarlettDesc ? *scarlettDesc : desc, projectedBase.value_or(0ull),
                      projectedBase.has_value(), native && retainProxyOwner});
            if (!inserted) return {};
            Entry* entryPtr = &tokenIt->second;
            const SpanItem spanItem = MakeSpanItem(*entryPtr);
            bool addedTokenTable = false;
            bool addedNative = false;
            bool addedNativeTable = false;
            bool addedLargeSpan = false;
            bool addedBuckets = false;
            bool addedExactBaseTex = false;
            bool addedLargeTex = false;
            try {
                reg.tokenTable_.Upsert(token, entryPtr);
                addedTokenTable = true;
                if (native) {
                    auto& vec = reg.entriesByNative_[native].entries;
                    vec.push_back(entryPtr);
                    addedNative = true;
                    reg.nativeTable_.Upsert(native, entryPtr, static_cast<UINT32>(vec.size()));
                    addedNativeTable = true;
                }
                if (effectiveBytes > kLargeEntryThresholdBytes) {
                    reg.largeSpans_.push_back(spanItem);
                    addedLargeSpan = true;
                    if (isTexture) {
                        reg.largeTextures_.push_back(spanItem);
                        addedLargeTex = true;
                    }
                    reg.UpdateLargeBoundsOnInsertLocked(spanItem);
                } else {
                    reg.InsertIntoBucketsLocked(spanItem);
                    addedBuckets = true;
                }
                if (isTexture && baseAddress < FlatBucketTable::kTombstoneKey) {
                    reg.exactBaseTextures_.PushItem(baseAddress, spanItem);
                    addedExactBaseTex = true;
                }
            } catch (...) {
                if (addedExactBaseTex) {
                    reg.exactBaseTextures_.EraseEntry(baseAddress, entryPtr);
                }
                if (addedLargeTex) {
                    reg.largeTextures_.pop_back();
                }
                if (addedLargeSpan) {
                    reg.largeSpans_.pop_back();
                    reg.RecomputeLargeBoundsLocked();
                }
                if (addedBuckets) {
                    reg.RemoveFromBucketsLocked(entryPtr, effectiveBytes);
                }
                if (native) {
                    if (addedNative) {
                        EraseEntryPtrPreserveOrderLocked(reg.entriesByNative_, native, entryPtr);
                    } else {
                        EraseIfEmptyLocked(reg.entriesByNative_, native);
                    }
                    if (addedNativeTable) {
                        const auto nit = reg.entriesByNative_.find(native);
                        if (nit != reg.entriesByNative_.end() && !nit->second.entries.empty()) {
                            reg.nativeTable_.UpdateExisting(
                                native, nit->second.entries.back(),
                                static_cast<UINT32>(nit->second.entries.size()));
                        } else {
                            reg.nativeTable_.Erase(native);
                        }
                    }
                }
                if (addedTokenTable) {
                    reg.tokenTable_.Erase(token);
                }
                reg.entriesByToken_.erase(tokenIt);
                throw;
            }
            if (native && desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && effectiveBytes > 0ull) {
                reg.NoteNativeBufferInsertedLocked(baseAddress, effectiveBytes);
            }
            if (addedExactBaseTex) {
                reg.NoteExactBaseTextureInsertedLocked(baseAddress);
            }
            if (native && retainProxyOwner) ++reg.entriesByNative_.find(native)->second.proxyOwners;
            ++reg.activeEntries_;
            ++reg.totalRegistered_;
            // Textures only ever match at exact base address in DecodeTextureSrv /
            // DecodePendingRawUavSnapshot; pass span=1 so large RT/texture footprints do
            // not falsely overlap unrelated buffer VAs inside pendingRawVaSpans_.
            reg.NotifyVaMutationLocked(baseAddress, isTexture ? 1ull : effectiveBytes, false);
            return Registration(std::move(self), baseAddress, token);
        } catch (...) {
            return {};
        }
    }
};

// ---------------------------------------------------------------------------
// FlatBucketTable & FlatNativeTable
// ---------------------------------------------------------------------------

void ScarlettResourceAddressRegistry::FlatBucketTable::Clear() noexcept
{
    for (Slot& s : slots_) {
        delete[] s.items;
        s = Slot{};
    }
    activeCount_ = 0u;
    tombstoneCount_ = 0u;
}

ScarlettResourceAddressRegistry::FlatBucketTable::~FlatBucketTable() noexcept { Clear(); }

ScarlettResourceAddressRegistry::BucketView
ScarlettResourceAddressRegistry::FlatBucketTable::Find(UINT64 key) const noexcept
{
    const Slot* s = FindFlatSlot(slots_, slotMask_, key, kEmptyKey);
    return s ? BucketView{s->items, s->count} : BucketView{};
}

void ScarlettResourceAddressRegistry::FlatBucketTable::AppendToSlot(Slot& s, const SpanItem& item)
{
    if (s.count == s.capacity) {
        const UINT32 newCap = (s.capacity < 4u) ? 4u : (s.capacity * 2u);
        auto* next = new SpanItem[newCap];
        for (UINT32 i = 0u; i < s.count; ++i) next[i] = s.items[i];
        delete[] s.items;
        s.items = next;
        s.capacity = newCap;
    }
    s.items[s.count++] = item;
}

void ScarlettResourceAddressRegistry::FlatBucketTable::Rehash(size_t newCap)
{
    RehashFlatTable(slots_, slotMask_, tombstoneCount_, newCap, kEmptyKey, kTombstoneKey);
}

void ScarlettResourceAddressRegistry::FlatBucketTable::PushItem(UINT64 key, const SpanItem& item)
{
    bool found = false;
    Slot& s = ProbeFlatInsertSlot(
        slots_, slotMask_, activeCount_, tombstoneCount_, key, kEmptyKey, kTombstoneKey, found);
    if (found) {
        AppendToSlot(s, item);
        return;
    }
    auto* buf = new SpanItem[2u];
    buf[0] = item;
    if (s.key == kTombstoneKey && tombstoneCount_ > 0u) --tombstoneCount_;
    s.key = key;
    s.items = buf;
    s.count = 1u;
    s.capacity = 2u;
    ++activeCount_;
}

void ScarlettResourceAddressRegistry::FlatBucketTable::EraseEntry(UINT64 key, const Entry* entryPtr) noexcept
{
    Slot* s = FindFlatSlot(slots_, slotMask_, key, kEmptyKey);
    if (!s) return;
    for (UINT32 i = 0u; i < s->count; ++i) {
        if (s->items[i].entry == entryPtr) {
            s->items[i] = s->items[--s->count];
            break;
        }
    }
    if (s->count == 0u) {
        delete[] s->items;
        s->items = nullptr;
        s->capacity = 0u;
        s->key = kTombstoneKey;
        if (activeCount_ > 0u) --activeCount_;
        ++tombstoneCount_;
    }
}

void ScarlettResourceAddressRegistry::FlatBucketTable::UpdateEntryTokenAndDim(
    UINT64 key, const Entry* entryPtr, UINT64 newTokenAndDim) noexcept
{
    Slot* s = FindFlatSlot(slots_, slotMask_, key, kEmptyKey);
    if (!s) return;
    for (UINT32 i = 0u; i < s->count; ++i) {
        if (s->items[i].entry == entryPtr) {
            s->items[i].tokenAndDim = newTokenAndDim;
            return;
        }
    }
}

void ScarlettResourceAddressRegistry::FlatBucketTable::UpdateEntryBytes(
    UINT64 key, const Entry* entryPtr, UINT64 bytes) noexcept
{
    Slot* slot = FindFlatSlot(slots_, slotMask_, key, kEmptyKey);
    if (!slot) return;
    for (UINT32 i = 0u; i < slot->count; ++i) {
        if (slot->items[i].entry == entryPtr) {
            slot->items[i].backingBytes = bytes;
            return;
        }
    }
}

ScarlettResourceAddressRegistry::FlatNativeTable::LookupResult
ScarlettResourceAddressRegistry::FlatNativeTable::Find(const ID3D12Resource* native) const noexcept
{
    if (!native) return {};
    const Slot* s = FindFlatSlot(
        slots_, slotMask_, static_cast<UINT64>(reinterpret_cast<uintptr_t>(native)), kEmptyKey);
    return s ? LookupResult{s->latest, s->bindingCount} : LookupResult{};
}

void ScarlettResourceAddressRegistry::FlatNativeTable::Rehash(size_t newCap)
{
    RehashFlatTable(slots_, slotMask_, tombstoneCount_, newCap, kEmptyKey, kTombstoneKey);
}

void ScarlettResourceAddressRegistry::FlatNativeTable::Upsert(
    const ID3D12Resource* native, const Entry* latest, UINT32 bindingCount)
{
    const UINT64 key = static_cast<UINT64>(reinterpret_cast<uintptr_t>(native));
    bool found = false;
    Slot& s = ProbeFlatInsertSlot(
        slots_, slotMask_, activeCount_, tombstoneCount_, key, kEmptyKey, kTombstoneKey, found);
    if (found) {
        s.latest = latest;
        s.bindingCount = bindingCount;
        return;
    }
    if (s.key == kTombstoneKey && tombstoneCount_ > 0u) --tombstoneCount_;
    s.key = key;
    s.latest = latest;
    s.bindingCount = bindingCount;
    ++activeCount_;
}

void ScarlettResourceAddressRegistry::FlatNativeTable::UpdateExisting(
    const ID3D12Resource* native, const Entry* latest, UINT32 bindingCount) noexcept
{
    if (!native) return;
    if (Slot* s = FindFlatSlot(
            slots_, slotMask_, static_cast<UINT64>(reinterpret_cast<uintptr_t>(native)), kEmptyKey)) {
        s->latest = latest;
        s->bindingCount = bindingCount;
    }
}

void ScarlettResourceAddressRegistry::FlatNativeTable::Erase(const ID3D12Resource* native) noexcept
{
    if (!native) return;
    if (Slot* s = FindFlatSlot(
            slots_, slotMask_, static_cast<UINT64>(reinterpret_cast<uintptr_t>(native)), kEmptyKey)) {
        s->key = kTombstoneKey;
        s->latest = nullptr;
        s->bindingCount = 0u;
        if (activeCount_ > 0u) --activeCount_;
        ++tombstoneCount_;
    }
}

void ScarlettResourceAddressRegistry::FlatNativeTable::Clear() noexcept
{
    for (Slot& s : slots_) s = Slot{};
    activeCount_ = 0u;
    tombstoneCount_ = 0u;
}

const ScarlettResourceAddressRegistry::Entry*
ScarlettResourceAddressRegistry::FlatTokenTable::Find(UINT64 token) const noexcept
{
    if (token == kEmptyKey || token == kTombstoneKey) return nullptr;
    const Slot* s = FindFlatSlot(slots_, slotMask_, token, kEmptyKey);
    return s ? s->entry : nullptr;
}

void ScarlettResourceAddressRegistry::FlatTokenTable::Rehash(size_t newCap)
{
    RehashFlatTable(slots_, slotMask_, tombstoneCount_, newCap, kEmptyKey, kTombstoneKey);
}

void ScarlettResourceAddressRegistry::FlatTokenTable::Upsert(UINT64 token, const Entry* entry)
{
    if (token == kEmptyKey || token == kTombstoneKey) return;
    bool found = false;
    Slot& s = ProbeFlatInsertSlot(
        slots_, slotMask_, activeCount_, tombstoneCount_, token, kEmptyKey, kTombstoneKey, found);
    if (found) {
        s.entry = entry;
        return;
    }
    if (s.key == kTombstoneKey && tombstoneCount_ > 0u) --tombstoneCount_;
    s.key = token;
    s.entry = entry;
    ++activeCount_;
}

void ScarlettResourceAddressRegistry::FlatTokenTable::Erase(UINT64 token) noexcept
{
    if (token == kEmptyKey || token == kTombstoneKey) return;
    if (Slot* s = FindFlatSlot(slots_, slotMask_, token, kEmptyKey)) {
        s->key = kTombstoneKey;
        s->entry = nullptr;
        if (activeCount_ > 0u) --activeCount_;
        ++tombstoneCount_;
    }
}

void ScarlettResourceAddressRegistry::FlatTokenTable::Clear() noexcept
{
    for (Slot& s : slots_) s = Slot{};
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
    if (item.baseAddress < largeMinBase_) largeMinBase_ = item.baseAddress;
    const UINT64 end = ComputeClampedEnd(item.baseAddress, item.backingBytes);
    if (end > largeMaxEnd_) largeMaxEnd_ = end;
}

void ScarlettResourceAddressRegistry::RecomputeLargeBoundsLocked() noexcept
{
    largeMinBase_ = (std::numeric_limits<UINT64>::max)();
    largeMaxEnd_ = 0ull;
    for (const SpanItem& item : largeSpans_) UpdateLargeBoundsOnInsertLocked(item);
}

void ScarlettResourceAddressRegistry::NoteNativeBufferInsertedLocked(
    UINT64 baseAddress, UINT64 backingBytes) noexcept
{
    if (backingBytes == 0ull) return;
    ++activeNativeBufCount_;
    if (baseAddress < bufMinBase_) bufMinBase_ = baseAddress;
    const UINT64 end = ComputeClampedEnd(baseAddress, backingBytes);
    if (end > bufMaxEnd_) bufMaxEnd_ = end;
    sync_->bufBounds.PublishLocked(activeNativeBufCount_, bufMinBase_, bufMaxEnd_);
}

void ScarlettResourceAddressRegistry::NoteNativeBufferRemovedLocked(
    UINT64 baseAddress, UINT64 backingBytes) noexcept
{
    if (activeNativeBufCount_ == 0ull) return;
    --activeNativeBufCount_;
    if (activeNativeBufCount_ == 0ull) {
        bufMinBase_ = (std::numeric_limits<UINT64>::max)();
        bufMaxEnd_ = 0ull;
        sync_->bufBounds.PublishLocked(0ull, bufMinBase_, 0ull);
        return;
    }
    const UINT64 end = ComputeClampedEnd(baseAddress, backingBytes);
    if (baseAddress == bufMinBase_ || end == bufMaxEnd_) {
        RecomputeNativeBufferBoundsLocked();
    } else {
        sync_->bufBounds.PublishLocked(activeNativeBufCount_, bufMinBase_, bufMaxEnd_);
    }
}

void ScarlettResourceAddressRegistry::RecomputeNativeBufferBoundsLocked() noexcept
{
    UINT64 count = 0ull;
    UINT64 mn = (std::numeric_limits<UINT64>::max)();
    UINT64 mx = 0ull;
    for (const auto& [tok, e] : entriesByToken_) {
        if (e.native != nullptr && e.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            e.backingBytes > 0ull) {
            ++count;
            if (e.baseAddress < mn) mn = e.baseAddress;
            const UINT64 end = ComputeClampedEnd(e.baseAddress, e.backingBytes);
            if (end > mx) mx = end;
        }
    }
    activeNativeBufCount_ = count;
    bufMinBase_ = mn;
    bufMaxEnd_ = mx;
    sync_->bufBounds.PublishLocked(count, mn, mx);
}

void ScarlettResourceAddressRegistry::NoteExactBaseTextureInsertedLocked(UINT64 baseAddress) noexcept
{
    ++activeExactTexCount_;
    if (baseAddress < exactTexMinBase_) exactTexMinBase_ = baseAddress;
    if (baseAddress > exactTexMaxBase_) exactTexMaxBase_ = baseAddress;
    sync_->exactTexBounds.PublishLocked(activeExactTexCount_, exactTexMinBase_, exactTexMaxBase_);
}

void ScarlettResourceAddressRegistry::NoteExactBaseTextureRemovedLocked(UINT64 baseAddress) noexcept
{
    if (activeExactTexCount_ == 0ull) return;
    --activeExactTexCount_;
    if (activeExactTexCount_ == 0ull) {
        exactTexMinBase_ = (std::numeric_limits<UINT64>::max)();
        exactTexMaxBase_ = 0ull;
        sync_->exactTexBounds.PublishLocked(0ull, exactTexMinBase_, 0ull);
        return;
    }
    if (baseAddress == exactTexMinBase_ || baseAddress == exactTexMaxBase_) {
        RecomputeExactBaseTextureBoundsLocked();
    } else {
        sync_->exactTexBounds.PublishLocked(activeExactTexCount_, exactTexMinBase_, exactTexMaxBase_);
    }
}

void ScarlettResourceAddressRegistry::RecomputeExactBaseTextureBoundsLocked() noexcept
{
    UINT64 count = 0ull;
    UINT64 mn = (std::numeric_limits<UINT64>::max)();
    UINT64 mx = 0ull;
    for (const auto& [tok, e] : entriesByToken_) {
        if (IsTextureDimension(e.desc.Dimension) && e.baseAddress < FlatBucketTable::kTombstoneKey) {
            ++count;
            if (e.baseAddress < mn) mn = e.baseAddress;
            if (e.baseAddress > mx) mx = e.baseAddress;
        }
    }
    activeExactTexCount_ = count;
    exactTexMinBase_ = mn;
    exactTexMaxBase_ = mx;
    sync_->exactTexBounds.PublishLocked(count, mn, mx);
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
            if (currentBucket == lastBucket) break;
        }
    } catch (...) {
        for (UINT64 b = firstBucket;; ++b) {
            EraseFromSingleBucketLocked(b, item.entry);
            if (b == currentBucket) break;
        }
        throw;
    }
}

void ScarlettResourceAddressRegistry::RemoveFromBucketsLocked(const Entry* entryPtr, UINT64 bytes) noexcept
{
    const auto [firstBucket, lastBucket] = BucketRangeFor(entryPtr->baseAddress, bytes);
    for (UINT64 b = firstBucket;; ++b) {
        EraseFromSingleBucketLocked(b, entryPtr);
        if (b == lastBucket) break;
    }
}

void ScarlettResourceAddressRegistry::TrimBufferSpanLocked(Entry& entry, UINT64 logicalBytes) noexcept
{
    const UINT64 oldBytes = entry.backingBytes;
    if (oldBytes == logicalBytes) return;
    if (oldBytes > kLargeEntryThresholdBytes) {
        const auto span = std::find_if(largeSpans_.begin(), largeSpans_.end(),
            [&](const SpanItem& item) { return item.entry == &entry; });
        if (span != largeSpans_.end()) {
            if (logicalBytes > kLargeEntryThresholdBytes) {
                span->backingBytes = logicalBytes;
            } else {
                // The narrower bucket entries were prepared before publication.
                *span = largeSpans_.back();
                largeSpans_.pop_back();
            }
            RecomputeLargeBoundsLocked();
        }
    } else {
        const auto [firstBucket, oldLastBucket] = BucketRangeFor(entry.baseAddress, oldBytes);
        const auto lastBucket = BucketRangeFor(entry.baseAddress, logicalBytes).second;
        for (UINT64 bucket = firstBucket; bucket <= oldLastBucket; ++bucket) {
            if (bucket <= lastBucket) {
                bucketTable_.UpdateEntryBytes(bucket, &entry, logicalBytes);
            } else {
                EraseFromSingleBucketLocked(bucket, &entry);
            }
        }
    }
    entry.backingBytes = logicalBytes;
}

void ScarlettResourceAddressRegistry::UpdateEntryDimensionLocked(
    const Entry& entry, D3D12_RESOURCE_DIMENSION prevDim) noexcept
{
    const UINT64 newTokenAndDim = (entry.token << 8u) | (static_cast<UINT64>(entry.desc.Dimension) & 0xFFull);
    const bool wasTex = IsTextureDimension(prevDim);
    const bool nowTex = IsTextureDimension(entry.desc.Dimension);
    const bool isLarge = entry.backingBytes > kLargeEntryThresholdBytes;
    if (isLarge) {
        for (SpanItem& item : largeSpans_) {
            if (item.entry == &entry) { item.tokenAndDim = newTokenAndDim; break; }
        }
        if (wasTex && !nowTex) {
            for (size_t i = 0u; i < largeTextures_.size(); ++i) {
                if (largeTextures_[i].entry == &entry) {
                    largeTextures_[i] = largeTextures_.back();
                    largeTextures_.pop_back();
                    break;
                }
            }
        } else if (!wasTex && nowTex) {
            try { largeTextures_.push_back(MakeSpanItem(entry)); } catch (...) {}
        } else if (wasTex && nowTex) {
            for (SpanItem& item : largeTextures_) {
                if (item.entry == &entry) { item.tokenAndDim = newTokenAndDim; break; }
            }
        }
    } else {
        const auto [firstBucket, lastBucket] = BucketRangeFor(entry.baseAddress, entry.backingBytes);
        for (UINT64 b = firstBucket;; ++b) {
            bucketTable_.UpdateEntryTokenAndDim(b, &entry, newTokenAndDim);
            if (b == lastBucket) break;
        }
    }
    if (entry.baseAddress < FlatBucketTable::kTombstoneKey) {
        if (wasTex && !nowTex) {
            exactBaseTextures_.EraseEntry(entry.baseAddress, &entry);
            RecomputeExactBaseTextureBoundsLocked();
        } else if (!wasTex && nowTex) {
            try {
                exactBaseTextures_.PushItem(entry.baseAddress, MakeSpanItem(entry));
                NoteExactBaseTextureInsertedLocked(entry.baseAddress);
            } catch (...) {}
        } else if (wasTex && nowTex) {
            exactBaseTextures_.UpdateEntryTokenAndDim(entry.baseAddress, &entry, newTokenAndDim);
        }
    }
}

void ScarlettResourceAddressRegistry::FillSpanMetadata(
    const Entry& entry, UINT64 offset, bool exactBase, SpanMetadata& out) noexcept
{
    out = SpanMetadata{
        entry.baseAddress, entry.backingBytes, offset, entry.token,
        static_cast<UINT64>(reinterpret_cast<uintptr_t>(entry.native)),
        static_cast<UINT64>(reinterpret_cast<uintptr_t>(entry.proxy)),
        entry.desc, entry.scarlettDesc, exactBase, entry.native != nullptr, entry.proxy != nullptr};
    out.nativeBaseOffset = entry.nativeBaseOffset;
    out.isProjectedBuffer = entry.isProjectedBuffer;
}

bool ScarlettResourceAddressRegistry::TryFillResolved(
    const Entry& entry, UINT64 offset, bool exactBase,
    const ResolveOptions& options, ResolvedEntry& out) noexcept
{
    if (options.includeProxy && entry.proxy != nullptr) {
        if (entry.tryAddRefProxy != nullptr) {
            if (!entry.tryAddRefProxy(entry.proxy)) {
                out.proxy.Reset();
                out.native.Reset();
                return false;
            }
            out.proxy.Attach(entry.proxy);
        } else {
            out.proxy = entry.proxy;
        }
    } else {
        out.proxy.Reset();
    }
    if (options.includeNative) out.native = entry.native;
    else out.native.Reset();
    out.baseAddress = entry.baseAddress;
    out.backingBytes = entry.backingBytes;
    out.offset = offset;
    out.desc = entry.desc;
    out.exactBase = exactBase;
    out.scarlettDesc = entry.scarlettDesc;
    out.token = entry.token;
    out.nativeBaseOffset = entry.nativeBaseOffset;
    out.isProjectedBuffer = entry.isProjectedBuffer;
    return true;
}

void ScarlettResourceAddressRegistry::ScanTiersLocked(
    UINT64 address, D3D12_RESOURCE_DIMENSION preferredDimension,
    const BucketView& smallBucket, bool checkLarge, TierWinners& w) const noexcept
{
    const auto consider = [&](const SpanItem& item) noexcept {
        if (address < item.baseAddress) return;
        const UINT64 offset = address - item.baseAddress;
        if (offset >= item.backingBytes) return;
        const bool isPref = (preferredDimension == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
                             item.Dimension() == preferredDimension);
        if (offset == 0ull) {
            const SpanItem*& dst = isPref ? w.exactPref : w.exactFall;
            if (!dst || item.tokenAndDim > dst->tokenAndDim) dst = &item;
        } else {
            const SpanItem*& dst = isPref ? w.intPref : w.intFall;
            UINT64& dstOff = isPref ? w.intPrefOffset : w.intFallOffset;
            if (!dst || offset < dstOff || (offset == dstOff && item.tokenAndDim > dst->tokenAndDim)) {
                dst = &item;
                dstOff = offset;
            }
        }
    };
    ForEachSpanCandidate(smallBucket, largeSpans_, checkLarge, consider);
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
            if (address < item.baseAddress) return;
            const UINT64 offset = address - item.baseAddress;
            if (offset >= item.backingBytes || (wantExact ? (offset != 0ull) : (offset == 0ull))) return;
            const bool isPreferred =
                (preferredDimension == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
                 item.Dimension() == preferredDimension);
            if (isPreferred != wantPreferred) return;
            const UINT64 tok = item.Token();
            if (offset < prevOffset || (offset == prevOffset && tok >= prevToken)) return;
            if (nextBest == nullptr || offset < nextBestOffset ||
                (offset == nextBestOffset && item.tokenAndDim > nextBest->tokenAndDim)) {
                nextBest = &item;
                nextBestOffset = offset;
            }
        };

        ForEachSpanCandidate(smallBucket, largeSpans_, checkLarge, consider);
        if (!nextBest) return false;
        if (TryFillResolved(*nextBest->entry, nextBestOffset, wantExact, options, out)) return true;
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
    const bool isBuffer = (entryPtr->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
                           entryPtr->scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool wasTexture = IsTextureDimension(entryPtr->desc.Dimension);
    if (isBuffer) {
        lock.MarkBuffersMutated();
    }
    if (wasTexture || !isBuffer) {
        lock.MarkTexturesMutated();
    }
    ID3D12Resource* removedNative = entryPtr->native;
    BindingRemoval result{};
    result.native = removedNative;
    result.baseAddress = baseAddress;
    result.projectionToken = entryPtr->isProjectedBuffer ? token : 0ull;
    const UINT64 removedBytes = entryPtr->backingBytes;

    const bool removedNativeBuf =
        (removedNative != nullptr && entryPtr->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
         removedBytes > 0ull);
    const bool removedExactTex = (wasTexture && baseAddress < FlatBucketTable::kTombstoneKey);

    if (removedExactTex) {
        exactBaseTextures_.EraseEntry(baseAddress, entryPtr);
    }
    if (removedBytes > kLargeEntryThresholdBytes) {
        for (size_t i = 0; i < largeSpans_.size(); ++i) {
            if (largeSpans_[i].entry == entryPtr) {
                largeSpans_[i] = largeSpans_.back();
                largeSpans_.pop_back();
                break;
            }
        }
        if (wasTexture) {
            for (size_t i = 0; i < largeTextures_.size(); ++i) {
                if (largeTextures_[i].entry == entryPtr) {
                    largeTextures_[i] = largeTextures_.back();
                    largeTextures_.pop_back();
                    break;
                }
            }
        }
        RecomputeLargeBoundsLocked();
    } else {
        RemoveFromBucketsLocked(entryPtr, removedBytes);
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
            nativeTable_.UpdateExisting(
                removedNative, entries.back(), static_cast<UINT32>(entries.size()));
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
    tokenTable_.Erase(token);
    entriesByToken_.erase(tokenIt);
    if (removedNativeBuf) {
        NoteNativeBufferRemovedLocked(baseAddress, removedBytes);
    }
    if (removedExactTex) {
        NoteExactBaseTextureRemovedLocked(baseAddress);
    }
    if (activeEntries_ > 0ull) {
        --activeEntries_;
    }
    ++totalUnregistered_;
    NotifyVaMutationLocked(baseAddress, wasTexture ? 1ull : removedBytes, false);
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
    if (!baseAddress || !backingBytes || !native) return {};
    return TierWinners::RegisterCommon(
        *this, baseAddress, backingBytes, native, native->GetDesc(),
        scarlettDesc, proxy, tryAddRefProxy, retainProxyOwner);
}

ScarlettResourceAddressRegistry::Registration ScarlettResourceAddressRegistry::RegisterProjectedBuffer(
    UINT64 titleBase, UINT64 logicalBytes, ID3D12Resource* native, UINT64 nativeBaseOffset,
    const D3D12_RESOURCE_DESC* scarlettDesc, ID3D12Resource* proxy, TryAddRefProxyFn tryAddRefProxy) noexcept
{
    if (!titleBase || !logicalBytes || !native || logicalBytes > UINT64_MAX - titleBase) return {};
    const auto desc = native->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || nativeBaseOffset > desc.Width ||
        logicalBytes > desc.Width - nativeBaseOffset) return {};
    return TierWinners::RegisterCommon(
        *this, titleBase, logicalBytes, native, desc, scarlettDesc, proxy, tryAddRefProxy,
        /*retainProxyOwner=*/proxy != nullptr, nativeBaseOffset);
}

ScarlettResourceAddressRegistry::Registration ScarlettResourceAddressRegistry::RegisterLazy(
    UINT64 baseAddress, UINT64 backingBytes, ID3D12Resource* proxy,
    const D3D12_RESOURCE_DESC& nativeDesc,
    const D3D12_RESOURCE_DESC* scarlettDesc,
    TryAddRefProxyFn tryAddRefProxy) noexcept
{
    if (!baseAddress || !backingBytes || !proxy) return {};
    return TierWinners::RegisterCommon(
        *this, baseAddress, backingBytes, nullptr, nativeDesc,
        scarlettDesc, proxy, tryAddRefProxy, false);
}

bool ScarlettResourceAddressRegistry::AttachNativeBindings(
    const Registration& primary, const Registration* secondary,
    ID3D12Resource* native, const D3D12_RESOURCE_DESC* actualDesc,
    bool retainProxyOwner, std::optional<UINT64> nativeBufferOrigin) noexcept
{
    if (!native) return false;
    if (nativeBufferOrigin &&
        (!primary.Valid() || (secondary && secondary->Valid()) || !actualDesc ||
         actualDesc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)) return false;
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
                if (target->native != native ||
                    (nativeBufferOrigin && (!target->isProjectedBuffer ||
                                            target->nativeBaseOffset != *nativeBufferOrigin))) return false;
                continue;
            }
            if (count && targets[0] == target) continue;
            targets[count++] = target;
        }
        if (!count && !retainProxyOwner) return true;
        if (const auto it = entriesByNative_.find(native);
            it != entriesByNative_.end() && it->second.pendingRetirements) return false;

        Entry* projectedEntry = nativeBufferOrigin && count ? targets[0] : nullptr;
        UINT64 logicalBytes = 0ull;
        UINT64 previousBytes = 0ull;
        if (projectedEntry) {
            logicalBytes = projectedEntry->scarlettDesc.Width;
            previousBytes = projectedEntry->backingBytes;
            if (projectedEntry->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                projectedEntry->scarlettDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                !logicalBytes || logicalBytes > previousBytes ||
                logicalBytes > UINT64_MAX - projectedEntry->baseAddress ||
                *nativeBufferOrigin > actualDesc->Width ||
                logicalBytes > actualDesc->Width - *nativeBufferOrigin) return false;
        }

        // Mark domain epochs odd before any table mutation so lock-free domain-epoch
        // TLS readers never observe a stale pre-attach bindingCount or Entry metadata.
        bool anyBufferTarget = false;
        for (size_t i = 0; i < count; ++i) {
            const auto& target = *targets[i];
            const bool isBuf =
                target.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
                target.scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
                (actualDesc && actualDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
            const bool isTex =
                IsTextureDimension(target.desc.Dimension) ||
                IsTextureDimension(target.scarlettDesc.Dimension) ||
                (actualDesc && IsTextureDimension(actualDesc->Dimension));
            if (isBuf || !isTex) {
                lock.MarkBuffersMutated();
                if (isBuf) anyBufferTarget = true;
            }
            if (isTex || !isBuf) {
                lock.MarkTexturesMutated();
            }
        }

        // Finish all potentially allocating operations before publishing any
        // entry. Readers are excluded by the same registry write transaction.
        bool preparedBuckets = false;
        try {
            if (projectedEntry && previousBytes > kLargeEntryThresholdBytes &&
                logicalBytes <= kLargeEntryThresholdBytes) {
                SpanItem projectedSpan = MakeSpanItem(*projectedEntry);
                projectedSpan.backingBytes = logicalBytes;
                InsertIntoBucketsLocked(projectedSpan);
                preparedBuckets = true;
            }
            auto& record = entriesByNative_[native];
            auto& entries = record.entries;
            if (count) {
                entries.reserve(entries.size() + count);
                nativeTable_.Upsert(
                    native, targets[count - 1], static_cast<UINT32>(entries.size() + count));
                for (size_t i = 0; i < count; ++i) entries.push_back(targets[i]);
            }
            if (retainProxyOwner) ++record.proxyOwners;
        } catch (...) {
            if (preparedBuckets) RemoveFromBucketsLocked(projectedEntry, logicalBytes);
            EraseIfEmptyLocked(entriesByNative_, native);
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            auto& target = *targets[i];
            const auto prevDimension = target.desc.Dimension;
            if (&target == projectedEntry) {
                TrimBufferSpanLocked(target, logicalBytes);
                target.nativeBaseOffset = *nativeBufferOrigin;
                target.isProjectedBuffer = true;
            }
            target.native = native;
            target.holdsProxyOwner = retainProxyOwner && target.token == primary.token_;
            if (actualDesc) target.desc = *actualDesc;
            if (target.desc.Dimension != prevDimension) UpdateEntryDimensionLocked(target, prevDimension);
        }
        if (anyBufferTarget) {
            RecomputeNativeBufferBoundsLocked();
        }
        for (size_t i = 0; i < count; ++i) {
            const bool isTexTarget = IsTextureDimension(targets[i]->desc.Dimension);
            const UINT64 invalidationBytes = targets[i] == projectedEntry ? previousBytes : targets[i]->backingBytes;
            NotifyVaMutationLocked(targets[i]->baseAddress, isTexTarget ? 1ull : invalidationBytes, false);
        }
        return true;
    } catch (...) {
        return false;
    }
}

HRESULT ScarlettResourceAddressRegistry::AttachProjectedFamily(
    std::span<const ProjectedAttachment> members, ID3D12Resource* native,
    const D3D12_RESOURCE_DESC& actualDesc, UINT64 expectedBufferEpoch,
    std::span<const XMemCompatPhysicalLayoutLease* const> layouts, UINT64 expectedMappingGeneration,
    const ProjectedFamilyPublication& publication) noexcept
try
{
    const bool join = publication.joinExistingBacking;
    const bool replace = publication.reservation != nullptr;
    if (members.size() < (join ? 1u : 2u) || !native || layouts.empty() ||
        (replace && (join || !publication.publish || publication.retired.empty())) ||
        (!replace && !publication.retired.empty()) || (join && !publication.publish) ||
        !expectedBufferEpoch || !expectedMappingGeneration ||
        actualDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !actualDesc.Width ||
        actualDesc.Height != 1u || actualDesc.DepthOrArraySize != 1u || actualDesc.MipLevels != 1u ||
        actualDesc.Format != DXGI_FORMAT_UNKNOWN || actualDesc.SampleDesc.Count != 1u ||
        actualDesc.SampleDesc.Quality != 0u || actualDesc.Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR) {
        return E_INVALIDARG;
    }

    struct Target {
        Entry* entry;
        UINT64 nativeOrigin;
        UINT64 previousBytes;

        bool NeedsBucketPreparation() const noexcept
        {
            return previousBytes > kLargeEntryThresholdBytes && entry->scarlettDesc.Width <= kLargeEntryThresholdBytes;
        }
    };
    std::vector<Target> targets;
    targets.reserve(members.size());
    std::vector<ID3D12Resource*> previous;
    if (replace) previous.reserve(members.size());
    ScopedWriteLock lock(*this);
    if (BufferMutationEpoch() != expectedBufferEpoch) return HRESULT_FROM_WIN32(ERROR_RETRY);
    const auto existing = entriesByNative_.find(native);
    if (join) {
        if (existing == entriesByNative_.end() || existing->second.pendingRetirements)
            return HRESULT_FROM_WIN32(ERROR_RETRY);
    } else if (existing != entriesByNative_.end()) {
        return DXGI_ERROR_INVALID_CALL;
    }

    for (const auto& member : members) {
        const Registration* const registration = member.registration;
        if (!registration || !registration->Valid() || registration->owner_.get() != this) return E_INVALIDARG;
        if (member.previousNative && (!replace || member.previousNative == native ||
            !publication.reservation->Covers(*member.previousNative))) return E_INVALIDARG;
        const auto it = entriesByToken_.find(registration->token_);
        if (it == entriesByToken_.end() || it->second.baseAddress != registration->baseAddress_ ||
            it->second.native != member.previousNative || it->second.nativeBaseOffset != member.previousOrigin ||
            it->second.holdsProxyOwner != (member.previousNative != nullptr) || !it->second.proxy) {
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        }
        auto& entry = it->second;
        const auto& planned = entry.desc;
        const UINT64 logicalBytes = entry.scarlettDesc.Width;
        if (entry.proxy == native || planned.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            entry.scarlettDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || entry.baseAddress < 0x10000ull ||
            !logicalBytes || logicalBytes > entry.backingBytes || logicalBytes > planned.Width ||
            logicalBytes > UINT64_MAX - entry.baseAddress || member.nativeOrigin > actualDesc.Width ||
            logicalBytes > actualDesc.Width - member.nativeOrigin || planned.Height != actualDesc.Height ||
            planned.DepthOrArraySize != actualDesc.DepthOrArraySize || planned.MipLevels != actualDesc.MipLevels ||
            planned.Format != actualDesc.Format || planned.SampleDesc.Count != actualDesc.SampleDesc.Count ||
            planned.SampleDesc.Quality != actualDesc.SampleDesc.Quality || planned.Layout != actualDesc.Layout ||
            (actualDesc.Flags & planned.Flags) != planned.Flags ||
            (actualDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) !=
                (planned.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        targets.push_back({&entry, member.nativeOrigin, entry.backingBytes});
        if (member.previousNative) previous.push_back(member.previousNative);
    }

    // A proxy owns exactly one native reference and contributes one retirement owner.
    std::sort(targets.begin(), targets.end(), [](const Target& a, const Target& b) noexcept {
        return std::less<>{}(a.entry->proxy, b.entry->proxy);
    });
    if (std::adjacent_find(targets.begin(), targets.end(), [](const Target& a, const Target& b) noexcept {
            return a.entry->proxy == b.entry->proxy;
        }) != targets.end()) return E_INVALIDARG;
    // Native lookups and removal expect the newest registration at the end.
    std::sort(targets.begin(), targets.end(), [](const Target& a, const Target& b) noexcept {
        return a.entry->token < b.entry->token;
    });

    // Partial replacement of a backing would leave surviving views on retired
    // storage. Count each source's entries before preparing any new indices.
    if (replace) {
        if (previous.empty()) return E_INVALIDARG;
        const std::less<> less;
        std::sort(previous.begin(), previous.end(), less);
        size_t sourceCount = 0u;
        for (auto it = previous.begin(); it != previous.end();) {
            const auto end = std::upper_bound(it, previous.end(), *it, less);
            const auto source = entriesByNative_.find(*it);
            const auto count = static_cast<size_t>(end - it);
            if (source == entriesByNative_.end() || source->second.pendingRetirements ||
                source->second.entries.size() != count || source->second.proxyOwners != count)
                return HRESULT_FROM_WIN32(ERROR_RETRY);
            previous[sourceCount++] = *it;
            it = end;
        }
        previous.resize(sourceCount);
        if (publication.retired.size() != sourceCount ||
            std::any_of(publication.retired.begin(), publication.retired.end(),
                [](const BindingRemoval& removal) noexcept {
                    return removal.native != nullptr || removal.retirement != nullptr;
                })) return E_INVALIDARG;
    }

    const auto nativeIt = entriesByNative_.try_emplace(native).first;
    auto& record = nativeIt->second;
    const size_t existingEntries = record.entries.size();
    size_t prepared = 0u;
    bool nativeSlotPrepared = false;
    const auto rollback = [&]() noexcept {
        for (const auto& target : std::span{targets}.first(prepared)) {
            if (target.NeedsBucketPreparation()) {
                RemoveFromBucketsLocked(target.entry, target.entry->scarlettDesc.Width);
            }
        }
        if (nativeSlotPrepared) nativeTable_.Erase(native);
        if (join) record.entries.resize(existingEntries);
        else entriesByNative_.erase(nativeIt);
    };

    try {
        // Index insertions can allocate. Prepare them under the registry writer
        // before acquiring XMem; readers still see the original bindings on rollback.
        record.entries.reserve(existingEntries + targets.size());
        if (!join) {
            nativeTable_.Upsert(native, nullptr, 0u);
            nativeSlotPrepared = true;
        }
        for (const auto& target : targets) {
            if (target.NeedsBucketPreparation()) {
                SpanItem span = MakeSpanItem(*target.entry);
                span.backingBytes = target.entry->scarlettDesc.Width;
                InsertIntoBucketsLocked(span);
            }
            record.entries.push_back(target.entry);
            ++prepared;
        }
    } catch (...) {
        rollback();
        throw;
    }

    auto commit = [&]() noexcept -> HRESULT {
        UINT64 generation = 0ull;
        if (!mapped_identity::TryGetStableMappingGeneration(generation)) return HRESULT_FROM_WIN32(ERROR_BUSY);
        // Family discovery also depends on which peers existed at this epoch.
        if (generation != expectedMappingGeneration) return HRESULT_FROM_WIN32(ERROR_RETRY);

        lock.MarkBuffersMutated();
        for (size_t i = 0u; i < previous.size(); ++i) {
            auto* const source = previous[i];
            auto& oldRecord = entriesByNative_.find(source)->second;
            oldRecord.entries.clear();
            oldRecord.proxyOwners = 0u;
            ++oldRecord.pendingRetirements;
            nativeTable_.Erase(source);
            auto& retirement = publication.retired[i];
            retirement.native = source;
            retirement.retirement = decltype(retirement.retirement)(source,
                NativeRetirementDeleter{weak_from_this().lock()});
        }
        for (const auto& target : targets) {
            auto& entry = *target.entry;
            TrimBufferSpanLocked(entry, entry.scarlettDesc.Width);
            entry.native = native;
            entry.desc = actualDesc;
            entry.nativeBaseOffset = target.nativeOrigin;
            entry.isProjectedBuffer = true;
            entry.holdsProxyOwner = true;
        }
        record.proxyOwners += targets.size();
        if (join) {
            std::sort(record.entries.begin(), record.entries.end(), [](const Entry* a, const Entry* b) noexcept {
                return a->token < b->token;
            });
        }
        nativeTable_.UpdateExisting(
            native, record.entries.back(), static_cast<UINT32>(record.entries.size()));
        RecomputeNativeBufferBoundsLocked();
        if (publication.publish) publication.publish(publication.context);
        return S_OK;
    };
    const HRESULT hr = mapped_identity::WithPhysicalLayoutLeases(layouts, [](void* context) noexcept -> HRESULT {
        return (*static_cast<decltype(commit)*>(context))();
    }, &commit);
    if (FAILED(hr)) {
        rollback();
        return hr;
    }

    // The registry notification can enter XMem, so publish it after the guard.
    for (const auto& target : targets) NotifyVaMutationLocked(target.entry->baseAddress, target.previousBytes, false);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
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
    AtomicRangeBounds::Snapshot bufBounds{};
    if (sync_->bufBounds.TrySnapshot(bufBounds) &&
        (bufBounds.count == 0ull || address < bufBounds.minBase || address >= bufBounds.maxEnd)) {
        BumpStripeCounter(stripe.misses);
        return E_NOTIMPL;
    }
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
                entry->nativeBaseOffset == 0ull &&
                (!entry->isProjectedBuffer || entry->backingBytes >= requiredBytes) &&
                entry->desc.Width >= requiredBytes) {
                best = entry;
                bestToken = tok;
            }
        }
    };

    const BucketView bucket = bucketTable_.Find(address >> kBucketShift);
    const bool checkLarge = !largeSpans_.empty() && address >= largeMinBase_ && address < largeMaxEnd_;
    ForEachSpanCandidate(bucket, largeSpans_, checkLarge, consider);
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
    ThreadLocalCache* const tl = ThreadLocalCache::TryGet();
    const UINT32 stripeIdx = ThreadLocalCache::GetStripeIndex(tl);
    ReadStripe& stripe = sync_->stripes[stripeIdx];
    const D3D12_RESOURCE_DIMENSION preferredDimension = options.preferredDimension;
    const ThreadLocalCache::EpochTriplet preEpochs =
        ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_acquire);

    // Single unified TLS lookup:
    //   - Cached negative hit (entry == nullptr): return false LOCK-FREE.
    //   - Cached positive hit (entry != nullptr): acquire own-stripe lock,
    //     verify domain epoch unchanged, and directly TryFillResolved with zero table probes.
    // A proxy lookup can skip a dying exact entry. A lookup that does not
    // request the proxy reference can still use that entry's metadata.
    const size_t addrSetIdx = ThreadLocalCache::AddrSetIndex(address, preferredDimension);
    ThreadLocalCache::TlAddrSlot* preCached = tl
        ? ThreadLocalCache::LookupTlAddrInSet(tl->addrSets[addrSetIdx], registryId_, preEpochs,
                                              address, options)
        : nullptr;
    if (preCached != nullptr) {
        if (preCached->entry == nullptr) {
            out = {};
            BumpStripeCounter(stripe.misses);
            return false;
        }
        const UINT8 cachedKind = preCached->epochKind;
        const UINT64 cachedEpoch = preCached->epoch;
        ScopedReadLock lock(stripe);
        const ThreadLocalCache::EpochTriplet curEpochs =
            ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_relaxed);
        if (curEpochs.ForKind(cachedKind) == cachedEpoch) {
            if (TryFillResolved(*preCached->entry, preCached->offset, preCached->exactBase, options, out)) {
                BumpStripeCounter(preCached->exactBase ? stripe.exactHits : stripe.intervalHits);
                return true;
            }
            // Cached lazy proxy died concurrently; invalidate slot and fall through.
            preCached->epoch = 0ull;
        }
    }

    ScopedReadLock lock(stripe);
    const ThreadLocalCache::EpochTriplet curEpochs =
        ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_relaxed);

    const BucketView smallBucket = bucketTable_.Find(address >> kBucketShift);
    const bool checkLarge = !largeSpans_.empty() && address >= largeMinBase_ && address < largeMaxEnd_;
    if (smallBucket.count == 0u && !checkLarge) {
        if (tl) {
            ThreadLocalCache::StoreTlAddrInSet(
                tl->addrSets[addrSetIdx], registryId_, curEpochs, ThreadLocalCache::kEpochGlobal,
                address, options, nullptr, 0ull, false);
        }
        out = {};
        BumpStripeCounter(stripe.misses);
        return false;
    }

    TierWinners winners{};
    ScanTiersLocked(address, preferredDimension, smallBucket, checkLarge, winners);

    auto tryTier = [&](const SpanItem* item, UINT64 offset, bool exact, bool pref,
                       std::atomic<UINT64>& hitCounter) noexcept -> bool {
        if (!item) return false;
        if (TryFillResolved(*item->entry, offset, exact, options, out)) {
            if (tl) {
                const UINT8 epochKind = ThreadLocalCache::AddrEpochKind(
                    preferredDimension, item->entry, exact);
                ThreadLocalCache::StoreTlAddrInSet(
                    tl->addrSets[addrSetIdx], registryId_, curEpochs, epochKind,
                    address, options, item->entry, offset, exact);
            }
            BumpStripeCounter(hitCounter);
            return true;
        }
        if (TryNextLiveInTierLocked(address, preferredDimension, exact, pref,
                                    offset, item->Token(), smallBucket, checkLarge, options, out)) {
            BumpStripeCounter(hitCounter);
            return true;
        }
        return false;
    };
    if (tryTier(winners.exactPref, 0ull, true, true, stripe.exactHits) ||
        tryTier(winners.exactFall, 0ull, true, false, stripe.exactHits) ||
        tryTier(winners.intPref, winners.intPrefOffset, false, true, stripe.intervalHits) ||
        tryTier(winners.intFall, winners.intFallOffset, false, false, stripe.intervalHits)) {
        return true;
    }

    // Only cache negative hits when no dying candidate existed at this address.
    if (!winners.AnyFound() && tl) {
        ThreadLocalCache::StoreTlAddrInSet(
            tl->addrSets[addrSetIdx], registryId_, curEpochs, ThreadLocalCache::kEpochGlobal,
            address, options, nullptr, 0ull, false);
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
    ResolvedEntry& out,
    bool* outHasCoLocatedTexture,
    const ID3D12Resource* excludeProxy,
    const ID3D12Resource* excludeNative) const noexcept
{
    out = {};
    if (outHasCoLocatedTexture) *outHasCoLocatedTexture = false;
    if (!address || address >= FlatBucketTable::kTombstoneKey ||
        dim == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
        dim == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    AtomicRangeBounds::Snapshot texBounds{};
    if (sync_->exactTexBounds.TrySnapshot(texBounds) &&
        (texBounds.count == 0ull || address < texBounds.minBase || address > texBounds.maxEnd)) {
        return false;
    }
    const UINT32 stripeIdx = ThreadLocalCache::ThreadStripeIndex();
    ScopedReadLock lock(sync_->stripes[stripeIdx]);

    const BucketView exactBucket = exactBaseTextures_.Find(address);
    if (exactBucket.count == 0u) return false;

    constexpr D3D12_RESOURCE_FLAGS kGpuColorWriteFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto& gpuTracker = GpuWrittenResourceTracker::Instance();
    // This entry point receives no source descriptor. For 3D, recover the
    // source logical layout from the excluded source registration when the
    // caller identifies it; otherwise the source layout is unavailable and
    // the candidate gate below treats it as UNKNOWN (different), admitting
    // only tracked GPU-written candidates.
    D3D12_RESOURCE_DESC source3dDesc{};
    bool hasSource3dDesc = false;
    if (dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        for (size_t i = 0u; i < exactBucket.count; ++i) {
            const SpanItem& item = exactBucket.items[i];
            if (!item.entry || item.Dimension() != dim) {
                continue;
            }
            const Entry& e = *item.entry;
            if (((excludeProxy != nullptr && e.proxy == excludeProxy) ||
                 (excludeNative != nullptr && e.native == excludeNative)) &&
                e.scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
                source3dDesc = e.scarlettDesc;
                hasSource3dDesc = true;
                break;
            }
        }
        if (!hasSource3dDesc && excludeNative != nullptr) {
            const auto nit = entriesByNative_.find(const_cast<ID3D12Resource*>(excludeNative));
            if (nit != entriesByNative_.end()) {
                for (const Entry* cand : nit->second.entries) {
                    if (cand != nullptr &&
                        cand->scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
                        source3dDesc = cand->scarlettDesc;
                        hasSource3dDesc = true;
                        break;
                    }
                }
            }
        }
    }
    // Rank candidates: (isTitleRtUav, exactMips, tokenAndDim) so explicit RT/UAV
    // exact-mip matches stay highest priority while Flags=0 GPU-copied sources and
    // larger-mip textures (e.g. 11-mip BC3 copied -> 9-mip BC7 view) are found too.
    struct RankedCandidate {
        const SpanItem* item = nullptr;
        bool isRtUav = false;
        bool exactMips = false;
        bool BetterThan(const RankedCandidate& other) const noexcept
        {
            if (!other.item) return true;
            if (isRtUav != other.isRtUav) return isRtUav;
            if (exactMips != other.exactMips) return exactMips;
            return item->tokenAndDim > other.item->tokenAndDim;
        }
    };
    std::vector<const SpanItem*> rejected;
    for (;;) {
        RankedCandidate best{};
        for (size_t i = 0u; i < exactBucket.count; ++i) {
            const SpanItem& item = exactBucket.items[i];
            if (item.baseAddress != address || item.Dimension() != dim || !item.entry) {
                continue;
            }
            if (!rejected.empty() &&
                std::find(rejected.begin(), rejected.end(), &item) != rejected.end()) {
                continue;
            }
            const Entry& e = *item.entry;
            if ((e.scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                (e.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                e.desc.SampleDesc.Count > 1u ||
                (reqWidth != 0ull && e.desc.Width != reqWidth) ||
                (reqHeight != 0u && e.desc.Height != reqHeight) ||
                (reqDepthOrArray != 0u && e.desc.DepthOrArraySize != reqDepthOrArray) ||
                (reqMips != 0u && e.desc.MipLevels < reqMips)) {
                continue;
            }
            if (outHasCoLocatedTexture &&
                (excludeProxy == nullptr || e.proxy != excludeProxy) &&
                (excludeNative == nullptr || e.native != excludeNative)) {
                *outHasCoLocatedTexture = true;
            }
            const bool isRtUav = (e.scarlettDesc.Flags & kGpuColorWriteFlags) != 0;
            const bool trackedGpuWritten =
                (!isRtUav || dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) &&
                e.native != nullptr &&
                gpuTracker.IsRangeWritten(e.native, 0ull, UINT64_MAX);
            const bool isGpuCopied = !isRtUav && trackedGpuWritten;
            if (!isRtUav && !isGpuCopied) {
                continue;
            }
            if (dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D && !trackedGpuWritten &&
                (!hasSource3dDesc ||
                 !Is3dLayoutRedirectAdmissible(source3dDesc, e.scarlettDesc, false))) {
                continue;
            }
            const RankedCandidate cand{
                &item, isRtUav, (reqMips == 0u || e.desc.MipLevels == reqMips)};
            if (cand.BetterThan(best)) {
                best = cand;
            }
        }
        if (!best.item || !best.item->entry) return false;
        ResolveOptions opts{dim, best.item->entry->native == nullptr, true};
        if (TryFillResolved(*best.item->entry, 0ull, true, opts, out)) return true;
        try {
            rejected.push_back(best.item);
        } catch (...) {
            return false;
        }
    }
}

UINT ScarlettResourceAddressRegistry::ResolveExactBasePlacedTwins(
    UINT64 address,
    D3D12_RESOURCE_DIMENSION dim,
    ID3D12Resource* excludeNative,
    std::vector<ResolvedEntry>& outSiblings) noexcept
{
    outSiblings.clear();
    if (!address || address >= FlatBucketTable::kTombstoneKey ||
        dim == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
        dim == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return 0u;
    }
    AtomicRangeBounds::Snapshot texBounds{};
    if (sync_->exactTexBounds.TrySnapshot(texBounds) &&
        (texBounds.count == 0ull || address < texBounds.minBase || address > texBounds.maxEnd)) {
        return 0u;
    }
    const UINT32 stripeIdx = ThreadLocalCache::ThreadStripeIndex();
    ScopedReadLock lock(sync_->stripes[stripeIdx]);

    const BucketView exactBucket = exactBaseTextures_.Find(address);
    if (exactBucket.count == 0u) {
        return 0u;
    }

    for (size_t i = 0u; i < exactBucket.count; ++i) {
        const SpanItem& item = exactBucket.items[i];
        if (item.baseAddress != address || item.Dimension() != dim || !item.entry) {
            continue;
        }
        const Entry& e = *item.entry;
        if (!e.native || e.native == excludeNative ||
            e.desc.SampleDesc.Count > 1u ||
            (e.scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
            (e.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
            continue;
        }
        bool duplicate = false;
        for (const auto& existing : outSiblings) {
            if (existing.native.Get() == e.native) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        ResolvedEntry resolved{};
        const ResolveOptions opts{dim, /*includeProxy=*/false, /*includeNative=*/true};
        if (TryFillResolved(e, 0ull, true, opts, resolved) && resolved.native) {
            try {
                outSiblings.push_back(std::move(resolved));
            } catch (...) {
            }
        }
    }
    return static_cast<UINT>(outSiblings.size());
}

bool ScarlettResourceAddressRegistry::HasForeignTextureInRange(
    UINT64 ownerBaseVa,
    UINT64 ownerAliasVa,
    UINT64 rangeStart,
    UINT64 rangeEnd) const noexcept
{
    if (rangeStart == 0ull || rangeEnd <= rangeStart) {
        return false;
    }
    const UINT32 stripeIdx = ThreadLocalCache::ThreadStripeIndex();
    ScopedReadLock lock(sync_->stripes[stripeIdx]);
    return HasForeignTextureInRangeLocked(ownerBaseVa, ownerAliasVa, rangeStart, rangeEnd);
}

bool ScarlettResourceAddressRegistry::HasForeignTextureInRangeLocked(
    UINT64 ownerBaseVa, UINT64 ownerAliasVa, UINT64 rangeStart, UINT64 rangeEnd) const noexcept
{
    const UINT64 firstBucket = rangeStart >> kBucketShift;
    const UINT64 lastBucket = (rangeEnd - 1ull) >> kBucketShift;
    auto isForeignOverlap = [&](const SpanItem& item) noexcept -> bool {
        const D3D12_RESOURCE_DIMENSION dim = item.Dimension();
        if (dim == D3D12_RESOURCE_DIMENSION_UNKNOWN || dim == D3D12_RESOURCE_DIMENSION_BUFFER) {
            return false;
        }
        if (item.baseAddress == ownerBaseVa ||
            (ownerAliasVa != 0ull && item.baseAddress == ownerAliasVa)) {
            return false;
        }
        const UINT64 itemEnd = (item.backingBytes > UINT64_MAX - item.baseAddress)
            ? UINT64_MAX
            : (item.baseAddress + item.backingBytes);
        return item.baseAddress < rangeEnd && itemEnd > rangeStart;
    };
    // A sparse window can overlap a small texture far beyond its first bucket.
    // Walk the registrations when there are fewer of them than range buckets.
    if (lastBucket - firstBucket >= entriesByToken_.size()) {
        for (const auto& [token, entry] : entriesByToken_) {
            if (isForeignOverlap(MakeSpanItem(entry))) return true;
        }
        return false;
    }
    for (UINT64 b = firstBucket; b <= lastBucket; ++b) {
        const BucketView bucket = bucketTable_.Find(b);
        for (size_t i = 0u; i < bucket.count; ++i) {
            if (isForeignOverlap(bucket.items[i])) {
                return true;
            }
        }
    }
    if (!largeTextures_.empty() && rangeEnd > largeMinBase_ && rangeStart < largeMaxEnd_) {
        for (const auto& item : largeTextures_) {
            if (isForeignOverlap(item)) {
                return true;
            }
        }
    }
    return false;
}

bool ScarlettResourceAddressRegistry::HasOverlappingBufferAlias(
    UINT64 rangeStart,
    UINT64 rangeBytes,
    const ID3D12Resource* excludeNative) const noexcept
{
    if (rangeStart < 0x10000ull || rangeBytes == 0ull) {
        return false;
    }
    const UINT64 rangeEnd = (rangeBytes > UINT64_MAX - rangeStart)
        ? UINT64_MAX
        : (rangeStart + rangeBytes);
    AtomicRangeBounds::Snapshot bufBounds{};
    if (sync_->bufBounds.TrySnapshot(bufBounds) &&
        (bufBounds.count == 0ull || rangeEnd <= bufBounds.minBase || rangeStart >= bufBounds.maxEnd)) {
        return false;
    }
    const UINT32 stripeIdx = ThreadLocalCache::ThreadStripeIndex();
    ScopedReadLock lock(sync_->stripes[stripeIdx]);
    if (activeNativeBufCount_ == 0ull || rangeEnd <= bufMinBase_ || rangeStart >= bufMaxEnd_) {
        return false;
    }
    const UINT64 scanStart = (std::max)(rangeStart, bufMinBase_);
    const UINT64 scanEnd = (std::min)(rangeEnd, bufMaxEnd_);
    if (scanEnd <= scanStart) {
        return false;
    }

    const UINT64 firstBucket = scanStart >> kBucketShift;
    const UINT64 lastBucket = (scanEnd - 1ull) >> kBucketShift;
    constexpr UINT64 kMaxScanBuckets = 256ull;
    const UINT64 clampedLast = (lastBucket > firstBucket + kMaxScanBuckets)
        ? (firstBucket + kMaxScanBuckets)
        : lastBucket;

    auto isOtherBufferOverlap = [&](const SpanItem& item) noexcept -> bool {
        if (item.Dimension() != D3D12_RESOURCE_DIMENSION_BUFFER || !item.entry ||
            item.backingBytes == 0ull) {
            return false;
        }
        const Entry& e = *item.entry;
        if (!e.native || e.native == excludeNative) {
            return false;
        }
        const UINT64 itemEnd = (item.backingBytes > UINT64_MAX - item.baseAddress)
            ? UINT64_MAX
            : (item.baseAddress + item.backingBytes);
        return item.baseAddress < rangeEnd && itemEnd > rangeStart;
    };

    // Wide spans can overlap small resources far beyond the first 256 buckets.
    // Walk the canonical registrations instead of probing a huge sparse VA range.
    if (clampedLast != lastBucket) {
        for (const auto& [token, entry] : entriesByToken_) {
            if (isOtherBufferOverlap(MakeSpanItem(entry))) return true;
        }
        return false;
    }
    for (UINT64 b = firstBucket; b <= lastBucket; ++b) {
        const BucketView bucket = bucketTable_.Find(b);
        for (size_t i = 0u; i < bucket.count; ++i) {
            if (isOtherBufferOverlap(bucket.items[i])) {
                return true;
            }
        }
    }
    if (!largeSpans_.empty() && rangeEnd > largeMinBase_ && rangeStart < largeMaxEnd_) {
        for (const auto& item : largeSpans_) {
            if (isOtherBufferOverlap(item)) {
                return true;
            }
        }
    }
    return false;
}

bool ScarlettResourceAddressRegistry::BufferSelfOverlapFilter::IsSelfSameStorage(
    UINT64 ovSrcOff, UINT64 dstOff, UINT64 ovBytes) const noexcept
{
    return ovSrcOff == dstOff ||
        (selfTiles && selfTiles->MapsSameStorage(ovSrcOff, dstOff, ovBytes));
}

HRESULT ScarlettResourceAddressRegistry::CollectOverlappingBufferAliases(
    UINT64 rangeStart, UINT64 rangeBytes, const ID3D12Resource* excludeNative,
    std::vector<ResolvedEntry>& outAliases, BufferSelfOverlapFilter* selfFilter) const noexcept
{
    if (rangeStart >= 0x10000ull && rangeBytes > 0ull) {
        const UINT64 rangeEnd = (rangeBytes > UINT64_MAX - rangeStart)
            ? UINT64_MAX
            : (rangeStart + rangeBytes);
        AtomicRangeBounds::Snapshot bufBounds{};
        if (sync_->bufBounds.TrySnapshot(bufBounds) &&
            (bufBounds.count == 0ull || rangeEnd <= bufBounds.minBase || rangeStart >= bufBounds.maxEnd)) {
            return S_OK;
        }
    }
    ScopedReadLock lock(sync_->stripes[ThreadLocalCache::ThreadStripeIndex()]);
    return BufferAliasReadView(*this).CollectOverlappingBufferAliases(
        rangeStart, rangeBytes, excludeNative, outAliases, selfFilter);
}

HRESULT ScarlettResourceAddressRegistry::WithBufferAliasReadView(
    HRESULT (*visit)(const BufferAliasReadView&, void*) noexcept, void* context) const noexcept
{
    if (!visit) return E_INVALIDARG;
    ScopedReadLock lock(sync_->stripes[ThreadLocalCache::ThreadStripeIndex()]);
    const BufferAliasReadView view(*this);
    return visit(view, context);
}

bool ScarlettResourceAddressRegistry::ResolveBufferRegistration(UINT64 token, ResolvedEntry& out) const noexcept
{
    ResolvedEntry resolved{};
    bool found = false;
    {
        ScopedReadLock lock(sync_->stripes[ThreadLocalCache::ThreadStripeIndex()]);
        const Entry* const entry = tokenTable_.Find(token);
        const ResolveOptions options{D3D12_RESOURCE_DIMENSION_BUFFER};
        found = entry != nullptr && entry->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            TryFillResolved(*entry, 0ull, true, options, resolved);
    }
    // Replacing an existing proxy can release its registration and acquire the writer.
    out = std::move(resolved);
    return found;
}

HRESULT ScarlettResourceAddressRegistry::CollectBufferMetadataByNative(
    const ID3D12Resource* native, std::vector<SpanMetadata>& out) const noexcept
{
    ScopedReadLock lock(sync_->stripes[ThreadLocalCache::ThreadStripeIndex()]);
    return BufferAliasReadView(*this).CollectBufferMetadataByNative(native, out);
}

HRESULT ScarlettResourceAddressRegistry::BufferAliasReadView::CollectBufferMetadataByNative(
    const ID3D12Resource* native, std::vector<SpanMetadata>& out) const noexcept
try
{
    const auto it = registry_.entriesByNative_.find(const_cast<ID3D12Resource*>(native));
    if (it == registry_.entriesByNative_.end()) {
        out.clear();
        return S_OK;
    }
    const auto& entries = it->second.entries;
    out.reserve(entries.size());
    out.clear();
    for (const auto* entry : entries) {
        if (entry->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) continue;
        FillSpanMetadata(*entry, 0ull, true, out.emplace_back());
    }
    return S_OK;
}
catch (...) {
    return E_OUTOFMEMORY;
}

HRESULT ScarlettResourceAddressRegistry::BufferAliasReadView::CollectOverlappingBufferAliases(
    UINT64 rangeStart, UINT64 rangeBytes, const ID3D12Resource* excludeNative,
    std::vector<ResolvedEntry>& outAliases, BufferSelfOverlapFilter* selfFilter) const noexcept
{
    return registry_.CollectOverlappingBufferAliasesLocked(
        rangeStart, rangeBytes, excludeNative, outAliases, selfFilter);
}

bool ScarlettResourceAddressRegistry::BufferAliasReadView::TryPeekBufferRegistration(
    UINT64 token, SpanMetadata& out) const noexcept
{
    const Entry* const entry = registry_.tokenTable_.Find(token);
    if (!entry || entry->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        out = {};
        return false;
    }
    FillSpanMetadata(*entry, 0ull, true, out);
    return true;
}

template<typename Visit>
void ScarlettResourceAddressRegistry::VisitOverlappingBufferSpansLocked(
    UINT64 rangeStart, UINT64 rangeEnd, Visit&& visit) const
{
    const auto visitItem = [&](const SpanItem& item) {
        if (item.Dimension() != D3D12_RESOURCE_DIMENSION_BUFFER || !item.entry ||
            item.backingBytes == 0ull || item.baseAddress >= rangeEnd ||
            (rangeStart >= item.baseAddress && rangeStart - item.baseAddress >= item.backingBytes)) return;
        visit(*item.entry);
    };
    const UINT64 firstBucket = rangeStart >> kBucketShift;
    const UINT64 lastBucket = (rangeEnd - 1ull) >> kBucketShift;
    constexpr UINT64 kMaxScanBuckets = 256ull;
    if (lastBucket > firstBucket + kMaxScanBuckets) {
        for (const auto& [token, entry] : entriesByToken_) {
            visitItem(MakeSpanItem(entry));
        }
        return;
    }
    for (UINT64 b = firstBucket; b <= lastBucket; ++b) {
        const BucketView bucket = bucketTable_.Find(b);
        for (size_t i = 0u; i < bucket.count; ++i) {
            visitItem(bucket.items[i]);
        }
    }
    if (!largeSpans_.empty() && rangeEnd > largeMinBase_ && rangeStart < largeMaxEnd_) {
        for (const auto& item : largeSpans_) {
            visitItem(item);
        }
    }
}

HRESULT ScarlettResourceAddressRegistry::BufferAliasReadView::CollectOverlappingBufferWindows(
    UINT64 rangeStart, UINT64 rangeBytes, std::vector<SpanMetadata>& out) const noexcept
{
    if (rangeStart < 0x10000ull || !rangeBytes || rangeBytes > UINT64_MAX - rangeStart) return E_INVALIDARG;
    const size_t initialCount = out.size();
    try {
        registry_.VisitOverlappingBufferSpansLocked(rangeStart, rangeStart + rangeBytes, [&](const Entry& entry) {
            const UINT64 bytes = (std::min)(entry.backingBytes, entry.scarlettDesc.Width);
            if (!bytes || (rangeStart >= entry.baseAddress && rangeStart - entry.baseAddress >= bytes)) return;
            if (std::any_of(out.begin(), out.end(), [&](const SpanMetadata& item) {
                    return item.token == entry.token;
                })) return;
            const UINT64 offset = rangeStart > entry.baseAddress ? rangeStart - entry.baseAddress : 0ull;
            FillSpanMetadata(entry, offset, entry.baseAddress == rangeStart, out.emplace_back());
        });
    } catch (...) {
        out.resize(initialCount);
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

bool ScarlettResourceAddressRegistry::BufferAliasReadView::HasResourceOverlap(UINT64 begin, UINT64 end) const noexcept
{
    if (begin >= end) return false;
    bool buffer = false;
    registry_.VisitOverlappingBufferSpansLocked(begin, end, [&](const Entry&) noexcept { buffer = true; });
    return buffer || registry_.HasForeignTextureInRangeLocked(0ull, 0ull, begin, end);
}

HRESULT ScarlettResourceAddressRegistry::CollectOverlappingBufferAliasesLocked(
    UINT64 rangeStart, UINT64 rangeBytes, const ID3D12Resource* excludeNative,
    std::vector<ResolvedEntry>& outAliases, BufferSelfOverlapFilter* selfFilter) const noexcept
{
    if (rangeStart < 0x10000ull || rangeBytes == 0ull) {
        return E_INVALIDARG;
    }
    const UINT64 rangeEnd = (rangeBytes > UINT64_MAX - rangeStart)
        ? UINT64_MAX
        : (rangeStart + rangeBytes);
    if (activeNativeBufCount_ == 0ull || rangeEnd <= bufMinBase_ || rangeStart >= bufMaxEnd_) {
        return S_OK;
    }
    const UINT64 scanStart = (std::max)(rangeStart, bufMinBase_);
    const UINT64 scanEnd = (std::min)(rangeEnd, bufMaxEnd_);
    if (scanEnd <= scanStart) {
        return S_OK;
    }

    const ResolveOptions opts{
        D3D12_RESOURCE_DIMENSION_BUFFER,
        /*includeProxy=*/false,
        /*includeNative=*/true};
    const size_t initialCount = outAliases.size();

    const auto visit = [&](const Entry& e) {
        if (!e.native || e.native == excludeNative) {
            return;
        }
        // Pre-prune proven same-storage self-overlaps. The guards reproduce
        // the caller's pre-checks exactly; anything not reproduced here
        // (including Width == 0, which the caller backfills via GetDesc)
        // falls through to the unchanged resolution path below. A pruned
        // token is remembered for this collect only, because one entry can
        // be visited once per crossed bucket and must count once.
        if (selfFilter != nullptr && e.native == selfFilter->selfNative &&
            e.desc.Width != 0ull &&
            e.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            (e.desc.Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) == 0u) {
            const UINT64 dstBytes = e.nativeBaseOffset < e.desc.Width
                ? (std::min)(e.backingBytes, e.desc.Width - e.nativeBaseOffset)
                : 0ull;
            if (dstBytes != 0ull && dstBytes <= UINT64_MAX - e.baseAddress) {
                const UINT64 begin = (std::max)(rangeStart, e.baseAddress);
                const UINT64 end = (std::min)(rangeEnd, e.baseAddress + dstBytes);
                if (begin < end) {
                    const UINT64 ovSrcOff = selfFilter->querySrcOff + (begin - rangeStart);
                    const UINT64 dstOff = e.nativeBaseOffset + (begin - e.baseAddress);
                    if (selfFilter->IsSelfSameStorage(ovSrcOff, dstOff, end - begin)) {
                        if (!selfFilter->Seen(e.token)) {
                            selfFilter->Remember(e.token);
                            ++selfFilter->prunedCount;
                        }
                        return;
                    }
                }
            }
        }
        for (const auto& existing : outAliases) {
            if (existing.token == e.token) {
                return;
            }
        }
        const UINT64 offset = (rangeStart > e.baseAddress) ? (rangeStart - e.baseAddress) : 0ull;
        auto& resolved = outAliases.emplace_back();
        if (!TryFillResolved(e, offset, e.baseAddress == rangeStart, opts, resolved)) {
            outAliases.pop_back();
        }
    };

    try {
        VisitOverlappingBufferSpansLocked(scanStart, scanEnd, visit);
    } catch (...) {
        outAliases.resize(initialCount);
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

bool ScarlettResourceAddressRegistry::TryPeekAnyMetadata(
    UINT64 address, SpanMetadata& out, D3D12_RESOURCE_DIMENSION preferredDimension) const noexcept
{
    if (!address) { out = {}; return false; }
    ThreadLocalCache* const tl = ThreadLocalCache::TryGet();
    const size_t setIdx = ThreadLocalCache::AddrSetIndex(address, preferredDimension);
    if (tl) {
        const ThreadLocalCache::EpochTriplet curEpochs =
            ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_acquire);
        const int way = ThreadLocalCache::LookupTlMetaWay(
            tl->metaTags[setIdx], registryId_, curEpochs, address, preferredDimension);
        if (way >= 0) {
            if (tl->metaTags[setIdx].ways[way].found) { out = tl->metaPayloads[setIdx].metas[way]; return true; }
            out = {};
            return false;
        }
    }
    ScopedReadLock lock(sync_->stripes[ThreadLocalCache::GetStripeIndex(tl)]);
    const ThreadLocalCache::EpochTriplet curEpochs =
        ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_relaxed);
    const BucketView smallBucket = bucketTable_.Find(address >> kBucketShift);
    const bool checkLarge = !largeSpans_.empty() && address >= largeMinBase_ && address < largeMaxEnd_;
    const SpanItem* chosen = nullptr;
    UINT64 chosenOffset = 0ull;
    bool chosenExact = false;
    if (smallBucket.count != 0u || checkLarge) {
        TierWinners winners{};
        ScanTiersLocked(address, preferredDimension, smallBucket, checkLarge, winners);
        chosen = winners.PickBest(chosenOffset, chosenExact);
    }
    if (chosen) {
        FillSpanMetadata(*chosen->entry, chosenOffset, chosenExact, out);
        if (tl) {
            const UINT8 epochKind = ThreadLocalCache::AddrEpochKind(
                preferredDimension, chosen->entry, chosenExact);
            ThreadLocalCache::StoreTlMeta(
                tl->metaTags[setIdx], tl->metaPayloads[setIdx],
                registryId_, curEpochs, epochKind, address, preferredDimension, &out);
            // A metadata peek does not establish that a proxy can be acquired.
            ResolveOptions nativeOptions{};
            nativeOptions.preferredDimension = preferredDimension;
            nativeOptions.includeProxy = false;
            ThreadLocalCache::StoreTlAddrInSet(
                tl->addrSets[setIdx], registryId_, curEpochs, epochKind,
                address, nativeOptions, chosen->entry, chosenOffset, chosenExact);
        }
        return true;
    }
    out = {};
    if (tl) {
        ThreadLocalCache::StoreTlMeta(
            tl->metaTags[setIdx], tl->metaPayloads[setIdx],
            registryId_, curEpochs, ThreadLocalCache::kEpochGlobal, address, preferredDimension, nullptr);
    }
    return false;
}

bool ScarlettResourceAddressRegistry::TryPeekByNativeMetadata(
    const ID3D12Resource* native, SpanMetadata& out) const noexcept
{
    if (!native) { out = {}; return false; }
    ThreadLocalCache* const tl = ThreadLocalCache::TryGet();
    const size_t setIdx = ThreadLocalCache::NativeSetIndex(native);
    if (tl) {
        const ThreadLocalCache::EpochTriplet curEpochs =
            ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_acquire);
        const int way = ThreadLocalCache::LookupTlNativeMetaWay(
            tl->nativeMetaTags[setIdx], registryId_, curEpochs, native);
        if (way >= 0) {
            if (tl->nativeMetaTags[setIdx].ways[way].found) {
                out = tl->nativeMetaPayloads[setIdx].metas[way];
                return true;
            }
            out = {};
            return false;
        }
    }
    ScopedReadLock lock(sync_->stripes[ThreadLocalCache::GetStripeIndex(tl)]);
    const ThreadLocalCache::EpochTriplet curEpochs =
        ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_relaxed);
    const FlatNativeTable::LookupResult hit = nativeTable_.Find(native);
    if (!hit.latest) {
        out = {};
        if (tl) {
            ThreadLocalCache::StoreTlNativeMeta(
                tl->nativeMetaTags[setIdx], tl->nativeMetaPayloads[setIdx],
                registryId_, curEpochs, ThreadLocalCache::kEpochGlobal, native, nullptr);
        }
        return false;
    }
    FillSpanMetadata(*hit.latest, 0ull, true, out);
    if (hit.latest->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        out.hasOtherNativeBindings = hit.bindingCount > 1u;
    }
    if (tl) {
        const UINT8 epochKind = ThreadLocalCache::NativeEpochKind(hit.latest);
        ThreadLocalCache::StoreTlNativeMeta(
            tl->nativeMetaTags[setIdx], tl->nativeMetaPayloads[setIdx],
            registryId_, curEpochs, epochKind, native, &out);
        ThreadLocalCache::StoreTlNativeInSet(
            tl->nativeSets[setIdx], registryId_, curEpochs, epochKind, native, hit.latest);
    }
    return true;
}

bool ScarlettResourceAddressRegistry::HasMultipleNativeBindings(const ID3D12Resource* native) const noexcept
{
    if (!native) return false;
    ThreadLocalCache* const tl = ThreadLocalCache::TryGet();
    ScopedReadLock lock(sync_->stripes[ThreadLocalCache::GetStripeIndex(tl)]);
    return nativeTable_.Find(native).bindingCount > 1u;
}

void ScarlettResourceAddressRegistry::FillNativeSpanMetadataLocked(
    const Entry& entry, SpanMetadata& out) const noexcept
{
    FillSpanMetadata(entry, 0ull, true, out);
    if (entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        const FlatNativeTable::LookupResult hit = nativeTable_.Find(entry.native);
        out.hasOtherNativeBindings = hit.bindingCount > 1u;
    }
}

bool ScarlettResourceAddressRegistry::TryPeekUnprojectedBufferMetadata(
    const ID3D12Resource* native, SpanMetadata& out) const noexcept
{
    if (!TryPeekByNativeMetadata(native, out) || out.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        out = {};
        return false;
    }
    if (!out.isProjectedBuffer) return true;

    ScopedReadLock lock(sync_->stripes[ThreadLocalCache::ThreadStripeIndex()]);
    const auto found = entriesByNative_.find(const_cast<ID3D12Resource*>(native));
    const Entry* best = nullptr;
    if (found != entriesByNative_.end()) {
        for (const auto* entry : found->second.entries) {
            if (entry->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !entry->isProjectedBuffer &&
                (!best || entry->token > best->token)) best = entry;
        }
    }
    if (!best) {
        out = {};
        return false;
    }
    FillNativeSpanMetadataLocked(*best, out);
    return true;
}

bool ScarlettResourceAddressRegistry::TryPeekBufferMetadataAtAddress(
    const ID3D12Resource* native, UINT64 address, SpanMetadata& out, UINT64 expectedBindingToken) const noexcept
{
    if (!native) {
        out = {};
        return false;
    }
    ThreadLocalCache* const tl = ThreadLocalCache::TryGet();
    if (expectedBindingToken != 0ull && tl) {
        const ThreadLocalCache::EpochTriplet curEpochs =
            ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_acquire);
        const size_t tokSet = ThreadLocalCache::TokenSetIndex(native, expectedBindingToken);
        const int tokWay = ThreadLocalCache::LookupTlTokenWay(
            tl->tokenTags[tokSet], registryId_, curEpochs, native, expectedBindingToken);
        if (tokWay >= 0) {
            const SpanMetadata& cached = tl->tokenPayloads[tokSet].metas[tokWay];
            if (cached.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                address >= cached.baseAddress && address - cached.baseAddress < cached.backingBytes) {
                out = cached;
                out.offset = address - cached.baseAddress;
                out.exactBase = (out.offset == 0ull);
                return true;
            }
            out = {};
            return false;
        }
    }

    if (!TryPeekByNativeMetadata(native, out) || out.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        out = {};
        return false;
    }
    if (expectedBindingToken != 0ull && out.token != expectedBindingToken) {
        ScopedReadLock lock(sync_->stripes[ThreadLocalCache::GetStripeIndex(tl)]);
        const ThreadLocalCache::EpochTriplet curEpochs =
            ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_relaxed);
        const Entry* const entry = tokenTable_.Find(expectedBindingToken);
        if (entry != nullptr && entry->native == native &&
            entry->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            SpanMetadata baseMeta{};
            FillNativeSpanMetadataLocked(*entry, baseMeta);
            if (tl) {
                const size_t tokSet = ThreadLocalCache::TokenSetIndex(native, expectedBindingToken);
                const UINT8 epochKind = ThreadLocalCache::NativeEpochKind(entry);
                ThreadLocalCache::StoreTlToken(
                    tl->tokenTags[tokSet], tl->tokenPayloads[tokSet],
                    registryId_, curEpochs, epochKind, native, expectedBindingToken, baseMeta);
            }
            if (address >= entry->baseAddress && address - entry->baseAddress < entry->backingBytes) {
                out = baseMeta;
                out.offset = address - entry->baseAddress;
                out.exactBase = (out.offset == 0ull);
                return true;
            }
        }
        out = {};
        return false;
    }
    if (!out.hasOtherNativeBindings || address == out.baseAddress || expectedBindingToken != 0ull) {
        if (address >= out.baseAddress && address - out.baseAddress < out.backingBytes) {
            out.offset = address - out.baseAddress;
            out.exactBase = out.offset == 0ull;
            return true;
        }
        out = {};
        return false;
    }

    // Map can add a newer private VA for the same resource. Match this address
    // against every binding of that resource without consulting unrelated backings.
    ScopedReadLock lock(sync_->stripes[ThreadLocalCache::GetStripeIndex(tl)]);
    const auto found = entriesByNative_.find(const_cast<ID3D12Resource*>(native));
    if (found == entriesByNative_.end()) {
        out = {};
        return false;
    }
    const Entry* best = nullptr;
    UINT64 bestOffset = UINT64_MAX;
    for (const auto* entry : found->second.entries) {
        if (entry->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || address < entry->baseAddress) continue;
        const UINT64 offset = address - entry->baseAddress;
        if (offset >= entry->backingBytes) continue;
        if (!best || offset < bestOffset || (offset == bestOffset && entry->token > best->token)) {
            best = entry;
            bestOffset = offset;
        }
    }
    if (!best) {
        out = {};
        return false;
    }
    FillSpanMetadata(*best, bestOffset, bestOffset == 0ull, out);
    out.hasOtherNativeBindings = found->second.entries.size() > 1u;
    return true;
}

bool ScarlettResourceAddressRegistry::IsNativeBindingCurrent(
    const ID3D12Resource* native, UINT64 token) const noexcept
{
    if (!native || token == 0ull) return false;
    ThreadLocalCache* const tl = ThreadLocalCache::TryGet();
    if (tl) {
        const ThreadLocalCache::EpochTriplet curEpochs =
            ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_acquire);
        const size_t set = ThreadLocalCache::NativeSetIndex(native);
        const int way = ThreadLocalCache::LookupTlNativeMetaWay(
            tl->nativeMetaTags[set], registryId_, curEpochs, native);
        if (way >= 0 && tl->nativeMetaTags[set].ways[way].found &&
            tl->nativeMetaPayloads[set].metas[way].token == token) {
            return true;
        }
        const size_t tokSet = ThreadLocalCache::TokenSetIndex(native, token);
        if (ThreadLocalCache::LookupTlTokenWay(
                tl->tokenTags[tokSet], registryId_, curEpochs, native, token) >= 0) {
            return true;
        }
    }
    ScopedReadLock lock(sync_->stripes[ThreadLocalCache::GetStripeIndex(tl)]);
    const ThreadLocalCache::EpochTriplet curEpochs =
        ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_relaxed);
    const Entry* const entry = tokenTable_.Find(token);
    if (entry != nullptr && entry->native == native) {
        if (tl) {
            SpanMetadata baseMeta{};
            FillNativeSpanMetadataLocked(*entry, baseMeta);
            const size_t tokSet = ThreadLocalCache::TokenSetIndex(native, token);
            const UINT8 epochKind = ThreadLocalCache::NativeEpochKind(entry);
            ThreadLocalCache::StoreTlToken(
                tl->tokenTags[tokSet], tl->tokenPayloads[tokSet],
                registryId_, curEpochs, epochKind, native, token, baseMeta);
        }
        return true;
    }
    return false;
}

bool ScarlettResourceAddressRegistry::IsNativeBindingPairCurrent(
    const ID3D12Resource* first, UINT64 firstToken, const ID3D12Resource* second, UINT64 secondToken) const noexcept
{
    if (!first || !second || !firstToken || !secondToken) return false;
    ThreadLocalCache* const tl = ThreadLocalCache::TryGet();
    if (tl) {
        // Validate both registrations against one shared quiescent epoch snapshot so
        // an atomic multi-binding transaction can never mix pre- and post-commit state.
        const ThreadLocalCache::EpochTriplet curEpochs =
            ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_acquire);
        constexpr UINT8 kMissKind = 0xFFu;
        const auto tlHitKind = [&](const ID3D12Resource* native, UINT64 token) noexcept -> UINT8 {
            const size_t tokSet = ThreadLocalCache::TokenSetIndex(native, token);
            const int tokWay = ThreadLocalCache::LookupTlTokenWay(
                tl->tokenTags[tokSet], registryId_, curEpochs, native, token);
            if (tokWay >= 0) {
                return tl->tokenTags[tokSet].ways[tokWay].epochKind;
            }
            const size_t natSet = ThreadLocalCache::NativeSetIndex(native);
            const int way = ThreadLocalCache::LookupTlNativeMetaWay(
                tl->nativeMetaTags[natSet], registryId_, curEpochs, native);
            if (way >= 0 && tl->nativeMetaTags[natSet].ways[way].found &&
                tl->nativeMetaPayloads[natSet].metas[way].token == token) {
                return tl->nativeMetaTags[natSet].ways[way].epochKind;
            }
            return kMissKind;
        };
        const UINT8 k1 = tlHitKind(first, firstToken);
        const UINT8 k2 = (k1 != kMissKind) ? tlHitKind(second, secondToken) : kMissKind;
        if (k1 != kMissKind && k2 != kMissKind) {
            // Matching epoch kinds validate against one scalar atomic epoch load;
            // mixed kinds require verifying mutationEpoch remained quiescent across the triplet load.
            if (k1 == k2 ||
                ((curEpochs.global & 1ull) == 0ull &&
                 sync_->mutationEpoch.load(std::memory_order_acquire) == curEpochs.global)) {
                return true;
            }
        }
    }
    // A writer can replace both registrations in one transaction. Checking
    // them separately could accept one from before and one from after it.
    ScopedReadLock lock(sync_->stripes[ThreadLocalCache::GetStripeIndex(tl)]);
    const ThreadLocalCache::EpochTriplet curEpochs =
        ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_relaxed);
    const Entry* const e1 = tokenTable_.Find(firstToken);
    if (!e1 || e1->native != first) return false;
    const Entry* const e2 = tokenTable_.Find(secondToken);
    if (!e2 || e2->native != second) return false;
    if (tl) {
        auto cacheEntry = [&](const ID3D12Resource* native, UINT64 token, const Entry& entry) noexcept {
            SpanMetadata baseMeta{};
            FillNativeSpanMetadataLocked(entry, baseMeta);
            const size_t tokSet = ThreadLocalCache::TokenSetIndex(native, token);
            const UINT8 epochKind = ThreadLocalCache::NativeEpochKind(&entry);
            ThreadLocalCache::StoreTlToken(
                tl->tokenTags[tokSet], tl->tokenPayloads[tokSet],
                registryId_, curEpochs, epochKind, native, token, baseMeta);
        };
        cacheEntry(first, firstToken, *e1);
        cacheEntry(second, secondToken, *e2);
    }
    return true;
}

bool ScarlettResourceAddressRegistry::ResolveByNative(ID3D12Resource* native, ResolvedEntry& out) noexcept
{
    return ResolveByNative(native, out, ResolveOptions{});
}

bool ScarlettResourceAddressRegistry::ResolveByNative(
    ID3D12Resource* native, ResolvedEntry& out, const ResolveOptions& options) noexcept
{
    if (!native) { out = {}; return false; }
    ThreadLocalCache* const tl = ThreadLocalCache::TryGet();
    ReadStripe& stripe = sync_->stripes[ThreadLocalCache::GetStripeIndex(tl)];
    const ThreadLocalCache::EpochTriplet preEpochs =
        ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_acquire);
    const size_t natSetIdx = ThreadLocalCache::NativeSetIndex(native);
    ThreadLocalCache::TlNativeSlot* preCached = tl
        ? ThreadLocalCache::LookupTlNativeInSet(tl->nativeSets[natSetIdx], registryId_, preEpochs, native)
        : nullptr;
    if (preCached) {
        if (!preCached->entry) { out = {}; return false; }
        const UINT8 cachedKind = preCached->epochKind;
        const UINT64 cachedEpoch = preCached->epoch;
        ScopedReadLock lock(stripe);
        const ThreadLocalCache::EpochTriplet curEpochs =
            ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_relaxed);
        if (curEpochs.ForKind(cachedKind) == cachedEpoch) {
            if (TryFillResolved(*preCached->entry, 0ull, true, options, out)) return true;
            preCached->epoch = 0ull;
        }
    }
    ScopedReadLock lock(stripe);
    const ThreadLocalCache::EpochTriplet curEpochs =
        ThreadLocalCache::EpochTriplet::Load(*sync_, std::memory_order_relaxed);
    const Entry* latest = nativeTable_.Find(native).latest;
    if (!latest) {
        if (tl) {
            ThreadLocalCache::StoreTlNativeInSet(
                tl->nativeSets[natSetIdx], registryId_, curEpochs, ThreadLocalCache::kEpochGlobal,
                native, nullptr);
        }
        out = {};
        return false;
    }
    if (TryFillResolved(*latest, 0ull, true, options, out)) {
        if (tl) {
            const UINT8 epochKind = ThreadLocalCache::NativeEpochKind(latest);
            ThreadLocalCache::StoreTlNativeInSet(
                tl->nativeSets[natSetIdx], registryId_, curEpochs, epochKind, native, latest);
        }
        return true;
    }
    const auto nit = entriesByNative_.find(native);
    if (nit != entriesByNative_.end()) {
        const auto& vec = nit->second.entries;
        for (size_t i = vec.size(); i > 0u; --i) {
            const Entry* cand = vec[i - 1u];
            if (cand && cand != latest && TryFillResolved(*cand, 0ull, true, options, out)) {
                if (tl) {
                    const UINT8 epochKind = ThreadLocalCache::NativeEpochKind(cand);
                    ThreadLocalCache::StoreTlNativeInSet(
                        tl->nativeSets[natSetIdx], registryId_, curEpochs, epochKind, native, cand);
                }
                return true;
            }
        }
    }
    out = {};
    return false;
}

ScarlettResourceAddressRegistry::Stats ScarlettResourceAddressRegistry::SnapshotStats() const noexcept
{
    ScopedReadLock lock(sync_->stripes[ThreadLocalCache::ThreadStripeIndex()]);
    UINT64 totalExact = 0ull, totalInterval = 0ull, totalMisses = 0ull;
    for (UINT32 i = 0u; i < kReadLockStripes; ++i) {
        totalExact += sync_->stripes[i].exactHits.load(std::memory_order_relaxed);
        totalInterval += sync_->stripes[i].intervalHits.load(std::memory_order_relaxed);
        totalMisses += sync_->stripes[i].misses.load(std::memory_order_relaxed);
    }
    return Stats{activeEntries_, totalRegistered_, totalUnregistered_, totalExact, totalInterval, totalMisses};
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
    ScopedWriteLock lock(*this, true, true);
    totalUnregistered_ += activeEntries_;
    activeEntries_ = 0ull;
    largeSpans_.clear();
    largeTextures_.clear();
    largeMinBase_ = (std::numeric_limits<UINT64>::max)();
    largeMaxEnd_ = 0ull;
    bucketTable_.Clear();
    exactBaseTextures_.Clear();
    nativeTable_.Clear();
    tokenTable_.Clear();
    activeNativeBufCount_ = 0ull;
    bufMinBase_ = (std::numeric_limits<UINT64>::max)();
    bufMaxEnd_ = 0ull;
    sync_->bufBounds.PublishLocked(0ull, bufMinBase_, 0ull);
    activeExactTexCount_ = 0ull;
    exactTexMinBase_ = (std::numeric_limits<UINT64>::max)();
    exactTexMaxBase_ = 0ull;
    sync_->exactTexBounds.PublishLocked(0ull, exactTexMinBase_, 0ull);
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
