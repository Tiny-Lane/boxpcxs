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
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

struct XMemCompatPhysicalLayoutLease;

namespace pc_compat {

class WritableBufferMigrationReservation;
struct WritableBufferTileLayout;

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
        // The registration selected by this lookup, even when a native buffer has several title VAs.
        UINT64 token = 0;
        // Byte offset of baseAddress in the complete native resource.
        UINT64 nativeBaseOffset = 0;
        // The registered window is authoritative even at native offset zero.
        bool isProjectedBuffer = false;
    };

    // Caller-owned single-threaded pre-filter for CollectOverlappingBufferAliases.
    // Prunes registrations the caller would discard anyway as proven
    // same-storage self-overlaps, before a COM AddRef and a result insertion
    // are paid for them. Reset() before each collect; prunedCount is
    // cumulative and callers diff it per collect so failed collects that the
    // caller discards also discard their prune accounting.
    struct BufferSelfOverlapFilter {
        const ID3D12Resource* selfNative = nullptr;
        const WritableBufferTileLayout* selfTiles = nullptr;
        UINT64 querySrcOff = 0ull;
        UINT64 prunedCount = 0ull;
        std::array<UINT64, 16u> seenTokens{};
        size_t seenCount = 0u;
        std::vector<UINT64> overflowTokens;

        void Reset(UINT64 srcOff) noexcept
        {
            querySrcOff = srcOff;
            seenCount = 0u;
            overflowTokens.clear();
        }
        [[nodiscard]] bool Seen(UINT64 token) const noexcept
        {
            const size_t inlineCount = (std::min)(seenCount, seenTokens.size());
            for (size_t i = 0u; i < inlineCount; ++i) {
                if (seenTokens[i] == token) return true;
            }
            for (const UINT64 seen : overflowTokens) {
                if (seen == token) return true;
            }
            return false;
        }
        void Remember(UINT64 token) noexcept
        {
            if (seenCount < seenTokens.size()) {
                seenTokens[seenCount] = token;
            } else {
                try {
                    overflowTokens.push_back(token);
                } catch (...) {
                }
            }
            ++seenCount;
        }
        [[nodiscard]] bool IsSelfSameStorage(UINT64 ovSrcOff, UINT64 dstOff, UINT64 ovBytes) const noexcept;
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
        // Populated by lookups whose key is a native resource.
        bool hasOtherNativeBindings = false;
        UINT64 nativeBaseOffset = 0;
        bool isProjectedBuffer = false;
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

    // Keep the removed native's registration gate closed until the
    // caller finishes its VA-dependent cleanup. No lock crosses a callback.
    struct NativeRetirementDeleter {
        std::shared_ptr<ScarlettResourceAddressRegistry> owner;
        void operator()(ID3D12Resource* native) const noexcept;
    };

    // Move-only removal transaction. Native is borrowed; the caller's
    // resource reference must outlive cleanup (including retirement reset).
    struct BindingRemoval {
        ID3D12Resource* native = nullptr;
        UINT64 baseAddress = 0;
        UINT64 projectionToken = 0;
        size_t remainingNativeBindings = 0;
        size_t remainingNativeOwners = 0;
        bool sameBaseStillBound = false;
        bool lastTextureBinding = false;
        std::unique_ptr<ID3D12Resource, NativeRetirementDeleter> retirement;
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
            return owner_->AttachNativeBindings(*this, nullptr, native, actualDesc);
        }

        BindingRemoval Reset() noexcept;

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

    static std::shared_ptr<ScarlettResourceAddressRegistry> Create() noexcept;

    ~ScarlettResourceAddressRegistry() noexcept;

    ScarlettResourceAddressRegistry(const ScarlettResourceAddressRegistry&) = delete;
    ScarlettResourceAddressRegistry& operator=(const ScarlettResourceAddressRegistry&) = delete;

    Registration Register(UINT64 baseAddress, UINT64 backingBytes, ID3D12Resource* native,
                          const D3D12_RESOURCE_DESC* scarlettDesc = nullptr,
                          ID3D12Resource* proxy = nullptr,
                          TryAddRefProxyFn tryAddRefProxy = nullptr,
                          bool retainProxyOwner = false) noexcept;

    // Maps exactly logicalBytes at titleBase into a native buffer. Lookup
    // offsets remain title-relative and the returned desc covers the whole buffer.
    Registration RegisterProjectedBuffer(UINT64 titleBase, UINT64 logicalBytes,
                                         ID3D12Resource* native, UINT64 nativeBaseOffset,
                                         const D3D12_RESOURCE_DESC* scarlettDesc = nullptr,
                                         ID3D12Resource* proxy = nullptr,
                                         TryAddRefProxyFn tryAddRefProxy = nullptr) noexcept;

    // Registers an unmaterialized lazy ScarlettResource proxy at baseAddress.
    // entry.native starts as nullptr and entriesByNative_ is NOT populated until
    // AttachNative() is called when the resource materializes.
    Registration RegisterLazy(UINT64 baseAddress, UINT64 backingBytes, ID3D12Resource* proxy,
                              const D3D12_RESOURCE_DESC& nativeDesc,
                              const D3D12_RESOURCE_DESC* scarlettDesc = nullptr,
                              TryAddRefProxyFn tryAddRefProxy = nullptr) noexcept;

    // Attach both proxy registrations in one transaction. A missing/stale
    // token or retirement conflict must leave every entry unmaterialized.
    // A projected result binds only the title registration and replaces its
    // allocation-sized interval with the logical buffer width.
    bool AttachNativeBindings(const Registration& primary, const Registration* secondary,
                              ID3D12Resource* native,
                              const D3D12_RESOURCE_DESC* actualDesc = nullptr,
                              bool retainProxyOwner = false,
                              std::optional<UINT64> nativeBufferOrigin = std::nullopt) noexcept;

    struct ProjectedAttachment {
        const Registration* registration;
        UINT64 nativeOrigin;
        ID3D12Resource* previousNative = nullptr;
        UINT64 previousOrigin = 0ull;
    };

    struct ProjectedFamilyPublication {
        // Publish the prepared proxy bindings or joined lease under both guards.
        // This callback must be allocation-free and must not re-enter the registry.
        void (*publish)(void*) noexcept = nullptr;
        void* context = nullptr;
        const WritableBufferMigrationReservation* reservation = nullptr;
        std::span<BindingRemoval> retired;
        bool joinExistingBacking = false;
    };

    // Cold attachment and in-place join require deferred registrations. A
    // replacement must cover every binding and owner of each reserved source.
    // The caller retains all proxies and the previous native references through
    // cleanup. It supplies one empty retirement slot per distinct source.
    HRESULT AttachProjectedFamily(std::span<const ProjectedAttachment> members,
        ID3D12Resource* native, const D3D12_RESOURCE_DESC& actualDesc, UINT64 expectedBufferEpoch,
        std::span<const XMemCompatPhysicalLayoutLease* const> layouts, UINT64 expectedMappingGeneration,
        const ProjectedFamilyPublication& publication) noexcept;

    // A committed resource can have a live proxy before any VA is exposed.
    // Its owner participates in the same native retirement gate as VA entries.
    bool AcquireNativeOwner(ID3D12Resource* native) noexcept;
    BindingRemoval ReleaseNativeOwner(ID3D12Resource* native, bool texture) noexcept;

    // Exact-base buffer resolver.
    // Prefers the newest compatible BUFFER resource placed at the exact base
    // address with Width >= requiredBytes and without DENY_SHADER_RESOURCE.
    // A projected binding is eligible only at native byte zero and within its logical span.
    HRESULT ResolveBuffer(UINT64 address, UINT64 requiredBytes,
                          Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept;

    // Resolves any registered resource at exact base address first, then by
    // enclosing [baseAddress, baseAddress + backingBytes) interval. When
    // multiple aliased resources occupy the same address, prefers the newest
    // entry matching preferredDimension (if not UNKNOWN), else newest overall.
    bool ResolveAny(UINT64 address, ResolvedEntry& out,
                    D3D12_RESOURCE_DIMENSION preferredDimension = D3D12_RESOURCE_DIMENSION_UNKNOWN) noexcept;

    // Overload supporting ResolveOptions (e.g. includeProxy=false to skip proxy AddRef).
    bool ResolveAny(UINT64 address, ResolvedEntry& out, const ResolveOptions& options) noexcept;

    // Finds the newest live non-depth GPU-written texture target (RT/UAV or
    // Flags=0 GPU-copied) at an exact base address whose geometry covers a
    // placed texture view (exact width/height/array and MipLevels >= reqMips).
    // When outHasCoLocatedTexture is non-null, sets it true if any other
    // geometry-compatible non-depth texture exists at exact address (excluding
    // excludeProxy/excludeNative) even if not yet marked GPU-written.
    bool ResolveExactBaseGpuTarget(UINT64 address,
                                   D3D12_RESOURCE_DIMENSION dim,
                                   UINT64 reqWidth,
                                   UINT reqHeight,
                                   UINT16 reqDepthOrArray,
                                   UINT16 reqMips,
                                   ResolvedEntry& out,
                                   bool* outHasCoLocatedTexture = nullptr,
                                   const ID3D12Resource* excludeProxy = nullptr,
                                   const ID3D12Resource* excludeNative = nullptr) const noexcept;

    // Collects all other live non-depth, non-MSAA native textures registered at
    // exact baseAddress with matching dimension (excluding excludeNative) so
    // GPU copies can propagate to sibling placed views sharing the same VA.
    UINT ResolveExactBasePlacedTwins(UINT64 address,
                                     D3D12_RESOURCE_DIMENSION dim,
                                     ID3D12Resource* excludeNative,
                                     std::vector<ResolvedEntry>& outSiblings) noexcept;

    // Returns true if any registered texture with a different base VA (neither
    // ownerBaseVa nor ownerAliasVa) intersects [rangeStart, rangeEnd). Used by
    // mip-on-demand probing on top mips without rejecting higher-offset mip tails.
    bool HasForeignTextureInRange(
        UINT64 ownerBaseVa,
        UINT64 ownerAliasVa,
        UINT64 rangeStart,
        UINT64 rangeEnd) const noexcept;

    // Zero-AddRef check for whether any other live native BUFFER resource
    // (excluding excludeNative) overlaps [rangeStart, rangeStart + rangeBytes).
    bool HasOverlappingBufferAlias(
        UINT64 rangeStart,
        UINT64 rangeBytes,
        const ID3D12Resource* excludeNative) const noexcept;

    // Appends one entry per overlapping registration. A null exclusion includes
    // every native resource. Allocation failure leaves
    // the caller's original entries intact. S_OK includes an empty result.
    HRESULT CollectOverlappingBufferAliases(
        UINT64 rangeStart, UINT64 rangeBytes, const ID3D12Resource* excludeNative,
        std::vector<ResolvedEntry>& outAliases, BufferSelfOverlapFilter* selfFilter = nullptr) const noexcept;

    class BufferAliasReadView final {
    public:
        BufferAliasReadView(const BufferAliasReadView&) = delete;
        BufferAliasReadView& operator=(const BufferAliasReadView&) = delete;

        HRESULT CollectBufferMetadataByNative(
            const ID3D12Resource* native, std::vector<SpanMetadata>& out) const noexcept;
        HRESULT CollectOverlappingBufferAliases(
            UINT64 rangeStart, UINT64 rangeBytes, const ID3D12Resource* excludeNative,
            std::vector<ResolvedEntry>& outAliases, BufferSelfOverlapFilter* selfFilter = nullptr) const noexcept;
        bool TryPeekBufferRegistration(UINT64 token, SpanMetadata& out) const noexcept;
        bool HasResourceOverlap(UINT64 begin, UINT64 end) const noexcept;
        // Includes deferred buffer registrations. The search is clipped to
        // logical bytes so allocation padding cannot connect two families.
        HRESULT CollectOverlappingBufferWindows(UINT64 rangeStart, UINT64 rangeBytes,
            std::vector<SpanMetadata>& out) const noexcept;

    private:
        friend class ScarlettResourceAddressRegistry;
        explicit BufferAliasReadView(const ScarlettResourceAddressRegistry& registry) noexcept
            : registry_(registry) {}

        const ScarlettResourceAddressRegistry& registry_;
    };

    // The view is valid only in visit, while one reader stripe is held. Use
    // the view for registry queries and defer registry mutations, resource
    // materialization, and GPU waits until after the visit.
    HRESULT WithBufferAliasReadView(
        HRESULT (*visit)(const BufferAliasReadView&, void*) noexcept, void* context) const noexcept;

    // Retain the exact registration's proxy without resolving an overlapping VA or taking a native reference.
    bool ResolveBufferRegistration(UINT64 token, ResolvedEntry& out) const noexcept;

    // Lightweight zero-AddRef/Release metadata query. Uses lock-free epoch-validated
    // thread-local POD cache on hot hits/misses and own-stripe SRWLOCK on cache miss.
    bool TryPeekAnyMetadata(UINT64 address, SpanMetadata& out,
                            D3D12_RESOURCE_DIMENSION preferredDimension = D3D12_RESOURCE_DIMENSION_UNKNOWN) const noexcept;

    // Lightweight zero-AddRef/Release metadata lookup by unwrapped native resource pointer.
    bool TryPeekByNativeMetadata(const ID3D12Resource* native, SpanMetadata& out) const noexcept;
    // True when the native resource has more than one live registration
    // (any dimension). SpanMetadata::hasOtherNativeBindings is buffer-only,
    // so texture callers use this dedicated query.
    [[nodiscard]] bool HasMultipleNativeBindings(const ID3D12Resource* native) const noexcept;
    // A native-only caller has no title VA to identify a projected view.
    bool TryPeekUnprojectedBufferMetadata(const ID3D12Resource* native, SpanMetadata& out) const noexcept;

    // Resolve a guest address among the bindings of this native buffer.
    bool TryPeekBufferMetadataAtAddress(const ID3D12Resource* native, UINT64 address, SpanMetadata& out,
                                        UINT64 expectedBindingToken = 0ull) const noexcept;

    // Replaces out with the buffer registrations of one native resource.
    HRESULT CollectBufferMetadataByNative(
        const ID3D12Resource* native, std::vector<SpanMetadata>& out) const noexcept;

    // Checks an exact registration even when a newer alias of this native resource also exists.
    [[nodiscard]] bool IsNativeBindingCurrent(const ID3D12Resource* native, UINT64 token) const noexcept;
    [[nodiscard]] bool IsNativeBindingPairCurrent(const ID3D12Resource* first, UINT64 firstToken,
        const ID3D12Resource* second, UINT64 secondToken) const noexcept;

    // Resolves the newest active registration for a live unwrapped native resource.
    bool ResolveByNative(ID3D12Resource* native, ResolvedEntry& out) noexcept;

    bool ResolveByNative(ID3D12Resource* native, ResolvedEntry& out, const ResolveOptions& options) noexcept;

    bool LookupByNative(ID3D12Resource* native, ResolvedEntry& out) noexcept
    {
        return ResolveByNative(native, out);
    }

    // Cache identity remains unique across registry object address reuse.
    [[nodiscard]] UINT64 RegistryId() const noexcept { return registryId_; }

    // Monotonic mutation epoch (even when quiescent, incremented twice per mutation).
    [[nodiscard]] UINT64 MutationEpoch() const noexcept
    {
        return sync_->mutationEpoch.load(std::memory_order_acquire);
    }

    // Monotonic buffer-only mutation epoch (even when quiescent; unaffected by texture streaming).
    [[nodiscard]] UINT64 BufferMutationEpoch() const noexcept
    {
        return sync_->bufferMutationEpoch.load(std::memory_order_acquire);
    }

    // Monotonic texture-only mutation epoch (even when quiescent; unaffected by buffer churn).
    [[nodiscard]] UINT64 TextureMutationEpoch() const noexcept
    {
        return sync_->textureMutationEpoch.load(std::memory_order_acquire);
    }

    Stats SnapshotStats() const noexcept;

    // Leaf-only callback invoked under the registry write lock whenever a VA
    // mapping is added, attached, removed, or cleared. Callbacks must not
    // re-enter ScarlettResourceAddressRegistry.
    using VaMutationCallbackFn = void (*)(
        void* ctx, UINT64 baseAddress, UINT64 spanBytes, bool isClear) noexcept;
    void SetVaMutationCallback(VaMutationCallbackFn fn, void* ctx) noexcept;

    // Optional hook invoked AFTER Unregister() releases all registry locks,
    // only when the last VA binding of a native texture is removed. Removing
    // one alias must not discard coherency state used by surviving bindings.
    // This is a VA registry notification, not a native COM retirement signal.
    using NativeUnregisterHookFn = void (*)(ID3D12Resource* native) noexcept;
    static void SetNativeUnregisterHook(NativeUnregisterHookFn fn) noexcept
    {
        NativeUnregisterHookStorage().store(fn, std::memory_order_release);
    }
    [[nodiscard]] static NativeUnregisterHookFn GetNativeUnregisterHook() noexcept
    {
        return NativeUnregisterHookStorage().load(std::memory_order_acquire);
    }

    // Clears all active registrations and internal bucket indices cleanly.
    // Outstanding Registration handles safely no-op when subsequently reset.
    void Clear() noexcept;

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
        UINT64 nativeBaseOffset = 0;
        bool isProjectedBuffer = false;
        bool holdsProxyOwner = false;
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
        ~FlatBucketTable() noexcept;

        FlatBucketTable(const FlatBucketTable&) = delete;
        FlatBucketTable& operator=(const FlatBucketTable&) = delete;

        [[nodiscard]] BucketView Find(UINT64 key) const noexcept;
        void PushItem(UINT64 key, const SpanItem& item);
        void EraseEntry(UINT64 key, const Entry* entryPtr) noexcept;
        void UpdateEntryTokenAndDim(UINT64 key, const Entry* entryPtr, UINT64 newTokenAndDim) noexcept;
        void UpdateEntryBytes(UINT64 key, const Entry* entryPtr, UINT64 bytes) noexcept;
        void Clear() noexcept;

    private:
        static void AppendToSlot(Slot& s, const SpanItem& item);
        void Rehash(size_t newCap);

        std::vector<Slot> slots_;
        size_t slotMask_ = 0u;
        size_t activeCount_ = 0u;
        size_t tombstoneCount_ = 0u;
    };

    // Power-of-two open-addressed flat hash table mapping unwrapped native ID3D12Resource* -> newest Entry*
    // plus live bindingCount (eliminating secondary entriesByNative_ probes on hot misses).
    class FlatNativeTable {
    public:
        static constexpr UINT64 kEmptyKey = 0ull;
        static constexpr UINT64 kTombstoneKey = 1ull;

        struct Slot {
            UINT64 key = kEmptyKey;
            const Entry* latest = nullptr;
            UINT32 bindingCount = 0u;
            UINT32 pad = 0u;
        };

        struct LookupResult {
            const Entry* latest = nullptr;
            UINT32 bindingCount = 0u;
        };

        [[nodiscard]] LookupResult Find(const ID3D12Resource* native) const noexcept;
        void Upsert(const ID3D12Resource* native, const Entry* latest, UINT32 bindingCount);
        void UpdateExisting(const ID3D12Resource* native, const Entry* latest, UINT32 bindingCount) noexcept;
        void Erase(const ID3D12Resource* native) noexcept;
        void Clear() noexcept;

    private:
        void Rehash(size_t newCap);

        std::vector<Slot> slots_;
        size_t slotMask_ = 0u;
        size_t activeCount_ = 0u;
        size_t tombstoneCount_ = 0u;
    };

    // Power-of-two open-addressed flat hash table mapping registration token -> Entry*
    // for zero-node-chase O(1) reads on IsNativeBindingCurrent / TryPeekBufferMetadataAtAddress.
    class FlatTokenTable {
    public:
        static constexpr UINT64 kEmptyKey = 0ull;
        static constexpr UINT64 kTombstoneKey = ~UINT64{0};

        struct Slot {
            UINT64 key = kEmptyKey;
            const Entry* entry = nullptr;
        };

        [[nodiscard]] const Entry* Find(UINT64 token) const noexcept;
        void Upsert(UINT64 token, const Entry* entry);
        void Erase(UINT64 token) noexcept;
        void Clear() noexcept;

    private:
        void Rehash(size_t newCap);

        std::vector<Slot> slots_;
        size_t slotMask_ = 0u;
        size_t activeCount_ = 0u;
        size_t tombstoneCount_ = 0u;
    };

    // Cache-line-aligned C++20 atomic seqlock range snapshot (zero non-atomic data races).
    struct alignas(64) AtomicRangeBounds {
        std::atomic<UINT64> seq{0ull};
        std::atomic<UINT64> count{0ull};
        std::atomic<UINT64> minBase{(std::numeric_limits<UINT64>::max)()};
        std::atomic<UINT64> maxEnd{0ull};
        UINT64 pad[4]{};

        struct Snapshot {
            UINT64 count = 0ull;
            UINT64 minBase = (std::numeric_limits<UINT64>::max)();
            UINT64 maxEnd = 0ull;
        };

        [[nodiscard]] bool TrySnapshot(Snapshot& out) const noexcept
        {
            const UINT64 s0 = seq.load(std::memory_order_acquire);
            if ((s0 & 1ull) != 0ull) {
                return false;
            }
            const UINT64 c = count.load(std::memory_order_acquire);
            const UINT64 mn = minBase.load(std::memory_order_acquire);
            const UINT64 mx = maxEnd.load(std::memory_order_acquire);
            std::atomic_thread_fence(std::memory_order_acquire);
            const UINT64 s1 = seq.load(std::memory_order_acquire);
            if (s0 != s1) {
                return false;
            }
            out = Snapshot{c, mn, mx};
            return true;
        }

        void PublishLocked(UINT64 newCount, UINT64 newMinBase, UINT64 newMaxEnd) noexcept
        {
            const UINT64 s = seq.load(std::memory_order_relaxed);
            seq.store(s + 1ull, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_release);
            count.store(newCount, std::memory_order_relaxed);
            minBase.store(newMinBase, std::memory_order_relaxed);
            maxEnd.store(newMaxEnd, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            seq.store(s + 2ull, std::memory_order_release);
        }
    };
    static_assert(sizeof(AtomicRangeBounds) == 64u, "AtomicRangeBounds must be exactly one 64-byte cache line");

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

    // 64-byte-aligned synchronization block allocated separately for cache-line isolation.
    struct alignas(64) StripeBlock {
        std::atomic<UINT64> mutationEpoch{2ull};
        std::atomic<UINT64> bufferMutationEpoch{2ull};
        std::atomic<UINT64> textureMutationEpoch{2ull};
        UINT64 epochPad[5]{};
        SRWLOCK writerLock = SRWLOCK_INIT;
        UINT64 writerPad[7]{};
        AtomicRangeBounds bufBounds{};
        AtomicRangeBounds exactTexBounds{};
        ReadStripe stripes[kReadLockStripes]{};
    };
    static_assert(alignof(StripeBlock) == 64u, "StripeBlock must be 64-byte aligned");
    static_assert(offsetof(StripeBlock, writerLock) == 64u, "writerLock must be on its own cache line");
    static_assert(offsetof(StripeBlock, bufBounds) == 128u, "bufBounds must start on a 64-byte cache line");
    static_assert(offsetof(StripeBlock, exactTexBounds) == 192u, "exactTexBounds must start on a 64-byte cache line");
    static_assert(offsetof(StripeBlock, stripes) == 256u, "stripes must start on a 64-byte cache line");

    class ScopedReadLock;
    class ScopedWriteLock;
    struct ThreadLocalCache;
    struct TierWinners;

    ScarlettResourceAddressRegistry();

    static StripeBlock* AllocateStripeBlock();
    static SpanItem MakeSpanItem(const Entry& e) noexcept;
    void UpdateLargeBoundsOnInsertLocked(const SpanItem& item) noexcept;
    void RecomputeLargeBoundsLocked() noexcept;
    void NoteNativeBufferInsertedLocked(UINT64 baseAddress, UINT64 backingBytes) noexcept;
    void NoteNativeBufferRemovedLocked(UINT64 baseAddress, UINT64 backingBytes) noexcept;
    void RecomputeNativeBufferBoundsLocked() noexcept;
    void NoteExactBaseTextureInsertedLocked(UINT64 baseAddress) noexcept;
    void NoteExactBaseTextureRemovedLocked(UINT64 baseAddress) noexcept;
    void RecomputeExactBaseTextureBoundsLocked() noexcept;
    bool HasForeignTextureInRangeLocked(UINT64 ownerBaseVa, UINT64 ownerAliasVa,
        UINT64 rangeStart, UINT64 rangeEnd) const noexcept;

    template<typename MapT, typename KeyT>
    static void EraseIfEmptyLocked(MapT& map, const KeyT& key) noexcept
    {
        const auto it = map.find(key);
        if (it != map.end() && it->second.entries.empty() && !it->second.pendingRetirements && !it->second.proxyOwners) {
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
        auto& vec = it->second.entries;
        for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
            if (*vit == entryPtr) {
                vec.erase(vit);
                break;
            }
        }
        if (vec.empty() && !it->second.pendingRetirements && !it->second.proxyOwners) {
            map.erase(it);
        }
    }

    void EraseFromSingleBucketLocked(UINT64 bucketKey, const Entry* entryPtr) noexcept;
    void InsertIntoBucketsLocked(const SpanItem& item);
    void RemoveFromBucketsLocked(const Entry* entryPtr, UINT64 bytes) noexcept;
    void TrimBufferSpanLocked(Entry& entry, UINT64 logicalBytes) noexcept;
    void UpdateEntryDimensionLocked(const Entry& entry, D3D12_RESOURCE_DIMENSION prevDim) noexcept;
    HRESULT CollectOverlappingBufferAliasesLocked(
        UINT64 rangeStart, UINT64 rangeBytes, const ID3D12Resource* excludeNative,
        std::vector<ResolvedEntry>& outAliases, BufferSelfOverlapFilter* selfFilter) const noexcept;
    template<typename Visit>
    void VisitOverlappingBufferSpansLocked(UINT64 rangeStart, UINT64 rangeEnd, Visit&& visit) const;
    static void FillSpanMetadata(const Entry& entry, UINT64 offset, bool exactBase, SpanMetadata& out) noexcept;
    void FillNativeSpanMetadataLocked(const Entry& entry, SpanMetadata& out) const noexcept;
    static bool TryFillResolved(const Entry& entry, UINT64 offset, bool exactBase,
                                const ResolveOptions& options, ResolvedEntry& out) noexcept;
    void ScanTiersLocked(UINT64 address,
                         D3D12_RESOURCE_DIMENSION preferredDimension,
                         const BucketView& smallBucket,
                         bool checkLarge,
                         TierWinners& w) const noexcept;
    bool TryNextLiveInTierLocked(UINT64 address,
                                 D3D12_RESOURCE_DIMENSION preferredDimension,
                                 bool wantExact,
                                 bool wantPreferred,
                                 UINT64 prevOffset,
                                 UINT64 prevToken,
                                 const BucketView& smallBucket,
                                 bool checkLarge,
                                 const ResolveOptions& options,
                                 ResolvedEntry& out) const noexcept;
    BindingRemoval Unregister(UINT64 baseAddress, UINT64 token,
                              const std::shared_ptr<ScarlettResourceAddressRegistry>& owner) noexcept;
    void CompleteNativeRetirement(ID3D12Resource* native) noexcept;
    void NotifyVaMutationLocked(UINT64 baseAddress, UINT64 spanBytes, bool isClear) const noexcept;
    static std::atomic<NativeUnregisterHookFn>& NativeUnregisterHookStorage() noexcept
    {
        static std::atomic<NativeUnregisterHookFn> s_hook{nullptr};
        return s_hook;
    }

    UINT64 registryId_ = 0ull;
    StripeBlock* sync_ = nullptr;
    // Canonical storage: node-based unordered_map keeps Entry* pointers stable across inserts/rehashes.
    std::unordered_map<UINT64, Entry> entriesByToken_;
    struct NativeBindings {
        std::vector<Entry*> entries;
        size_t pendingRetirements = 0u;
        size_t proxyOwners = 0u;
    };
    // Records are allocated at registration; unregister never allocates.
    // Keep an empty record until its last cleanup token is released.
    std::unordered_map<ID3D12Resource*, NativeBindings> entriesByNative_;
    FlatBucketTable bucketTable_;
    FlatBucketTable exactBaseTextures_;
    FlatNativeTable nativeTable_;
    FlatTokenTable tokenTable_;
    std::vector<SpanItem> largeSpans_;
    std::vector<SpanItem> largeTextures_;
    UINT64 largeMinBase_ = (std::numeric_limits<UINT64>::max)();
    UINT64 largeMaxEnd_ = 0ull;
    UINT64 activeNativeBufCount_ = 0ull;
    UINT64 bufMinBase_ = (std::numeric_limits<UINT64>::max)();
    UINT64 bufMaxEnd_ = 0ull;
    UINT64 activeExactTexCount_ = 0ull;
    UINT64 exactTexMinBase_ = (std::numeric_limits<UINT64>::max)();
    UINT64 exactTexMaxBase_ = 0ull;
    UINT64 nextToken_ = 0ull;
    UINT64 activeEntries_ = 0ull;
    UINT64 totalRegistered_ = 0ull;
    UINT64 totalUnregistered_ = 0ull;
    VaMutationCallbackFn vaMutationCallback_ = nullptr;
    void* vaMutationCtx_ = nullptr;
};

inline void ScarlettResourceAddressRegistry::NativeRetirementDeleter::operator()(
    ID3D12Resource* native) const noexcept
{
    if (owner && native) owner->CompleteNativeRetirement(native);
}

inline ScarlettResourceAddressRegistry::BindingRemoval
ScarlettResourceAddressRegistry::Registration::Reset() noexcept
{
    BindingRemoval result{};
    if (owner_ && token_ != 0ull) {
        result = owner_->Unregister(baseAddress_, token_, owner_);
        const auto hook = ScarlettResourceAddressRegistry::GetNativeUnregisterHook();
        if (hook && result.lastTextureBinding) hook(result.native);
    }
    owner_.reset();
    baseAddress_ = 0ull;
    token_ = 0ull;
    return result;
}

} // namespace pc_compat
