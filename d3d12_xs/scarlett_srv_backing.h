#pragma once

#include "scarlett_descriptor_bridge.h"
#include "scarlett_resource_registry.h"
#include "uma_upload/uma_upload_memory.h"
#include "uma_upload/uma_upload_layout.h"
#include "uma_upload/uma_upload_uploader.h"
#include "uma_upload/uma_upload_recorder.h"
#include "scarlett_vram_budget.h"
#include "../xg_xs/rdna2_tiling.h"
#include "srv_backing/srv_backing_formats.h"
#include "srv_backing/srv_backing_layout.h"

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace pc_compat {

namespace srv_backing {

inline constexpr size_t kSharedCbvMemoSlots = 16384u;
inline constexpr size_t kFormatSupportHitShardCount = 16u;
inline constexpr size_t kPlaceholderShardCount = 16u;
inline std::atomic<UINT64> g_srvBackingResolverEpoch{1ull};

struct CbvUploadSlab;
struct CbvMemoSlot {
    UINT64 titleAddr = 0;
    UINT titleSize = 0;
    uint64_t hashLo = 0, hashHi = 0, head = 0;
    uint32_t tail = 0;
    std::weak_ptr<const ScarlettDescriptorBridge::CbvSnapshot> snapshot;
};
struct CbvUploadState {
    std::vector<std::shared_ptr<CbvUploadSlab>> slabs;
    std::array<CbvMemoSlot, kSharedCbvMemoSlots> memo{};
};

// Cache-line-spaced without alignas(64) so enclosing class retains default 8-byte alignment (0 C4324).
struct FormatSupportHitShard {
    std::atomic<UINT64> count{0ull};
    UINT64 pad[7]{};
};
static_assert(sizeof(FormatSupportHitShard) == 64u);

struct UmaTextureLifecycleHelper;
struct HostedUmaTexture;
struct TextureContentStoreStats;

} // namespace srv_backing

struct DecodedBufferMeta {
    UINT64 titleAddr = 0u;
    UINT64 resByteSize = 0u;
    UINT64 firstElement = 0u;
    UINT numElements = 0u;
    UINT stride = 0u;
    UINT flags = 0u;
    UINT64 resolvedOffset = 0u;
    bool isTaggedFallback = false;
    UINT64 projectedTitleVa = 0ull;
    UINT64 projectionToken = 0ull;
};

struct DeferredUmaTextureDesc {
    bool isDeferred = false;
    UINT64 titleAddr = 0u;
    UINT64 backingBytes = 0u;
    D3D12_RESOURCE_DESC scarlettDesc{};
    DXGI_FORMAT createFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_DIMENSION expectedDim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    D3D12_SRV_DIMENSION viewDim = D3D12_SRV_DIMENSION_UNKNOWN;
    UINT width = 0u;
    UINT height = 0u;
    UINT16 depthOrArray = 1u;
    UINT16 mipLevels = 1u;
    UINT mostDetailedMip = 0u;
    UINT srvMipLevels = 0u;
    UINT minResidentMip = 0u;
    float minLodClamp = 0.0f;
    UINT shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
};

// Extended Scarlett WriteShaderResourceViewX (device slot 0x230) decoder and
// Desktop D3D12 resource backing resolver.
//
// Verified live ABI of slot 0x230 (across 32 distinct live shapes):
//   - resourceInfo: standard 56-byte D3D12_RESOURCE_DESC (or 24-byte buffer prefix)
//   - viewInfo:     standard 40-byte D3D12_SHADER_RESOURCE_VIEW_DESC at +0x00..+0x27
//                   (with standard x64 struct padding at +0x0C and +0x24),
//                   followed by UINT64 titleAddress at +0x28, optional metadata at
//                   +0x30..+0x3B, and UINT32 kindTag at +0x3C (0=buffer, 3=texture).
//
// Resolution & memory discipline:
//   - Null VAs (titleAddr == 0): valid Desktop D3D12 null texture / buffer
//     descriptors (0 extra VRAM for textures and typed buffers, 0 Debug errors).
//   - Buffers: exact-base or element-aligned enclosing native buffer in
//     ScarlettResourceAddressRegistry first (0 extra VRAM); else bounded LRU
//     UPLOAD-heap copy of MEM_COMMIT UMA memory (up to 32 MiB single / 128 MiB
//     total, with retirement ring); else a shared tag buffer or emergency fallback.
//     Lazy buffer SRVs prefer tags and preserve the original UMA view in metadata.
//   - Textures: exact-base registered native texture with matching dimension
//     first (never interval-aliased into an adjacent texture), with Desktop
//     format/mip/array/MSAA reconciliation; else real full-size DEFAULT-heap
//     materialization + RDNA2 detile/upload for committed MEM_COMMIT UMA
//     textures (bounded LRU up to 32 MiB single / 128 MiB total, with
//     retirement ring); else canonical shared placeholder texture for
//     uncommitted/MEM_RESERVE streaming VAs, oversized, or MSAA textures.
//
// Implementation is split into modular headers under srv_backing/:
//   - srv_backing/srv_backing_formats.h     : format translation, compatibility, SRV desc builder
//   - srv_backing/srv_backing_layout.h      : partial UMA memory reads (layout shared with uma_upload)
//   - srv_backing/srv_backing_upload.h      : CBV ring, upload/placeholder caches, default GPU uploader
//   - srv_backing/srv_backing_uma_texture.h : full-size DEFAULT UMA texture materialization & LRU eviction
//   - srv_backing/srv_backing_decode.cpp    : 0x230 SRV decoding entry points (null/buffer/texture)
class ScarlettSrvBackingResolver final {
public:
    using DecodedBufferMeta = ::pc_compat::DecodedBufferMeta;
    using DeferredUmaTextureDesc = ::pc_compat::DeferredUmaTextureDesc;
    using UploadTextureFn = HRESULT (*)(void* context, ID3D12Device& device, ID3D12Resource& destTexture,
                                        const D3D12_RESOURCE_DESC& scarlettDesc, const void* cpuSrc) noexcept;
    using TextureEvictionFn = void(*)(void* ctx, ID3D12Resource* resource);
    using LiveNativeViewCountsFn = bool(*)(
        void* ctx, const ID3D12Resource* resource,
        uint32_t& outDirectCount, uint32_t& outTotalCount) noexcept;

    struct Stats {
        UINT64 bufExact = 0;
        UINT64 bufInterval = 0;
        UINT64 bufUmaUpload = 0;
        UINT64 bufFallback = 0;
        UINT64 texExact = 0;
        UINT64 texPlaceholder = 0;
        UINT64 failed = 0;
        UINT64 umaUploadBytes = 0;
        UINT64 placeholderCount = 0;
        UINT64 cbvStaged = 0;
        UINT64 cbvFailed = 0;
        UINT64 texUmaUploaded = 0;
        UINT64 texNullDesc = 0;
        UINT64 bufNullDesc = 0;
        UINT64 umaTextureBytes = 0;
        UINT64 umaTextureCount = 0;
        UINT64 retiredCount = 0;
        UINT64 retiredBytes = 0;
        UINT64 umaTextureEvictions = 0;
        UINT64 texUmaDeferred = 0;
        UINT64 tagBufWraparounds = 0;
    };

    ~ScarlettSrvBackingResolver() noexcept
    ;
    void Clear() noexcept;

    void SetLazyWorldTextures(bool enable) noexcept
    {
        lazyWorldTextures_.store(enable, std::memory_order_relaxed);
    }

    bool LazyWorldTextures() const noexcept
    {
        return lazyWorldTextures_.load(std::memory_order_relaxed);
    }

    void SetTextureUploader(UploadTextureFn fn, void* context) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        uploadTextureFn_ = fn;
        uploadTextureCtx_ = context;
    }

    void SetTextureEvictionCallback(TextureEvictionFn fn, void* ctx) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        textureEvictionFn_ = fn;
        textureEvictionCtx_ = ctx;
    }

    void SetLiveNativeViewCountsCallback(LiveNativeViewCountsFn fn, void* ctx) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        liveNativeViewCountsFn_ = fn;
        liveNativeViewCountsCtx_ = ctx;
    }

    void SetVramBudget(std::shared_ptr<ScarlettVramBudget> budget) noexcept
    {
        std::shared_ptr<ScarlettVramBudget> oldBudget;
        std::shared_ptr<ScarlettVramBudget> newBudget;
        UINT64 committedTexBytes = 0ull;
        UINT64 committedStagingBytes = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (vramBudget_.get() == budget.get()) {
                return;
            }
            oldBudget = std::move(vramBudget_);
            vramBudget_ = std::move(budget);
            newBudget = vramBudget_;
            committedTexBytes = umaTextureBytes_ + retiredTextureBytes_;
            committedStagingBytes = umaUploadBytes_ + retiredBufferBytes_;
        }
        const UINT64 keptBytes = KeptTextureBytes();
        committedTexBytes += keptBytes;
        if (oldBudget) {
            if (committedTexBytes > 0ull) {
                oldBudget->RecordSrvTextureFree(committedTexBytes);
            }
            if (committedStagingBytes > 0ull) {
                oldBudget->RecordStagingFree(committedStagingBytes);
            }
            oldBudget->SetKeptCacheBytes(0ull);
        }
        if (newBudget) {
            if (committedTexBytes > 0ull) {
                newBudget->RecordSrvTextureAlloc(committedTexBytes);
            }
            if (committedStagingBytes > 0ull) {
                newBudget->RecordStagingAlloc(committedStagingBytes);
            }
            newBudget->SetKeptCacheBytes(keptBytes);
        }
    }

    UINT64 LiveUmaTextureBytes() const noexcept
    {
        return liveUmaTextureBytes_.load(std::memory_order_relaxed);
    }

    UINT64 RetiredTextureBytes() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return retiredTextureBytes_;
    }

    UINT64 LiveUmaBufferBytes() const noexcept
    {
        return liveUmaBufferBytes_.load(std::memory_order_relaxed);
    }

    UINT64 TrimTextureCacheToTotalBudget(UINT64 targetBytes) noexcept;
    // Lossless Class::Cache maintenance: detaches dead/unmapped VA bindings (including
    // pinned/1D/cube/3D/HDR once unmapped) and trims ONLY unreferenced kept textures
    // down to keptCapBytes. Pass precomputedDecision to reuse the caller's single
    // ComputeKeptCacheTrimDecision evaluation without redundant budget queries.
    UINT64 TrimKeptTexturesToBudget(
        UINT64 keptCapBytes,
        UINT64 curFrame = 0ull,
        const CacheTrimDecision* precomputedDecision = nullptr) noexcept;
    srv_backing::TextureContentStoreStats SnapshotTextureContentStoreStats() const noexcept;
    UINT64 KeptTextureBytes() const noexcept;
    UINT64 TrimUmaBuffersTo(UINT64 targetBytes) noexcept;
    UINT64 DrainRetiredResources() noexcept;
    void NotifyUmaTextureCpuWrite(UINT64 titleAddr, UINT64 spanBytes) noexcept;
    // Enqueues an unmapped/freed guest VA range (e.g. from XMem unmap/free notifications)
    // for priority dead-VA retirement on the next TrimKeptTexturesToBudget pass.
    void NotifyUmaTextureVaUnmapped(UINT64 titleAddr, UINT64 spanBytes = 0ull) noexcept;

    static std::shared_ptr<ScarlettSrvBackingResolver> Create(
        ID3D12Device* device,
        const std::shared_ptr<ScarlettResourceAddressRegistry>& registry) noexcept
    {
        if (!device) {
            return nullptr;
        }
        try {
            return std::shared_ptr<ScarlettSrvBackingResolver>(
                new ScarlettSrvBackingResolver(device, registry));
        } catch (...) {
            return nullptr;
        }
    }

    HRESULT Decode(const void* resourceInfo, const void* viewInfo,
                   ScarlettDescriptorBridge::NativeSrv& out) noexcept;

    HRESULT Decode(const void* resourceInfo, const void* viewInfo,
                   ScarlettDescriptorBridge::NativeSrv& out,
                   DecodedBufferMeta* outBufMeta,
                   DeferredUmaTextureDesc* outDeferredTex = nullptr) noexcept;

    HRESULT LookupDeferredUmaTexture(
        const DeferredUmaTextureDesc& desc,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept;

    HRESULT MaterializeDeferredUmaTextureAndUpload(
        const DeferredUmaTextureDesc& desc,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept;

    bool BuildSrvDescForDeferredUmaTexture(
        const DeferredUmaTextureDesc& desc,
        ID3D12Resource* nativeResource,
        D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc) const noexcept;

    HRESULT StageConstantBufferView(UINT64 titleAddr, UINT titleSizeBytes,
                                    D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc,
                                    ScarlettDescriptorBridge::CbvSnapshotPtr& outSnapshot) noexcept;

    Stats SnapshotStats() const noexcept
    {
        UINT64 placeholderCount = 0ull;
        for (const auto& shard : placeholderShards_) {
            AcquireSRWLockShared(&shard.lock);
            placeholderCount += static_cast<UINT64>(shard.entries.size());
            ReleaseSRWLockShared(&shard.lock);
        }
        UINT64 texPlaceholderTotal = texPlaceholder_.load(std::memory_order_relaxed);
        for (const auto& shard : texPlaceholderShards_) {
            texPlaceholderTotal += shard.count.load(std::memory_order_relaxed);
        }

        std::lock_guard<std::mutex> lock(mutex_);
        return Stats{
            bufExact_.load(std::memory_order_relaxed),
            bufInterval_.load(std::memory_order_relaxed),
            bufUmaUpload_.load(std::memory_order_relaxed),
            bufFallback_.load(std::memory_order_relaxed),
            texExact_.load(std::memory_order_relaxed),
            texPlaceholderTotal,
            failed_.load(std::memory_order_relaxed),
            umaUploadBytes_,
            placeholderCount,
            cbvStaged_.load(std::memory_order_relaxed),
            cbvFailed_.load(std::memory_order_relaxed),
            texUmaUploaded_.load(std::memory_order_relaxed),
            texNullDesc_.load(std::memory_order_relaxed),
            bufNullDesc_.load(std::memory_order_relaxed),
            umaTextureBytes_,
            static_cast<UINT64>(umaTextures_.size()),
            static_cast<UINT64>(retiredResources_.size()),
            retiredBytes_,
            umaTextureEvictions_.load(std::memory_order_relaxed),
            texUmaDeferred_.load(std::memory_order_relaxed),
            tagBufWraparounds_.load(std::memory_order_relaxed),
        };
    }

    struct UmaTextureMeta {
        UINT64 titleAddress = 0;
        UINT64 backingBytes = 0;
        D3D12_RESOURCE_DESC scarlettDesc{};
    };

    bool ResolveUmaTextureByNative(ID3D12Resource* native, UmaTextureMeta& out) const noexcept;

private:
    static constexpr UINT64 kMaxSingleUmaBufferBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxTotalUmaBufferBytes = 128ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxSingleUmaTextureBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT kMaxUmaTextureDimension = 16384u;   // D3D12_REQ_TEXTURE1D_U / TEXTURE2D_U_OR_V
    static constexpr UINT kMaxUmaTexture3DDimension = 2048u;  // D3D12_REQ_TEXTURE3D_U_V_OR_W
    static constexpr UINT kMaxUmaTextureDepthOrArray = 256u;
    static constexpr size_t kRetiredRingMaxCount = 64u;
    static constexpr UINT64 kRetiredRingMaxBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT64 kFallbackBufferBytes = 65536ull;
    static constexpr UINT64 kTagBufferBytes = 512ull << 20u;
    static constexpr size_t kMaxTagBufEntries = 131072u;
    static constexpr UINT64 kSrvCapRefreshThresholdBytes = 16ull * 1024ull * 1024ull;
    static constexpr UINT kMaxCbvBytes = 65536u;
    static constexpr UINT kMaxPlaceholderArraySlices = 64u;
    static constexpr UINT kMaxPlaceholderCubeCount = 12u;

    static_assert(sizeof(D3D12_RESOURCE_DESC) == 56u);
    static_assert(offsetof(D3D12_RESOURCE_DESC, Width) == 0x10u);
    static_assert(offsetof(D3D12_RESOURCE_DESC, Height) == 0x18u);
    static_assert(offsetof(D3D12_RESOURCE_DESC, DepthOrArraySize) == 0x1Cu);
    static_assert(offsetof(D3D12_RESOURCE_DESC, MipLevels) == 0x1Eu);
    static_assert(offsetof(D3D12_RESOURCE_DESC, Format) == 0x20u);
    static_assert(offsetof(D3D12_RESOURCE_DESC, SampleDesc) == 0x24u);
    static_assert(offsetof(D3D12_RESOURCE_DESC, Layout) == 0x2Cu);
    static_assert(offsetof(D3D12_RESOURCE_DESC, Flags) == 0x30u);

    struct UmaBufferKey {
        UINT64 address = 0; // CPU VA, or first PFN for explicit physical spans
        UINT64 bytes = 0;
        UINT64 physicalByteOffset = 0;
        bool physical = false;
        bool operator<(const UmaBufferKey& o) const noexcept
        {
            if (physical != o.physical) return physical < o.physical;
            if (address != o.address) return address < o.address;
            if (physicalByteOffset != o.physicalByteOffset) return physicalByteOffset < o.physicalByteOffset;
            return bytes < o.bytes;
        }
    };

    struct UmaBufferCacheNode {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        UINT64 bytes = 0;
        std::list<UmaBufferKey>::iterator lruIt;
        UINT64 copyBytes = 0ull;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        bool hasDigest = false;
    };

    struct UmaTextureKey {
        UINT64 address = 0;
        UINT dimension = 0;
        UINT width = 0;
        UINT height = 0;
        UINT16 depthOrArray = 1;
        UINT16 mipLevels = 1;
        UINT createFormat = 0;
        UINT scarlettFormat = 0;
        UINT layout = 0;
        bool operator<(const UmaTextureKey& o) const noexcept
        {
            if (address != o.address) return address < o.address;
            if (dimension != o.dimension) return dimension < o.dimension;
            if (width != o.width) return width < o.width;
            if (height != o.height) return height < o.height;
            if (depthOrArray != o.depthOrArray) return depthOrArray < o.depthOrArray;
            if (mipLevels != o.mipLevels) return mipLevels < o.mipLevels;
            if (createFormat != o.createFormat) return createFormat < o.createFormat;
            if (scarlettFormat != o.scarlettFormat) return scarlettFormat < o.scarlettFormat;
            return layout < o.layout;
        }
    };

    struct UmaTextureCacheNode {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::shared_ptr<srv_backing::HostedUmaTexture> hosted;
        UINT64 bytes = 0;
        // Monotonic per-binding identity (closes same-key ABA across lock-free dead-VA probes).
        UINT64 bindingToken = 0;
        std::list<UmaTextureKey>::iterator lruIt;
        // Non-downgradable while live; still participates in dead-VA retirement when unmapped.
        bool nonDowngradable = false;
    };

    struct PendingDeadVaHint {
        UINT64 base = 0ull;
        UINT64 end = 0ull;
    };

    struct RetiredResource {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        UINT64 bytes = 0;
        bool isTexture = true;
    };

    struct PlaceholderKey {
        UINT dimension = 0;
        UINT format = 0;
        UINT arraySlices = 1;
        bool operator<(const PlaceholderKey& o) const noexcept
        {
            if (dimension != o.dimension) return dimension < o.dimension;
            if (format != o.format) return format < o.format;
            return arraySlices < o.arraySlices;
        }
    };

    struct TagBufKey {
        UINT64 titleAddr = 0;
        UINT64 resByteSize = 0;
        UINT64 firstElement = 0;
        UINT numElements = 0;
        UINT stride = 0;
        UINT flags = 0;
        UINT format = 0;
        bool operator==(const TagBufKey& o) const noexcept = default;
    };

    struct TagBufKeyHash {
        size_t operator()(const TagBufKey& k) const noexcept
        {
            auto mix = [](UINT64 h, UINT64 v) noexcept -> UINT64 {
                v += 0x9E3779B97F4A7C15ull;
                v = (v ^ (v >> 30u)) * 0xBF58476D1CE4E5B9ull;
                v = (v ^ (v >> 27u)) * 0x94D049BB133111EBull;
                v ^= (v >> 31u);
                return h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6u) + (h >> 2u));
            };
            UINT64 h = 0x517CC1B727220A95ull;
            h = mix(h, k.titleAddr);
            h = mix(h, k.resByteSize);
            h = mix(h, k.firstElement);
            h = mix(h, (static_cast<UINT64>(k.numElements) << 32u) | static_cast<UINT64>(k.stride));
            h = mix(h, (static_cast<UINT64>(k.flags) << 32u) | static_cast<UINT64>(k.format));
            return static_cast<size_t>(h);
        }
    };

    ScarlettSrvBackingResolver(ID3D12Device* device,
                               const std::shared_ptr<ScarlettResourceAddressRegistry>& registry) noexcept
        : device_(device), registry_(registry)
    {
        umaTextureResolverEpoch_.store(
            srv_backing::g_srvBackingResolverEpoch.fetch_add(1ull, std::memory_order_relaxed),
            std::memory_order_release);
    }

    bool QueryFormatSupport1(DXGI_FORMAT fmt, UINT& outSupport1) const noexcept;
    bool SupportsTypedBufferSrv(DXGI_FORMAT fmt) const noexcept;
    bool SupportsTextureSrv(D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT fmt) const noexcept;
    bool SupportsMsaaTextureSrv(DXGI_FORMAT fmt) const noexcept;

    void RetireResourceLocked(Microsoft::WRL::ComPtr<ID3D12Resource>&& res, UINT64 bytes,
                              bool isTexture,
                              std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* droppedOut = nullptr,
                              UINT64* droppedTexBytesOut = nullptr,
                              UINT64* droppedBufBytesOut = nullptr) noexcept;
    HRESULT GetOrCreateUploadBuffer(UINT64 titleAddr, UINT64 copyBytes,
                                    Microsoft::WRL::ComPtr<ID3D12Resource>& out,
                                    bool allowPhysical = true) noexcept;
    HRESULT GetOrCreateFallbackBuffer(Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept;
    enum class TagBufferKind { None, Reserved, CommittedL0, CommittedDefault };
    struct TagBufferCreation {
        TagBufferKind kind = TagBufferKind::None;
        HRESULT reservedHr = E_PENDING;
        HRESULT l0Hr = E_PENDING;
        HRESULT defaultHr = E_PENDING;
    };
    HRESULT CreateZeroVramTagBuffer(UINT64 byteSize,
                                    Microsoft::WRL::ComPtr<ID3D12Resource>& out,
                                    TagBufferCreation& result) noexcept;
    HRESULT EnsureTagBufferLocked() noexcept;
    uint32_t GetOrAssignTagBufId(const TagBufKey& key, UINT64 maxSlots,
                                Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept;
    uint32_t& SelectTagBufCounterLocked(const TagBufKey& key) noexcept
    {
        if ((key.flags & static_cast<UINT>(D3D12_BUFFER_SRV_FLAG_RAW)) != 0u || key.stride == 4u) {
            return nextTagBufIdRaw_;
        }
        if (key.stride == 48u) {
            return nextTagBufIdStride48_;
        }
        if (key.stride == 64u) {
            return nextTagBufIdStride64_;
        }
        return nextTagBufId_;
    }
    HRESULT CreateUmaTextureWithOomRetry(
        const D3D12_RESOURCE_DESC& nativeDesc,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outCreated,
        const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo = nullptr,
        bool* outNeedsZeroClear = nullptr,
        UINT64* outPlacedBytes = nullptr) noexcept;
    void InsertOrReuseUmaTexture(const UmaTextureKey& key,
                                 std::shared_ptr<srv_backing::HostedUmaTexture> hosted,
                                 bool isNewlyAllocated,
                                 bool isPinned,
                                 const UmaTextureMeta& meta,
                                 Microsoft::WRL::ComPtr<ID3D12Resource>& outTex) noexcept;
    HRESULT GetOrCreatePlaceholderTexture(D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT fmt, UINT arraySlices,
                                          Microsoft::WRL::ComPtr<ID3D12Resource>& out,
                                          DXGI_FORMAT& actualFmt) noexcept;
    HRESULT UploadInitialUmaTexture(
        UploadTextureFn uploader, void* context, ID3D12Resource& dest,
        const D3D12_RESOURCE_DESC& desc, const ScarlettTextureLayout& layout,
        UINT64 cpuVa, bool fullRangeCommitted, bool fullDigest, bool needsZeroClear,
        bool& hasDigest, uint64_t& digestLo, uint64_t& digestHi, bool& uploadedAny) noexcept;

    friend struct srv_backing::UmaTextureLifecycleHelper;

    HRESULT DecodeNullBufferSrv(const std::byte* viewBuf, DXGI_FORMAT rawViewFmt, UINT mapping,
                                ScarlettDescriptorBridge::NativeSrv& out) noexcept;
    HRESULT DecodeNullTextureSrv(const std::byte* resBuf, SIZE_T resRead, const std::byte* viewBuf,
                                 DXGI_FORMAT rawViewFmt, D3D12_SRV_DIMENSION viewDim, UINT mapping,
                                 ScarlettDescriptorBridge::NativeSrv& out) noexcept;
    bool TryMaterializeUmaTexture(const std::byte* resBuf, SIZE_T resRead, const std::byte* viewBuf,
                                  DXGI_FORMAT rawViewFmt, DXGI_FORMAT desiredFmt,
                                  D3D12_SRV_DIMENSION reqViewDim, D3D12_RESOURCE_DIMENSION expectedDim,
                                  UINT mapping, UINT64 titleAddr,
                                  UINT reqMostDetailedMip, UINT reqMipLevels,
                                  UINT reqField18, UINT reqField1C,
                                  ScarlettDescriptorBridge::NativeSrv& out,
                                  float reqMinLodClamp = 0.0f,
                                  DeferredUmaTextureDesc* outDeferredTex = nullptr) noexcept;
    HRESULT DecodeBufferSrv(const std::byte* resBuf, SIZE_T resRead, const std::byte* viewBuf,
                            DXGI_FORMAT rawViewFmt, UINT mapping, UINT64 titleAddr,
                            ScarlettDescriptorBridge::NativeSrv& out,
                            DecodedBufferMeta* outBufMeta = nullptr) noexcept;
    HRESULT DecodeTextureSrv(const std::byte* resBuf, SIZE_T resRead, const std::byte* viewBuf,
                             DXGI_FORMAT rawViewFmt, D3D12_SRV_DIMENSION reqViewDim, UINT mapping,
                             UINT64 titleAddr, ScarlettDescriptorBridge::NativeSrv& out,
                             DeferredUmaTextureDesc* outDeferredTex = nullptr) noexcept;

    void RecordFailure() noexcept
    {
        failed_.fetch_add(1u, std::memory_order_relaxed);
    }

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    std::shared_ptr<ScarlettResourceAddressRegistry> registry_;

    mutable std::mutex mutex_;
    // Serialize lookup and allocation of each immutable upload snapshot.
    std::array<std::mutex, 64> umaBufferCreationLocks_;
    std::list<UmaBufferKey> umaBufferLru_;
    std::map<UmaBufferKey, UmaBufferCacheNode> umaBuffers_;
    UINT64 umaUploadBytes_ = 0;
    void AdvanceDeadVaCursorPastLocked(std::list<UmaTextureKey>::iterator it) noexcept
    {
        if (deadVaSweepCursorValid_ && deadVaSweepCursor_ == it) {
            ++deadVaSweepCursor_;
            if (deadVaSweepCursor_ == umaTextureLru_.end()) {
                deadVaSweepCursorValid_ = false;
            }
        }
    }

    void EraseUmaTextureNodeLocked(std::map<UmaTextureKey, UmaTextureCacheNode>::iterator it) noexcept
    {
        if (it == umaTextures_.end()) return;
        AdvanceDeadVaCursorPastLocked(it->second.lruIt);
        umaTextureLru_.erase(it->second.lruIt);
        umaTextures_.erase(it);
    }

    std::list<UmaTextureKey> umaTextureLru_;
    std::list<UmaTextureKey>::iterator deadVaSweepCursor_{};
    bool deadVaSweepCursorValid_ = false;
    std::deque<PendingDeadVaHint> pendingDeadVaHints_;
    bool pendingDeadVaFullSweep_ = false;
    UINT64 nextTextureBindingToken_ = 1ull;
    std::map<UmaTextureKey, UmaTextureCacheNode> umaTextures_;
    std::unordered_map<ID3D12Resource*, UmaTextureMeta> umaTexturesByNative_;
    UINT64 umaTextureBytes_ = 0;
    std::deque<RetiredResource> retiredResources_;
    UINT64 retiredBytes_ = 0;
    UINT64 retiredTextureBytes_ = 0;
    UINT64 retiredBufferBytes_ = 0;
    std::shared_ptr<ScarlettVramBudget> vramBudget_;
    UINT64 bytesMaterializedSinceCapRefresh_ = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> fallbackBuffer_;
    Microsoft::WRL::ComPtr<ID3D12Resource> tagBuffer_;
    std::unordered_map<TagBufKey, uint32_t, TagBufKeyHash> tagBufIds_;
    std::deque<TagBufKey> tagBufOrder_;
    uint32_t nextTagBufId_ = 1u;
    uint32_t nextTagBufIdRaw_ = 1u;
    uint32_t nextTagBufIdStride48_ = 1u;
    uint32_t nextTagBufIdStride64_ = 1u;
    struct PlaceholderShard {
        mutable SRWLOCK lock = SRWLOCK_INIT;
        std::map<PlaceholderKey, Microsoft::WRL::ComPtr<ID3D12Resource>> entries;
        UINT64 pad[4]{};
    };
    std::array<PlaceholderShard, srv_backing::kPlaceholderShardCount> placeholderShards_{};
    UploadTextureFn uploadTextureFn_ = nullptr;
    void* uploadTextureCtx_ = nullptr;
    TextureEvictionFn textureEvictionFn_ = nullptr;
    void* textureEvictionCtx_ = nullptr;
    LiveNativeViewCountsFn liveNativeViewCountsFn_ = nullptr;
    void* liveNativeViewCountsCtx_ = nullptr;

    // Allocation/memo publication is serialized; individual slab ranges are
    // reclaimed by their last snapshot owner, never by a modulo cursor.
    mutable std::mutex cbvStagingMutex_;
    std::unique_ptr<srv_backing::CbvUploadState> cbvState_;

    std::atomic<UINT64> bufExact_{0};
    std::atomic<UINT64> bufInterval_{0};
    std::atomic<UINT64> bufUmaUpload_{0};
    std::atomic<UINT64> bufFallback_{0};
    std::atomic<UINT64> tagBufWraparounds_{0};
    std::atomic<bool> tagBufWrapLogged_{false};
    std::atomic<UINT64> texExact_{0};
    std::atomic<UINT64> texUmaUploaded_{0};
    std::atomic<UINT64> umaTextureEvictions_{0};
    std::atomic<UINT64> umaTextureResolverEpoch_{1};
    std::atomic<UINT64> umaTextureMetaGeneration_{1};
    std::atomic<UINT64> texUmaDeferred_{0};
    std::atomic<UINT64> texPlaceholder_{0};
    std::array<srv_backing::FormatSupportHitShard, srv_backing::kFormatSupportHitShardCount>
        texPlaceholderShards_{};
    std::atomic<UINT64> texNullDesc_{0};
    std::atomic<UINT64> bufNullDesc_{0};
    std::atomic<UINT64> failed_{0};
    UINT64 cbvStatsPadBefore_[8]{};
    std::atomic<UINT64> cbvStaged_{0};
    std::atomic<UINT64> cbvFailed_{0};
    UINT64 cbvStatsPadAfter_[8]{};
    std::atomic<UINT64> liveUmaTextureBytes_{0};
    std::atomic<UINT64> liveUmaBufferBytes_{0};
    std::atomic<bool> lazyWorldTextures_{false};
};

} // namespace pc_compat

namespace pc_compat::srv_backing {

HRESULT DecodeWithTrustedOption(
    ScarlettSrvBackingResolver& resolver,
    const void* resourceInfo, SIZE_T resLen,
    const void* viewInfo, SIZE_T viewLen,
    ScarlettDescriptorBridge::NativeSrv& out,
    ScarlettSrvBackingResolver::DecodedBufferMeta* outBufMeta,
    ScarlettSrvBackingResolver::DeferredUmaTextureDesc* outDeferredTex,
    bool trustedLocalBuffer = false,
    bool allowUmaBufferSlab = false) noexcept;

} // namespace pc_compat::srv_backing

#define PC_COMPAT_SCARLETT_SRV_BACKING_CLASS_DEFINED 1
#include "srv_backing/srv_backing_upload.h"
#include "srv_backing/srv_backing_uma_texture.h"
