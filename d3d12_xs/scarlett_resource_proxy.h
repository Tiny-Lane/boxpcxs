#pragma once

#include "scarlett_resource_format_policy.h"
#include "scarlett_resource_registry.h"
#include "memory/scarlett_writable_buffer_use.h"
#include "../common/scarlett_native_unwrap.h"

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace pc_compat {

namespace scarlett_resource_detail {

struct ReservedBackingRange {
    UINT_PTR begin = 0u;
    UINT_PTR end = 0u;
    SIZE_T demandCommittedBytes = 0u;
};

// Tracks MEM_RESERVE-only texture VA ranges so GetGPUVirtualAddress() never eagerly
// commits shadow RAM, while any direct CPU read/write through the returned VA still
// commits only the touched 64 KiB slice on demand (and Map() commits in-place).
class DemandCommitRegistry final {
public:
    DemandCommitRegistry() noexcept = default;

    bool Register(void* base, SIZE_T size, std::atomic<UINT64>* committedBytesCounter) noexcept
    {
        if (!base || size == 0u || !alive_.load(std::memory_order_acquire)) {
            return false;
        }
        const UINT_PTR begin = reinterpret_cast<UINT_PTR>(base);
        if (size > UINTPTR_MAX - begin) {
            return false;
        }
        const UINT_PTR end = begin + size;
        ScopedLockGuardDepth lockGuard;
        AcquireSRWLockExclusive(&lock_);
        if (!alive_.load(std::memory_order_relaxed)) {
            ReleaseSRWLockExclusive(&lock_);
            return false;
        }
        if (committedBytesCounter) {
            committedBytesCounter_ = committedBytesCounter;
        }
        if (!vehHandle_) {
            vehHandle_ = AddVectoredExceptionHandler(1u, &VectoredHandler);
        }
        bool ok = false;
        try {
            auto it = std::lower_bound(
                ranges_.begin(), ranges_.end(), begin,
                [](const ReservedBackingRange& r, UINT_PTR addr) noexcept { return r.begin < addr; });
            if (it == ranges_.end() || it->begin != begin) {
                ranges_.insert(it, ReservedBackingRange{begin, end, 0u});
                count_.store(ranges_.size(), std::memory_order_release);
            }
            ok = true;
        } catch (...) {
            ok = false;
        }
        ReleaseSRWLockExclusive(&lock_);
        return ok;
    }

    // Unregisters base and returns the cumulative bytes already demand-committed
    // through the vectored handler so callers committing the full reservation
    // do not double-count lazy backing bytes.
    SIZE_T Unregister(void* base) noexcept
    {
        if (!base || !alive_.load(std::memory_order_acquire)) {
            return 0u;
        }
        const UINT_PTR begin = reinterpret_cast<UINT_PTR>(base);
        SIZE_T demandCommitted = 0u;
        ScopedLockGuardDepth lockGuard;
        AcquireSRWLockExclusive(&lock_);
        auto it = std::lower_bound(
            ranges_.begin(), ranges_.end(), begin,
            [](const ReservedBackingRange& r, UINT_PTR addr) noexcept { return r.begin < addr; });
        if (it != ranges_.end() && it->begin == begin) {
            demandCommitted = it->demandCommittedBytes;
            ranges_.erase(it);
            count_.store(ranges_.size(), std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&lock_);
        return demandCommitted;
    }

    static DemandCommitRegistry& Instance() noexcept
    {
        // Intentionally leaked process-wide singleton so RemoveVectoredExceptionHandler
        // is never invoked under DllMain loader lock.
        static DemandCommitRegistry* const s_registry = new DemandCommitRegistry();
        return *s_registry;
    }

private:
    ~DemandCommitRegistry() noexcept = default;

    static LONG CALLBACK VectoredHandler(PEXCEPTION_POINTERS ep) noexcept
    {
        if (InExclusiveLockDepth() != 0u) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        if (!ep || !ep->ExceptionRecord ||
            ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
            ep->ExceptionRecord->NumberParameters < 2u) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        auto& reg = Instance();
        if (!reg.alive_.load(std::memory_order_acquire) ||
            reg.count_.load(std::memory_order_acquire) == 0u) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        const UINT_PTR faultAddr = static_cast<UINT_PTR>(ep->ExceptionRecord->ExceptionInformation[1]);
        UINT_PTR chunkBegin = 0u;
        SIZE_T commitBytes = 0u;
        std::atomic<UINT64>* counter = nullptr;
        AcquireSRWLockShared(&reg.lock_);
        auto it = std::upper_bound(
            reg.ranges_.begin(), reg.ranges_.end(), faultAddr,
            [](UINT_PTR addr, const ReservedBackingRange& r) noexcept { return addr < r.begin; });
        if (it != reg.ranges_.begin()) {
            --it;
            if (faultAddr >= it->begin && faultAddr < it->end) {
                constexpr UINT_PTR kCommitChunk = 65536u;
                chunkBegin = (std::max)(it->begin, faultAddr & ~(kCommitChunk - 1u));
                const UINT_PTR chunkEnd = (std::min)(it->end, chunkBegin + kCommitChunk);
                commitBytes = static_cast<SIZE_T>(chunkEnd - chunkBegin);
                counter = reg.committedBytesCounter_;
            }
        }
        ReleaseSRWLockShared(&reg.lock_);
        if (commitBytes > 0u &&
            VirtualAlloc(reinterpret_cast<void*>(chunkBegin), commitBytes,
                         MEM_COMMIT, PAGE_READWRITE) != nullptr) {
            // Track committed bytes on the range entry so a later full Map() commit
            // accounts only the delta.
            ScopedLockGuardDepth lockGuard;
            AcquireSRWLockExclusive(&reg.lock_);
            auto rit = std::upper_bound(
                reg.ranges_.begin(), reg.ranges_.end(), faultAddr,
                [](UINT_PTR addr, const ReservedBackingRange& r) noexcept { return addr < r.begin; });
            if (rit != reg.ranges_.begin()) {
                --rit;
                if (faultAddr >= rit->begin && faultAddr < rit->end) {
                    const SIZE_T maxRangeBytes = static_cast<SIZE_T>(rit->end - rit->begin);
                    const SIZE_T remaining = (maxRangeBytes > rit->demandCommittedBytes)
                        ? (maxRangeBytes - rit->demandCommittedBytes)
                        : 0u;
                    const SIZE_T delta = (std::min)(commitBytes, remaining);
                    rit->demandCommittedBytes += delta;
                    commitBytes = delta;
                }
            }
            ReleaseSRWLockExclusive(&reg.lock_);
            if (counter && commitBytes > 0u) {
                counter->fetch_add(commitBytes, std::memory_order_relaxed);
            }
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    static uint32_t& InExclusiveLockDepth() noexcept
    {
        thread_local uint32_t depth = 0u;
        return depth;
    }

    struct ScopedLockGuardDepth {
        ScopedLockGuardDepth() noexcept { ++InExclusiveLockDepth(); }
        ~ScopedLockGuardDepth() noexcept { --InExclusiveLockDepth(); }
    };

    SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<ReservedBackingRange> ranges_;
    std::atomic<size_t> count_{0u};
    PVOID vehHandle_ = nullptr;
    std::atomic<bool> alive_{true};
    std::atomic<UINT64>* committedBytesCounter_ = nullptr;
};

} // namespace scarlett_resource_detail

class ScarlettResource;
struct WritableBufferFamilyPlan;

// Backing-layer aliasing topology contract shared between P0-M1 (Alias Pool Heap)
// and P0-R5 (Compute UAV cross-alias fast-skip).
enum class AliasBackingTopology : uint8_t {
    SinglePhysicalBacking = 0,
    AliasPoolGpuOwned = 1,
    MultiReplicaShared = 2,
};

struct AliasBackingTopologyInfo {
    AliasBackingTopology topology = AliasBackingTopology::SinglePhysicalBacking;
    uint64_t physicalStorageId = 0ull;
    uint64_t aliasTopologyGen = 0ull;
    uint64_t aliasHeapOffset = 0ull;

    [[nodiscard]] constexpr bool SharesPhysicalBackingWith(
        const AliasBackingTopologyInfo& other,
        uint64_t selfByteOffset = 0ull,
        uint64_t otherByteOffset = 0ull) const noexcept
    {
        return physicalStorageId != 0ull &&
               physicalStorageId == other.physicalStorageId &&
               aliasHeapOffset + selfByteOffset == other.aliasHeapOffset + otherByteOffset;
    }
};
static_assert(std::is_trivially_copyable_v<AliasBackingTopologyInfo>);

// Lifetime-safe weak handle to a ScarlettResource. Allows descriptor tables,
// clear-view maps, and provenance caches to reference a lazy ScarlettResource
// without forming a COM refcount cycle. AcquireStrong() returns a live ComPtr
// only while refcount > 0; Release() clears raw under lock before delete this.
struct ScarlettResourceLazyHandle {
    SRWLOCK lock = SRWLOCK_INIT;
    ScarlettResource* raw = nullptr;

    [[nodiscard]] Microsoft::WRL::ComPtr<ScarlettResource> AcquireStrong() noexcept;
};

struct ScarlettResourceMaterialization {
    Microsoft::WRL::ComPtr<ID3D12Resource> native;
    std::optional<UINT64> nativeBufferOrigin;
    std::optional<bool> isDefaultHeapOverride;
    bool preserveTitleAddressIdentity = false;
    bool isAliasedPoolResource = false;
    std::optional<AliasBackingTopology> aliasBackingTopology;
    uint64_t physicalStorageId = 0ull;
    uint64_t aliasHeapOffset = 0ull;
    std::shared_ptr<void> extraDestroyOwner;
};

using ScarlettResourceMaterializerFn = HRESULT (*)(
    void* ctx,
    ScarlettResource& self,
    ScarlettResourceMaterialization& result) noexcept;

// Optional group materialization runs before the per-proxy native lock.
// S_FALSE selects ordinary materialization. Failure leaves the proxy cold.
using ScarlettResourceFamilyMaterializerFn = HRESULT (*)(void* ctx, ScarlettResource& self) noexcept;

struct ScarlettResourceLazySpec {
    ScarlettResourceMaterializerFn fn = nullptr;
    ScarlettResourceFamilyMaterializerFn familyFn = nullptr;
    std::shared_ptr<void> owner;
    void* ctx = nullptr;
    ID3D12Device* desktopDevice = nullptr; // AddRef'd into ComPtr on ScarlettResource
    D3D12_RESOURCE_DESC nativeDesc{};
    D3D12_HEAP_PROPERTIES plannedHeap{};
    D3D12_CLEAR_VALUE plannedClear{};
    bool hasPlannedClear = false;
    UINT64 estBytes = 0u;
    D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_COMMON;
    bool plannedPackedHdrCastable = false;
    bool mayMaterializeProjectedBuffer = false;
    bool aliasedPoolCandidate = false;
    AliasBackingTopology aliasBackingTopology = AliasBackingTopology::SinglePhysicalBacking;
    uint64_t physicalStorageId = 0ull;
    uint64_t aliasHeapOffset = 0ull;
    std::shared_ptr<ScarlettResourceAddressRegistry> registry;
};

struct ScarlettResourceRetirement {
    ScarlettResourceAddressRegistry::BindingRemoval owned;
    ScarlettResourceAddressRegistry::BindingRemoval primary;
    bool hasSurvivingNativeBinding = false;
};

using ScarlettResourceDestroyCallback =
    void (*)(void* ctx, ID3D12Resource* nativeResource,
             const ScarlettResourceRetirement& retirement) noexcept;

using ScarlettResourceLazyDestroyCallback =
    void (*)(void* ctx, ScarlettResource* self, UINT64 lazyDeferredBytes) noexcept;

struct ScarlettResourceDestroyHook {
    ScarlettResourceDestroyCallback fn = nullptr;
    std::shared_ptr<void> owner;
    void* ctx = nullptr;
    UINT64 lazyDeferredBytes = 0ull;
    ScarlettResourceLazyDestroyCallback lazyDestroyFn = nullptr;
};

// Thin COM proxy around a desktop ID3D12Resource that models Xbox Scarlett UMA
// semantics for GetGPUVirtualAddress() and Map()/Unmap():
//   - Resources placed at an explicit title address (CreateResourceFromAddressX)
//     return that title virtual address from GetGPUVirtualAddress().
//   - Committed/mock resources without an explicit title address lazily allocate
//     64 KiB-aligned zero-initialized CPU-writable memory on first
//     GetGPUVirtualAddress() or Map() call, avoiding desktop D3D12's 0 return
//     value for textures and DEFAULT-heap Map() debug errors.
// Unwrap() recovers the underlying native ID3D12Resource* at every desktop
// D3D12 API boundary (RTV/DSV/SRV/UAV, PresentX, MakeResident, barriers, etc.).
class __declspec(uuid("a3e91f62-4b8c-4d71-9f2a-7c51d8e06b44"))
ScarlettResource final : public ID3D12Resource {
public:
    static HRESULT PublishColdWritableBufferFamily(
        const WritableBufferFamilyPlan& plan, std::span<ScarlettResource* const> members,
        ID3D12Resource& initializedBacking) noexcept;
    HRESULT JoinWritableBufferFamily(const WritableBufferFamilyPlan& plan) noexcept;

    [[nodiscard]] UINT64 TitleRegistrationToken() const noexcept { return registration_.Token(); }
    [[nodiscard]] UINT64 TitleRegistrationRegistryId() const noexcept { return registry_ ? registry_->RegistryId() : 0ull; }

    struct Stats {
        UINT64 gpuVaCalls = 0;
        UINT64 titleAddressHits = 0;
        UINT64 lazyBackingAllocs = 0;
        UINT64 lazyBackingBytes = 0;
        UINT64 mapCalls = 0;
        UINT64 lazyResourcesCreated = 0;
        UINT64 lazyResourcesMaterialized = 0;
    };

    struct TexMapSample {
        UINT64 width = 0;
        UINT height = 0;
        UINT format = 0;
        UINT flags = 0;
        UINT64 hits = 0;
        UINT8 isDefault = 0;
        UINT8 materialized = 0;
        UINT8 readHint = 0;
        UINT8 dimension = 0;
        UINT16 depthOrArray = 1;
        UINT16 subresource = 0;
        UINT8 hasDataPtr = 0;
        UINT8 offsetNonZero = 0;
        UINT16 mipLevels = 1;
    };

    struct TexMapStats {
        UINT64 totalCalls = 0;
        UINT64 defaultHeapCalls = 0;
        UINT64 gpuTargetCalls = 0;
        UINT64 gpuTargetReadHintCalls = 0;
        UINT32 sampleCount = 0;
        TexMapSample samples[8]{};
    };

    using MappedTextureReadbackAcquireFn = void* (*)(
        ID3D12Resource* nativeTexture,
        const D3D12_RESOURCE_DESC& scarlettDesc,
        UINT subresource,
        const D3D12_RANGE* readRange,
        bool hasReadRange) noexcept;
    using MappedTextureReadbackForgetFn = void (*)(ID3D12Resource* nativeTexture) noexcept;
    struct MappedTextureMapBeginInfo {
        ID3D12Resource* nativeTexture = nullptr;
        D3D12_RESOURCE_DESC scarlettDesc{};
        UINT64 titleAddress = 0ull;
        const void* cpuData = nullptr;
        UINT64 cpuBytes = 0ull;
        UINT subresource = 0u;
        uint64_t otherOpenSubresourcesMask = 0ull;
        bool otherOpenAbove63 = false;
    };
    struct MappedTextureUnmapCommitInfo {
        ID3D12Resource* nativeTexture = nullptr;
        D3D12_RESOURCE_DESC scarlettDesc{};
        UINT64 titleAddress = 0ull;
        const void* cpuData = nullptr;
        UINT64 cpuBytes = 0ull;
        UINT subresource = 0u;
        bool hasWrittenRange = false;
        bool sawUnboundedUnmap = false;
        bool unmatchedUnmap = false;
        UINT64 writtenBegin = 0ull;
        UINT64 writtenEnd = 0ull;
        uint64_t otherOpenSubresourcesMask = 0ull;
        bool otherOpenAbove63 = false;
    };
    using MappedTextureMapBeginFn = void (*)(const MappedTextureMapBeginInfo& info) noexcept;
    using MappedTextureUnmapCommitFn = void (*)(const MappedTextureUnmapCommitInfo& info) noexcept;

    static void SetMappedTextureReadbackHooks(
        MappedTextureReadbackAcquireFn acquireFn,
        MappedTextureReadbackForgetFn forgetFn) noexcept
    {
        sMappedTexReadbackAcquireHook_.store(acquireFn, std::memory_order_release);
        sMappedTexReadbackForgetHook_.store(forgetFn, std::memory_order_release);
    }

    static void SetMappedTextureUnmapCommitHooks(
        MappedTextureMapBeginFn beginFn,
        MappedTextureUnmapCommitFn commitFn) noexcept
    {
        sMappedTexMapBeginHook_.store(beginFn, std::memory_order_release);
        sMappedTexUnmapCommitHook_.store(commitFn, std::memory_order_release);
    }

    // Optional destroyHook.fn is invoked exactly once in ~ScarlettResource() (BEFORE
    // native_.Reset()) if and only if Wrap() succeeds.
    static HRESULT Wrap(ID3D12Resource* native, UINT64 titleAddress, UINT64 backingBytes,
                        bool isDefaultHeap, REFIID iid, void** out,
                        const std::shared_ptr<ScarlettResourceAddressRegistry>& registry = nullptr,
                        const D3D12_RESOURCE_DESC* scarlettDesc = nullptr,
                        ScarlettResourceDestroyHook destroyHook = {},
                        std::optional<UINT64> nativeBufferOrigin = std::nullopt) noexcept
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (!native) {
            return E_INVALIDARG;
        }
        if (!Supports(iid)) {
            return E_NOINTERFACE;
        }

        D3D12_RESOURCE_DESC resolvedScarlettDesc{};
        if (!scarlettDesc ||
            !scarlett_format_policy_detail::ReadStructSafePolicy(scarlettDesc, resolvedScarlettDesc)) {
            resolvedScarlettDesc = native->GetDesc();
        }
        if (nativeBufferOrigin) {
            const auto desc = native->GetDesc();
            const UINT64 logicalWidth = resolvedScarlettDesc.Width;
            if (!registry || !isDefaultHeap || !titleAddress || !logicalWidth ||
                resolvedScarlettDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                logicalWidth > backingBytes || logicalWidth > UINT64_MAX - titleAddress ||
                *nativeBufferOrigin > desc.Width || logicalWidth > desc.Width - *nativeBufferOrigin) {
                return E_INVALIDARG;
            }
            // The committed title mapping can include padding after the last
            // logical byte, which remains outside this resource's views.
            backingBytes = logicalWidth;
        }

        auto* wrapper = new (std::nothrow) ScarlettResource(
            native, titleAddress, backingBytes, isDefaultHeap, registry, resolvedScarlettDesc,
            std::move(destroyHook), nativeBufferOrigin);
        if (!wrapper) {
            return E_OUTOFMEMORY;
        }
        if (registry && !wrapper->nativeOwnerRegistered_) {
            // Never publish a missing title binding or purge another owner's
            // native state if an allocation/reuse registration was refused.
            wrapper->destroyHook_.fn = nullptr;
            wrapper->destroyHook_.lazyDestroyFn = nullptr;
            delete wrapper;
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        }
        *out = wrapper->Interface(iid);
        return S_OK;
    }

    // Creates a lazy ScarlettResource proxy that allocates 0 bytes of Desktop GPU
    // VRAM/L0 until EnsureNative() / Unwrap() is first invoked.
    static HRESULT CreateLazy(
        const ScarlettResourceLazySpec& spec,
        UINT64 titleAddress,
        UINT64 backingBytes,
        bool isDefaultHeap,
        REFIID iid,
        void** out,
        const std::shared_ptr<ScarlettResourceAddressRegistry>& registry = nullptr,
        const D3D12_RESOURCE_DESC* scarlettDesc = nullptr,
        ScarlettResourceDestroyHook destroyHook = {}) noexcept
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (!spec.fn || !spec.desktopDevice) {
            return E_INVALIDARG;
        }
        if (!Supports(iid)) {
            return E_NOINTERFACE;
        }

        D3D12_RESOURCE_DESC resolvedScarlettDesc{};
        if (!scarlettDesc ||
            !scarlett_format_policy_detail::ReadStructSafePolicy(scarlettDesc, resolvedScarlettDesc)) {
            resolvedScarlettDesc = spec.nativeDesc;
        }

        std::shared_ptr<ScarlettResourceLazyHandle> handle;
        try {
            handle = std::make_shared<ScarlettResourceLazyHandle>();
        } catch (...) {
            return E_OUTOFMEMORY;
        }

        if (destroyHook.lazyDeferredBytes == 0ull) {
            destroyHook.lazyDeferredBytes = spec.estBytes;
        }

        const auto effectiveRegistry = registry ? registry : spec.registry;
        auto* wrapper = new (std::nothrow) ScarlettResource(
            spec, titleAddress, backingBytes, isDefaultHeap, effectiveRegistry,
            resolvedScarlettDesc, std::move(destroyHook), std::move(handle));
        if (!wrapper) {
            return E_OUTOFMEMORY;
        }
        if (effectiveRegistry && titleAddress && !wrapper->registration_.Valid()) {
            // Caller rolls back deferred allocation accounting on failure.
            wrapper->destroyHook_.fn = nullptr;
            wrapper->destroyHook_.lazyDestroyFn = nullptr;
            delete wrapper;
            return E_OUTOFMEMORY;
        }
        sLazyResourcesCreated_.fetch_add(1ull, std::memory_order_relaxed);
        *out = wrapper->Interface(iid);
        return S_OK;
    }

    static HRESULT CreateLazy(
        const ScarlettResourceLazySpec& spec,
        UINT64 titleAddress,
        UINT64 backingBytes,
        bool isDefaultHeap,
        const D3D12_RESOURCE_DESC* scarlettDesc,
        const ScarlettResourceDestroyHook* destroyHook,
        ID3D12Resource** outResource,
        const std::shared_ptr<ScarlettResourceAddressRegistry>& registry = nullptr) noexcept
    {
        if (!outResource) {
            return E_POINTER;
        }
        *outResource = nullptr;
        ScarlettResourceDestroyHook hookCopy = destroyHook ? *destroyHook : ScarlettResourceDestroyHook{};
        void* rawOut = nullptr;
        const HRESULT hr = CreateLazy(spec, titleAddress, backingBytes, isDefaultHeap,
                                      __uuidof(ID3D12Resource), &rawOut, registry,
                                      scarlettDesc, std::move(hookCopy));
        if (SUCCEEDED(hr)) {
            *outResource = static_cast<ID3D12Resource*>(rawOut);
        }
        return hr;
    }

    static Microsoft::WRL::ComPtr<ScarlettResource> AcquireFromResource(ID3D12Resource* resource) noexcept
    {
        Microsoft::WRL::ComPtr<ScarlettResource> result;
        if (!resource) {
            return result;
        }
        void* view = nullptr;
        if (SUCCEEDED(resource->QueryInterface(__uuidof(ScarlettResource), &view)) && view) {
            result.Attach(static_cast<ScarlettResource*>(view));
        }
        return result;
    }

    // Returns a borrowed ScarlettResource* if resource is a ScarlettResource proxy,
    // else nullptr. Keep the input interface alive across use.
    static ScarlettResource* TryFromResource(ID3D12Resource* resource) noexcept
    {
        if (!resource) {
            return nullptr;
        }
        void* view = nullptr;
        if (FAILED(resource->QueryInterface(__uuidof(ScarlettResource), &view)) || !view) {
            return nullptr;
        }
        auto* wrapper = static_cast<ScarlettResource*>(view);
        wrapper->Release();
        return wrapper;
    }

    // Returns the underlying native desktop resource ONLY if already materialized
    // (NEVER triggers lazy allocation). Non-wrapped inputs are returned unchanged.
    static ID3D12Resource* UnwrapIfMaterialized(ID3D12Resource* resource) noexcept
    {
        if (!resource) {
            return nullptr;
        }
        void* view = nullptr;
        if (FAILED(resource->QueryInterface(__uuidof(ScarlettResource), &view))) {
            return resource;
        }
        auto* wrapper = static_cast<ScarlettResource*>(view);
        ID3D12Resource* native = wrapper->NativeResourceIfMaterialized();
        wrapper->Release();
        return native;
    }

    // Returns a borrowed pointer to the underlying native desktop resource.
    // Materializes lazy resources on demand. Keep the input interface alive
    // across the native call. Non-wrapped inputs are returned unchanged.
    static ID3D12Resource* Unwrap(ID3D12Resource* resource) noexcept
    {
        if (!resource) {
            return nullptr;
        }
        void* view = nullptr;
        if (FAILED(resource->QueryInterface(__uuidof(ScarlettResource), &view))) {
            return resource;
        }
        auto* wrapper = static_cast<ScarlettResource*>(view);
        ID3D12Resource* native = wrapper->EnsureNative();
        wrapper->Release();
        return native;
    }

    static void MaterializeRegisteredBuffer(ScarlettResourceAddressRegistry& registry,
        UINT64 titleVa, ScarlettResourceAddressRegistry::ResolvedEntry& entry) noexcept
    {
        if (entry.native || !entry.proxy || entry.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return;
        auto* proxy = TryFromResource(entry.proxy.Get());
        ID3D12Resource* const native = proxy ? proxy->EnsureNative() : entry.proxy.Get();
        if (!native) return;
        if (proxy && proxy->HasBufferProjection()) {
            // A planned allocation can become a subrange of a different
            // native buffer. Refresh the exact registration, including bounds.
            entry.isProjectedBuffer = true;
            ScarlettResourceAddressRegistry::SpanMetadata published{};
            if (!registry.TryPeekBufferMetadataAtAddress(native, titleVa, published, entry.token) ||
                !published.isProjectedBuffer) return;
            entry.backingBytes = published.backingBytes;
            entry.offset = published.offset;
            entry.nativeBaseOffset = published.nativeBaseOffset;
            entry.desc = published.desc;
        } else {
            entry.desc = native->GetDesc();
        }
        entry.native = native;
    }

    static ID3D12DeviceChild* UnwrapDeviceChild(ID3D12DeviceChild* object) noexcept
    {
        if (!object) {
            return nullptr;
        }
        void* view = nullptr;
        if (FAILED(object->QueryInterface(__uuidof(ScarlettResource), &view))) {
            return object;
        }
        auto* wrapper = static_cast<ScarlettResource*>(view);
        ID3D12DeviceChild* native = wrapper->EnsureNative();
        wrapper->Release();
        return native;
    }

    static Stats SnapshotStats() noexcept
    {
        return Stats{
            sGpuVaCalls_.load(std::memory_order_relaxed),
            sTitleAddressHits_.load(std::memory_order_relaxed),
            sLazyBackingAllocs_.load(std::memory_order_relaxed),
            sLazyBackingBytes_.load(std::memory_order_relaxed),
            sMapCalls_.load(std::memory_order_relaxed),
            sLazyResourcesCreated_.load(std::memory_order_relaxed),
            sLazyResourcesMaterialized_.load(std::memory_order_relaxed),
        };
    }

    static TexMapStats SnapshotTexMapStats() noexcept
    {
        TexMapStats out{};
        out.totalCalls = sTexMapTotal_.load(std::memory_order_relaxed);
        out.defaultHeapCalls = sTexMapDefault_.load(std::memory_order_relaxed);
        out.gpuTargetCalls = sTexMapGpuTarget_.load(std::memory_order_relaxed);
        out.gpuTargetReadHintCalls = sTexMapGpuTargetReadHint_.load(std::memory_order_relaxed);
        AcquireSRWLockShared(&sTexMapSampleLock_);
        out.sampleCount = sTexMapSampleCount_.load(std::memory_order_acquire);
        for (UINT32 i = 0u; i < out.sampleCount && i < 8u; ++i) {
            out.samples[i] = sTexMapSamples_[i];
        }
        ReleaseSRWLockShared(&sTexMapSampleLock_);
        return out;
    }

    [[nodiscard]] bool IsMaterialized() const noexcept
    {
        return nativeMaterialized_.load(std::memory_order_acquire);
    }

    // Returns true when this resource (or its lazy materialization plan) supports
    // direct Relaxed Format Casting between R32_UINT/R32_TYPELESS and R9G9B9E5_SHAREDEXP
    // without forcing lazy GPU materialization.
    [[nodiscard]] bool IsPackedHdrCastable() const noexcept
    {
        return packedHdrCastable_.load(std::memory_order_acquire);
    }

    // Queries packed-HDR castability on either a ScarlettResource proxy (without
    // triggering lazy materialization) or a raw native ID3D12Resource*.
    [[nodiscard]] static bool IsResourceOrProxyPackedHdrCastable(ID3D12Resource* resource) noexcept
    {
        if (!resource) {
            return false;
        }
        auto proxy = AcquireFromResource(resource);
        if (proxy) {
            return proxy->IsPackedHdrCastable();
        }
        return IsResourcePackedHdrCastable(resource);
    }

    // Physical-PFN alias pool heap predicates for BarrierX ALIASING / DISCARD translation.
    // Neither predicate forces lazy materialization.
    static constexpr GUID kAliasedPoolResourceGuid = {
        0x5f3c8d21u, 0x9b42u, 0x4e7au,
        {0xa1u, 0x6cu, 0x38u, 0xd4u, 0x72u, 0x0eu, 0xb5u, 0x93u}};

    static constexpr GUID kAliasBackingTopologyGuid = {
        0x7a4e19c3u, 0x3f85u, 0x4b12u,
        {0x8cu, 0x29u, 0x64u, 0xe1u, 0x0au, 0x7bu, 0x52u, 0xd8u}};

    static uint64_t AllocatePhysicalStorageId() noexcept
    {
        return sNextPhysicalStorageId_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    }

    static bool SetNativeAliasBackingTopology(
        ID3D12Resource* native, const AliasBackingTopologyInfo& info) noexcept
    {
        if (!native) return false;
        return SUCCEEDED(native->SetPrivateData(
            kAliasBackingTopologyGuid, static_cast<UINT>(sizeof(info)), &info));
    }

    [[nodiscard]] static bool TryGetNativeAliasBackingTopology(
        ID3D12Resource* native, AliasBackingTopologyInfo& out) noexcept
    {
        out = {};
        if (!native) return false;
        UINT sz = static_cast<UINT>(sizeof(out));
        return SUCCEEDED(native->GetPrivateData(kAliasBackingTopologyGuid, &sz, &out)) &&
               sz == static_cast<UINT>(sizeof(out));
    }

    static bool MarkNativeAliasedPoolResource(ID3D12Resource* native) noexcept
    {
        if (!native) return false;
        const UINT8 tag = 1u;
        return SUCCEEDED(native->SetPrivateData(kAliasedPoolResourceGuid, sizeof(tag), &tag));
    }

    [[nodiscard]] static bool IsNativeAliasedPoolResource(ID3D12Resource* native) noexcept
    {
        if (!native) return false;
        UINT8 tag = 0u;
        UINT sz = sizeof(tag);
        return SUCCEEDED(native->GetPrivateData(kAliasedPoolResourceGuid, &sz, &tag)) &&
               sz == sizeof(tag) && tag != 0u;
    }

    [[nodiscard]] AliasBackingTopology BackingTopology() const noexcept
    {
        return static_cast<AliasBackingTopology>(
            aliasBackingTopology_.load(std::memory_order_acquire));
    }

    [[nodiscard]] uint64_t PhysicalStorageId() const noexcept
    {
        return physicalStorageId_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint64_t AliasTopologyGen() const noexcept
    {
        return aliasTopologyGen_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint64_t AliasHeapOffset() const noexcept
    {
        return aliasHeapOffset_.load(std::memory_order_acquire);
    }

    [[nodiscard]] AliasBackingTopologyInfo SnapshotAliasBackingTopology() const noexcept
    {
        AcquireSRWLockShared(&backingLock_);
        const AliasBackingTopologyInfo info{
            static_cast<AliasBackingTopology>(
                aliasBackingTopology_.load(std::memory_order_acquire)),
            physicalStorageId_.load(std::memory_order_acquire),
            aliasTopologyGen_.load(std::memory_order_acquire),
            aliasHeapOffset_.load(std::memory_order_acquire)};
        ReleaseSRWLockShared(&backingLock_);
        return info;
    }

    uint64_t SetAliasBackingTopology(
        AliasBackingTopology topology,
        uint64_t physicalStorageId = 0ull,
        bool bumpGen = true,
        std::optional<uint64_t> aliasHeapOffset = std::nullopt) noexcept
    {
        AcquireSRWLockExclusive(&backingLock_);
        if (physicalStorageId != 0ull) {
            physicalStorageId_.store(physicalStorageId, std::memory_order_release);
        }
        if (aliasHeapOffset.has_value()) {
            aliasHeapOffset_.store(*aliasHeapOffset, std::memory_order_release);
        }
        aliasBackingTopology_.store(static_cast<uint8_t>(topology), std::memory_order_release);
        const uint64_t gen = bumpGen
            ? (aliasTopologyGen_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull)
            : aliasTopologyGen_.load(std::memory_order_acquire);
        if (nativeMaterialized_.load(std::memory_order_acquire) && native_) {
            const AliasBackingTopologyInfo info{
                topology,
                physicalStorageId_.load(std::memory_order_relaxed),
                gen,
                aliasHeapOffset_.load(std::memory_order_relaxed)};
            (void)SetNativeAliasBackingTopology(native_.Get(), info);
        }
        ReleaseSRWLockExclusive(&backingLock_);
        return gen;
    }

    uint64_t BumpAliasTopologyGen() noexcept
    {
        AcquireSRWLockExclusive(&backingLock_);
        const uint64_t gen = aliasTopologyGen_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
        if (nativeMaterialized_.load(std::memory_order_acquire) && native_) {
            const AliasBackingTopologyInfo info{
                static_cast<AliasBackingTopology>(
                    aliasBackingTopology_.load(std::memory_order_relaxed)),
                physicalStorageId_.load(std::memory_order_relaxed),
                gen,
                aliasHeapOffset_.load(std::memory_order_relaxed)};
            (void)SetNativeAliasBackingTopology(native_.Get(), info);
        }
        ReleaseSRWLockExclusive(&backingLock_);
        return gen;
    }

    [[nodiscard]] static AliasBackingTopologyInfo QueryResourceOrProxyAliasBackingTopology(
        ID3D12Resource* resource) noexcept
    {
        if (!resource) return {};
        if (auto proxy = AcquireFromResource(resource)) {
            return proxy->SnapshotAliasBackingTopology();
        }
        AliasBackingTopologyInfo info{};
        if (TryGetNativeAliasBackingTopology(resource, info)) {
            return info;
        }
        if (IsNativeAliasedPoolResource(resource)) {
            return AliasBackingTopologyInfo{
                AliasBackingTopology::AliasPoolGpuOwned, 0ull, 1ull};
        }
        return {};
    }

    [[nodiscard]] static bool IsResourceOrProxyAliasPoolGpuOwned(ID3D12Resource* resource) noexcept
    {
        return QueryResourceOrProxyAliasBackingTopology(resource).topology ==
               AliasBackingTopology::AliasPoolGpuOwned;
    }

    [[nodiscard]] bool IsAliasedPoolCandidate() const noexcept
    {
        return aliasedPoolCandidate_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool IsAliasedPoolResource() const noexcept
    {
        return aliasedPoolResource_.load(std::memory_order_acquire);
    }

    [[nodiscard]] ID3D12Resource* NativeResourceIfMaterialized() const noexcept
    {
        return nativeMaterialized_.load(std::memory_order_acquire) ? native_.Get() : nullptr;
    }

    [[nodiscard]] Microsoft::WRL::ComPtr<ID3D12Resource> AcquireNativeIfMaterialized() const noexcept
    {
        if (!nativeMaterialized_.load(std::memory_order_acquire)) {
            return {};
        }
        AcquireSRWLockShared(&nativeLock_);
        Microsoft::WRL::ComPtr<ID3D12Resource> res = native_;
        ReleaseSRWLockShared(&nativeLock_);
        return res;
    }

    ID3D12Resource* EnsureNative() noexcept
    {
        if (nativeMaterialized_.load(std::memory_order_acquire)) {
            return native_.Get();
        }
        auto tryMaterializeFamily = [&]() noexcept -> bool {
            if (!lazySpec_.familyFn) {
                return false;
            }
            // Take a strong context reference before dropping the proxy lock.
            // Another first use can publish the family and release this spec.
            std::shared_ptr<void> owner;
            void* context = nullptr;
            ScarlettResourceFamilyMaterializerFn familyFn = nullptr;
            AcquireSRWLockExclusive(&nativeLock_);
            if (nativeMaterialized_.load(std::memory_order_relaxed)) {
                ReleaseSRWLockExclusive(&nativeLock_);
                return true;
            }
            owner = lazySpec_.owner;
            context = lazySpec_.ctx ? lazySpec_.ctx : owner.get();
            familyFn = lazySpec_.familyFn;
            ReleaseSRWLockExclusive(&nativeLock_);
            if (!familyFn) {
                return false;
            }
            const HRESULT grouped = familyFn(context, *this);
            return grouped != S_FALSE;
        };
        if (lazySpec_.familyFn && !aliasedPoolCandidate_.load(std::memory_order_acquire)) {
            if (tryMaterializeFamily()) {
                return NativeResourceIfMaterialized();
            }
        }
        std::shared_ptr<void> releasedSpecOwner;
        for (int attempt = 0; attempt < 2; ++attempt) {
            bool retryViaFamily = false;
            AcquireSRWLockExclusive(&nativeLock_);
            if (!nativeMaterialized_.load(std::memory_order_relaxed) && lazySpec_.fn) {
                ScarlettResourceMaterialization created;
                void* const ctx = lazySpec_.ctx ? lazySpec_.ctx : lazySpec_.owner.get();
                const HRESULT hr = lazySpec_.fn(ctx, *this, created);
                if (hr == S_FALSE && !created.native && attempt == 0 && lazySpec_.familyFn) {
                    // AliasPool declined this candidate (vaRej / lateFallback): promote
                    // to projected WritableBufferFamily fallback before standalone commit.
                    aliasedPoolCandidate_.store(false, std::memory_order_release);
                    AcquireSRWLockExclusive(&backingLock_);
                    mayMaterializeProjectedBuffer_.store(true, std::memory_order_release);
                    ReleaseSRWLockExclusive(&backingLock_);
                    retryViaFamily = true;
                } else if (SUCCEEDED(hr) && created.native) {
                    const D3D12_RESOURCE_DESC actualDesc = created.native->GetDesc();
                    const bool castable = IsResourcePackedHdrCastable(created.native.Get());
                    AcquireSRWLockExclusive(&backingLock_);
                    const bool effectiveIsDefaultHeap = created.isDefaultHeapOverride.value_or(
                        isDefaultHeap_.load(std::memory_order_acquire));
                    // A private CPU shadow is a different memory identity. Never
                    // publish it as part of a title buffer's physical projection.
                    const bool validProjection = !created.nativeBufferOrigin ||
                        (mayMaterializeProjectedBuffer_.load(std::memory_order_acquire) && registry_ &&
                         effectiveIsDefaultHeap && titleAddress_ &&
                         !ownedBacking_.load(std::memory_order_relaxed) && !ownedRegistration_.Valid());
                    const bool attached = validProjection && (!registry_ || registry_->AttachNativeBindings(
                        registration_, &ownedRegistration_, created.native.Get(), &actualDesc,
                        /*retainProxyOwner=*/true, created.nativeBufferOrigin));
                    if (attached) {
                        if (created.preserveTitleAddressIdentity) {
                            preserveTitleAddressIdentity_.store(true, std::memory_order_release);
                        }
                        if (created.isDefaultHeapOverride.has_value()) {
                            isDefaultHeap_.store(*created.isDefaultHeapOverride, std::memory_order_release);
                            if (!*created.isDefaultHeapOverride) {
                                mayMaterializeProjectedBuffer_.store(false, std::memory_order_release);
                            }
                        }
                        if (created.isAliasedPoolResource) {
                            aliasedPoolResource_.store(true, std::memory_order_release);
                        }
                        const auto resolvedTopology = created.aliasBackingTopology.value_or(
                            created.isAliasedPoolResource
                                ? AliasBackingTopology::AliasPoolGpuOwned
                                : static_cast<AliasBackingTopology>(
                                    aliasBackingTopology_.load(std::memory_order_relaxed)));
                        const auto prevTopology = static_cast<AliasBackingTopology>(
                            aliasBackingTopology_.load(std::memory_order_relaxed));
                        const uint64_t prevStorageId = physicalStorageId_.load(std::memory_order_relaxed);
                        const uint64_t prevHeapOffset = aliasHeapOffset_.load(std::memory_order_relaxed);
                        uint64_t resolvedStorageId = created.physicalStorageId != 0ull
                            ? created.physicalStorageId
                            : prevStorageId;
                        if (resolvedStorageId == 0ull) {
                            resolvedStorageId = AllocatePhysicalStorageId();
                        }
                        const uint64_t resolvedHeapOffset =
                            created.isAliasedPoolResource ? created.aliasHeapOffset : 0ull;
                        aliasBackingTopology_.store(
                            static_cast<uint8_t>(resolvedTopology), std::memory_order_release);
                        physicalStorageId_.store(resolvedStorageId, std::memory_order_release);
                        aliasHeapOffset_.store(resolvedHeapOffset, std::memory_order_release);
                        uint64_t gen = aliasTopologyGen_.load(std::memory_order_relaxed);
                        if (resolvedTopology != prevTopology ||
                            resolvedStorageId != prevStorageId ||
                            resolvedHeapOffset != prevHeapOffset) {
                            gen = aliasTopologyGen_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
                        }
                        AliasBackingTopologyInfo existingNativeInfo{};
                        if (TryGetNativeAliasBackingTopology(created.native.Get(), existingNativeInfo) &&
                            existingNativeInfo.aliasTopologyGen > gen) {
                            gen = existingNativeInfo.aliasTopologyGen;
                            aliasTopologyGen_.store(gen, std::memory_order_release);
                        }
                        const AliasBackingTopologyInfo publishedInfo{
                            resolvedTopology, resolvedStorageId, gen, resolvedHeapOffset};
                        (void)SetNativeAliasBackingTopology(created.native.Get(), publishedInfo);
                        if (created.isAliasedPoolResource) {
                            (void)MarkNativeAliasedPoolResource(created.native.Get());
                        }
                        if (created.extraDestroyOwner) {
                            extraDestroyOwner_ = std::move(created.extraDestroyOwner);
                        }
                        nativeOwnerRegistered_ = registry_ != nullptr;
                        native_ = std::move(created.native);
                        nativeBufferOrigin_ = created.nativeBufferOrigin;
                        packedHdrCastable_.store(castable, std::memory_order_release);
                        nativeMaterialized_.store(true, std::memory_order_release);
                    }
                    ReleaseSRWLockExclusive(&backingLock_);
                    if (attached) {
                        ReleaseDeferredCharge();
                        lazySpec_.fn = nullptr;
                        lazySpec_.ctx = nullptr;
                        releasedSpecOwner = std::move(lazySpec_.owner);
                        sLazyResourcesMaterialized_.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    // Failed attachment keeps the deferred proxy retryable.
                    // The candidate's native lifetime tag owns its charge.
                }
            }
            ID3D12Resource* result = nativeMaterialized_.load(std::memory_order_acquire) ? native_.Get() : nullptr;
            ReleaseSRWLockExclusive(&nativeLock_);
            releasedSpecOwner.reset();
            if (retryViaFamily) {
                if (tryMaterializeFamily()) {
                    return NativeResourceIfMaterialized();
                }
                continue;
            }
            return result;
        }
        return NativeResourceIfMaterialized();
    }

    [[nodiscard]] std::shared_ptr<ScarlettResourceLazyHandle> GetLazyHandle() const noexcept
    {
        AcquireSRWLockShared(&handleLock_);
        if (lazyHandle_) {
            auto copy = lazyHandle_;
            ReleaseSRWLockShared(&handleLock_);
            return copy;
        }
        ReleaseSRWLockShared(&handleLock_);

        AcquireSRWLockExclusive(&handleLock_);
        if (!lazyHandle_) {
            try {
                auto handle = std::make_shared<ScarlettResourceLazyHandle>();
                handle->raw = const_cast<ScarlettResource*>(this);
                lazyHandle_ = std::move(handle);
            } catch (...) {
            }
        }
        auto copy = lazyHandle_;
        ReleaseSRWLockExclusive(&handleLock_);
        return copy;
    }

    [[nodiscard]] const D3D12_RESOURCE_DESC& PlannedNativeDesc() const noexcept { return plannedNativeDesc_; }
    [[nodiscard]] const D3D12_HEAP_PROPERTIES& PlannedHeap() const noexcept { return plannedHeap_; }
    [[nodiscard]] const D3D12_CLEAR_VALUE* PlannedClearValue() const noexcept
    {
        return hasPlannedClear_ ? &plannedClear_ : nullptr;
    }
    [[nodiscard]] D3D12_RESOURCE_STATES InitialState() const noexcept { return initialState_; }
    [[nodiscard]] UINT64 EstimatedBytes() const noexcept { return estBytes_; }
    [[nodiscard]] UINT64 TitleAddress() const noexcept { return titleAddress_; }
    [[nodiscard]] const D3D12_RESOURCE_DESC& ScarlettDesc() const noexcept { return scarlettDesc_; }
    [[nodiscard]] D3D12_RESOURCE_DESC1 BuildScarlettDesc1() const noexcept
    {
        D3D12_RESOURCE_DESC1 desc1{};
        desc1.Dimension = scarlettDesc_.Dimension;
        desc1.Alignment = scarlettDesc_.Alignment;
        desc1.Width = scarlettDesc_.Width;
        desc1.Height = scarlettDesc_.Height;
        desc1.DepthOrArraySize = scarlettDesc_.DepthOrArraySize;
        desc1.MipLevels = scarlettDesc_.MipLevels;
        desc1.Format = scarlettDesc_.Format;
        desc1.SampleDesc = scarlettDesc_.SampleDesc;
        desc1.Layout = scarlettDesc_.Layout;
        desc1.Flags = scarlettDesc_.Flags;
        desc1.SamplerFeedbackMipRegion = {0u, 0u, 0u};
        return desc1;
    }
    [[nodiscard]] bool IsDefaultHeap() const noexcept { return isDefaultHeap_.load(std::memory_order_acquire); }

    [[nodiscard]] bool MayMaterializeProjectedBuffer() const noexcept
    {
        // The backing may already contain GPU writes from another proxy.
        // Callers cannot infer CPU ownership from this proxy being deferred.
        return mayMaterializeProjectedBuffer_.load(std::memory_order_acquire) && !IsMaterialized();
    }

    [[nodiscard]] bool HasBufferProjection() const noexcept
    {
        // The lazy materializer publishes the origin before the native becomes
        // visible. The origin stays immutable after that publication.
        return nativeMaterialized_.load(std::memory_order_acquire) && nativeBufferOrigin_.has_value();
    }

    [[nodiscard]] UINT64 BufferProjectionToken() const noexcept
    {
        return HasBufferProjection() ? registration_.Token() : 0ull;
    }

    struct NativeBufferBinding {
        Microsoft::WRL::ComPtr<ID3D12Resource> native;
        std::optional<UINT64> origin;
        UINT64 logicalBytes = 0ull;
        UINT64 token = 0ull;
        UINT64 titleAddress = 0ull;
        UINT64 registryId = 0ull;

        [[nodiscard]] bool TranslateRange(UINT64& offset, UINT64 bytes) const noexcept
        {
            if (!origin) return true;
            if (offset > logicalBytes || bytes > logicalBytes - offset) return false;
            offset += *origin;
            return true;
        }
    };

    // Retain the buffer and its coordinates under the same publication lock.
    // Do not use the borrowed EnsureNative result to record the operation.
    [[nodiscard]] NativeBufferBinding AcquireNativeBufferBinding() noexcept
    {
        if (!EnsureNative()) return {};
        return SnapshotNativeBufferBinding();
    }

    // Inspect a binding without materializing a deferred resource.
    [[nodiscard]] NativeBufferBinding SnapshotNativeBufferBinding() const noexcept
    {
        AcquireSRWLockShared(&nativeLock_);
        NativeBufferBinding binding{native_, nativeBufferOrigin_, scarlettDesc_.Width, registration_.Token(),
            titleAddress_, TitleRegistrationRegistryId()};
        ReleaseSRWLockShared(&nativeLock_);
        return binding;
    }

    [[nodiscard]] bool TranslateBufferRange(UINT64& offset, UINT64 bytes) const noexcept
    {
        if (!HasBufferProjection()) return true;
        if (offset > scarlettDesc_.Width || bytes > scarlettDesc_.Width - offset) return false;
        offset += *nativeBufferOrigin_;
        return true;
    }

    [[nodiscard]] void* ActiveCpuAddress() const noexcept
    {
        if (void* owned = ownedBacking_.load(std::memory_order_acquire)) {
            return owned;
        }
        if (titleAddress_ != 0ull) {
            return reinterpret_cast<void*>(static_cast<UINT_PTR>(titleAddress_));
        }
        return nullptr;
    }

    [[nodiscard]] UINT64 ActiveCpuBytes() const noexcept
    {
        if (ownedBacking_.load(std::memory_order_acquire) != nullptr) {
            return backingBytes_;
        }
        if (titleAddress_ != 0ull) {
            return HasBufferProjection() ? scarlettDesc_.Width : mapBytes_;
        }
        return 0ull;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (IsEqualIID(iid, pc_compat::kScarlettNativeResourceUnwrapIid)) {
            ID3D12Resource* const nat = EnsureNative();
            if (!nat) {
                return E_FAIL;
            }
            *out = nat;
            nat->AddRef();
            return S_OK;
        }
        if (!Supports(iid)) {
            return E_NOINTERFACE;
        }
        *out = Interface(iid);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (!remaining) {
            std::shared_ptr<ScarlettResourceLazyHandle> handle;
            AcquireSRWLockExclusive(&handleLock_);
            handle = lazyHandle_;
            ReleaseSRWLockExclusive(&handleLock_);
            if (handle) {
                AcquireSRWLockExclusive(&handle->lock);
                handle->raw = nullptr;
                ReleaseSRWLockExclusive(&handle->lock);
            }
            delete this;
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* bytes, void* data) noexcept override
    {
        if (!IsMaterialized()) {
            static_cast<void>(guid);
            static_cast<void>(bytes);
            static_cast<void>(data);
            return DXGI_ERROR_NOT_FOUND;
        }
        return native_->GetPrivateData(guid, bytes, data);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT bytes, const void* data) noexcept override
    {
        if (!IsMaterialized()) {
            static_cast<void>(guid);
            static_cast<void>(bytes);
            static_cast<void>(data);
            return S_OK;
        }
        return native_->SetPrivateData(guid, bytes, data);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* value) noexcept override
    {
        if (!IsMaterialized()) {
            static_cast<void>(guid);
            static_cast<void>(value);
            return S_OK;
        }
        return native_->SetPrivateDataInterface(guid, value);
    }

    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) noexcept override
    {
        if (!IsMaterialized()) {
            static_cast<void>(name);
            return S_OK;
        }
        return native_->SetName(name);
    }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID iid, void** out) noexcept override
    {
        if (!IsMaterialized()) {
            if (!out) {
                return E_POINTER;
            }
            *out = nullptr;
            if (!desktopDevice_) {
                return E_NOINTERFACE;
            }
            return desktopDevice_->QueryInterface(iid, out);
        }
        return native_->GetDevice(iid, out);
    }

    HRESULT STDMETHODCALLTYPE Map(UINT subresource, const D3D12_RANGE* readRange, void** data) noexcept override
    {
        sMapCalls_.fetch_add(1, std::memory_order_relaxed);
        // Load isDefaultHeap_ (acquire) BEFORE preserveTitleAddressIdentity_ (acquire) to
        // pair with EnsureNative()'s release-store order (preserveTitleAddressIdentity_ then isDefaultHeap_).
        const bool isDefault = IsDefaultHeap();
        if (scarlettDesc_.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            RecordTexMapTelemetry(isDefault, subresource, readRange, data != nullptr);
        }
        const bool preserveTitleIdentity = preserveTitleAddressIdentity_.load(std::memory_order_acquire);
        if (!isDefault && !preserveTitleIdentity) {
            if (IsMaterialized()) {
                return native_->Map(subresource, readRange, data);
            }
            // If a lazy CPU-mappable resource has no writable title backing,
            // materialize and map the native heap directly instead of allocating
            // a detached shadow RAM buffer that would diverge after EnsureNative().
            if (!IsRangeWritable(titleAddress_, mapBytes_)) {
                if (ID3D12Resource* nat = EnsureNative()) {
                    return nat->Map(subresource, readRange, data);
                }
            }
        }
        static_cast<void>(subresource);
        static_cast<void>(readRange);
        if (data) {
            if (isDefault &&
                scarlettDesc_.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                IsMaterialized()) {
                if (auto* acquireFn = sMappedTexReadbackAcquireHook_.load(std::memory_order_acquire)) {
                    D3D12_RANGE rr{};
                    const bool hasRr = readRange &&
                        scarlett_format_policy_detail::ReadStructSafePolicy(readRange, rr);
                    if (void* rbPtr = acquireFn(native_.Get(), scarlettDesc_, subresource,
                                                hasRr ? &rr : nullptr, hasRr)) {
                        *data = rbPtr;
                        return S_OK;
                    }
                }
            }
            void* ptr = nullptr;
            const bool projected = HasBufferProjection();
            if (preserveTitleIdentity && titleAddress_ != 0ull) {
                ptr = reinterpret_cast<void*>(static_cast<UINT_PTR>(titleAddress_));
            } else if (IsRangeWritable(titleAddress_, projected ? scarlettDesc_.Width : mapBytes_)) {
                ptr = reinterpret_cast<void*>(static_cast<UINT_PTR>(titleAddress_));
            } else if (!projected &&
                       scarlettDesc_.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                       IsRangePartiallyWritableTitleMemory(titleAddress_, mapBytes_)) {
                ptr = reinterpret_cast<void*>(static_cast<UINT_PTR>(titleAddress_));
            } else if (!projected) {
                ptr = EnsureOwnedBacking();
            }
            *data = ptr;
            if (!ptr) {
                return E_OUTOFMEMORY;
            }
        }
        if (isDefault &&
            scarlettDesc_.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            scarlettDesc_.SampleDesc.Count <= 1u) {
            constexpr UINT kGpuWriteTargetMask =
                static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
                static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) |
                static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            if ((static_cast<UINT>(scarlettDesc_.Flags) & kGpuWriteTargetMask) == 0u) {
                bool firstOpenForSub = false;
                uint64_t otherOpenMask = 0ull;
                bool otherOpenHigh = false;
                AcquireSRWLockExclusive(&texMapLock_);
                TexMapSubresourceEntry* found = nullptr;
                for (auto& entry : openTexMaps_) {
                    if (entry.subresource == subresource) {
                        found = &entry;
                    } else if (entry.openCount > 0u) {
                        if (entry.subresource < 64u) {
                            otherOpenMask |= (1ull << entry.subresource);
                        } else {
                            otherOpenHigh = true;
                        }
                    }
                }
                if (found) {
                    firstOpenForSub = (found->openCount == 0u);
                    ++found->openCount;
                } else {
                    firstOpenForSub = true;
                    try {
                        TexMapSubresourceEntry created{};
                        created.subresource = subresource;
                        created.openCount = 1u;
                        openTexMaps_.push_back(created);
                    } catch (...) {
                    }
                }
                ReleaseSRWLockExclusive(&texMapLock_);
                if (firstOpenForSub) {
                    if (auto* beginFn = sMappedTexMapBeginHook_.load(std::memory_order_acquire)) {
                        Microsoft::WRL::ComPtr<ID3D12Resource> nat = AcquireNativeIfMaterialized();
                        if (nat) {
                            MappedTextureMapBeginInfo beginInfo{};
                            beginInfo.nativeTexture = nat.Get();
                            beginInfo.scarlettDesc = scarlettDesc_;
                            beginInfo.titleAddress = titleAddress_;
                            beginInfo.cpuData = ActiveCpuAddress();
                            beginInfo.cpuBytes = ActiveCpuBytes();
                            beginInfo.subresource = subresource;
                            beginInfo.otherOpenSubresourcesMask = otherOpenMask;
                            beginInfo.otherOpenAbove63 = otherOpenHigh;
                            beginFn(beginInfo);
                        }
                    }
                }
            }
        }
        return S_OK;
    }

    void STDMETHODCALLTYPE Unmap(UINT subresource, const D3D12_RANGE* writtenRange) noexcept override
    {
        const bool isDefault = IsDefaultHeap();
        if (!isDefault && !preserveTitleAddressIdentity_.load(std::memory_order_acquire) && IsMaterialized()) {
            native_->Unmap(subresource, writtenRange);
            return;
        }
        if (isDefault &&
            scarlettDesc_.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            scarlettDesc_.SampleDesc.Count <= 1u) {
            constexpr UINT kGpuWriteTargetMask =
                static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
                static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) |
                static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            if ((static_cast<UINT>(scarlettDesc_.Flags) & kGpuWriteTargetMask) == 0u) {
                D3D12_RANGE wr{};
                const bool hasWr = writtenRange &&
                    scarlett_format_policy_detail::ReadStructSafePolicy(writtenRange, wr);
                const bool explicitNonEmpty = hasWr && (wr.End > wr.Begin);
                const bool unbounded = !hasWr;

                bool shouldCommit = false;
                MappedTextureUnmapCommitInfo commitInfo{};
                commitInfo.subresource = subresource;

                AcquireSRWLockExclusive(&texMapLock_);
                size_t matchIdx = openTexMaps_.size();
                for (size_t i = 0u; i < openTexMaps_.size(); ++i) {
                    if (openTexMaps_[i].subresource == subresource) {
                        matchIdx = i;
                        break;
                    }
                }
                if (matchIdx < openTexMaps_.size()) {
                    TexMapSubresourceEntry& entry = openTexMaps_[matchIdx];
                    if (explicitNonEmpty) {
                        entry.sawWrite = true;
                        entry.sawExplicitRange = true;
                        const UINT64 b = static_cast<UINT64>(wr.Begin);
                        const UINT64 e = static_cast<UINT64>(wr.End);
                        if (b < entry.writtenBegin) entry.writtenBegin = b;
                        if (e > entry.writtenEnd) entry.writtenEnd = e;
                    } else if (unbounded) {
                        entry.sawWrite = true;
                        entry.sawUnboundedUnmap = true;
                    }
                    if (entry.openCount > 0u) {
                        --entry.openCount;
                    }
                    if (entry.openCount == 0u) {
                        shouldCommit = entry.sawWrite;
                        commitInfo.hasWrittenRange = entry.sawExplicitRange;
                        commitInfo.sawUnboundedUnmap = entry.sawUnboundedUnmap;
                        commitInfo.writtenBegin = entry.sawExplicitRange ? entry.writtenBegin : 0ull;
                        commitInfo.writtenEnd = entry.sawExplicitRange ? entry.writtenEnd : 0ull;
                        openTexMaps_[matchIdx] = openTexMaps_.back();
                        openTexMaps_.pop_back();
                    }
                } else if (explicitNonEmpty || unbounded) {
                    shouldCommit = true;
                    commitInfo.unmatchedUnmap = true;
                    commitInfo.hasWrittenRange = explicitNonEmpty;
                    commitInfo.sawUnboundedUnmap = unbounded;
                    commitInfo.writtenBegin = explicitNonEmpty ? static_cast<UINT64>(wr.Begin) : 0ull;
                    commitInfo.writtenEnd = explicitNonEmpty ? static_cast<UINT64>(wr.End) : 0ull;
                }
                if (shouldCommit) {
                    for (const auto& other : openTexMaps_) {
                        if (other.openCount == 0u) continue;
                        if (other.subresource < 64u) {
                            commitInfo.otherOpenSubresourcesMask |= (1ull << other.subresource);
                        } else {
                            commitInfo.otherOpenAbove63 = true;
                        }
                    }
                }
                ReleaseSRWLockExclusive(&texMapLock_);

                if (shouldCommit) {
                    if (auto* commitFn = sMappedTexUnmapCommitHook_.load(std::memory_order_acquire)) {
                        Microsoft::WRL::ComPtr<ID3D12Resource> nat = AcquireNativeIfMaterialized();
                        commitInfo.nativeTexture = nat.Get();
                        commitInfo.scarlettDesc = scarlettDesc_;
                        commitInfo.titleAddress = titleAddress_;
                        commitInfo.cpuData = ActiveCpuAddress();
                        commitInfo.cpuBytes = ActiveCpuBytes();
                        commitFn(commitInfo);
                    }
                }
            }
        }
    }

    D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() noexcept override
    {
        if (!IsMaterialized()) {
            return plannedNativeDesc_;
        }
        auto desc = native_->GetDesc();
        if (HasBufferProjection()) desc.Width = scarlettDesc_.Width;
        return desc;
    }

    D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() noexcept override
    {
        sGpuVaCalls_.fetch_add(1, std::memory_order_relaxed);
        if (!IsDefaultHeap() && !preserveTitleAddressIdentity_.load(std::memory_order_acquire) && IsMaterialized()) {
            return native_->GetGPUVirtualAddress();
        }
        if (titleAddress_ != 0) {
            sTitleAddressHits_.fetch_add(1, std::memory_order_relaxed);
            return titleAddress_;
        }
        if (void* existing = ownedBacking_.load(std::memory_order_acquire)) {
            return static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(reinterpret_cast<UINT_PTR>(existing));
        }
        if (ID3D12Resource* nat = NativeResourceIfMaterialized()) {
            const D3D12_GPU_VIRTUAL_ADDRESS natVa = nat->GetGPUVirtualAddress();
            if (natVa != 0ull) {
                if (registry_ && !nativeVaRegistered_.load(std::memory_order_acquire)) {
                    AcquireSRWLockExclusive(&backingLock_);
                    if (!nativeVaRegistered_.load(std::memory_order_relaxed) &&
                        !ownedBacking_.load(std::memory_order_relaxed)) {
                        ownedRegistration_ = registry_->Register(
                            natVa, mapBytes_, nat, &scarlettDesc_);
                        nativeVaRegistered_.store(ownedRegistration_.Valid(), std::memory_order_release);
                    }
                    ReleaseSRWLockExclusive(&backingLock_);
                }
                return natVa;
            }
        }
        // For textures (where desktop GetGPUVirtualAddress() returns 0), reserve an aligned
        // virtual range WITHOUT committing shadow RAM; pages commit only on Map() or touch.
        void* reserved = EnsureOwnedBackingReserved();
        if (reserved) {
            return static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(reinterpret_cast<UINT_PTR>(reserved));
        }
        return 0ull;
    }

    HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT dstSubresource, const D3D12_BOX* dstBox,
                                                 const void* srcData, UINT srcRowPitch,
                                                 UINT srcDepthPitch) noexcept override
    {
        ID3D12Resource* const nat = EnsureNative();
        if (!nat) {
            return E_OUTOFMEMORY;
        }
        return nat->WriteToSubresource(dstSubresource, dstBox, srcData, srcRowPitch, srcDepthPitch);
    }

    HRESULT STDMETHODCALLTYPE ReadFromSubresource(void* dstData, UINT dstRowPitch, UINT dstDepthPitch,
                                                  UINT srcSubresource, const D3D12_BOX* srcBox) noexcept override
    {
        ID3D12Resource* const nat = EnsureNative();
        if (!nat) {
            return E_OUTOFMEMORY;
        }
        return nat->ReadFromSubresource(dstData, dstRowPitch, dstDepthPitch, srcSubresource, srcBox);
    }

    HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES* heapProperties,
                                                D3D12_HEAP_FLAGS* heapFlags) noexcept override
    {
        if (!IsMaterialized()) {
            if (heapProperties) {
                *heapProperties = plannedHeap_;
            }
            if (heapFlags) {
                *heapFlags = D3D12_HEAP_FLAG_NONE;
            }
            return S_OK;
        }
        return GetBufferBackingHeapProperties(*native_.Get(), heapProperties, heapFlags);
    }

    // GDKX 261000 ID3D12Resource / ID3D12Resource1 / ID3D12Resource2 vtable slots
    // immediately following +0x70 GetHeapProperties:
    //   +0x78 GetPlacementDescX
    //   +0x80 GetValidationFlagsX
    //   +0x88 SetValidationFlagsX
    //   +0x90 GetProtectedResourceSession
    //   +0x98 GetDesc1
    //
    // Win64 C ABI note: GDKX declares GetPlacementDescX and GetDesc1 as free C
    // function pointers returning >8B structs by value, so the caller passes the
    // hidden output buffer in RCX and pResource in RDX and expects RAX = out.
    // As C++ virtual slots, RCX arrives as this and RDX as the first parameter.
    virtual D3D12_RESOURCE_DESC* STDMETHODCALLTYPE GetPlacementDescX(
        ScarlettResource* pResource) noexcept
    {
        auto* const outDesc = reinterpret_cast<D3D12_RESOURCE_DESC*>(this);
        if (outDesc) {
            *outDesc = pResource ? pResource->ScarlettDesc() : D3D12_RESOURCE_DESC{};
        }
        return outDesc;
    }

    virtual UINT STDMETHODCALLTYPE GetValidationFlagsX() noexcept
    {
        return validationFlags_.load(std::memory_order_acquire);
    }

    virtual void STDMETHODCALLTYPE SetValidationFlagsX(UINT flags) noexcept
    {
        validationFlags_.store(flags, std::memory_order_release);
    }

    virtual HRESULT STDMETHODCALLTYPE GetProtectedResourceSession(
        REFIID riid, void** ppProtectedSession) noexcept
    {
        static_cast<void>(riid);
        if (ppProtectedSession) {
            *ppProtectedSession = nullptr;
        }
        return E_NOINTERFACE;
    }

    virtual D3D12_RESOURCE_DESC1* STDMETHODCALLTYPE GetDesc1(
        ScarlettResource* pResource) noexcept
    {
        auto* const outDesc1 = reinterpret_cast<D3D12_RESOURCE_DESC1*>(this);
        if (outDesc1) {
            *outDesc1 = pResource ? pResource->BuildScarlettDesc1() : D3D12_RESOURCE_DESC1{};
        }
        return outDesc1;
    }

private:
    friend struct ScarlettResourceLazyHandle;

    static constexpr UINT64 kMinBackingBytes = 65536ull;
    static constexpr UINT64 kBackingAlignment = 65536ull;

    ScarlettResource(ID3D12Resource* native, UINT64 titleAddress, UINT64 backingBytes, bool isDefaultHeap,
                     const std::shared_ptr<ScarlettResourceAddressRegistry>& registry,
                     const D3D12_RESOURCE_DESC& scarlettDesc,
                     ScarlettResourceDestroyHook destroyHook, std::optional<UINT64> nativeBufferOrigin) noexcept
        : native_(native),
          nativeMaterialized_(true),
          packedHdrCastable_(IsResourcePackedHdrCastable(native)),
          plannedNativeDesc_(native->GetDesc()),
          titleAddress_(titleAddress),
          mapBytes_(backingBytes),
          backingBytes_(AlignBackingBytes(backingBytes)),
          isDefaultHeap_(isDefaultHeap),
          scarlettDesc_(scarlettDesc),
          registry_(registry),
          destroyHook_(std::move(destroyHook)),
          nativeBufferOrigin_(nativeBufferOrigin)
    {
        AliasBackingTopologyInfo nativeTopo{};
        if (TryGetNativeAliasBackingTopology(native_.Get(), nativeTopo)) {
            aliasBackingTopology_.store(
                static_cast<uint8_t>(nativeTopo.topology), std::memory_order_release);
            physicalStorageId_.store(
                nativeTopo.physicalStorageId != 0ull
                    ? nativeTopo.physicalStorageId
                    : AllocatePhysicalStorageId(),
                std::memory_order_release);
            aliasTopologyGen_.store(
                nativeTopo.aliasTopologyGen != 0ull ? nativeTopo.aliasTopologyGen : 1ull,
                std::memory_order_release);
            aliasHeapOffset_.store(nativeTopo.aliasHeapOffset, std::memory_order_release);
            if (IsNativeAliasedPoolResource(native_.Get())) {
                aliasedPoolResource_.store(true, std::memory_order_release);
            }
        } else {
            const bool aliased = IsNativeAliasedPoolResource(native_.Get());
            const auto topo = aliased
                ? AliasBackingTopology::AliasPoolGpuOwned
                : AliasBackingTopology::SinglePhysicalBacking;
            const uint64_t sid = AllocatePhysicalStorageId();
            aliasBackingTopology_.store(static_cast<uint8_t>(topo), std::memory_order_release);
            physicalStorageId_.store(sid, std::memory_order_release);
            aliasTopologyGen_.store(1ull, std::memory_order_release);
            aliasHeapOffset_.store(0ull, std::memory_order_release);
            if (aliased) {
                aliasedPoolResource_.store(true, std::memory_order_release);
            }
            (void)SetNativeAliasBackingTopology(
                native_.Get(), AliasBackingTopologyInfo{topo, sid, 1ull, 0ull});
        }
        if (registry_ && titleAddress_ != 0ull) {
            // A materialized title buffer still needs its CPU backing owner
            // for fence-delayed writeback. Keep the registry reference weak.
            const bool buffer = scarlettDesc_.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
            registration_ = nativeBufferOrigin_
                ? registry_->RegisterProjectedBuffer(titleAddress_, mapBytes_, native_.Get(), *nativeBufferOrigin_,
                    &scarlettDesc_, this, &TryAddRefComPtr)
                : registry_->Register(titleAddress_, mapBytes_, native_.Get(), &scarlettDesc_,
                    buffer ? this : nullptr, buffer ? &TryAddRefComPtr : nullptr,
                    /*retainProxyOwner=*/true);
            nativeOwnerRegistered_ = registration_.Valid();
        } else if (registry_) {
            nativeOwnerRegistered_ = registry_->AcquireNativeOwner(native_.Get());
        }
    }

    ScarlettResource(const ScarlettResourceLazySpec& spec, UINT64 titleAddress, UINT64 backingBytes,
                     bool isDefaultHeap,
                     const std::shared_ptr<ScarlettResourceAddressRegistry>& registry,
                     const D3D12_RESOURCE_DESC& scarlettDesc,
                     ScarlettResourceDestroyHook destroyHook,
                     std::shared_ptr<ScarlettResourceLazyHandle> lazyHandle) noexcept
        : nativeMaterialized_(false),
          packedHdrCastable_(spec.plannedPackedHdrCastable),
          aliasedPoolCandidate_(spec.aliasedPoolCandidate),
          aliasedPoolResource_(false),
          aliasBackingTopology_(static_cast<uint8_t>(spec.aliasBackingTopology)),
          physicalStorageId_(
              spec.physicalStorageId != 0ull ? spec.physicalStorageId : AllocatePhysicalStorageId()),
          aliasTopologyGen_(1ull),
          aliasHeapOffset_(spec.aliasHeapOffset),
          desktopDevice_(spec.desktopDevice),
          plannedNativeDesc_(spec.nativeDesc),
          plannedHeap_(spec.plannedHeap),
          plannedClear_(spec.plannedClear),
          hasPlannedClear_(spec.hasPlannedClear),
          estBytes_(spec.estBytes),
          initialState_(spec.initialState),
          lazySpec_(spec),
          lazyHandle_(std::move(lazyHandle)),
          titleAddress_(titleAddress),
          mapBytes_(backingBytes),
          backingBytes_(AlignBackingBytes(backingBytes)),
          isDefaultHeap_(isDefaultHeap),
          scarlettDesc_(scarlettDesc),
          registry_(registry),
          destroyHook_(std::move(destroyHook)),
          mayMaterializeProjectedBuffer_(spec.mayMaterializeProjectedBuffer)
    {
        lazySpec_.registry.reset();
        if (lazyHandle_) {
            lazyHandle_->raw = this;
        }
        if (registry_ && titleAddress_ != 0ull) {
            registration_ = registry_->RegisterLazy(titleAddress_, mapBytes_, this, plannedNativeDesc_,
                                                    &scarlettDesc_, &TryAddRefComPtr);
        }
    }

    // A deferred estimate is released exactly once, on successful native
    // publication or destruction before publication. Native charges live
    // exclusively on ScarlettBackingBudgetTag, never on a proxy.
    void ReleaseDeferredCharge() noexcept
    {
        const UINT64 bytes = std::exchange(destroyHook_.lazyDeferredBytes, 0ull);
        if (bytes && destroyHook_.lazyDestroyFn) {
            void* ctx = destroyHook_.ctx ? destroyHook_.ctx : destroyHook_.owner.get();
            destroyHook_.lazyDestroyFn(ctx, this, bytes);
        }
    }

    ~ScarlettResource()
    {
        // Unregister BOTH handles BEFORE running destroy hooks, freeing ownedBacking_,
        // or releasing native_ so any concurrent ResolveBuffer/ResolveAny sees a live
        // native_ COM refcount and cannot re-insert stale entries during cache purge.
        ScarlettResourceRetirement retirement{};
        retirement.owned = ownedRegistration_.Reset();
        retirement.primary = registration_.Reset();
        if (retireJoinedProjection_ && retirement.primary.projectionToken && native_) {
            retireJoinedProjection_(*native_.Get(), retirement.primary.projectionToken);
        }
        // One owner per materialized proxy, independent of the number of
        // address registrations. Its removal closes the rebind gate even
        // when this proxy never exposed a title VA.
        ScarlettResourceAddressRegistry::BindingRemoval ownerRemoval{};
        if (nativeOwnerRegistered_) {
            ownerRemoval = registry_->ReleaseNativeOwner(native_.Get(),
                scarlettDesc_.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                plannedNativeDesc_.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER);
            retirement.hasSurvivingNativeBinding =
                ownerRemoval.remainingNativeOwners != 0 || ownerRemoval.remainingNativeBindings != 0;
        }
        void* const hookCtx = destroyHook_.ctx ? destroyHook_.ctx : destroyHook_.owner.get();
        ReleaseDeferredCharge();
        if (native_ && !retirement.hasSurvivingNativeBinding &&
            scarlettDesc_.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (auto* forgetFn = sMappedTexReadbackForgetHook_.load(std::memory_order_acquire)) {
                forgetFn(native_.Get());
            }
        }
        if (destroyHook_.fn && native_) {
            destroyHook_.fn(hookCtx, native_.Get(), retirement);
        }
        void* backing = ownedBacking_.exchange(nullptr, std::memory_order_acq_rel);
        if (backing) {
            scarlett_resource_detail::DemandCommitRegistry::Instance().Unregister(backing);
            VirtualFree(backing, 0, MEM_RELEASE);
        }
        // Finish VA cleanup while the proxy still owns the native reference.
        retirement.owned.retirement.reset();
        retirement.primary.retirement.reset();
        ownerRemoval.retirement.reset();
        native_.Reset();
        desktopDevice_.Reset();
        lazySpec_.owner.reset();
        destroyHook_.owner.reset();
        extraDestroyOwner_.reset();
    }

    [[nodiscard]] bool TryAddRefNonZero() noexcept
    {
        ULONG cur = refs_.load(std::memory_order_acquire);
        while (cur != 0u) {
            if (refs_.compare_exchange_weak(cur, cur + 1u,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    static bool TryAddRefComPtr(ID3D12Resource* proxy) noexcept
    {
        if (!proxy) {
            return false;
        }
        return static_cast<ScarlettResource*>(proxy)->TryAddRefNonZero();
    }

    static UINT64 AlignBackingBytes(UINT64 bytes) noexcept
    {
        const UINT64 clamped = bytes > kMinBackingBytes ? bytes : kMinBackingBytes;
        if (clamped > UINT64_MAX - (kBackingAlignment - 1ull)) {
            return clamped;
        }
        return (clamped + (kBackingAlignment - 1ull)) & ~(kBackingAlignment - 1ull);
    }

    static bool IsRangeWritable(UINT64 address, UINT64 bytes) noexcept
    {
        if (!address || !bytes || address > UINTPTR_MAX || bytes > UINTPTR_MAX - address) {
            return false;
        }
        const UINT64 end = address + bytes;
        while (address < end) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(address)), &mbi, sizeof(mbi)) ||
                mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD)) {
                return false;
            }
            const DWORD protection = mbi.Protect & 0xFFu;
            if (protection != PAGE_READWRITE && protection != PAGE_WRITECOPY &&
                protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY) {
                return false;
            }
            const auto base = reinterpret_cast<UINT_PTR>(mbi.BaseAddress);
            if (mbi.RegionSize > UINTPTR_MAX - base || base + mbi.RegionSize <= address) {
                return false;
            }
            address = base + mbi.RegionSize;
        }
        return true;
    }

    static bool IsRangePartiallyWritableTitleMemory(UINT64 address, UINT64 bytes) noexcept
    {
        if (!address || !bytes || address > UINTPTR_MAX || bytes > UINTPTR_MAX - address) {
            return false;
        }
        const UINT64 end = address + bytes;
        bool sawWritableCommit = false;
        while (address < end) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(address)), &mbi, sizeof(mbi)) ||
                (mbi.State != MEM_COMMIT && mbi.State != MEM_RESERVE) ||
                (mbi.Protect & PAGE_GUARD)) {
                return false;
            }
            if (mbi.State == MEM_COMMIT) {
                const DWORD protection = mbi.Protect & 0xFFu;
                if (protection == PAGE_READWRITE || protection == PAGE_WRITECOPY ||
                    protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY) {
                    sawWritableCommit = true;
                }
            }
            const auto base = reinterpret_cast<UINT_PTR>(mbi.BaseAddress);
            if (mbi.RegionSize > UINTPTR_MAX - base || base + mbi.RegionSize <= address) {
                return false;
            }
            address = base + mbi.RegionSize;
        }
        return sawWritableCommit;
    }

    void* EnsureOwnedBackingReserved() noexcept
    {
        if (void* existing = ownedBacking_.load(std::memory_order_acquire)) {
            return existing;
        }
        AcquireSRWLockExclusive(&backingLock_);
        void* result = ownedBacking_.load(std::memory_order_relaxed);
        if (!result && !HasBufferProjection() && backingBytes_ <= SIZE_MAX) {
            const SIZE_T bytes = static_cast<SIZE_T>(backingBytes_);
            result = VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
            if (result) {
                scarlett_resource_detail::DemandCommitRegistry::Instance().Register(
                    result, bytes, &sLazyBackingBytes_);
                if (registry_) {
                    const UINT64 ownedVa = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(result));
                    if (nativeMaterialized_.load(std::memory_order_acquire) && native_) {
                        ownedRegistration_ = registry_->Register(
                            ownedVa, backingBytes_, native_.Get(), &scarlettDesc_);
                    } else {
                        ownedRegistration_ = registry_->RegisterLazy(
                            ownedVa, backingBytes_, this, plannedNativeDesc_,
                            &scarlettDesc_, &TryAddRefComPtr);
                    }
                }
                if (registry_ && !ownedRegistration_.Valid()) {
                    scarlett_resource_detail::DemandCommitRegistry::Instance().Unregister(result);
                    VirtualFree(result, 0, MEM_RELEASE);
                    result = nullptr;
                } else {
                    ownedBacking_.store(result, std::memory_order_release);
                    sLazyBackingAllocs_.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        ReleaseSRWLockExclusive(&backingLock_);
        return result;
    }

    void* EnsureOwnedBacking() noexcept
    {
        if (ownedBackingCommitted_.load(std::memory_order_acquire)) {
            return ownedBacking_.load(std::memory_order_acquire);
        }
        void* base = EnsureOwnedBackingReserved();
        if (!base || backingBytes_ > SIZE_MAX) {
            return nullptr;
        }
        AcquireSRWLockExclusive(&backingLock_);
        if (!ownedBackingCommitted_.load(std::memory_order_relaxed)) {
            const SIZE_T bytes = static_cast<SIZE_T>(backingBytes_);
            if (!VirtualAlloc(base, bytes, MEM_COMMIT, PAGE_READWRITE)) {
                ReleaseSRWLockExclusive(&backingLock_);
                return nullptr;
            }
            const SIZE_T alreadyCommitted =
                scarlett_resource_detail::DemandCommitRegistry::Instance().Unregister(base);
            ownedBackingCommitted_.store(true, std::memory_order_release);
            if (bytes > alreadyCommitted) {
                sLazyBackingBytes_.fetch_add(bytes - alreadyCommitted, std::memory_order_relaxed);
            }
        }
        ReleaseSRWLockExclusive(&backingLock_);
        return base;
    }

    static bool Supports(REFIID iid) noexcept
    {
        return IsEqualIID(iid, __uuidof(ScarlettResource)) ||
               IsEqualIID(iid, __uuidof(ID3D12Resource2)) ||
               IsEqualIID(iid, __uuidof(ID3D12Resource1)) ||
               IsEqualIID(iid, __uuidof(ID3D12Resource)) ||
               IsEqualIID(iid, __uuidof(ID3D12Pageable)) ||
               IsEqualIID(iid, __uuidof(ID3D12DeviceChild)) ||
               IsEqualIID(iid, __uuidof(ID3D12Object)) ||
               IsEqualIID(iid, __uuidof(IUnknown));
    }

    void* Interface(REFIID iid) noexcept
    {
        if (IsEqualIID(iid, __uuidof(ScarlettResource))) {
            return this;
        }
        return static_cast<ID3D12Resource*>(this);
    }

    std::atomic<ULONG> refs_{1};
    Microsoft::WRL::ComPtr<ID3D12Resource> native_;
    std::atomic<bool> nativeMaterialized_{false};
    std::atomic<bool> packedHdrCastable_{false};
    std::atomic<bool> aliasedPoolCandidate_{false};
    std::atomic<bool> aliasedPoolResource_{false};
    std::atomic<uint8_t> aliasBackingTopology_{
        static_cast<uint8_t>(AliasBackingTopology::SinglePhysicalBacking)};
    std::atomic<uint64_t> physicalStorageId_{0ull};
    std::atomic<uint64_t> aliasTopologyGen_{1ull};
    std::atomic<uint64_t> aliasHeapOffset_{0ull};
    mutable SRWLOCK nativeLock_ = SRWLOCK_INIT;
    Microsoft::WRL::ComPtr<ID3D12Device> desktopDevice_;
    D3D12_RESOURCE_DESC plannedNativeDesc_{};
    D3D12_HEAP_PROPERTIES plannedHeap_{};
    D3D12_CLEAR_VALUE plannedClear_{};
    bool hasPlannedClear_{false};
    UINT64 estBytes_{0};
    D3D12_RESOURCE_STATES initialState_{D3D12_RESOURCE_STATE_COMMON};
    std::atomic<UINT> validationFlags_{0u};
    ScarlettResourceLazySpec lazySpec_{};
    mutable SRWLOCK handleLock_ = SRWLOCK_INIT;
    mutable std::shared_ptr<ScarlettResourceLazyHandle> lazyHandle_;
    UINT64 titleAddress_{0};
    UINT64 mapBytes_{0};
    UINT64 backingBytes_{kMinBackingBytes};
    std::atomic<bool> isDefaultHeap_{true};
    std::atomic<bool> preserveTitleAddressIdentity_{false};
    D3D12_RESOURCE_DESC scarlettDesc_{};
    std::atomic<void*> ownedBacking_{nullptr};
    std::atomic<bool> ownedBackingCommitted_{false};
    std::atomic<bool> nativeVaRegistered_{false};
    mutable SRWLOCK backingLock_ = SRWLOCK_INIT;
    std::shared_ptr<ScarlettResourceAddressRegistry> registry_;
    ScarlettResourceAddressRegistry::Registration registration_;
    ScarlettResourceAddressRegistry::Registration ownedRegistration_;
    bool nativeOwnerRegistered_ = false;
    ScarlettResourceDestroyHook destroyHook_{};
    std::shared_ptr<void> extraDestroyOwner_;
    std::optional<UINT64> nativeBufferOrigin_;
    void (*retireJoinedProjection_)(ID3D12Resource&, UINT64) noexcept = nullptr;
    std::atomic<bool> mayMaterializeProjectedBuffer_{false};
    struct TexMapSubresourceEntry {
        UINT subresource = UINT_MAX;
        uint32_t openCount = 0u;
        bool sawWrite = false;
        bool sawExplicitRange = false;
        bool sawUnboundedUnmap = false;
        UINT64 writtenBegin = UINT64_MAX;
        UINT64 writtenEnd = 0ull;
    };
    mutable SRWLOCK texMapLock_ = SRWLOCK_INIT;
    std::vector<TexMapSubresourceEntry> openTexMaps_;

    void RecordTexMapTelemetry(
        bool isDefault, UINT subresource, const D3D12_RANGE* readRange, bool hasDataPtr) const noexcept
    {
        sTexMapTotal_.fetch_add(1u, std::memory_order_relaxed);
        if (isDefault) {
            sTexMapDefault_.fetch_add(1u, std::memory_order_relaxed);
        }
        constexpr UINT kGpuTargetMask =
            static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
            static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) |
            static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
        const bool gpuTarget = (static_cast<UINT>(scarlettDesc_.Flags) & kGpuTargetMask) != 0u;
        if (!gpuTarget) {
            return;
        }
        sTexMapGpuTarget_.fetch_add(1u, std::memory_order_relaxed);
        D3D12_RANGE rr{};
        const bool hasRr = readRange && scarlett_format_policy_detail::ReadStructSafePolicy(readRange, rr);
        const bool readHint = !hasRr || rr.End > rr.Begin;
        if (isDefault && readHint) {
            sTexMapGpuTargetReadHint_.fetch_add(1u, std::memory_order_relaxed);
        }
        const UINT8 mat = IsMaterialized() ? 1u : 0u;
        const UINT8 defU8 = isDefault ? 1u : 0u;
        const UINT8 rhU8 = readHint ? 1u : 0u;
        const UINT8 dimU8 = static_cast<UINT8>(scarlettDesc_.Dimension);
        const UINT16 depthU16 = scarlettDesc_.DepthOrArraySize;
        const UINT16 subU16 = static_cast<UINT16>(subresource > 0xFFFFu ? 0xFFFFu : subresource);
        const UINT8 hasPtrU8 = hasDataPtr ? 1u : 0u;
        const UINT8 offNzU8 = (hasRr && rr.Begin != 0u) ? 1u : 0u;
        const UINT16 mipsU16 = scarlettDesc_.MipLevels;
        const UINT fmt = static_cast<UINT>(scarlettDesc_.Format);
        const UINT flg = static_cast<UINT>(scarlettDesc_.Flags);
        AcquireSRWLockExclusive(&sTexMapSampleLock_);
        const UINT32 cnt = sTexMapSampleCount_.load(std::memory_order_relaxed);
        bool matched = false;
        for (UINT32 i = 0u; i < cnt; ++i) {
            auto& s = sTexMapSamples_[i];
            if (s.width == scarlettDesc_.Width && s.height == scarlettDesc_.Height &&
                s.format == fmt && s.flags == flg && s.isDefault == defU8 &&
                s.materialized == mat && s.dimension == dimU8 && s.depthOrArray == depthU16 &&
                s.subresource == subU16 && s.hasDataPtr == hasPtrU8 && s.offsetNonZero == offNzU8 &&
                s.mipLevels == mipsU16) {
                ++s.hits;
                if (rhU8) s.readHint = 1u;
                matched = true;
                break;
            }
        }
        if (!matched && cnt < 8u) {
            auto& s = sTexMapSamples_[cnt];
            s.width = scarlettDesc_.Width;
            s.height = scarlettDesc_.Height;
            s.format = fmt;
            s.flags = flg;
            s.hits = 1u;
            s.isDefault = defU8;
            s.materialized = mat;
            s.readHint = rhU8;
            s.dimension = dimU8;
            s.depthOrArray = depthU16;
            s.subresource = subU16;
            s.hasDataPtr = hasPtrU8;
            s.offsetNonZero = offNzU8;
            s.mipLevels = mipsU16;
            sTexMapSampleCount_.store(cnt + 1u, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&sTexMapSampleLock_);
    }

    inline static std::atomic<MappedTextureReadbackAcquireFn> sMappedTexReadbackAcquireHook_{nullptr};
    inline static std::atomic<MappedTextureReadbackForgetFn> sMappedTexReadbackForgetHook_{nullptr};
    inline static std::atomic<MappedTextureMapBeginFn> sMappedTexMapBeginHook_{nullptr};
    inline static std::atomic<MappedTextureUnmapCommitFn> sMappedTexUnmapCommitHook_{nullptr};
    inline static std::atomic<UINT64> sGpuVaCalls_{0};
    inline static std::atomic<UINT64> sTitleAddressHits_{0};
    inline static std::atomic<UINT64> sLazyBackingAllocs_{0};
    inline static std::atomic<UINT64> sLazyBackingBytes_{0};
    inline static std::atomic<UINT64> sMapCalls_{0};
    inline static std::atomic<UINT64> sLazyResourcesCreated_{0};
    inline static std::atomic<UINT64> sLazyResourcesMaterialized_{0};
    inline static std::atomic<uint64_t> sNextPhysicalStorageId_{0};
    inline static std::atomic<UINT64> sTexMapTotal_{0};
    inline static std::atomic<UINT64> sTexMapDefault_{0};
    inline static std::atomic<UINT64> sTexMapGpuTarget_{0};
    inline static std::atomic<UINT64> sTexMapGpuTargetReadHint_{0};
    inline static SRWLOCK sTexMapSampleLock_ = SRWLOCK_INIT;
    inline static std::atomic<UINT32> sTexMapSampleCount_{0};
    inline static TexMapSample sTexMapSamples_[8]{};
};

inline Microsoft::WRL::ComPtr<ScarlettResource> ScarlettResourceLazyHandle::AcquireStrong() noexcept
{
    Microsoft::WRL::ComPtr<ScarlettResource> strong;
    AcquireSRWLockShared(&lock);
    if (raw && raw->TryAddRefNonZero()) {
        strong.Attach(raw);
    }
    ReleaseSRWLockShared(&lock);
    return strong;
}

static_assert(sizeof(void*) == 8);

} // namespace pc_compat
