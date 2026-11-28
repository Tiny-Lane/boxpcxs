#pragma once

#include "scarlett_descriptor_bridge.h"
#include "scarlett_resource_registry.h"
#include "scarlett_uma_upload.h"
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

inline constexpr size_t kCbvRingMaxSlabs = 8u;
inline constexpr size_t kSharedCbvMemoSlots = 16384u;
inline constexpr size_t kFormatSupportHitShardCount = 16u;
inline constexpr size_t kPlaceholderShardCount = 16u;
inline std::atomic<UINT64> g_srvBackingResolverEpoch{1ull};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324) // Intentional cache-line alignment for zero-contention multi-core access
#endif
struct alignas(64) SharedCbvMemoSlot {
    std::atomic<uint64_t> seq{0ull}; // even = stable, odd = writer active
    std::atomic<uint64_t> ownerEpochTag{0ull};
    std::atomic<UINT64> titleAddr{0ull};
    std::atomic<uint64_t> hashLo{0ull};
    std::atomic<uint64_t> hashHi{0ull};
    std::atomic<uint64_t> headWord{0ull};
    std::atomic<UINT64> monotonicStart{0ull};
    std::atomic<uint64_t> sizeAndTail{0ull}; // [15:0]=titleSize, [31:16]=alignedSize, [63:32]=tailWordLo
};
static_assert(sizeof(SharedCbvMemoSlot) == 64u);

struct alignas(64) CbvRingState {
    // Cache line 0: read-only after each slab's one-time lazy creation.
    alignas(64) std::array<std::atomic<std::byte*>, kCbvRingMaxSlabs> slabMapped{};
    // Cache line 1: read-only after each slab's one-time lazy creation.
    alignas(64) std::array<std::atomic<D3D12_GPU_VIRTUAL_ADDRESS>, kCbvRingMaxSlabs> slabGpuBase{};
    // Cache line 2: hot monotonic bump cursor (isolated from read-only slab metadata).
    alignas(64) std::atomic<UINT64> cursor{0ull};
    // Cache line 3: cross-thread lock-free seqlock L2 memo (128 KiB, lazily allocated on first CBV).
    alignas(64) std::array<SharedCbvMemoSlot, kSharedCbvMemoSlots> sharedMemo{};
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

// Cache-line-spaced without alignas(64) so enclosing class retains default 8-byte alignment (0 C4324).
struct FormatSupportHitShard {
    std::atomic<UINT64> count{0ull};
    UINT64 pad[7]{};
};
static_assert(sizeof(FormatSupportHitShard) == 64u);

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
//   - srv_backing/srv_backing_layout.h      : Scarlett RDNA2 texture layout, detiling, UMA memory reads
//   - srv_backing/srv_backing_upload.h      : CBV ring, upload/placeholder caches, default GPU uploader
//   - srv_backing/srv_backing_uma_texture.h : full-size DEFAULT UMA texture materialization & LRU eviction
//   - srv_backing/srv_backing_decode.h      : 0x230 SRV decoding entry points (null/buffer/texture)
class ScarlettSrvBackingResolver final {
public:
    using DecodedBufferMeta = ::pc_compat::DecodedBufferMeta;
    using DeferredUmaTextureDesc = ::pc_compat::DeferredUmaTextureDesc;
    using UploadTextureFn = HRESULT (*)(void* context, ID3D12Device& device, ID3D12Resource& destTexture,
                                        const D3D12_RESOURCE_DESC& scarlettDesc, const void* cpuSrc) noexcept;
    using TextureEvictionFn = void(*)(void* ctx, ID3D12Resource* resource);
    using TextureBytesChangedFn = void(*)(void* ctx, UINT64 liveUmaTextureBytes);

    struct Stats {
        UINT64 bufExact = 0;
        UINT64 bufInterval = 0;
        UINT64 bufUmaUpload = 0;
        UINT64 bufFallback = 0;
        UINT64 bufLazyTagged = 0;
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
        UINT64 deferredTexTagWraparounds = 0;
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

    void SetAlwaysDeferWorldTextures(bool enable) noexcept
    {
        alwaysDeferWorldTextures_.store(enable, std::memory_order_relaxed);
    }

    bool AlwaysDeferWorldTextures() const noexcept
    {
        return alwaysDeferWorldTextures_.load(std::memory_order_relaxed);
    }

    void SetLazyBufferSrvs(bool enable) noexcept
    {
        if (enable) {
            // Allocate the shared buffer before publishing the lazy decode path.
            Microsoft::WRL::ComPtr<ID3D12Resource> tagBuf;
            GetOrCreateTagBuffer(tagBuf);
        }
        lazyBufferSrvs_.store(enable, std::memory_order_relaxed);
    }

    bool LazyBufferSrvs() const noexcept
    {
        return lazyBufferSrvs_.load(std::memory_order_relaxed);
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

    void SetTextureBytesChangedCallback(TextureBytesChangedFn fn, void* ctx) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        textureBytesChangedFn_ = fn;
        textureBytesChangedCtx_ = ctx;
    }

    void SetVramBudget(std::shared_ptr<ScarlettVramBudget> budget) noexcept
    {
        std::shared_ptr<ScarlettVramBudget> oldBudget;
        std::shared_ptr<ScarlettVramBudget> newBudget;
        UINT64 committedTexBytes = 0ull;
        UINT64 committedInternalL1Bytes = 0ull;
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
            committedInternalL1Bytes = cbvRingAccountedL1Bytes_;
            committedStagingBytes = umaUploadBytes_ + retiredBufferBytes_ + cbvRingAccountedL0Bytes_;
        }
        if (oldBudget) {
            if (committedTexBytes > 0ull) {
                oldBudget->RecordSrvTextureFree(committedTexBytes);
            }
            if (committedInternalL1Bytes > 0ull) {
                oldBudget->RecordPooledGpuUploadFree(committedInternalL1Bytes);
            }
            if (committedStagingBytes > 0ull) {
                oldBudget->RecordStagingFree(committedStagingBytes);
            }
        }
        if (newBudget) {
            if (committedTexBytes > 0ull) {
                newBudget->RecordSrvTextureAlloc(committedTexBytes);
            }
            if (committedInternalL1Bytes > 0ull) {
                newBudget->RecordPooledGpuUploadAlloc(committedInternalL1Bytes);
            }
            if (committedStagingBytes > 0ull) {
                newBudget->RecordStagingAlloc(committedStagingBytes);
            }
        }
    }

    void SetMaxUmaTextureBytes(UINT64 maxBytes) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (maxBytes >= kMaxSingleUmaTextureBytes) {
            maxTotalUmaTextureBytes_.store(maxBytes, std::memory_order_relaxed);
        }
    }

    UINT64 MaxUmaTextureBytes() const noexcept
    {
        return maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    }

    void SetMaxPinnedUmaTextureBytes(UINT64 maxBytes) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        maxPinnedUmaTextureBytes_ = maxBytes;
    }

    UINT64 LiveUmaTextureBytes() const noexcept
    {
        return liveUmaTextureBytes_.load(std::memory_order_relaxed);
    }

    // Total physically resident SRV texture bytes (active cache + retired-but-not-yet-released).
    UINT64 LiveCommittedUmaTextureBytes() const noexcept
    {
        return liveCommittedUmaTextureBytes_.load(std::memory_order_relaxed);
    }

    UINT64 RetiredTextureBytes() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return retiredTextureBytes_;
    }

    size_t TagBufIdCacheSize() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return tagBufIds_.size();
    }

    size_t DeferredTexTagIdCacheSize() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return deferredTexTagIds_.size();
    }

    UINT64 LiveUmaBufferBytes() const noexcept
    {
        return liveUmaBufferBytes_.load(std::memory_order_relaxed);
    }

    bool TagBufferIsReserved() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return tagBuffer_ != nullptr && tagBufferReserved_;
    }

    bool DeferredTexTagBufferIsReserved() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return deferredTexTagBuffer_ != nullptr && deferredTexTagBufferReserved_;
    }

    UINT64 TrimUmaTexturesTo(UINT64 targetBytes) noexcept;
    UINT64 TrimUmaBuffersTo(UINT64 targetBytes) noexcept;
    UINT64 DrainRetiredResources() noexcept;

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

    static HRESULT DecodeArgument(void* context, const void* resourceInfo, const void* viewInfo,
                                  ScarlettDescriptorBridge::NativeSrv& out) noexcept
    {
        out = {};
        if (!context) {
            return E_NOTIMPL;
        }
        return static_cast<ScarlettSrvBackingResolver*>(context)->Decode(resourceInfo, viewInfo, out);
    }

    HRESULT Decode(const void* resourceInfo, const void* viewInfo,
                   ScarlettDescriptorBridge::NativeSrv& out) noexcept;

    HRESULT Decode(const void* resourceInfo, const void* viewInfo,
                   ScarlettDescriptorBridge::NativeSrv& out,
                   DecodedBufferMeta* outBufMeta,
                   DeferredUmaTextureDesc* outDeferredTex = nullptr) noexcept;

    HRESULT MaterializeDeferredUmaTexture(
        const DeferredUmaTextureDesc& desc,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept;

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
                                    D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc) noexcept;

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
            bufLazyTagged_.load(std::memory_order_relaxed),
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
            deferredTexTagWraparounds_.load(std::memory_order_relaxed),
        };
    }

    UINT64 TagBufWraparounds() const noexcept
    {
        return tagBufWraparounds_.load(std::memory_order_relaxed);
    }

    UINT64 DeferredTexTagWraparounds() const noexcept
    {
        return deferredTexTagWraparounds_.load(std::memory_order_relaxed);
    }

    UINT64 FormatSupportCacheHits() const noexcept
    {
        UINT64 total = 0ull;
        for (const auto& shard : formatSupportCacheHitShards_) {
            total += shard.count.load(std::memory_order_relaxed);
        }
        return total;
    }

    UINT64 FormatSupportCacheMisses() const noexcept
    {
        return formatSupportCacheMisses_.load(std::memory_order_relaxed);
    }

    struct UmaTextureMeta {
        UINT64 titleAddress = 0;
        UINT64 backingBytes = 0;
        D3D12_RESOURCE_DESC scarlettDesc{};
    };

    bool ResolveUmaTextureByNative(ID3D12Resource* native, UmaTextureMeta& out) const noexcept;

    struct TextureLayoutSummary {
        struct MipSummary {
            UINT widthElements = 0;
            UINT heightElements = 0;
            UINT pitchElements = 0;
            UINT paddedHeightElements = 0;
            UINT rowPitchBytes = 0;
            size_t offsetBytes = 0;
            size_t slice2DSizeBytes = 0;
            size_t sizeBytes = 0;
            bool inMipTail = false;
        };
        UINT mipLevels = 0;
        UINT slices = 1;
        UINT tailMip = 0;
        size_t baseAlignmentBytes = 0;
        size_t arrayStrideBytes = 0;
        size_t mip0Bytes = 0;
        size_t minResidentBytes = 0;
        size_t totalBytes = 0;
        std::array<MipSummary, XG_MAX_MIPS> mips{};
    };

    static bool InspectTextureLayout(const D3D12_RESOURCE_DESC& desc, TextureLayoutSummary& out) noexcept
    {
        out = {};
        srv_backing::TextureLayout layout{};
        if (!srv_backing::ComputeScarlettTextureLayout(desc, layout)) {
            return false;
        }
        out.mipLevels = layout.mipLevels;
        out.slices = layout.slices;
        out.tailMip = layout.tailMip;
        out.baseAlignmentBytes = layout.baseAlignmentBytes;
        out.arrayStrideBytes = layout.arrayStrideBytes;
        out.mip0Bytes = layout.mip0Bytes;
        out.minResidentBytes = layout.minResidentBytes;
        out.totalBytes = layout.totalBytes;
        for (UINT i = 0u; i < layout.mipLevels && i < XG_MAX_MIPS; ++i) {
            const auto& src = layout.mips[i];
            auto& dst = out.mips[i];
            dst.widthElements = src.widthElements;
            dst.heightElements = src.heightElements;
            dst.pitchElements = src.pitchElements;
            dst.paddedHeightElements = src.paddedHeightElements;
            dst.rowPitchBytes = src.rowPitchBytes;
            dst.offsetBytes = src.offsetBytes;
            dst.slice2DSizeBytes = src.slice2DSizeBytes;
            dst.sizeBytes = src.sizeBytes;
            dst.inMipTail = src.inMipTail;
        }
        return true;
    }

private:
    static constexpr UINT64 kMaxSingleUmaBufferBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxTotalUmaBufferBytes = 128ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxSingleUmaTextureBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxTotalUmaTextureBytes = 128ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxPinnedUmaTextureBytes = 128ull * 1024ull * 1024ull;
    static constexpr UINT kMaxUmaTextureDimension = 16384u;   // D3D12_REQ_TEXTURE1D_U / TEXTURE2D_U_OR_V
    static constexpr UINT kMaxUmaTexture3DDimension = 2048u;  // D3D12_REQ_TEXTURE3D_U_V_OR_W
    static constexpr UINT kMaxUmaTextureDepthOrArray = 256u;
    static constexpr size_t kRetiredRingMaxCount = 64u;
    static constexpr UINT64 kRetiredRingMaxBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT64 kFallbackBufferBytes = 65536ull;
    static constexpr UINT64 kTagBufferBytes = 512ull << 20u;
    static constexpr size_t kMaxTagBufEntries = 131072u;
    static constexpr UINT64 kDeferredTexTagBufferBytes = 128ull << 20u; // 128 MiB reserved (0 VRAM, 8,388,608 x 16B slots)
    static constexpr UINT kDeferredTexTagStrideBytes = 16u;
    static constexpr size_t kMaxDeferredTexTagEntries = 131072u;
    static_assert(kDeferredTexTagBufferBytes / kDeferredTexTagStrideBytes > 1ull,
                  "Deferred texture tag buffer must provide at least two slots");
    static constexpr UINT64 kSrvCapRefreshThresholdBytes = 16ull * 1024ull * 1024ull;
    static constexpr UINT64 kCbvRingBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT kMaxCbvBytes = 65536u;
    static constexpr UINT kMaxPlaceholderArraySlices = 64u;
    static constexpr UINT kMaxPlaceholderCubeCount = 12u;
    static constexpr size_t kFormatSupportCacheSize = 256u;
    static constexpr uint64_t kFormatSupportQueriedBit = uint64_t{1} << 63u;
    static constexpr uint64_t kFormatSupportSucceededBit = uint64_t{1} << 62u;
    static constexpr uint64_t kFormatSupport1Mask = 0xFFFFFFFFull;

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
        UINT64 address = 0;
        UINT64 bytes = 0;
        bool operator<(const UmaBufferKey& o) const noexcept
        {
            return address != o.address ? address < o.address : bytes < o.bytes;
        }
    };

    struct UmaBufferCacheNode {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        UINT64 bytes = 0;
        std::list<UmaBufferKey>::iterator lruIt;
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
        UINT64 bytes = 0;
        std::list<UmaTextureKey>::iterator lruIt;
        bool pinned = false;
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

    struct DeferredTexTagKey {
        UINT64 titleAddr = 0;
        UINT dimension = 0;
        UINT viewDim = 0;
        UINT width = 0;
        UINT height = 0;
        UINT16 depthOrArray = 1;
        UINT16 mipLevels = 1;
        UINT createFormat = 0;
        UINT viewFormat = 0;
        UINT scarlettFormat = 0;
        UINT layout = 0;
        UINT mostDetailedMip = 0;
        UINT srvMipLevels = 0;
        UINT minLodBits = 0;
        UINT shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        bool operator==(const DeferredTexTagKey& o) const noexcept = default;
    };

    struct DeferredTexTagKeyHash {
        size_t operator()(const DeferredTexTagKey& k) const noexcept
        {
            auto mix = [](UINT64 h, UINT64 v) noexcept -> UINT64 {
                v += 0x9E3779B97F4A7C15ull;
                v = (v ^ (v >> 30u)) * 0xBF58476D1CE4E5B9ull;
                v = (v ^ (v >> 27u)) * 0x94D049BB133111EBull;
                v ^= (v >> 31u);
                return h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6u) + (h >> 2u));
            };
            UINT64 h = 0x94D049BB133111EBull;
            h = mix(h, k.titleAddr);
            h = mix(h, (static_cast<UINT64>(k.dimension) << 32u) | static_cast<UINT64>(k.viewDim));
            h = mix(h, (static_cast<UINT64>(k.width) << 32u) | static_cast<UINT64>(k.height));
            h = mix(h, (static_cast<UINT64>(k.depthOrArray) << 16u) | static_cast<UINT64>(k.mipLevels));
            h = mix(h, (static_cast<UINT64>(k.createFormat) << 32u) | static_cast<UINT64>(k.viewFormat));
            h = mix(h, (static_cast<UINT64>(k.scarlettFormat) << 32u) | static_cast<UINT64>(k.layout));
            h = mix(h, (static_cast<UINT64>(k.mostDetailedMip) << 32u) | static_cast<UINT64>(k.srvMipLevels));
            h = mix(h, (static_cast<UINT64>(k.minLodBits) << 32u) |
                       static_cast<UINT64>(k.shader4ComponentMapping));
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
                                    Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept;
    HRESULT GetOrCreateFallbackBuffer(Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept;
    HRESULT CreateZeroVramTagBuffer(UINT64 byteSize,
                                    Microsoft::WRL::ComPtr<ID3D12Resource>& out,
                                    bool& outReserved) noexcept;
    HRESULT EnsureTagBufferLocked() noexcept;
    HRESULT GetOrCreateTagBuffer(Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept;
    uint32_t GetOrAssignTagBufId(const TagBufKey& key) noexcept;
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
    HRESULT GetOrCreateDeferredTexTagBuffer(Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept;
    uint32_t GetOrAssignDeferredTexTagId(const DeferredTexTagKey& key) noexcept;
    HRESULT CreateUmaTextureWithOomRetry(
        const D3D12_RESOURCE_DESC& nativeDesc,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outCreated,
        const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo = nullptr,
        bool skipPlacedPool = false,
        bool* outNeedsZeroClear = nullptr) noexcept;
    void InsertOrReuseUmaTexture(const UmaTextureKey& key,
                                 Microsoft::WRL::ComPtr<ID3D12Resource>&& created,
                                 UINT64 vramBytes,
                                 bool isPinned,
                                 const UmaTextureMeta& meta,
                                 Microsoft::WRL::ComPtr<ID3D12Resource>& outTex) noexcept;
    HRESULT GetOrCreatePlaceholderTexture(D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT fmt, UINT arraySlices,
                                          Microsoft::WRL::ComPtr<ID3D12Resource>& out,
                                          DXGI_FORMAT& actualFmt) noexcept;
    HRESULT EnsureCbvSlab(size_t slabIdx,
                          srv_backing::CbvRingState*& outState,
                          std::byte*& outMapped,
                          D3D12_GPU_VIRTUAL_ADDRESS& outGpuBase) noexcept;

    HRESULT EnsureDefaultUploadPipelineLocked() noexcept;
    HRESULT DefaultUploadTexture(ID3D12Resource& destTexture, const srv_backing::TextureLayout& layout,
                                 UINT64 titleAddr) noexcept;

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
    std::list<UmaBufferKey> umaBufferLru_;
    std::map<UmaBufferKey, UmaBufferCacheNode> umaBuffers_;
    UINT64 umaUploadBytes_ = 0;
    std::list<UmaTextureKey> umaTextureLru_;
    std::map<UmaTextureKey, UmaTextureCacheNode> umaTextures_;
    std::unordered_map<ID3D12Resource*, UmaTextureMeta> umaTexturesByNative_;
    UINT64 umaTextureBytes_ = 0;
    UINT64 pinnedUmaTextureBytes_ = 0;
    UINT64 lastAllRecentTrimFrame_ = 0;
    std::atomic<UINT64> maxTotalUmaTextureBytes_{kMaxTotalUmaTextureBytes};
    UINT64 maxPinnedUmaTextureBytes_ = kMaxPinnedUmaTextureBytes;
    std::deque<RetiredResource> retiredResources_;
    UINT64 retiredBytes_ = 0;
    UINT64 retiredTextureBytes_ = 0;
    UINT64 retiredBufferBytes_ = 0;
    std::shared_ptr<ScarlettVramBudget> vramBudget_;
    UINT64 bytesMaterializedSinceCapRefresh_ = 0;
    UINT64 cbvRingAccountedL1Bytes_ = 0;
    UINT64 cbvRingAccountedL0Bytes_ = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> fallbackBuffer_;
    Microsoft::WRL::ComPtr<ID3D12Resource> tagBuffer_;
    bool tagBufferReserved_ = false;
    std::unordered_map<TagBufKey, uint32_t, TagBufKeyHash> tagBufIds_;
    std::deque<TagBufKey> tagBufOrder_;
    uint32_t nextTagBufId_ = 1u;
    uint32_t nextTagBufIdRaw_ = 1u;
    uint32_t nextTagBufIdStride48_ = 1u;
    uint32_t nextTagBufIdStride64_ = 1u;
    Microsoft::WRL::ComPtr<ID3D12Resource> deferredTexTagBuffer_;
    bool deferredTexTagBufferReserved_ = false;
    std::unordered_map<DeferredTexTagKey, uint32_t, DeferredTexTagKeyHash> deferredTexTagIds_;
    std::deque<DeferredTexTagKey> deferredTexTagOrder_;
    uint32_t nextDeferredTexTagId_ = 1u;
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
    TextureBytesChangedFn textureBytesChangedFn_ = nullptr;
    void* textureBytesChangedCtx_ = nullptr;

    // Dedicated lock for CBV multi-slab ring (disjoint from mutex_ so CBV staging never blocks on texture cache / trim).
    // Hot-path staging is 100% lock-free via atomic slab pointers + isolated cache-line cursor;
    // lazy slab init (up to 8 x 4 MiB = 32 MiB) and Clear() acquire unique_lock.
    mutable std::shared_mutex cbvStagingMutex_;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, srv_backing::kCbvRingMaxSlabs> cbvSlabs_{};
    std::unique_ptr<srv_backing::CbvRingState> cbvState_;
    std::atomic<srv_backing::CbvRingState*> cbvStatePtr_{nullptr};
    std::byte* cbvRingMapped_ = nullptr; // Non-null once slab 0 is live (fast-path cold-init gate).

    std::mutex uploadMutex_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> uploadQueue_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> uploadAlloc_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> uploadList_;
    Microsoft::WRL::ComPtr<ID3D12Fence> uploadFence_;
    HANDLE uploadFenceEvent_ = nullptr;
    UINT64 uploadFenceValue_ = 0ull;

    std::atomic<UINT64> bufExact_{0};
    std::atomic<UINT64> bufInterval_{0};
    std::atomic<UINT64> bufUmaUpload_{0};
    std::atomic<UINT64> bufFallback_{0};
    std::atomic<UINT64> bufLazyTagged_{0};
    std::atomic<UINT64> tagBufWraparounds_{0};
    std::atomic<bool> tagBufWrapLogged_{false};
    std::atomic<UINT64> deferredTexTagWraparounds_{0};
    std::atomic<bool> deferredTexTagWrapLogged_{false};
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
    std::atomic<UINT64> liveCommittedUmaTextureBytes_{0};
    std::atomic<UINT64> liveUmaBufferBytes_{0};
    std::atomic<bool> lazyWorldTextures_{false};
    std::atomic<bool> alwaysDeferWorldTextures_{false};
    std::atomic<bool> lazyBufferSrvs_{false};

    mutable std::array<std::atomic<uint64_t>, kFormatSupportCacheSize> formatSupport1Cache_{};
    mutable std::array<srv_backing::FormatSupportHitShard, srv_backing::kFormatSupportHitShardCount>
        formatSupportCacheHitShards_{};
    mutable std::atomic<UINT64> formatSupportCacheMisses_{0};
};

} // namespace pc_compat

#define PC_COMPAT_SCARLETT_SRV_BACKING_CLASS_DEFINED 1
#include "srv_backing/srv_backing_upload.h"
#include "srv_backing/srv_backing_uma_texture.h"
#include "srv_backing/srv_backing_decode.h"
