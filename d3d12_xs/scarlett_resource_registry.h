#pragma once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat {

// Thread-safe address registry mapping Xbox Scarlett UMA title virtual
// addresses to live unwrapped desktop ID3D12Resource objects.
//
// Lifetime safety (zero cycles, zero dangling pointers):
//   - The registry holds ONLY non-owning ID3D12Resource* pointers.
//   - Each ScarlettResource owns both ComPtr<ID3D12Resource> native_ and an
//     RAII Registration handle whose Reset() runs in ~ScarlettResource()
//     BEFORE ownedBacking_ is freed and BEFORE native_ is released.
//   - Readers acquire only their thread-assigned cache-line-isolated SRWLOCK
//     stripe (zero cross-core lock cache-line bouncing on read-heavy workloads),
//     while writers (Register/RegisterLazy/AttachNative/Unregister/Clear)
//     acquire all stripes exclusively and bump an atomic seqlock mutationEpoch.
//   - Thus native_ is guaranteed refcount >= 1 for the entire duration of every
//     COM-acquiring lookup, while zero-AddRef metadata queries and negative
//     lookups run lock-free against epoch-validated thread-local caches.
class ScarlettResourceAddressRegistry final
    : public std::enable_shared_from_this<ScarlettResourceAddressRegistry> {
public:
    static constexpr UINT64 kLargeEntryThresholdBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT32 kBucketShift = 20u; // 1 MiB bucket granularity (1 << 20)
    static constexpr UINT32 kReadLockStripes = 64u;
    static constexpr UINT32 kReadLockStripeMask = kReadLockStripes - 1u;

    // Optional lock-free non-zero AddRef callback for ScarlettResource proxies so
    // concurrent lookups can never resurrect a proxy whose refcount already hit 0
    // and is waiting on writer serialization inside ~ScarlettResource().
    using TryAddRefProxyFn = bool (*)(ID3D12Resource* proxy) noexcept;

    struct ResolvedEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> native;
        UINT64 baseAddress = 0;
        UINT64 backingBytes = 0;
        UINT64 offset = 0;
        D3D12_RESOURCE_DESC desc{};
        bool exactBase = false;
        D3D12_RESOURCE_DESC scarlettDesc{};
        Microsoft::WRL::ComPtr<ID3D12Resource> proxy;
    };

    // Lightweight POD metadata snapshot returned with ZERO COM AddRef/Release.
    // nativeIdentity / proxyIdentity are opaque integer identities for equality
    // comparison ONLY -- never cast back to pointers or dereference them.
    struct SpanMetadata {
        UINT64 baseAddress = 0;
        UINT64 backingBytes = 0;
        UINT64 offset = 0;
        UINT64 token = 0;
        UINT64 nativeIdentity = 0;
        UINT64 proxyIdentity = 0;
        D3D12_RESOURCE_DESC desc{};
        D3D12_RESOURCE_DESC scarlettDesc{};
        bool exactBase = false;
        bool hasNative = false;
        bool hasProxy = false;
    };

    // Fine-grained control for ResolveAny() to skip unnecessary COM AddRef/Release.
    struct ResolveOptions {
        D3D12_RESOURCE_DIMENSION preferredDimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
        bool includeProxy = true;
        bool includeNative = true;
    };

    struct Stats {
        UINT64 activeEntries = 0;
        UINT64 totalRegistered = 0;
        UINT64 totalUnregistered = 0;
        UINT64 exactHits = 0;
        UINT64 intervalHits = 0;
        UINT64 misses = 0;
    };

    class Registration {
    public:
        Registration() noexcept = default;
        ~Registration() noexcept { Reset(); }

        Registration(const Registration&) = delete;
        Registration& operator=(const Registration&) = delete;

        Registration(Registration&& other) noexcept
            : owner_(std::move(other.owner_)),
              baseAddress_(std::exchange(other.baseAddress_, 0ull)),
              token_(std::exchange(other.token_, 0ull))
        {
        }

        Registration& operator=(Registration&& other) noexcept
        {
            if (this != &other) {
                Reset();
                owner_ = std::move(other.owner_);
                baseAddress_ = std::exchange(other.baseAddress_, 0ull);
                token_ = std::exchange(other.token_, 0ull);
            }
            return *this;
        }

        [[nodiscard]] bool Valid() const noexcept
        {
            return owner_ != nullptr && token_ != 0ull;
        }

        [[nodiscard]] UINT64 BaseAddress() const noexcept { return baseAddress_; }
        [[nodiscard]] UINT64 Token() const noexcept { return token_; }

        bool AttachNative(ID3D12Resource* native,
                          const D3D12_RESOURCE_DESC* actualDesc = nullptr) noexcept
        {
            if (!owner_ || token_ == 0ull) {
                return false;
            }
            return owner_->AttachNative(baseAddress_, token_, native, actualDesc);
        }

        void Reset() noexcept
        {
            if (owner_ && token_ != 0ull) {
                owner_->Unregister(baseAddress_, token_);
            }
            owner_.reset();
            baseAddress_ = 0ull;
            token_ = 0ull;
        }

    private:
        friend class ScarlettResourceAddressRegistry;

        Registration(std::shared_ptr<ScarlettResourceAddressRegistry> owner,
                     UINT64 baseAddress, UINT64 token) noexcept
            : owner_(std::move(owner)), baseAddress_(baseAddress), token_(token)
        {
        }

        std::shared_ptr<ScarlettResourceAddressRegistry> owner_;
        UINT64 baseAddress_ = 0ull;
        UINT64 token_ = 0ull;
    };

    static std::shared_ptr<ScarlettResourceAddressRegistry> Create() noexcept
    {
        try {
            return std::shared_ptr<ScarlettResourceAddressRegistry>(new ScarlettResourceAddressRegistry());
        } catch (...) {
            return nullptr;
        }
    }

    ~ScarlettResourceAddressRegistry() noexcept
    {
        if (sync_) {
            sync_->~StripeBlock();
            ::operator delete(sync_, std::align_val_t{64u});
            sync_ = nullptr;
        }
    }

    ScarlettResourceAddressRegistry(const ScarlettResourceAddressRegistry&) = delete;
    ScarlettResourceAddressRegistry& operator=(const ScarlettResourceAddressRegistry&) = delete;

    Registration Register(UINT64 baseAddress, UINT64 backingBytes, ID3D12Resource* native,
                          const D3D12_RESOURCE_DESC* scarlettDesc = nullptr,
                          ID3D12Resource* proxy = nullptr,
                          TryAddRefProxyFn tryAddRefProxy = nullptr) noexcept
    {
        if (!baseAddress || !backingBytes || !native) {
            return {};
        }
        const D3D12_RESOURCE_DESC desc = native->GetDesc();
        const UINT64 effectiveBytes = ComputeEffectiveSpan(desc, backingBytes);
        try {
            std::shared_ptr<ScarlettResourceAddressRegistry> self = shared_from_this();
            ScopedWriteLock lock(*this);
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
                entriesByNative_[native].push_back(entryPtr);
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
                    if (nit != entriesByNative_.end() && !nit->second.empty()) {
                        nativeTable_.UpdateExisting(native, nit->second.back());
                    } else {
                        nativeTable_.Erase(native);
                    }
                }
                entriesByToken_.erase(tokenIt);
                throw;
            }
            ++activeEntries_;
            ++totalRegistered_;
            return Registration(std::move(self), baseAddress, token);
        } catch (...) {
            return {};
        }
    }

    // Registers an unmaterialized lazy ScarlettResource proxy at baseAddress.
    // entry.native starts as nullptr and entriesByNative_ is NOT populated until
    // AttachNative() is called when the resource materializes.
    Registration RegisterLazy(UINT64 baseAddress, UINT64 backingBytes, ID3D12Resource* proxy,
                              const D3D12_RESOURCE_DESC& nativeDesc,
                              const D3D12_RESOURCE_DESC* scarlettDesc = nullptr,
                              TryAddRefProxyFn tryAddRefProxy = nullptr) noexcept
    {
        if (!baseAddress || !backingBytes || !proxy) {
            return {};
        }
        const UINT64 effectiveBytes = ComputeEffectiveSpan(nativeDesc, backingBytes);
        try {
            std::shared_ptr<ScarlettResourceAddressRegistry> self = shared_from_this();
            ScopedWriteLock lock(*this);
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
            return Registration(std::move(self), baseAddress, token);
        } catch (...) {
            return {};
        }
    }

    // Attaches a newly materialized native ID3D12Resource to an existing lazy registration.
    bool AttachNative(UINT64 baseAddress, UINT64 token, ID3D12Resource* native,
                      const D3D12_RESOURCE_DESC* actualDesc = nullptr) noexcept
    {
        if (!baseAddress || !token || !native) {
            return false;
        }
        try {
            ScopedWriteLock lock(*this);
            const auto tokenIt = entriesByToken_.find(token);
            if (tokenIt == entriesByToken_.end() || tokenIt->second.baseAddress != baseAddress) {
                return false;
            }
            Entry* target = &tokenIt->second;
            if (target->native != nullptr) {
                return target->native == native;
            }
            const D3D12_RESOURCE_DESC prevDesc = target->desc;
            target->native = native;
            if (actualDesc) {
                target->desc = *actualDesc;
            }
            bool addedNativeVec = false;
            try {
                entriesByNative_[native].push_back(target);
                addedNativeVec = true;
                nativeTable_.Upsert(native, target);
            } catch (...) {
                if (addedNativeVec) {
                    EraseEntryPtrPreserveOrderLocked(entriesByNative_, native, target);
                } else {
                    EraseIfEmptyLocked(entriesByNative_, native);
                }
                target->native = nullptr;
                target->desc = prevDesc;
                return false;
            }
            if (actualDesc && actualDesc->Dimension != prevDesc.Dimension) {
                UpdateEntryDimensionLocked(*target);
            }
            return true;
        } catch (...) {
            return false;
        }
    }

    // Exact-base buffer resolver matching pc_compat::scarlett_srv::ResolveBuffer.
    // Prefers the newest compatible BUFFER resource placed at the exact base
    // address with Width >= requiredBytes and without DENY_SHADER_RESOURCE.
    HRESULT ResolveBuffer(UINT64 address, UINT64 requiredBytes,
                          Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
    {
        out.Reset();
        if (!address || !requiredBytes) {
            return E_INVALIDARG;
        }
        const UINT32 stripeIdx = ThreadStripeIndex();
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

    static HRESULT ResolveBufferCallback(void* context, UINT64 address, UINT64 requiredBytes,
                                         Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
    {
        if (!context) {
            out.Reset();
            return E_NOTIMPL;
        }
        return static_cast<ScarlettResourceAddressRegistry*>(context)->ResolveBuffer(address, requiredBytes, out);
    }

    // Resolves any registered resource at exact base address first, then by
    // enclosing [baseAddress, baseAddress + backingBytes) interval. When
    // multiple aliased resources occupy the same address, prefers the newest
    // entry matching preferredDimension (if not UNKNOWN), else newest overall.
    bool ResolveAny(UINT64 address, ResolvedEntry& out,
                    D3D12_RESOURCE_DIMENSION preferredDimension = D3D12_RESOURCE_DIMENSION_UNKNOWN) noexcept
    {
        ResolveOptions options{};
        options.preferredDimension = preferredDimension;
        return ResolveAny(address, out, options);
    }

    // Overload supporting ResolveOptions (e.g. includeProxy=false to skip proxy AddRef).
    bool ResolveAny(UINT64 address, ResolvedEntry& out, const ResolveOptions& options) noexcept
    {
        if (!address) {
            out = {};
            return false;
        }
        ThreadLocalCache& tl = GetTlCache();
        const UINT32 stripeIdx = GetStripeIndex(tl);
        ReadStripe& stripe = sync_->stripes[stripeIdx];
        const D3D12_RESOURCE_DIMENSION preferredDimension = options.preferredDimension;
        const UINT64 preEpoch = sync_->mutationEpoch.load(std::memory_order_acquire);

        // Single unified TLS lookup:
        //   - Cached negative hit (entry == nullptr): return false LOCK-FREE.
        //   - Cached positive hit (entry != nullptr): acquire own-stripe lock,
        //     verify epoch unchanged, and directly TryFillResolved with zero table probes.
        const size_t addrSetIdx = TlAddrSetIndex(address, preferredDimension);
        TlAddrSlot* preCached = ((preEpoch & 1ull) == 0ull)
            ? LookupTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, preEpoch,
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
            StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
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
                StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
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
                StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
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
                StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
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
                StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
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
            StoreTlAddrInSet(tl.addrSets[addrSetIdx], registryId_, curEpoch,
                             address, preferredDimension, nullptr, 0ull, false);
        }
        out = {};
        BumpStripeCounter(stripe.misses);
        return false;
    }

    // Finds the newest live non-depth GPU-written RT/UAV target at an exact base
    // address whose geometry matches a placed texture view (e.g., an R9G9B9E5
    // texture placed over an R32_UINT UAV target at the same Xbox VA).
    bool ResolveExactBaseGpuTarget(UINT64 address,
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
        ThreadLocalCache& tl = GetTlCache();
        const UINT32 stripeIdx = GetStripeIndex(tl);
        ScopedReadLock lock(sync_->stripes[stripeIdx]);

        const BucketView smallBucket = bucketTable_.Find(address >> kBucketShift);
        const bool checkLarge = !largeSpans_.empty() && address >= largeMinBase_ && address < largeMaxEnd_;
        if (smallBucket.count == 0u && !checkLarge) {
            return false;
        }

        constexpr D3D12_RESOURCE_FLAGS kGpuColorWriteFlags =
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const SpanItem* best = nullptr;
        auto consider = [&](const SpanItem& item) noexcept {
            if (item.baseAddress != address || item.Dimension() != dim || !item.entry) {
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
        return TryFillResolved(*best->entry, 0ull, true, opts, out);
    }

    // Lightweight zero-AddRef/Release metadata query. Uses lock-free epoch-validated
    // thread-local POD cache on hot hits/misses and own-stripe SRWLOCK on cache miss.
    bool TryPeekAnyMetadata(UINT64 address, SpanMetadata& out,
                            D3D12_RESOURCE_DIMENSION preferredDimension = D3D12_RESOURCE_DIMENSION_UNKNOWN) const noexcept
    {
        if (!address) {
            out = {};
            return false;
        }
        ThreadLocalCache& tl = GetTlCache();
        const size_t metaSetIdx = TlMetaSetIndex(address, preferredDimension);
        {
            const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_acquire);
            if ((curEpoch & 1ull) == 0ull) {
                const int way = LookupTlMetaWay(tl.metaTags[metaSetIdx], registryId_, curEpoch,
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

        const UINT32 stripeIdx = GetStripeIndex(tl);
        ScopedReadLock lock(sync_->stripes[stripeIdx]);
        const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_relaxed);

        const BucketView smallBucket = bucketTable_.Find(address >> kBucketShift);
        const bool checkLarge = !largeSpans_.empty() && address >= largeMinBase_ && address < largeMaxEnd_;
        if (smallBucket.count == 0u && !checkLarge) {
            out = {};
            StoreTlMetaMiss(tl.metaTags[metaSetIdx], registryId_, curEpoch, address, preferredDimension);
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
            StoreTlMetaHit(tl.metaTags[metaSetIdx], tl.metaPayloads[metaSetIdx],
                           registryId_, curEpoch, address, preferredDimension, out);
            StoreTlAddrInSet(tl.addrSets[TlAddrSetIndex(address, preferredDimension)],
                             registryId_, curEpoch, address, preferredDimension,
                             chosen->entry, chosenOffset, chosenExact);
            return true;
        }
        out = {};
        StoreTlMetaMiss(tl.metaTags[metaSetIdx], registryId_, curEpoch, address, preferredDimension);
        return false;
    }

    // Alias for TryPeekAnyMetadata.
    bool TryQuerySpanMetadata(UINT64 address, SpanMetadata& out,
                              D3D12_RESOURCE_DIMENSION preferredDimension = D3D12_RESOURCE_DIMENSION_UNKNOWN) const noexcept
    {
        return TryPeekAnyMetadata(address, out, preferredDimension);
    }

    // Lightweight zero-AddRef/Release metadata lookup by unwrapped native resource pointer.
    bool TryPeekByNativeMetadata(const ID3D12Resource* native, SpanMetadata& out) const noexcept
    {
        if (!native) {
            out = {};
            return false;
        }
        ThreadLocalCache& tl = GetTlCache();
        const size_t setIdx = TlNativeMetaSetIndex(native);
        {
            const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_acquire);
            if ((curEpoch & 1ull) == 0ull) {
                const int way = LookupTlNativeMetaWay(tl.nativeMetaTags[setIdx], registryId_, curEpoch, native);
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
        const UINT32 stripeIdx = GetStripeIndex(tl);
        ScopedReadLock lock(sync_->stripes[stripeIdx]);
        const UINT64 curEpoch = sync_->mutationEpoch.load(std::memory_order_relaxed);
        const Entry* latest = nativeTable_.Find(native);
        if (latest == nullptr) {
            out = {};
            StoreTlNativeMetaMiss(tl.nativeMetaTags[setIdx], registryId_, curEpoch, native);
            return false;
        }
        FillSpanMetadata(*latest, 0ull, true, out);
        StoreTlNativeMetaHit(tl.nativeMetaTags[setIdx], tl.nativeMetaPayloads[setIdx],
                             registryId_, curEpoch, native, out);
        StoreTlNativeInSet(tl.nativeSets[TlNativeSetIndex(native)], registryId_, curEpoch, native, latest);
        return true;
    }

    // Resolves the newest active registration for a live unwrapped native resource.
    bool ResolveByNative(ID3D12Resource* native, ResolvedEntry& out) noexcept
    {
        ResolveOptions options{};
        return ResolveByNative(native, out, options);
    }

    bool ResolveByNative(ID3D12Resource* native, ResolvedEntry& out, const ResolveOptions& options) noexcept
    {
        if (!native) {
            out = {};
            return false;
        }
        ThreadLocalCache& tl = GetTlCache();
        const UINT32 stripeIdx = GetStripeIndex(tl);
        ReadStripe& stripe = sync_->stripes[stripeIdx];
        const UINT64 preEpoch = sync_->mutationEpoch.load(std::memory_order_acquire);
        const size_t natSetIdx = TlNativeSetIndex(native);
        TlNativeSlot* preCached = ((preEpoch & 1ull) == 0ull)
            ? LookupTlNativeInSet(tl.nativeSets[natSetIdx], registryId_, preEpoch, native)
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
            StoreTlNativeInSet(tl.nativeSets[natSetIdx], registryId_, curEpoch, native, nullptr);
            out = {};
            return false;
        }
        const bool ok = TryFillResolved(*latest, 0ull, true, options, out);
        if (ok) {
            StoreTlNativeInSet(tl.nativeSets[natSetIdx], registryId_, curEpoch, native, latest);
        } else {
            out = {};
        }
        return ok;
    }

    bool LookupByNative(ID3D12Resource* native, ResolvedEntry& out) noexcept
    {
        return ResolveByNative(native, out);
    }

    // Monotonic mutation epoch (even when quiescent, incremented twice per mutation).
    [[nodiscard]] UINT64 MutationEpoch() const noexcept
    {
        return sync_->mutationEpoch.load(std::memory_order_acquire);
    }

    Stats SnapshotStats() const noexcept
    {
        const UINT32 stripeIdx = ThreadStripeIndex();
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

    // Clears all active registrations and internal bucket indices cleanly.
    // Outstanding Registration handles safely no-op when subsequently reset.
    void Clear() noexcept
    {
        ScopedWriteLock lock(*this);
        totalUnregistered_ += activeEntries_;
        activeEntries_ = 0ull;
        largeSpans_.clear();
        largeMinBase_ = (std::numeric_limits<UINT64>::max)();
        largeMaxEnd_ = 0ull;
        bucketTable_.Clear();
        nativeTable_.Clear();
        entriesByNative_.clear();
        entriesByToken_.clear();
    }

    [[nodiscard]] size_t ActiveBucketCount() const noexcept
    {
        const UINT32 stripeIdx = ThreadStripeIndex();
        ScopedReadLock lock(sync_->stripes[stripeIdx]);
        return bucketTable_.ActiveCount();
    }

private:
    struct Entry {
        UINT64 token = 0;
        UINT64 baseAddress = 0;
        UINT64 backingBytes = 0;
        ID3D12Resource* native = nullptr;
        ID3D12Resource* proxy = nullptr;
        TryAddRefProxyFn tryAddRefProxy = nullptr;
        D3D12_RESOURCE_DESC desc{};
        D3D12_RESOURCE_DESC scarlettDesc{};
    };

    // Compact 32-byte inline span descriptor stored contiguously in buckets & largeSpans_.
    struct SpanItem {
        UINT64 baseAddress = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 tokenAndDim = 0ull;
        const Entry* entry = nullptr;

        [[nodiscard]] UINT64 Token() const noexcept { return tokenAndDim >> 8u; }
        [[nodiscard]] D3D12_RESOURCE_DIMENSION Dimension() const noexcept
        {
            return static_cast<D3D12_RESOURCE_DIMENSION>(tokenAndDim & 0xFFull);
        }
    };
    static_assert(sizeof(SpanItem) == 32u, "SpanItem must remain 32 bytes for cache density");

    struct BucketView {
        const SpanItem* items = nullptr;
        UINT32 count = 0u;
    };

    static UINT64 HashU64(UINT64 x) noexcept
    {
        x ^= x >> 30u;
        x *= 0xBF58476D1CE4E5B9ull;
        x ^= x >> 27u;
        x *= 0x94D049BB133111EBull;
        x ^= x >> 31u;
        return x;
    }

    // Power-of-two open-addressed flat hash table for 1 MiB VA buckets.
    // Bucket keys are (va >> 20), so top 20 bits are always 0; ~0 and ~0-1 are impossible keys.
    // Each slot directly owns a flat contiguous SpanItem array (single indirection on hit).
    class FlatBucketTable {
    public:
        static constexpr UINT64 kEmptyKey = ~UINT64{0};
        static constexpr UINT64 kTombstoneKey = ~UINT64{0} - 1ull;

        struct Slot {
            UINT64 key = kEmptyKey;
            SpanItem* items = nullptr;
            UINT32 count = 0u;
            UINT32 capacity = 0u;
        };

        FlatBucketTable() noexcept = default;
        ~FlatBucketTable() noexcept { Clear(); }

        FlatBucketTable(const FlatBucketTable&) = delete;
        FlatBucketTable& operator=(const FlatBucketTable&) = delete;

        [[nodiscard]] size_t ActiveCount() const noexcept { return activeCount_; }

        [[nodiscard]] BucketView Find(UINT64 key) const noexcept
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

        void PushItem(UINT64 key, const SpanItem& item)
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

        void EraseEntry(UINT64 key, const Entry* entryPtr) noexcept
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

        void UpdateEntryTokenAndDim(UINT64 key, const Entry* entryPtr, UINT64 newTokenAndDim) noexcept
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

        void Clear() noexcept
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

    private:
        static void AppendToSlot(Slot& s, const SpanItem& item)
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

        void Rehash(size_t newCap)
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

        std::vector<Slot> slots_;
        size_t slotMask_ = 0u;
        size_t activeCount_ = 0u;
        size_t tombstoneCount_ = 0u;
    };

    // Power-of-two open-addressed flat hash table mapping unwrapped native ID3D12Resource* -> newest Entry*.
    class FlatNativeTable {
    public:
        static constexpr UINT64 kEmptyKey = 0ull;
        static constexpr UINT64 kTombstoneKey = 1ull;

        struct Slot {
            UINT64 key = kEmptyKey;
            const Entry* latest = nullptr;
        };

        [[nodiscard]] const Entry* Find(const ID3D12Resource* native) const noexcept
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

        void Upsert(const ID3D12Resource* native, const Entry* latest)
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

        void UpdateExisting(const ID3D12Resource* native, const Entry* latest) noexcept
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

        void Erase(const ID3D12Resource* native) noexcept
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

        void Clear() noexcept
        {
            for (Slot& s : slots_) {
                s.key = kEmptyKey;
                s.latest = nullptr;
            }
            activeCount_ = 0u;
            tombstoneCount_ = 0u;
        }

    private:
        void Rehash(size_t newCap)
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

        std::vector<Slot> slots_;
        size_t slotMask_ = 0u;
        size_t activeCount_ = 0u;
        size_t tombstoneCount_ = 0u;
    };

    // Exactly 64 bytes per reader stripe so each thread operates on its own cache line.
    static constexpr UINT32 kStripeWriterBit = 0x80000000u;
    struct alignas(64) ReadStripe {
        SRWLOCK lock = SRWLOCK_INIT;
        std::atomic<UINT32> state{0u};
        UINT32 statePad = 0u;
        std::atomic<UINT64> exactHits{0ull};
        std::atomic<UINT64> intervalHits{0ull};
        std::atomic<UINT64> misses{0ull};
        UINT64 pad[3]{};
    };
    static_assert(sizeof(ReadStripe) == 64u, "ReadStripe must be exactly one 64-byte cache line");
    static_assert(alignof(ReadStripe) == 64u, "ReadStripe must be 64-byte aligned");

    static void BumpStripeCounter(std::atomic<UINT64>& counter) noexcept
    {
        // Per-thread isolated cache line; relaxed load+store avoids x86 LOCK XADD stall.
        counter.store(counter.load(std::memory_order_relaxed) + 1ull, std::memory_order_relaxed);
    }

    // 64-byte-aligned synchronization block allocated separately for cache-line isolation.
    struct alignas(64) StripeBlock {
        std::atomic<UINT64> mutationEpoch{2ull};
        UINT64 epochPad[7]{};
        SRWLOCK writerLock = SRWLOCK_INIT;
        UINT64 writerPad[7]{};
        ReadStripe stripes[kReadLockStripes]{};
    };
    static_assert(alignof(StripeBlock) == 64u, "StripeBlock must be 64-byte aligned");
    static_assert(offsetof(StripeBlock, writerLock) == 64u, "writerLock must be on its own cache line");
    static_assert(offsetof(StripeBlock, stripes) == 128u, "stripes must start on a 64-byte cache line");

    class ScopedReadLock {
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

    class ScopedWriteLock {
    public:
        explicit ScopedWriteLock(ScarlettResourceAddressRegistry& reg) noexcept : block_(*reg.sync_)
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
        }
        ~ScopedWriteLock() noexcept
        {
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
    };

    static UINT32 NextStripeIndex() noexcept
    {
        static std::atomic<UINT32> s_nextStripe{0u};
        return s_nextStripe.fetch_add(1u, std::memory_order_relaxed);
    }

    static UINT64 NextRegistryId() noexcept
    {
        static std::atomic<UINT64> s_nextId{1ull};
        return s_nextId.fetch_add(1ull, std::memory_order_relaxed);
    }

    // Unified thread-local POD cache (2-way set-associative, trivially destructible, zero COM refs).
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
    static_assert(sizeof(TlMetaTag) == 32u, "TlMetaTag must be 32 bytes so 2 ways fill one 64-byte cache line");
    struct TlMetaTagSet {
        TlMetaTag ways[2]{};
    };
    static_assert(sizeof(TlMetaTagSet) == 64u, "TlMetaTagSet must be exactly one 64-byte cache line");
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
    static_assert(sizeof(TlNativeMetaTagSet) == 64u, "TlNativeMetaTagSet must be exactly one 64-byte cache line");
    struct TlNativeMetaPayloadSet {
        SpanMetadata metas[2]{};
    };

    struct ThreadLocalCache {
        std::array<TlMetaTagSet, kTlMetaSets> metaTags{};
        std::array<TlNativeMetaTagSet, kTlNativeMetaSets> nativeMetaTags{};
        std::array<TlAddrSet, kTlAddrSets> addrSets{};
        std::array<TlNativeSet, kTlNativeSets> nativeSets{};
        std::array<TlMetaPayloadSet, kTlMetaSets> metaPayloads{};
        std::array<TlNativeMetaPayloadSet, kTlNativeMetaSets> nativeMetaPayloads{};
        UINT32 stripeIdxPlusOne = 0u;
    };
    static_assert(std::is_trivially_destructible_v<ThreadLocalCache>,
                  "ThreadLocalCache must remain trivially destructible");

    static ThreadLocalCache& GetTlCache() noexcept
    {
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
        return GetStripeIndex(GetTlCache());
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

    ScarlettResourceAddressRegistry()
        : registryId_(NextRegistryId()),
          sync_(AllocateStripeBlock())
    {
    }

    static StripeBlock* AllocateStripeBlock()
    {
        void* mem = ::operator new(sizeof(StripeBlock), std::align_val_t{64u});
        return ::new (mem) StripeBlock{};
    }

    static SpanItem MakeSpanItem(const Entry& e) noexcept
    {
        return SpanItem{
            e.baseAddress,
            e.backingBytes,
            (e.token << 8u) | (static_cast<UINT64>(e.desc.Dimension) & 0xFFull),
            &e,
        };
    }

    static UINT64 ComputeClampedEnd(UINT64 baseAddress, UINT64 backingBytes) noexcept
    {
        const UINT64 maxRem = (std::numeric_limits<UINT64>::max)() - baseAddress;
        return baseAddress + (backingBytes <= maxRem ? backingBytes : maxRem);
    }

    void UpdateLargeBoundsOnInsertLocked(const SpanItem& item) noexcept
    {
        if (item.baseAddress < largeMinBase_) {
            largeMinBase_ = item.baseAddress;
        }
        const UINT64 end = ComputeClampedEnd(item.baseAddress, item.backingBytes);
        if (end > largeMaxEnd_) {
            largeMaxEnd_ = end;
        }
    }

    void RecomputeLargeBoundsLocked() noexcept
    {
        largeMinBase_ = (std::numeric_limits<UINT64>::max)();
        largeMaxEnd_ = 0ull;
        for (const SpanItem& item : largeSpans_) {
            UpdateLargeBoundsOnInsertLocked(item);
        }
    }

    static std::pair<UINT64, UINT64> BucketRangeFor(UINT64 baseAddress, UINT64 backingBytes) noexcept
    {
        const UINT64 maxOffset = (std::numeric_limits<UINT64>::max)() - baseAddress;
        const UINT64 lastOffset = (backingBytes > 0ull) ? (backingBytes - 1ull) : 0ull;
        const UINT64 lastAddress = baseAddress + (lastOffset <= maxOffset ? lastOffset : maxOffset);
        return {baseAddress >> kBucketShift, lastAddress >> kBucketShift};
    }

    template<typename MapT, typename KeyT>
    static void EraseIfEmptyLocked(MapT& map, const KeyT& key) noexcept
    {
        const auto it = map.find(key);
        if (it != map.end() && it->second.empty()) {
            map.erase(it);
        }
    }

    template<typename MapT, typename KeyT>
    static void EraseEntryPtrPreserveOrderLocked(MapT& map, const KeyT& key, const Entry* entryPtr) noexcept
    {
        const auto it = map.find(key);
        if (it == map.end()) {
            return;
        }
        auto& vec = it->second;
        for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
            if (*vit == entryPtr) {
                vec.erase(vit);
                break;
            }
        }
        if (vec.empty()) {
            map.erase(it);
        }
    }

    void EraseFromSingleBucketLocked(UINT64 bucketKey, const Entry* entryPtr) noexcept
    {
        bucketTable_.EraseEntry(bucketKey, entryPtr);
    }

    void InsertIntoBucketsLocked(const SpanItem& item)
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

    void RemoveFromBucketsLocked(const Entry* entryPtr) noexcept
    {
        const auto [firstBucket, lastBucket] = BucketRangeFor(entryPtr->baseAddress, entryPtr->backingBytes);
        for (UINT64 b = firstBucket;; ++b) {
            EraseFromSingleBucketLocked(b, entryPtr);
            if (b == lastBucket) {
                break;
            }
        }
    }

    void UpdateEntryDimensionLocked(const Entry& entry) noexcept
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

    static UINT64 ComputeEffectiveSpan(const D3D12_RESOURCE_DESC& desc, UINT64 backingBytes) noexcept
    {
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc.Width > backingBytes) {
            return desc.Width;
        }
        return backingBytes;
    }

    static void FillSpanMetadata(const Entry& entry, UINT64 offset, bool exactBase, SpanMetadata& out) noexcept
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

    static bool TryFillResolved(const Entry& entry, UINT64 offset, bool exactBase,
                                const ResolveOptions& options, ResolvedEntry& out) noexcept
    {
        if (options.includeProxy && entry.proxy != nullptr) {
            if (entry.tryAddRefProxy != nullptr) {
                Microsoft::WRL::ComPtr<ID3D12Resource> proxyRef;
                if (entry.tryAddRefProxy(entry.proxy)) {
                    proxyRef.Attach(entry.proxy);
                    out.proxy = std::move(proxyRef);
                } else if (entry.native == nullptr) {
                    return false;
                } else {
                    out.proxy.Reset();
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

    struct TierWinners {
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

    void ScanTiersLocked(UINT64 address,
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

    bool TryNextLiveInTierLocked(UINT64 address,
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

    void Unregister(UINT64 baseAddress, UINT64 token) noexcept
    {
        ScopedWriteLock lock(*this);
        const auto tokenIt = entriesByToken_.find(token);
        if (tokenIt == entriesByToken_.end() || tokenIt->second.baseAddress != baseAddress) {
            return;
        }
        const Entry* entryPtr = &tokenIt->second;
        ID3D12Resource* removedNative = entryPtr->native;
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
            EraseEntryPtrPreserveOrderLocked(entriesByNative_, removedNative, entryPtr);
            const auto nit = entriesByNative_.find(removedNative);
            if (nit != entriesByNative_.end() && !nit->second.empty()) {
                nativeTable_.UpdateExisting(removedNative, nit->second.back());
            } else {
                nativeTable_.Erase(removedNative);
            }
        }
        entriesByToken_.erase(tokenIt);
        if (activeEntries_ > 0ull) {
            --activeEntries_;
        }
        ++totalUnregistered_;
    }

    UINT64 registryId_ = 0ull;
    StripeBlock* sync_ = nullptr;
    // Canonical storage: node-based unordered_map keeps Entry* pointers stable across inserts/rehashes.
    std::unordered_map<UINT64, Entry> entriesByToken_;
    std::unordered_map<ID3D12Resource*, std::vector<Entry*>> entriesByNative_;
    FlatBucketTable bucketTable_;
    FlatNativeTable nativeTable_;
    std::vector<SpanItem> largeSpans_;
    UINT64 largeMinBase_ = (std::numeric_limits<UINT64>::max)();
    UINT64 largeMaxEnd_ = 0ull;
    UINT64 nextToken_ = 0ull;
    UINT64 activeEntries_ = 0ull;
    UINT64 totalRegistered_ = 0ull;
    UINT64 totalUnregistered_ = 0ull;
};

} // namespace pc_compat
