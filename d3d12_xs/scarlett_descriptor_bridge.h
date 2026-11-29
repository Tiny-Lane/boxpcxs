#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include "scarlett_render_binding.h"
#include "scarlett_resource_proxy.h"
#include "scarlett_resource_view_reconcile.h"
#include "scarlett_gpu_written_tracker.h"
#include "srv_backing/srv_backing_formats.h"
#include "translated/translated_depth_plane_blit.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pc_compat {

inline constexpr GUID kScarlettClearRestoreCommonGuid{
    0x948ef3f1, 0x2078, 0x464d, {0xb1, 0x47, 0xa6, 0x0c, 0x11, 0x35, 0x4e, 0x33}};

// Compact inline flat map with lazy unordered_map overflow.
// Optimized for per-command-list caches (average ~1.78 entries/list) so common
// emplace/find/clear cycles perform zero heap allocations or bucket clears while
// supporting unbounded overflow transparently.
template<class Key, class Value, size_t kInlineCapacity = 16u>
class InlineFlatMap {
public:
    using OverflowMap = std::unordered_map<Key, Value>;
    struct NullSafeEndTag {};

    struct ValueProxy {
        Key first;
        Value& second;
        ValueProxy* operator->() noexcept { return this; }
        const ValueProxy* operator->() const noexcept { return this; }
    };

    struct ConstValueProxy {
        Key first;
        const Value& second;
        const ConstValueProxy* operator->() const noexcept { return this; }
    };

    struct Iterator {
        Key key{};
        Value* valuePtr = nullptr;

        bool operator==(const Iterator& other) const noexcept { return valuePtr == other.valuePtr; }
        bool operator!=(const Iterator& other) const noexcept { return valuePtr != other.valuePtr; }
        ValueProxy operator->() const noexcept { return ValueProxy{key, *valuePtr}; }
        ValueProxy operator*() const noexcept { return ValueProxy{key, *valuePtr}; }
    };

    struct ConstIterator {
        Key key{};
        const Value* valuePtr = nullptr;

        bool operator==(const ConstIterator& other) const noexcept { return valuePtr == other.valuePtr; }
        bool operator!=(const ConstIterator& other) const noexcept { return valuePtr != other.valuePtr; }
        ConstValueProxy operator->() const noexcept { return ConstValueProxy{key, *valuePtr}; }
        ConstValueProxy operator*() const noexcept { return ConstValueProxy{key, *valuePtr}; }
    };

    using iterator = Iterator;
    using const_iterator = ConstIterator;

    static Iterator NullEnd() noexcept { return Iterator{}; }

    bool empty() const noexcept
    {
        return inlineCount_ == 0u && (!overflow_ || overflow_->empty());
    }

    size_t size() const noexcept
    {
        return static_cast<size_t>(inlineCount_) + (overflow_ ? overflow_->size() : 0u);
    }

    bool has_overflow() const noexcept
    {
        return overflow_ != nullptr;
    }

    Iterator end() noexcept { return Iterator{}; }
    ConstIterator end() const noexcept { return ConstIterator{}; }

    Iterator find(const Key& key) noexcept
    {
        for (uint32_t i = 0u; i < inlineCount_; ++i) {
            if (keys_[i] == key) {
                return Iterator{keys_[i], &values_[i]};
            }
        }
        if (overflow_ && !overflow_->empty()) {
            const auto it = overflow_->find(key);
            if (it != overflow_->end()) {
                return Iterator{it->first, &it->second};
            }
        }
        return Iterator{};
    }

    ConstIterator find(const Key& key) const noexcept
    {
        for (uint32_t i = 0u; i < inlineCount_; ++i) {
            if (keys_[i] == key) {
                return ConstIterator{keys_[i], &values_[i]};
            }
        }
        if (overflow_ && !overflow_->empty()) {
            const auto it = overflow_->find(key);
            if (it != overflow_->end()) {
                return ConstIterator{it->first, &it->second};
            }
        }
        return ConstIterator{};
    }

    bool contains(const Key& key) const noexcept
    {
        return find(key) != end();
    }

    size_t count(const Key& key) const noexcept
    {
        return contains(key) ? 1u : 0u;
    }

    std::pair<Iterator, bool> emplace(const Key& key, const Value& value)
    {
        for (uint32_t i = 0u; i < inlineCount_; ++i) {
            if (keys_[i] == key) {
                return {Iterator{keys_[i], &values_[i]}, false};
            }
        }
        if (inlineCount_ < kInlineCapacity) {
            const uint32_t idx = inlineCount_;
            keys_[idx] = key;
            values_[idx] = value;
            ++inlineCount_;
            return {Iterator{keys_[idx], &values_[idx]}, true};
        }
        if (!overflow_) {
            overflow_ = std::make_unique<OverflowMap>();
        }
        auto [it, inserted] = overflow_->emplace(key, value);
        return {Iterator{it->first, &it->second}, inserted};
    }

    std::pair<Iterator, bool> emplace(const Key& key, Value&& value)
    {
        for (uint32_t i = 0u; i < inlineCount_; ++i) {
            if (keys_[i] == key) {
                return {Iterator{keys_[i], &values_[i]}, false};
            }
        }
        if (inlineCount_ < kInlineCapacity) {
            const uint32_t idx = inlineCount_;
            keys_[idx] = key;
            values_[idx] = std::move(value);
            ++inlineCount_;
            return {Iterator{keys_[idx], &values_[idx]}, true};
        }
        if (!overflow_) {
            overflow_ = std::make_unique<OverflowMap>();
        }
        auto [it, inserted] = overflow_->emplace(key, std::move(value));
        return {Iterator{it->first, &it->second}, inserted};
    }

    void clear() noexcept
    {
        for (uint32_t i = 0u; i < inlineCount_; ++i) {
            values_[i] = Value{};
            keys_[i] = Key{};
        }
        inlineCount_ = 0u;
        if (overflow_ && !overflow_->empty()) {
            overflow_->clear();
        }
    }

private:
    uint32_t inlineCount_ = 0u;
    std::array<Key, kInlineCapacity> keys_{};
    std::array<Value, kInlineCapacity> values_{};
    std::unique_ptr<OverflowMap> overflow_;
};

namespace descriptor_bridge_detail {

inline std::atomic<uint64_t> g_bridgeHeapGeneration{1ull};

// Per-slot-bucket invalidation counters so L1b/L2 synthetic hits can safely skip
// WriteSyntheticDescriptor (and descriptors->mutex_) when the destination mirror
// already holds the exact globally-unique synthetic token bytes.
constexpr size_t kSrvSlotInvBucketCount = 16384u;
inline std::array<std::atomic<uint32_t>, kSrvSlotInvBucketCount> g_srvSlotInvBuckets{};

inline size_t SrvSlotInvBucketIndex(SIZE_T destination) noexcept
{
    const UINT64 x = static_cast<UINT64>(destination) >> 5u;
    return static_cast<size_t>((x ^ (x >> 12u)) & (kSrvSlotInvBucketCount - 1u));
}

inline void NoteSrvSlotInvalidated(SIZE_T destination) noexcept
{
    g_srvSlotInvBuckets[SrvSlotInvBucketIndex(destination)].fetch_add(1u, std::memory_order_release);
}

inline uint32_t LoadSrvSlotInvGen(SIZE_T destination) noexcept
{
    return g_srvSlotInvBuckets[SrvSlotInvBucketIndex(destination)].load(std::memory_order_acquire);
}

inline uint64_t HeapGeneration() noexcept
{
    return g_bridgeHeapGeneration.load(std::memory_order_acquire);
}

inline bool CanReuseSrvWriteSlot(size_t destination, uint32_t slotGeneration, uint64_t heapGeneration) noexcept
{
    return slotGeneration == LoadSrvSlotInvGen(destination) && heapGeneration == HeapGeneration();
}

inline size_t BridgeThreadStripeSeed() noexcept
{
    static std::atomic<size_t> s_next{0u};
    static thread_local const size_t tlStripe = s_next.fetch_add(1u, std::memory_order_relaxed);
    return tlStripe;
}

struct BridgeDedupCounterShard {
    std::atomic<uint64_t> hits{0ull};
    uint8_t pad_[64u - sizeof(std::atomic<uint64_t>)]{};
};
static_assert(sizeof(BridgeDedupCounterShard) == 64u, "BridgeDedupCounterShard must span one cache line");

inline std::array<BridgeDedupCounterShard, 32u> g_bridgeSrvWriteDedupShards{};

inline void CountBridgeSrvWriteDedupHit() noexcept
{
    g_bridgeSrvWriteDedupShards[BridgeThreadStripeSeed() & (g_bridgeSrvWriteDedupShards.size() - 1u)]
        .hits.fetch_add(1ull, std::memory_order_relaxed);
}

inline uint64_t GetBridgeSrvWriteDedupHits() noexcept
{
    uint64_t total = 0ull;
    for (const auto& shard : g_bridgeSrvWriteDedupShards) {
        total += shard.hits.load(std::memory_order_relaxed);
    }
    return total;
}

// Thin native SRWLOCK wrapper satisfying SharedMutex without MSVC STL
// _Smtx_* CRT wrapper indirection.
class SrwLock {
public:
    SrwLock() noexcept = default;
    SrwLock(const SrwLock&) = delete;
    SrwLock& operator=(const SrwLock&) = delete;

    void lock() noexcept { AcquireSRWLockExclusive(&lock_); }
    bool try_lock() noexcept { return TryAcquireSRWLockExclusive(&lock_) != 0; }
    void unlock() noexcept { ReleaseSRWLockExclusive(&lock_); }
    void lock_shared() noexcept { AcquireSRWLockShared(&lock_); }
    bool try_lock_shared() noexcept { return TryAcquireSRWLockShared(&lock_) != 0; }
    void unlock_shared() noexcept { ReleaseSRWLockShared(&lock_); }

private:
    mutable SRWLOCK lock_ = SRWLOCK_INIT;
};
static_assert(sizeof(SrwLock) == sizeof(SRWLOCK));

// Cache-line-striped native SRWLOCK so concurrent worker threads reading heap
// or clear-view tables do not bounce a single SRWLOCK cache line across cores.
// Uses explicit 64-byte stride padding (8-byte natural alignment) so embedding
// in standard-layout structs never triggers MSVC C4324.
template<size_t kStripeCount = 32u>
class StripedSrwLock {
public:
    static constexpr size_t kStripes = kStripeCount;
    static_assert((kStripes & (kStripes - 1u)) == 0u && kStripes > 0u);

    void lock() noexcept
    {
        for (size_t i = 0u; i < kStripes; ++i) {
            stripes_[i].m.lock();
        }
    }

    void unlock() noexcept
    {
        for (size_t i = kStripes; i > 0u; --i) {
            stripes_[i - 1u].m.unlock();
        }
    }

    void lock_shared() noexcept
    {
        stripes_[BridgeThreadStripeSeed() & (kStripes - 1u)].m.lock_shared();
    }

    void unlock_shared() noexcept
    {
        stripes_[BridgeThreadStripeSeed() & (kStripes - 1u)].m.unlock_shared();
    }

private:
    struct Stripe {
        mutable SrwLock m{};
        uint8_t pad_[64u - sizeof(SrwLock)]{};
    };
    static_assert(sizeof(Stripe) == 64u, "StripedSrwLock::Stripe must span one cache line");

    std::array<Stripe, kStripes> stripes_{};
};

using StripedSharedMutex = StripedSrwLock<32u>;
using StripedHeapMutex = StripedSrwLock<8u>;

} // namespace descriptor_bridge_detail

namespace synthetic_descriptor {

inline constexpr uint64_t kMagicLo = 0x58534353594E5448ull;
inline constexpr uint64_t kMagicHi = 0xD312534341524C54ull;
inline constexpr UINT kMinSyntheticBytes = 24u;

inline constexpr uint8_t kKindBufferSrv = 1u;
inline constexpr uint8_t kKindDeferredTexSrv = 2u;
inline constexpr uint8_t kKindLazyUav = 3u;

inline std::atomic<uint64_t> g_nextSyntheticTokenId{1ull};

inline uint64_t AllocateSyntheticTokenId() noexcept
{
    uint64_t id = g_nextSyntheticTokenId.fetch_add(1ull, std::memory_order_relaxed);
    if (id == 0ull) {
        id = g_nextSyntheticTokenId.fetch_add(1ull, std::memory_order_relaxed);
    }
    return id;
}

inline void BuildTokenBytes(void* outBytes, UINT byteCount, uint8_t kind, uint64_t tokenId) noexcept
{
    if (!outBytes || byteCount == 0u) {
        return;
    }
    std::memset(outBytes, 0, byteCount);
    const uint64_t words[4] = {
        (kMagicLo & 0x00FFFFFFFFFFFFFFull) | (static_cast<uint64_t>(kind) << 56u),
        tokenId,
        kMagicHi ^ (tokenId * 0x9E3779B97F4A7C15ull),
        (static_cast<uint64_t>(kind) << 56u) | (tokenId ^ 0xA5A55A5AF00DF00Dull),
    };
    const size_t copyLen = (std::min)(static_cast<size_t>(byteCount), sizeof(words));
    std::memcpy(outBytes, words, copyLen);
}

inline uint8_t GetSyntheticKind(const void* bytes, UINT byteCount) noexcept
{
    if (!bytes || byteCount < kMinSyntheticBytes) {
        return 0u;
    }
    uint64_t words[3]{};
    std::memcpy(words, bytes, sizeof(words));
    if ((words[0] & 0x00FFFFFFFFFFFFFFull) != (kMagicLo & 0x00FFFFFFFFFFFFFFull)) {
        return 0u;
    }
    const uint8_t kind = static_cast<uint8_t>(words[0] >> 56u);
    if (kind == 0u || kind > 15u) {
        return 0u;
    }
    const uint64_t tokenId = words[1];
    if (tokenId == 0ull) {
        return 0u;
    }
    if (words[2] != (kMagicHi ^ (tokenId * 0x9E3779B97F4A7C15ull))) {
        return 0u;
    }
    return kind;
}

inline bool IsSyntheticTokenBytes(const void* bytes, UINT byteCount) noexcept
{
    return GetSyntheticKind(bytes, byteCount) != 0u;
}

} // namespace synthetic_descriptor

namespace descriptor_bridge_detail {

inline __declspec(noinline) bool SehProbeReadable(UINT64 address, SIZE_T byteCount) noexcept
{
    if (byteCount == 0u) {
        return true;
    }
    const UINT64 maxAddr = static_cast<UINT64>((std::numeric_limits<SIZE_T>::max)());
    if constexpr (sizeof(SIZE_T) < sizeof(UINT64)) {
        if (address > maxAddr) {
            return false;
        }
    }
    if (address == 0u || static_cast<UINT64>(byteCount - 1u) > maxAddr - address) {
        return false;
    }
    SIZE_T addr = static_cast<SIZE_T>(address);
    const SIZE_T end = addr + byteCount - 1u;
    constexpr SIZE_T kPageStep = 4096u;
    __try {
        for (;;) {
            const volatile unsigned char* p = reinterpret_cast<const volatile unsigned char*>(addr);
            const unsigned char v = *p;
            (void)v;
            const SIZE_T nextPage = (addr & ~(kPageStep - 1u)) + kPageStep;
            if (nextPage <= addr || nextPage > end) {
                break;
            }
            addr = nextPage;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline __declspec(noinline) bool SehProbeWritable(UINT64 address, SIZE_T byteCount) noexcept
{
    if (byteCount == 0u) {
        return true;
    }
    const UINT64 maxAddr = static_cast<UINT64>((std::numeric_limits<SIZE_T>::max)());
    if constexpr (sizeof(SIZE_T) < sizeof(UINT64)) {
        if (address > maxAddr) {
            return false;
        }
    }
    if (address == 0u || static_cast<UINT64>(byteCount - 1u) > maxAddr - address) {
        return false;
    }
    SIZE_T addr = static_cast<SIZE_T>(address);
    const SIZE_T end = addr + byteCount - 1u;
    constexpr SIZE_T kPageStep = 4096u;
    __try {
        for (;;) {
            volatile unsigned char* p = reinterpret_cast<volatile unsigned char*>(addr);
            const unsigned char v = *p;
            *p = v;
            const SIZE_T nextPage = (addr & ~(kPageStep - 1u)) + kPageStep;
            if (nextPage <= addr || nextPage > end) {
                break;
            }
            addr = nextPage;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline __declspec(noinline) bool SehCopyMemory(void* dest, const void* src, SIZE_T byteCount) noexcept
{
    if (byteCount == 0u) {
        return true;
    }
    if (!dest || !src) {
        return false;
    }
    __try {
        std::memcpy(dest, src, byteCount);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline __declspec(noinline) bool SehMoveMemory(void* dest, const void* src, SIZE_T byteCount) noexcept
{
    if (byteCount == 0u) {
        return true;
    }
    if (!dest || !src) {
        return false;
    }
    __try {
        std::memmove(dest, src, byteCount);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline __declspec(noinline) bool SehZeroMemory(void* dest, SIZE_T byteCount) noexcept
{
    if (byteCount == 0u) {
        return true;
    }
    if (!dest) {
        return false;
    }
    __try {
        std::memset(dest, 0, byteCount);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace descriptor_bridge_detail

// One bridge per desktop device. Keep it alive until the last wrapped heap is
// released. All writes and copies into bridge heaps go through this interface.
class ScarlettDescriptorBridge {
    template<class T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;

    struct Range {
        UINT64 base = 0;
        UINT increment = 0;
        UINT count = 0;

        UINT64 Bytes() const { return UINT64{increment} * count; }

        bool Valid() const
        {
            return base && increment && count &&
                   Bytes() - 1 <= (std::numeric_limits<UINT64>::max)() - base;
        }

        bool Index(UINT64 handle, UINT length, UINT& index) const
        {
            if (!count || !length || handle < base) {
                return false;
            }
            const UINT64 offset = handle - base;
            if (offset >= Bytes() || offset % increment) {
                return false;
            }
            index = static_cast<UINT>(offset / increment);
            return length <= count - index;
        }

        UINT64 At(UINT index) const { return base + UINT64{increment} * index; }

        bool Overlaps(const Range& other) const
        {
            if (!count || !other.count) {
                return false;
            }
            return base <= other.base ? other.base - base < Bytes() : base - other.base < other.Bytes();
        }

        bool Conflicts(const Range& other) const
        {
            return Overlaps(other) && (base != other.base || increment != other.increment);
        }
    };

    struct ClearMetadata {
        static constexpr uint8_t kClearRestoreUnknown = 0u;
        static constexpr uint8_t kClearRestoreFalse = 1u;
        static constexpr uint8_t kClearRestoreTrue = 2u;

        ComPtr<ID3D12Resource> resource;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT mip = 0;
        UINT plane = 0;
        D3D12_DSV_FLAGS depthFlags = D3D12_DSV_FLAG_NONE;
        uint8_t clearRestoreCommon = kClearRestoreUnknown;
        // Deferred lazy view state (F1): populated when RTV/DSV is created on an
        // unmaterialized ScarlettResource so 0 VRAM is committed until first render/clear.
        std::shared_ptr<ScarlettResourceLazyHandle> lazyHandle;
        D3D12_RENDER_TARGET_VIEW_DESC lazyRtvDesc{};
        D3D12_DEPTH_STENCIL_VIEW_DESC lazyDsvDesc{};
        bool hasLazyDesc = false;
        bool lazyMaterialized = true;
    };

    struct LazyUavSlot {
        std::shared_ptr<ScarlettResourceLazyHandle> resourceHandle;
        std::shared_ptr<ScarlettResourceLazyHandle> counterHandle;
        ComPtr<ID3D12Resource> eagerCounter;
        D3D12_UNORDERED_ACCESS_VIEW_DESC rawDesc{};
        bool hasRawDesc = false;
    };

    struct LazySrvSlot {
        std::shared_ptr<ScarlettResourceLazyHandle> resourceHandle;
        D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{};
        bool hasRawDesc = false;
        bool materialized = false;
    };

    struct NativeView {
        ComPtr<ID3D12Resource> resource;
        ComPtr<ID3D12Resource> counter;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        std::array<uint8_t, 64> bytes{};
        uint64_t key = 0;
        bool unordered = false;
        bool isBindlessUmaCandidate = false;
    };

    struct NativeViewStripe {
        std::recursive_mutex mutex;
        std::unordered_map<UINT, std::shared_ptr<const NativeView>> views;
        std::atomic<uint32_t> bufferSrvCount{0u};
    };

    static constexpr UINT kNativeViewStripeCount = 512u;

    static bool IsDirectBufferSrvView(const NativeView& view) noexcept
    {
        return !view.unordered &&
               view.resource != nullptr &&
               view.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
    }

public:
    struct DirectBufferSrvEntry {
        UINT slot = 0u;
        ComPtr<ID3D12Resource> resource;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    };

    static constexpr uint32_t kCpuMirrorTokenMagic = 0x53434D54u; // "SCMT"
    static constexpr uint32_t kPendingRawRecordFlag = 0x80000000u;
    static constexpr uint32_t kSamplerMirrorTokenMagic = 0x534D5054u; // "SMPT"

    enum CpuMirrorTokenKind : uint8_t {
        kCpuMirrorKindNone = 0u,
        kCpuMirrorKindCbv = 1u,
        kCpuMirrorKindSrv = 2u,
        kCpuMirrorKindUav = 3u,
        kCpuMirrorKindLazySrv = 4u,
        kCpuMirrorKindLazyUav = 5u,
        kCpuMirrorKindDeferredUmaTex = 6u,
    };

    struct DeferredUmaTexMirrorDesc {
        UINT64 titleAddr = 0ull;
        UINT64 backingBytes = 0ull;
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
        UINT srvMipLevels = 1u;
        UINT minResidentMip = 0u;
        float minLodClamp = 0.0f;
        UINT shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    };

    using DeferredUmaTexMaterializeFn = HRESULT (*)(
        void* context,
        const DeferredUmaTexMirrorDesc& desc,
        bool allowCreate,
        ComPtr<ID3D12Resource>& outResource,
        D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc) noexcept;

    struct CpuMirrorToken {
        uint32_t magic;
        uint32_t kindAndGen;
        union {
            struct {
                uint64_t gpuVa;
                uint32_t alignedSize;
                uint32_t titleSize;
                uint64_t titleAddr;
            } cbv;
            struct {
                uint32_t recordId;
                uint32_t encodedStride;
                uint64_t contentHash;
                uint64_t reserved;
            } view;
        };
    };
    static_assert(sizeof(CpuMirrorToken) == 32u);
    static_assert(std::is_trivially_copyable_v<CpuMirrorToken>);

    struct SamplerMirrorToken {
        uint32_t magic;
        uint32_t generation;
        uint32_t recordId;
        uint32_t hash32;
    };
    static_assert(sizeof(SamplerMirrorToken) == 16u);
    static_assert(std::is_trivially_copyable_v<SamplerMirrorToken>);

    struct UavShadowEntry {
        ComPtr<ID3D12Resource> shadowResource;
        ComPtr<ID3D12Resource> sourceNativeResource;
        DXGI_FORMAT sourceFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT shadowFormat = DXGI_FORMAT_UNKNOWN;
        UINT subresource = 0u;
        UINT shadowSubresource = 0u;
        UINT plane = 0u;
        bool isDepthStencil = false;
        UINT64 srcByteOffset = 0ull;
        UINT64 copyByteSize = 0ull;
        bool readOnly = false;
    };

    static UavShadowEntry BuildBufferRangeShadowEntry(
        ComPtr<ID3D12Resource> shadowResource,
        ID3D12Resource* sourceNativeResource,
        UINT64 srcByteOffset,
        UINT64 copyByteSize,
        bool readOnly) noexcept
    {
        UavShadowEntry entry{};
        entry.shadowResource = std::move(shadowResource);
        entry.sourceNativeResource = sourceNativeResource;
        entry.srcByteOffset = srcByteOffset;
        entry.copyByteSize = copyByteSize;
        entry.readOnly = readOnly;
        return entry;
    }

    static UavShadowEntry BuildTextureOrBufferUavShadowEntry(
        ComPtr<ID3D12Resource> shadowResource,
        ID3D12Resource* sourceNativeResource,
        const D3D12_RESOURCE_DESC& srcDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* origUavDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc) noexcept
    {
        return BuildUavShadowEntry(
            std::move(shadowResource), sourceNativeResource, srcDesc, origUavDesc, shadowUavDesc);
    }

    bool AcquireUnalignedRawBufferShadow(ID3D12Resource* srcRes,
                                         UINT64 startBytes,
                                         UINT64 spanBytes,
                                         bool allowUav,
                                         ComPtr<ID3D12Resource>& outShadow) const noexcept
    {
        return GetOrCreateUnalignedRawBufferShadow(srcRes, startBytes, spanBytes, allowUav, outShadow);
    }

    HRESULT WriteShadowedUnorderedAccessView(D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                             UavShadowEntry shadowEntry,
                                             ID3D12Resource* counter,
                                             const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                             D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu = nullptr,
                                             UINT encodedStrideOverride = 0u)
    {
        return WriteUavWithShadow(
            dest, std::move(shadowEntry), counter, desc, outNativeCpu, encodedStrideOverride);
    }

    struct PendingRawWriteRequest {
        uint8_t resBytes[56]{};
        uint8_t viewBytes[64]{};
        uint8_t resLen = 0u;
        uint8_t viewLen = 0u;
        bool isUav = false;
        SIZE_T destination = 0u;
    };

    struct PendingRawMaterializeResult {
        bool ok = false;
        bool isNull = false;
        bool isDeferredUmaTex = false;
        bool useDefaultDesc = false;
        bool isUav = false;
        bool skipReconcileForTrustedBuffer = false;
        bool wroteDirect = false;
        bool hasNativeResourceDesc = false;
        ComPtr<ID3D12Resource> resource;
        ComPtr<ID3D12Resource> counter;
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        D3D12_RESOURCE_DESC nativeResourceDesc{};
        DeferredUmaTexMirrorDesc deferredUmaTex{};
        UINT encodedStride = 0u;
        CpuMirrorToken resolvedMirrorToken{};
        UavShadowEntry uavShadow{};
    };

    using PendingRawMaterializeFn = bool (*)(
        void* context,
        const PendingRawWriteRequest& request,
        bool commitToDestination,
        PendingRawMaterializeResult& outResult) noexcept;

    using BindlessBufferUmaFilterFn = bool (*)(
        void* context,
        ID3D12Resource* resource) noexcept;

    static constexpr bool IsPendingRawToken(const CpuMirrorToken& tok) noexcept
    {
        if (tok.magic != kCpuMirrorTokenMagic ||
            (tok.view.recordId & kPendingRawRecordFlag) == 0u ||
            UnpackGen(tok.kindAndGen) == 0u) {
            return false;
        }
        const uint8_t kind = UnpackKind(tok.kindAndGen);
        return kind == kCpuMirrorKindLazySrv || kind == kCpuMirrorKindLazyUav;
    }

    void InspectCpuMirrorSrv(const CpuMirrorToken& token,
                             D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                             ComPtr<ID3D12Resource>& resource) const noexcept
    {
        if (token.magic != kCpuMirrorTokenMagic) {
            return;
        }
        CpuMirrorToken effectiveToken = token;
        if (IsPendingRawToken(token)) {
            if (UnpackKind(token.kindAndGen) != kCpuMirrorKindLazySrv) {
                return;
            }
            CpuMirrorToken resolved{};
            if (!ResolvePendingRawToken(token, true, resolved, nullptr)) {
                return;
            }
            effectiveToken = resolved;
        }
        const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        const auto kind = UnpackKind(effectiveToken.kindAndGen);
        if (!store || (kind != kCpuMirrorKindSrv &&
                       kind != kCpuMirrorKindLazySrv &&
                       kind != kCpuMirrorKindDeferredUmaTex)) {
            return;
        }
        const auto record = store->Lookup(effectiveToken.view.recordId, UnpackGen(effectiveToken.kindAndGen));
        if (!record || record->kind != kind) {
            return;
        }
        if (kind == kCpuMirrorKindDeferredUmaTex) {
            if (!record->deferredUmaTex) {
                return;
            }
            DeferredUmaTexMaterializeFn fn = nullptr;
            void* ctx = nullptr;
            if (deferredTexMatFn_.load(std::memory_order_acquire) != nullptr) {
                std::shared_lock texLock(deferredTexMatLock_);
                fn = deferredTexMatFn_.load(std::memory_order_relaxed);
                ctx = deferredTexMatCtx_;
            }
            if (!fn) {
                return;
            }
            ComPtr<ID3D12Resource> res;
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            if (SUCCEEDED(fn(ctx, *record->deferredUmaTex, false, res, srvDesc)) && res) {
                desc = srvDesc;
                resource = std::move(res);
            }
            return;
        }
        desc = record->srv;
        if (kind == kCpuMirrorKindLazySrv && record->lazyHandle) {
            if (const auto proxy = record->lazyHandle->AcquireStrong()) {
                resource = proxy->NativeResourceIfMaterialized();
            }
        } else {
            resource = record->resource;
        }
    }

    void InspectCpuMirrorUav(const CpuMirrorToken& token,
                             D3D12_UNORDERED_ACCESS_VIEW_DESC& desc,
                             ComPtr<ID3D12Resource>& resource) const noexcept
    {
        if (token.magic != kCpuMirrorTokenMagic) {
            return;
        }
        CpuMirrorToken effectiveToken = token;
        if (IsPendingRawToken(token)) {
            if (UnpackKind(token.kindAndGen) != kCpuMirrorKindLazyUav) {
                return;
            }
            CpuMirrorToken resolved{};
            if (!ResolvePendingRawToken(token, true, resolved, nullptr)) {
                return;
            }
            effectiveToken = resolved;
        }
        const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        const auto kind = UnpackKind(effectiveToken.kindAndGen);
        if (!store || (kind != kCpuMirrorKindUav && kind != kCpuMirrorKindLazyUav)) {
            return;
        }
        const auto record = store->Lookup(effectiveToken.view.recordId, UnpackGen(effectiveToken.kindAndGen));
        if (!record || record->kind != kind) {
            return;
        }
        desc = record->uav;
        if (kind == kCpuMirrorKindLazyUav && record->lazyHandle) {
            if (const auto proxy = record->lazyHandle->AcquireStrong()) {
                resource = proxy->NativeResourceIfMaterialized();
            }
        } else {
            resource = record->resource;
        }
    }

    // Fast buffer-only inspection for UMA buffer refresh paths. Never triggers
    // synchronous texture materialization or deferred texture locks, and never
    // AddRefs non-buffer resources.
    void InspectCpuMirrorBufferSrv(const CpuMirrorToken& token,
                                   D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                                   ComPtr<ID3D12Resource>& resource) const noexcept
    {
        if (token.magic != kCpuMirrorTokenMagic) {
            return;
        }
        CpuMirrorToken effectiveToken = token;
        if (IsPendingRawToken(token)) {
            if (UnpackKind(token.kindAndGen) != kCpuMirrorKindLazySrv) {
                return;
            }
            CpuMirrorToken resolved{};
            if (!ResolvePendingRawToken(token, false, resolved, nullptr)) {
                return;
            }
            effectiveToken = resolved;
        }
        const auto kind = UnpackKind(effectiveToken.kindAndGen);
        if (kind != kCpuMirrorKindSrv && kind != kCpuMirrorKindLazySrv) {
            return;
        }
        const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store) {
            return;
        }
        const auto record = store->Lookup(effectiveToken.view.recordId, UnpackGen(effectiveToken.kindAndGen));
        if (!record || record->kind != kind || record->srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
            return;
        }
        desc = record->srv;
        if (kind == kCpuMirrorKindLazySrv && record->lazyHandle) {
            if (const auto proxy = record->lazyHandle->AcquireStrong()) {
                resource = proxy->NativeResourceIfMaterialized();
            }
        } else {
            resource = record->resource;
        }
    }

    using CbvRestageFn = HRESULT (*)(void* context, UINT64 titleAddr, UINT titleSizeBytes,
                                     D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc) noexcept;
    using QueryWriteWatchFn = BOOL (WINAPI*)(PVOID baseAddr, SIZE_T regionSize, PVOID* outAddrs,
                                             ULONG_PTR* inOutCount, LPDWORD outGranularity, BOOL reset);
    using HasWriteWatchFn = BOOL (WINAPI*)(LPCVOID addr, SIZE_T size);

    struct CpuMirrorStats {
        UINT64 tableSyncs = 0;
        UINT64 cbvMirrored = 0;
        UINT64 srvMirrored = 0;
        UINT64 uavMirrored = 0;
        UINT64 lazyMirrored = 0;
        UINT64 nullSlots = 0;
        UINT64 bindlessPages = 0;
        UINT64 bindlessSlots = 0;
        UINT64 writeWatchActive = 0;
        UINT64 resolveOom = 0;
        UINT64 resolveInv = 0;
        UINT64 resolveDirectInPlace = 0;
        UINT64 resolveDynLease = 0;
        UINT64 bindlessSweepOverflow = 0;
        UINT64 bindlessSweepFrame = 0;
        UINT64 bindlessSweepZero = 0;
        UINT64 bindlessIncDrains = 0;
    };

    static bool LazySrvEnabled() noexcept
    {
        static const bool enabled = [] {
            char value[2]{};
            return GetEnvironmentVariableA("PC_COMPAT_D3D12_LAZY_SRV", value, 2u) != 1u ||
                value[0] != '0';
        }();
        return enabled;
    }

    static bool LazyRawWriteEnabled() noexcept
    {
        static const bool enabled = [] {
            char value[2]{};
            return GetEnvironmentVariableA("PC_COMPAT_D3D12_LAZY_RAW_SRV", value, 2u) != 1u ||
                value[0] != '0';
        }();
        return enabled && LazySrvEnabled();
    }

    static UINT ResolveDynamicSlotCount(UINT translatedCap) noexcept
    {
        // Reserve 262,144 slots on 1M heaps, or 131,072 on half-sized raw_views=500k heaps
        // so direct-visible 1:1 slots retain ~369k capacity instead of collapsing to ~238k.
        const UINT defaultDynamicSlots =
            (translatedCap <= 512000u) ? (1u << 17u) : (1u << 18u);
        if (translatedCap <= 2u) {
            return 0u;
        }
        const UINT maxDynamic = (translatedCap - 1u) / 2u;
        static const UINT kEnvOverride = []() noexcept -> UINT {
            char value[32]{};
            const DWORD len = GetEnvironmentVariableA(
                "PC_COMPAT_D3D12_DYNAMIC_SLOTS", value, static_cast<DWORD>(sizeof(value)));
            if (len == 0u || len >= sizeof(value)) {
                return 0u;
            }
            const char* p = value;
            while (*p == ' ' || *p == '\t') {
                ++p;
            }
            if (*p < '0' || *p > '9') {
                return 0u;
            }
            UINT64 parsed = 0ull;
            while (*p >= '0' && *p <= '9') {
                parsed = parsed * 10ull + static_cast<UINT64>(*p - '0');
                if (parsed > (std::numeric_limits<UINT>::max)()) {
                    parsed = (std::numeric_limits<UINT>::max)();
                    break;
                }
                ++p;
            }
            return static_cast<UINT>(parsed);
        }();
        const UINT requested = (kEnvOverride != 0u) ? kEnvOverride : defaultDynamicSlots;
        return (std::min)((std::max)(requested, 1u), maxDynamic);
    }

    static UINT EncodeBufferStride(DXGI_FORMAT format, UINT structuredStride, bool raw) noexcept
    {
        constexpr UINT integer = 1u << 31u;
        constexpr UINT signedInteger = integer | (1u << 30u);
        if (structuredStride != 0u) {
            return structuredStride & 0x3FFFFFFFu;
        }
        if (raw) {
            // Translated shaders expect raw ByteAddressBuffer views to carry byte
            // stride 1 with kind 0 (no VIEW_INTEGER bit).
            return 1u;
        }
        const UINT stride = srv_backing::TypedBufferElementBytes(format);
        switch (format) {
        case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8_UINT:
            return stride | integer;
        case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT:
        case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT:
            return stride | signedInteger;
        default:
            return stride;
        }
    }

    struct Alias {
        UINT64 base = 0;
        UINT increment = 0;
    };

    struct HeapOptions {
        // The caller supplies observed Xbox ranges and keeps any CPU backing
        // alive. CPU aliases are slot addresses unless mirroring is enabled.
        Alias xboxCpu;
        Alias xboxGpu;
        // Opt in to a GPU-visible prefix after full-size creation fails.
        // Zero permits full-size CPU storage only in that case.
        UINT visiblePrefixOnFailure = 0;
        bool allowCpuOnlyFallback = false;
        // Copy native staging bytes to the external CPU backing for explicit
        // writes and copies. The caller owns the backing and its lifetime.
        bool mirrorXboxCpu = false;
    };

    struct DynamicTablePool {
        std::mutex mutex;
        std::vector<uint64_t> takenBits;
        UINT capacity = 0;
        std::atomic<UINT> freeCount{0};
        std::atomic<UINT> tooLong{UINT_MAX};
        UINT base = 0;
        UINT cursor = 0;

        void Init(UINT baseSlot, UINT size)
        {
            base = baseSlot;
            capacity = size;
            cursor = 0u;
            const size_t words = (static_cast<size_t>(size) + 63u) >> 6u;
            takenBits.assign(words, 0ull);
            const UINT rem = size & 63u;
            if (rem != 0u && !takenBits.empty()) {
                takenBits.back() = ~((uint64_t{1} << rem) - 1ull);
            }
            freeCount.store(size, std::memory_order_relaxed);
            tooLong.store(UINT_MAX, std::memory_order_relaxed);
        }

        void SetRange(UINT start, UINT count, bool set) noexcept
        {
            UINT pos = start;
            UINT rem = count;
            while (rem > 0u) {
                const UINT wordIdx = pos >> 6u;
                const UINT bitIdx = pos & 63u;
                const UINT take = (std::min)(rem, 64u - bitIdx);
                const uint64_t mask = (take == 64u)
                    ? ~uint64_t{0}
                    : (((uint64_t{1} << take) - 1ull) << bitIdx);
                if (set) {
                    takenBits[wordIdx] |= mask;
                } else {
                    takenBits[wordIdx] &= ~mask;
                }
                pos += take;
                rem -= take;
            }
        }

        bool AllocateDynamicSlice(UINT count, UINT& outBase)
        {
            const UINT size = capacity;
            if (!count || count > size ||
                count >= tooLong.load(std::memory_order_acquire) ||
                count > freeCount.load(std::memory_order_relaxed)) {
                return false;
            }
            std::lock_guard lock(mutex);
            if (count >= tooLong.load(std::memory_order_relaxed) ||
                count > freeCount.load(std::memory_order_relaxed)) {
                return false;
            }
            const auto scan = [&](UINT first, UINT last) noexcept -> bool {
                if (last <= first || (last - first) < count) {
                    return false;
                }
                UINT run = 0;
                UINT i = first;
                while (i < last) {
                    const UINT wordIdx = i >> 6u;
                    const UINT bitIdx = i & 63u;
                    const UINT wordAvail = (std::min)(64u - bitIdx, last - i);
                    uint64_t word = takenBits[wordIdx] >> bitIdx;
                    if (wordAvail < 64u) {
                        word |= (~uint64_t{0} << wordAvail);
                    }
                    if (word == 0ull) {
                        if (run + wordAvail >= count) {
                            const UINT start = i - run;
                            SetRange(start, count, true);
                            freeCount.fetch_sub(count, std::memory_order_relaxed);
                            cursor = (start + count) % size;
                            outBase = base + start;
                            return true;
                        }
                        run += wordAvail;
                        i += wordAvail;
                        continue;
                    }
                    if (word == ~uint64_t{0}) {
                        run = 0u;
                        i += wordAvail;
                        continue;
                    }
                    UINT localPos = 0u;
                    while (localPos < wordAvail) {
                        const uint64_t shifted = word >> localPos;
                        const UINT freeBits = (shifted == 0ull)
                            ? (wordAvail - localPos)
                            : (std::min)(static_cast<UINT>(std::countr_zero(shifted)), wordAvail - localPos);
                        if (freeBits > 0u) {
                            if (run + freeBits >= count) {
                                const UINT start = (i + localPos) - run;
                                SetRange(start, count, true);
                                freeCount.fetch_sub(count, std::memory_order_relaxed);
                                cursor = (start + count) % size;
                                outBase = base + start;
                                return true;
                            }
                            run += freeBits;
                            localPos += freeBits;
                        } else {
                            const uint64_t inv = ~shifted;
                            const UINT takenRun = (inv == 0ull)
                                ? (wordAvail - localPos)
                                : (std::min)(static_cast<UINT>(std::countr_zero(inv)), wordAvail - localPos);
                            run = 0u;
                            localPos += takenRun;
                        }
                    }
                    i += wordAvail;
                }
                return false;
            };
            const UINT wrapEnd = (cursor <= size - (count - 1u)) ? (cursor + count - 1u) : size;
            if (scan(cursor, size) || (cursor != 0u && scan(0u, wrapEnd))) {
                return true;
            }
            const UINT prevTooLong = tooLong.load(std::memory_order_relaxed);
            if (count < prevTooLong) {
                tooLong.store(count, std::memory_order_release);
            }
            return false;
        }

        void ReleaseDynamicSlice(UINT first, UINT count) noexcept
        {
            if (!count || first < base) {
                return;
            }
            const UINT offset = first - base;
            std::lock_guard lock(mutex);
            if (offset > capacity || count > capacity - offset) {
                return;
            }
            SetRange(offset, count, false);
            freeCount.fetch_add(count, std::memory_order_release);
            tooLong.store(UINT_MAX, std::memory_order_release);
        }
    };

    // The queue already fence-retires IUnknown keep-alive objects. The lease owns
    // everything it needs independently of the title heap wrapper and bridge.
    class DynamicTableLease final : public IUnknown {
    public:
        uint64_t HeapId() const noexcept { return heapId_; }
        UINT BaseIndex() const noexcept { return base_; }
        UINT Count() const noexcept { return count_; }
        const std::vector<UavShadowEntry>& UavShadows() const noexcept { return uavShadows_; }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
        {
            if (!out) {
                return E_POINTER;
            }
            *out = nullptr;
            if (iid != __uuidof(IUnknown)) {
                return E_NOINTERFACE;
            }
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }

        ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG remaining = --references_;
            if (!remaining) {
                delete this;
            }
            return remaining;
        }

    private:
        friend class ScarlettDescriptorBridge;
        ~DynamicTableLease()
        {
            if (count_ && pool_) {
                if (device_ && visible_ && nullHeap_ && nullHeapCount_ > 0u && descriptorIncrement_ > 0u) {
                    const D3D12_CPU_DESCRIPTOR_HANDLE srcNull =
                        nullHeap_->GetCPUDescriptorHandleForHeapStart();
                    const SIZE_T visStart =
                        visible_->GetCPUDescriptorHandleForHeapStart().ptr;
                    UINT remaining = count_;
                    UINT offset = 0u;
                    while (remaining > 0u) {
                        const UINT chunk = (std::min)(remaining, nullHeapCount_);
                        const D3D12_CPU_DESCRIPTOR_HANDLE dst{
                            visStart + SIZE_T{base_ + offset} * descriptorIncrement_};
                        device_->CopyDescriptorsSimple(
                            chunk, dst, srcNull, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        offset += chunk;
                        remaining -= chunk;
                    }
                }
                if (device_ && visible_ && rawViewsBase_ != 0u && nullRawHeap_ && nullRawHeapCount_ > 0u &&
                    descriptorIncrement_ > 0u &&
                    UINT64{rawViewsBase_} + UINT64{base_} + UINT64{count_} <= UINT64{visibleCount_}) {
                    const D3D12_CPU_DESCRIPTOR_HANDLE srcNullRaw =
                        nullRawHeap_->GetCPUDescriptorHandleForHeapStart();
                    const SIZE_T visStart =
                        visible_->GetCPUDescriptorHandleForHeapStart().ptr;
                    UINT remaining = count_;
                    UINT offset = 0u;
                    while (remaining > 0u) {
                        const UINT chunk = (std::min)(remaining, nullRawHeapCount_);
                        const D3D12_CPU_DESCRIPTOR_HANDLE dstRaw{
                            visStart + SIZE_T{rawViewsBase_ + base_ + offset} * descriptorIncrement_};
                        device_->CopyDescriptorsSimple(
                            chunk, dstRaw, srcNullRaw, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        offset += chunk;
                        remaining -= chunk;
                    }
                }
                pool_->ReleaseDynamicSlice(base_, count_);
            }
        }

        std::atomic<ULONG> references_{1};
        uint64_t heapId_ = 0ull;
        std::shared_ptr<DynamicTablePool> pool_;
        ComPtr<ID3D12Device> device_;
        ComPtr<ID3D12DescriptorHeap> visible_;
        ComPtr<ID3D12DescriptorHeap> nullHeap_;
        UINT nullHeapCount_ = 0u;
        ComPtr<ID3D12DescriptorHeap> nullRawHeap_;
        UINT nullRawHeapCount_ = 0u;
        UINT rawViewsBase_ = 0u;
        UINT visibleCount_ = 0u;
        UINT descriptorIncrement_ = 0u;
        ComPtr<ID3D12Resource> strides_;
        std::vector<std::shared_ptr<const NativeView>> views_;
        std::vector<ComPtr<ID3D12Resource>> resources_;
        std::vector<UavShadowEntry> uavShadows_;
        UINT base_ = 0;
        UINT count_ = 0;
    };

    class Heap {
    public:
        ~Heap()
        {
            if (owner_) {
                owner_->Unregister(this);
            }
            if (liveStrideBuffer_ && liveStrideMapped_.load(std::memory_order_acquire) != nullptr) {
                liveStrideMapped_.store(nullptr, std::memory_order_release);
                liveStrideBuffer_->Unmap(0u, nullptr);
            }
            if (pendingRawPages_) {
                for (UINT p = 0u; p < pendingRawPageCount_; ++p) {
                    PendingRawSlot* page = pendingRawPages_[p].exchange(nullptr, std::memory_order_acq_rel);
                    delete[] page;
                }
            }
        }

        Heap(const Heap&) = delete;
        Heap& operator=(const Heap&) = delete;

        SIZE_T CpuStart() const
        {
            return static_cast<SIZE_T>(cpuRanges_[0].count ? cpuRanges_[0].base : cpuRanges_[1].base);
        }

        uint64_t HeapId() const noexcept { return heapId_; }
        UINT64 GpuStart() const { return gpuRanges_[0].count ? gpuRanges_[0].base : gpuRanges_[1].base; }
        UINT LogicalCount() const { return cpuRanges_[1].count; }
        UINT VisibleCount() const { return gpuRanges_[1].count; }
        UINT DirectVisibleCount() const { return cpuRanges_[2].count; }
        UINT RawViewsBase() const noexcept { return rawViewsBase_; }
        UINT TranslatedViewHeapLimit() const noexcept { return translatedViewHeapLimit_; }
        bool HasRawTwinStaging() const noexcept { return rawTwinStaging_ != nullptr; }
        bool HasRawTwins() const noexcept { return rawViewsBase_ != 0u && visible_ != nullptr; }
        bool HasRawTwinSlot(UINT visibleSlot) const noexcept
        {
            return rawViewsBase_ != 0u && visible_ != nullptr &&
                visibleSlot < rawViewsBase_ &&
                UINT64{visibleSlot} + UINT64{rawViewsBase_} < UINT64{VisibleCount()};
        }
        D3D12_CPU_DESCRIPTOR_HANDLE RawTwinStagingCpuAt(UINT index) const noexcept
        {
            return (rawTwinStaging_ != nullptr && index < LogicalCount())
                ? D3D12_CPU_DESCRIPTOR_HANDLE{
                      static_cast<SIZE_T>(rawTwinStagingStart_ + UINT64{cpuRanges_[1].increment} * index)}
                : D3D12_CPU_DESCRIPTOR_HANDLE{};
        }
        D3D12_CPU_DESCRIPTOR_HANDLE RawTwinVisibleCpuAt(UINT visibleSlot) const noexcept
        {
            return HasRawTwinSlot(visibleSlot)
                ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(cpuRanges_[2].At(visibleSlot + rawViewsBase_))}
                : D3D12_CPU_DESCRIPTOR_HANDLE{};
        }
        bool IsShaderVisible() const noexcept { return visible_ != nullptr; }
        UINT VisibleSamplerCount() const noexcept
        {
            return type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? VisibleCount() : 0u;
        }
        UINT GetSlotEncodedStride(UINT slot) const noexcept
        {
            return slot < slotEncodedStrides_.size()
                ? slotEncodedStrides_[slot].load(std::memory_order_acquire) : 0u;
        }
        uint64_t EncodedStrideGeneration() const noexcept
        {
            return strideGeneration_.load(std::memory_order_acquire);
        }
        // Returns the number of nonzero entries, including any beyond the caller's capacity.
        template<class StrideEntry>
        UINT CopyNonZeroStrides(StrideEntry* out, UINT capacity) const noexcept
        {
            UINT count = 0;
            for (UINT index = 0; index < slotEncodedStrides_.size(); ++index) {
                const UINT encoded = GetSlotEncodedStride(index);
                if (encoded) {
                    if (count < capacity) {
                        out[count] = StrideEntry{index, encoded};
                    }
                    ++count;
                }
            }
            return count;
        }
        HRESULT FullVisibilityResult() const { return fullVisibilityResult_; }
        ID3D12DescriptorHeap* NativeVisibleHeap() const { return visible_.Get(); }

        HRESULT ResolveGpu(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                           bool requireInitialized = false) const
        {
            out = {};
            if (!visible_) {
                return E_NOTIMPL;
            }
            UINT index = 0;
            for (const auto& range : gpuRanges_) {
                if (range.Index(handle, count, index) && index < VisibleCount() &&
                    count <= VisibleCount() - index) {
                    if (requireInitialized) {
                        if (!GpuInitialized(*this, index, count)) {
                            return E_NOTIMPL;
                        }
                    }
                    out.ptr = gpuRanges_[1].At(index);
                    return S_OK;
                }
            }
            return E_INVALIDARG;
        }

    private:
        friend class ScarlettDescriptorBridge;

        static constexpr uint8_t kSlotStateUninitialized = 0u;
        static constexpr uint8_t kSlotStateNative = 1u;
        static constexpr uint8_t kSlotStateSynthetic = 2u;
        static constexpr uint8_t kSlotStatePendingRaw = 3u;
        static constexpr UINT kPendingPageShift = 12u;
        static constexpr UINT kPendingPageSize = 1u << kPendingPageShift;
        static constexpr UINT kPendingPageMask = kPendingPageSize - 1u;
        static constexpr UINT kPendingStripeCount = 256u;

        static constexpr uint8_t kPendingStateEmpty = 0u;
        static constexpr uint8_t kPendingStatePending = 1u;
        static constexpr uint8_t kPendingStateMaterializedOk = 2u;
        static constexpr uint8_t kPendingStateMaterializedNull = 3u;

        struct PendingRawSlot {
            uint8_t resBytes[56]{};
            uint8_t viewBytes[64]{};
            uint8_t resLen = 0u;
            uint8_t viewLen = 0u;
            uint8_t isUav = 0u;
            uint8_t state = kPendingStateEmpty;
            uint32_t reserved = 0u;
            uint64_t seq = 0ull;
            CpuMirrorToken cachedMirrorToken{};
        };

        struct PendingStripe {
            mutable descriptor_bridge_detail::SrwLock lock{};
            uint8_t pad_[64u - sizeof(descriptor_bridge_detail::SrwLock)]{};
        };
        static_assert(sizeof(PendingStripe) == 64u, "PendingStripe must span one cache line");

        PendingStripe& PendingRawStripe(UINT index) const noexcept
        {
            return pendingRawStripes_[index & (kPendingStripeCount - 1u)];
        }

        bool IsPendingRawDirty(UINT index) const noexcept
        {
            const UINT word = index >> 6u;
            return pendingRawDirtyBits_ != nullptr &&
                word < pendingRawDirtyWordCount_ &&
                (pendingRawDirtyBits_[word].load(std::memory_order_acquire) & (uint64_t{1} << (index & 63u))) != 0ull;
        }

        void SetPendingRawDirty(UINT index) const noexcept
        {
            const UINT word = index >> 6u;
            if (!pendingRawDirtyBits_ || word >= pendingRawDirtyWordCount_) {
                return;
            }
            const uint64_t bit = uint64_t{1} << (index & 63u);
            const uint64_t prev = pendingRawDirtyBits_[word].fetch_or(bit, std::memory_order_acq_rel);
            if (pendingRawDirtyL0Bits_) {
                const UINT l0Word = word >> 6u;
                if (l0Word < pendingRawDirtyL0WordCount_) {
                    const uint64_t l0Bit = uint64_t{1} << (word & 63u);
                    if ((pendingRawDirtyL0Bits_[l0Word].load(std::memory_order_acquire) & l0Bit) == 0ull) {
                        pendingRawDirtyL0Bits_[l0Word].fetch_or(l0Bit, std::memory_order_release);
                    }
                }
            }
            if ((prev & bit) == 0ull) {
                pendingRawDirtyCount_.fetch_add(1ull, std::memory_order_release);
                if (shaderVisibleDirtyCounter_ != nullptr && index < DirectVisibleCount()) {
                    directVisiblePendingRawDirtyCount_.fetch_add(1ull, std::memory_order_release);
                    shaderVisibleDirtyCounter_->fetch_add(1ull, std::memory_order_release);
                    if (shaderVisibleDirtyEpoch_ != nullptr) {
                        shaderVisibleDirtyEpoch_->fetch_add(1ull, std::memory_order_release);
                    }
                }
            }
        }

        bool ClearPendingRawDirty(UINT index) const noexcept
        {
            const UINT word = index >> 6u;
            if (!pendingRawDirtyBits_ || word >= pendingRawDirtyWordCount_) {
                return false;
            }
            const uint64_t bit = uint64_t{1} << (index & 63u);
            if ((pendingRawDirtyBits_[word].load(std::memory_order_relaxed) & bit) == 0ull) {
                return false;
            }
            const uint64_t prev = pendingRawDirtyBits_[word].fetch_and(~bit, std::memory_order_acq_rel);
            if ((prev & bit) != 0ull) {
                pendingRawDirtyCount_.fetch_sub(1ull, std::memory_order_release);
                if (shaderVisibleDirtyCounter_ != nullptr && index < DirectVisibleCount()) {
                    directVisiblePendingRawDirtyCount_.fetch_sub(1ull, std::memory_order_release);
                    shaderVisibleDirtyCounter_->fetch_sub(1ull, std::memory_order_release);
                }
                return true;
            }
            return false;
        }

        uint64_t ClaimPendingRawDirtyWord(UINT word, uint64_t mask) const noexcept
        {
            if (!pendingRawDirtyBits_ || word >= pendingRawDirtyWordCount_ || mask == 0ull) {
                return 0ull;
            }
            const uint64_t cur = pendingRawDirtyBits_[word].load(std::memory_order_acquire);
            if ((cur & mask) == 0ull) {
                if (cur == 0ull && pendingRawDirtyL0Bits_) {
                    const UINT l0Word = word >> 6u;
                    if (l0Word < pendingRawDirtyL0WordCount_) {
                        const uint64_t l0Bit = uint64_t{1} << (word & 63u);
                        if ((pendingRawDirtyL0Bits_[l0Word].load(std::memory_order_relaxed) & l0Bit) != 0ull) {
                            pendingRawDirtyL0Bits_[l0Word].fetch_and(~l0Bit, std::memory_order_acq_rel);
                            if (pendingRawDirtyBits_[word].load(std::memory_order_acquire) != 0ull) {
                                pendingRawDirtyL0Bits_[l0Word].fetch_or(l0Bit, std::memory_order_release);
                            }
                        }
                    }
                }
                return 0ull;
            }
            const uint64_t prev = pendingRawDirtyBits_[word].fetch_and(~mask, std::memory_order_acq_rel);
            const uint64_t claimed = prev & mask;
            if (claimed != 0ull) {
                const uint64_t totalCleared = static_cast<uint64_t>(std::popcount(claimed));
                pendingRawDirtyCount_.fetch_sub(totalCleared, std::memory_order_release);
                const UINT directSlots = DirectVisibleCount();
                const UINT wordBase = word << 6u;
                if (shaderVisibleDirtyCounter_ != nullptr && wordBase < directSlots) {
                    const UINT remDirect = directSlots - wordBase;
                    const uint64_t directMask =
                        (remDirect >= 64u) ? ~0ull : ((uint64_t{1} << remDirect) - 1ull);
                    const uint64_t directCleared = static_cast<uint64_t>(std::popcount(claimed & directMask));
                    if (directCleared != 0ull) {
                        directVisiblePendingRawDirtyCount_.fetch_sub(directCleared, std::memory_order_release);
                        shaderVisibleDirtyCounter_->fetch_sub(directCleared, std::memory_order_release);
                    }
                }
            }
            if ((prev & ~mask) == 0ull && pendingRawDirtyL0Bits_) {
                const UINT l0Word = word >> 6u;
                if (l0Word < pendingRawDirtyL0WordCount_) {
                    const uint64_t l0Bit = uint64_t{1} << (word & 63u);
                    pendingRawDirtyL0Bits_[l0Word].fetch_and(~l0Bit, std::memory_order_acq_rel);
                    if (pendingRawDirtyBits_[word].load(std::memory_order_acquire) != 0ull) {
                        pendingRawDirtyL0Bits_[l0Word].fetch_or(l0Bit, std::memory_order_release);
                    }
                }
            }
            return claimed;
        }

        void SetDeferredTexPending(UINT index) const noexcept
        {
            const UINT directSlots = DirectVisibleCount();
            if (index >= directSlots) {
                return;
            }
            const UINT word = index >> 6u;
            if (!deferredTexPendingBits_ || word >= deferredTexPendingWordCount_) {
                return;
            }
            const uint64_t bit = uint64_t{1} << (index & 63u);
            const uint64_t prev = deferredTexPendingBits_[word].fetch_or(bit, std::memory_order_acq_rel);
            if (deferredTexPendingL0Bits_) {
                const UINT l0Word = word >> 6u;
                if (l0Word < deferredTexPendingL0WordCount_) {
                    const uint64_t l0Bit = uint64_t{1} << (word & 63u);
                    if ((deferredTexPendingL0Bits_[l0Word].load(std::memory_order_acquire) & l0Bit) == 0ull) {
                        deferredTexPendingL0Bits_[l0Word].fetch_or(l0Bit, std::memory_order_release);
                    }
                }
            }
            if ((prev & bit) == 0ull) {
                deferredTexPendingCount_.fetch_add(1ull, std::memory_order_release);
                if (shaderVisibleDeferredTexCounter_ != nullptr) {
                    shaderVisibleDeferredTexCounter_->fetch_add(1ull, std::memory_order_release);
                }
            }
        }

        void ClearDeferredTexPending(UINT index) const noexcept
        {
            if (deferredTexPendingCount_.load(std::memory_order_acquire) == 0ull) {
                return;
            }
            const UINT word = index >> 6u;
            if (!deferredTexPendingBits_ || word >= deferredTexPendingWordCount_) {
                return;
            }
            const uint64_t bit = uint64_t{1} << (index & 63u);
            if ((deferredTexPendingBits_[word].load(std::memory_order_relaxed) & bit) == 0ull) {
                return;
            }
            const uint64_t prev = deferredTexPendingBits_[word].fetch_and(~bit, std::memory_order_acq_rel);
            if ((prev & bit) != 0ull) {
                deferredTexPendingCount_.fetch_sub(1ull, std::memory_order_release);
                if (shaderVisibleDeferredTexCounter_ != nullptr) {
                    shaderVisibleDeferredTexCounter_->fetch_sub(1ull, std::memory_order_release);
                }
            }
        }

        uint64_t ClaimDeferredTexPendingWord(UINT word, uint64_t mask) const noexcept
        {
            if (!deferredTexPendingBits_ || word >= deferredTexPendingWordCount_ || mask == 0ull) {
                return 0ull;
            }
            const uint64_t cur = deferredTexPendingBits_[word].load(std::memory_order_acquire);
            if ((cur & mask) == 0ull) {
                if (cur == 0ull && deferredTexPendingL0Bits_) {
                    const UINT l0Word = word >> 6u;
                    if (l0Word < deferredTexPendingL0WordCount_) {
                        const uint64_t l0Bit = uint64_t{1} << (word & 63u);
                        if ((deferredTexPendingL0Bits_[l0Word].load(std::memory_order_relaxed) & l0Bit) != 0ull) {
                            deferredTexPendingL0Bits_[l0Word].fetch_and(~l0Bit, std::memory_order_acq_rel);
                            if (deferredTexPendingBits_[word].load(std::memory_order_acquire) != 0ull) {
                                deferredTexPendingL0Bits_[l0Word].fetch_or(l0Bit, std::memory_order_release);
                            }
                        }
                    }
                }
                return 0ull;
            }
            const uint64_t prev = deferredTexPendingBits_[word].fetch_and(~mask, std::memory_order_acq_rel);
            const uint64_t claimed = prev & mask;
            if (claimed != 0ull) {
                const uint64_t cleared = static_cast<uint64_t>(std::popcount(claimed));
                deferredTexPendingCount_.fetch_sub(cleared, std::memory_order_release);
                if (shaderVisibleDeferredTexCounter_ != nullptr) {
                    shaderVisibleDeferredTexCounter_->fetch_sub(cleared, std::memory_order_release);
                }
            }
            if ((prev & ~mask) == 0ull && deferredTexPendingL0Bits_) {
                const UINT l0Word = word >> 6u;
                if (l0Word < deferredTexPendingL0WordCount_) {
                    const uint64_t l0Bit = uint64_t{1} << (word & 63u);
                    deferredTexPendingL0Bits_[l0Word].fetch_and(~l0Bit, std::memory_order_acq_rel);
                    if (deferredTexPendingBits_[word].load(std::memory_order_acquire) != 0ull) {
                        deferredTexPendingL0Bits_[l0Word].fetch_or(l0Bit, std::memory_order_release);
                    }
                }
            }
            return claimed;
        }

        void RestoreDeferredTexPendingBits(UINT word, uint64_t bits) const noexcept
        {
            if (!deferredTexPendingBits_ || word >= deferredTexPendingWordCount_ || bits == 0ull) {
                return;
            }
            const UINT directSlots = DirectVisibleCount();
            const UINT wordBase = word << 6u;
            if (wordBase >= directSlots) {
                return;
            }
            const UINT rem = directSlots - wordBase;
            const uint64_t validMask = (rem >= 64u) ? ~0ull : ((uint64_t{1} << rem) - 1ull);
            bits &= validMask;
            if (bits == 0ull) {
                return;
            }
            const uint64_t prev = deferredTexPendingBits_[word].fetch_or(bits, std::memory_order_acq_rel);
            if (deferredTexPendingL0Bits_) {
                const UINT l0Word = word >> 6u;
                if (l0Word < deferredTexPendingL0WordCount_) {
                    const uint64_t l0Bit = uint64_t{1} << (word & 63u);
                    if ((deferredTexPendingL0Bits_[l0Word].load(std::memory_order_acquire) & l0Bit) == 0ull) {
                        deferredTexPendingL0Bits_[l0Word].fetch_or(l0Bit, std::memory_order_release);
                    }
                }
            }
            const uint64_t added = static_cast<uint64_t>(std::popcount(bits & ~prev));
            if (added != 0ull) {
                deferredTexPendingCount_.fetch_add(added, std::memory_order_release);
                if (shaderVisibleDeferredTexCounter_ != nullptr) {
                    shaderVisibleDeferredTexCounter_->fetch_add(added, std::memory_order_release);
                }
            }
        }

        PendingRawSlot* GetPendingRawSlot(UINT index) const noexcept
        {
            const UINT pageIdx = index >> kPendingPageShift;
            if (!pendingRawPages_ || pageIdx >= pendingRawPageCount_) {
                return nullptr;
            }
            PendingRawSlot* page = pendingRawPages_[pageIdx].load(std::memory_order_acquire);
            return page ? &page[index & kPendingPageMask] : nullptr;
        }

        PendingRawSlot* EnsurePendingRawSlot(UINT index) const noexcept
        {
            const UINT pageIdx = index >> kPendingPageShift;
            if (!pendingRawPages_ || pageIdx >= pendingRawPageCount_) {
                return nullptr;
            }
            PendingRawSlot* page = pendingRawPages_[pageIdx].load(std::memory_order_acquire);
            if (!page) {
                std::lock_guard<std::mutex> allocLock(pendingRawPageAllocMutex_);
                page = pendingRawPages_[pageIdx].load(std::memory_order_relaxed);
                if (!page) {
                    page = new (std::nothrow) PendingRawSlot[kPendingPageSize]{};
                    if (!page) {
                        return nullptr;
                    }
                    pendingRawPages_[pageIdx].store(page, std::memory_order_release);
                }
            }
            return &page[index & kPendingPageMask];
        }

        Heap() = default;

        D3D12_CPU_DESCRIPTOR_HANDLE CpuAt(UINT index) const
        {
            return {static_cast<SIZE_T>(cpuRanges_[1].At(index))};
        }

        void InvalidateWriteMemo(UINT index) const noexcept
        {
            if (type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                for (const auto& range : cpuRanges_) {
                    if (index < range.count) {
                        descriptor_bridge_detail::NoteSrvSlotInvalidated(static_cast<SIZE_T>(range.At(index)));
                    }
                }
            }
        }

        void SetEncodedStride(UINT index, UINT encoded) noexcept
        {
            if (index < slotEncodedStrides_.size()) {
                const uint32_t prev = slotEncodedStrides_[index].exchange(encoded, std::memory_order_seq_cst);
                if (prev != encoded) {
                    strideGeneration_.fetch_add(1u, std::memory_order_seq_cst);
                }
                if (uint32_t* mapped = liveStrideMapped_.load(std::memory_order_seq_cst)) {
                    if (index < DirectVisibleCount() && index < kLiveStrideTableDwords) {
                        mapped[index] = encoded;
                    }
                }
            }
        }

        ID3D12Resource* AcquireLiveStrideBuffer(ID3D12Device* device) const noexcept
        {
            if (type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !visible_) {
                return nullptr;
            }
            if (liveStrideMapped_.load(std::memory_order_acquire) != nullptr) {
                return liveStrideBuffer_.Get();
            }
            if (!device) {
                return nullptr;
            }
            const std::lock_guard<std::mutex> lock(liveStrideMutex_);
            if (liveStrideMapped_.load(std::memory_order_acquire) != nullptr) {
                return liveStrideBuffer_.Get();
            }
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            heap.CreationNodeMask = 1u;
            heap.VisibleNodeMask = 1u;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = UINT64{kLiveStrideTableDwords} * sizeof(uint32_t);
            desc.Height = 1u;
            desc.DepthOrArraySize = 1u;
            desc.MipLevels = 1u;
            desc.SampleDesc.Count = 1u;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ComPtr<ID3D12Resource> buf;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(buf.GetAddressOf())))) {
                return nullptr;
            }
            void* mapped = nullptr;
            const D3D12_RANGE noRead{0u, 0u};
            if (FAILED(buf->Map(0u, &noRead, &mapped)) || !mapped) {
                return nullptr;
            }
            auto* dst = static_cast<uint32_t*>(mapped);
            std::memset(dst, 0, static_cast<size_t>(desc.Width));
            const size_t copyCount = (std::min)(static_cast<size_t>(DirectVisibleCount()), static_cast<size_t>(kLiveStrideTableDwords));
            const uint64_t genBefore = strideGeneration_.load(std::memory_order_seq_cst);
            for (size_t i = 0u; i < copyCount; ++i) {
                const uint32_t v = slotEncodedStrides_[i].load(std::memory_order_acquire);
                if (v != 0u) {
                    dst[i] = v;
                }
            }
            liveStrideBuffer_ = std::move(buf);
            liveStrideMapped_.store(dst, std::memory_order_seq_cst);
            if (strideGeneration_.load(std::memory_order_seq_cst) != genBefore) {
                for (size_t i = 0u; i < copyCount; ++i) {
                    dst[i] = slotEncodedStrides_[i].load(std::memory_order_acquire);
                }
            }
            return liveStrideBuffer_.Get();
        }

        bool IsDirty(UINT index) const noexcept
        {
            return !dirtySlots_.empty() &&
                (dirtySlots_[index >> 6u].load(std::memory_order_acquire) & (1ull << (index & 63u)));
        }

        void SetDirty(UINT index, bool value) noexcept
        {
            const auto bit = 1ull << (index & 63u);
            auto& word = dirtySlots_[index >> 6u];
            if (value) {
                word.fetch_or(bit, std::memory_order_release);
            } else if (word.load(std::memory_order_relaxed) & bit) {
                word.fetch_and(~bit, std::memory_order_release);
            }
        }

        NativeViewStripe& ViewStripe(UINT index) const noexcept
        {
            return viewStripes_[index & (kNativeViewStripeCount - 1u)];
        }

        bool HasMetaBit(UINT index) const noexcept
        {
            const UINT word = index >> 6u;
            if (!metaBits_ || word >= metaWordCount_) {
                return false;
            }
            return (metaBits_[word].load(std::memory_order_acquire) & (1ull << (index & 63u))) != 0ull;
        }

        bool HasAnyMetaBitInRange(UINT index, UINT count) const noexcept
        {
            if (!metaBits_ || count == 0u || index >= initializedCount_) {
                return false;
            }
            const UINT clampedCount = (std::min)(count, initializedCount_ - index);
            const UINT end = index + clampedCount;
            UINT word = index >> 6u;
            const UINT lastWord = (end - 1u) >> 6u;
            if (lastWord >= metaWordCount_) {
                return false;
            }
            const UINT startBit = index & 63u;
            const UINT endBit = end & 63u;
            if (word == lastWord) {
                uint64_t mask = ~0ull << startBit;
                if (endBit != 0u) {
                    mask &= (1ull << endBit) - 1ull;
                }
                return (metaBits_[word].load(std::memory_order_acquire) & mask) != 0ull;
            }
            const uint64_t firstMask = ~0ull << startBit;
            if ((metaBits_[word].load(std::memory_order_acquire) & firstMask) != 0ull) {
                return true;
            }
            for (++word; word < lastWord; ++word) {
                if (metaBits_[word].load(std::memory_order_acquire) != 0ull) {
                    return true;
                }
            }
            const uint64_t lastMask = (endBit != 0u) ? ((1ull << endBit) - 1ull) : ~0ull;
            return (metaBits_[lastWord].load(std::memory_order_acquire) & lastMask) != 0ull;
        }

        void SetMetaBit(UINT index) noexcept
        {
            const UINT word = index >> 6u;
            if (metaBits_ && word < metaWordCount_) {
                metaBits_[word].fetch_or(1ull << (index & 63u), std::memory_order_release);
            }
        }

        void ClearMetaBit(UINT index) noexcept
        {
            const UINT word = index >> 6u;
            if (metaBits_ && word < metaWordCount_) {
                metaBits_[word].fetch_and(~(1ull << (index & 63u)), std::memory_order_release);
            }
        }

        static constexpr size_t kMaxRetiredUavShadows = 256u;

        void RetireUavShadowLocked(ComPtr<ID3D12Resource>&& oldShadow) noexcept
        {
            if (!oldShadow) {
                return;
            }
            retiredUavShadows_[retiredUavShadowCursor_ & (kMaxRetiredUavShadows - 1u)] = std::move(oldShadow);
            ++retiredUavShadowCursor_;
        }

        bool EraseUavShadowLocked(UINT index) noexcept
        {
            if (uavShadowSlots_.empty()) {
                return false;
            }
            const auto it = uavShadowSlots_.find(index);
            if (it == uavShadowSlots_.end()) {
                return false;
            }
            RetireUavShadowLocked(std::move(it->second.shadowResource));
            uavShadowSlots_.erase(it);
            return true;
        }

        void SetUavShadowLocked(UINT index, UavShadowEntry&& entry)
        {
            auto [it, inserted] = uavShadowSlots_.try_emplace(index, std::move(entry));
            if (!inserted) {
                RetireUavShadowLocked(std::move(it->second.shadowResource));
                it->second = std::move(entry);
            }
            uavShadowCount_.store(
                static_cast<uint32_t>(uavShadowSlots_.size()), std::memory_order_release);
        }

        void EnqueueVaRebindDirtySlot(UINT slot) const noexcept
        {
            try {
                std::unique_lock lock(vaRebindDirtyMutex_);
                vaRebindDirtySlots_.push_back(slot);
                vaRebindDirtyCount_.store(
                    static_cast<uint32_t>(vaRebindDirtySlots_.size()), std::memory_order_release);
            } catch (const std::bad_alloc&) {
            }
        }

        void DrainVaRebindDirtySlots(std::vector<UINT>& out) const noexcept
        {
            out.clear();
            if (vaRebindDirtyCount_.load(std::memory_order_acquire) == 0u) {
                return;
            }
            std::unique_lock lock(vaRebindDirtyMutex_);
            out.swap(vaRebindDirtySlots_);
            vaRebindDirtyCount_.store(0u, std::memory_order_release);
        }

        std::atomic<uint64_t>* EnsureLastSyncedTokenSigs() const noexcept
        {
            if (auto* existing = lastSyncedTokenSigPtr_.load(std::memory_order_acquire)) {
                return existing;
            }
            const UINT count = LogicalCount();
            if (count == 0u) {
                return nullptr;
            }
            std::lock_guard<std::mutex> lock(lastSyncedSigMutex_);
            if (auto* existing = lastSyncedTokenSigPtr_.load(std::memory_order_acquire)) {
                return existing;
            }
            std::unique_ptr<std::atomic<uint64_t>[]> alloc(new (std::nothrow) std::atomic<uint64_t>[count]{});
            if (!alloc) {
                return nullptr;
            }
            const UINT nzWords = (count + 63u) >> 6u;
            std::unique_ptr<std::atomic<uint64_t>[]> nzAlloc(new (std::nothrow) std::atomic<uint64_t>[nzWords]{});
            if (nzAlloc) {
                std::atomic<uint64_t>* nzRaw = nzAlloc.get();
                lastSyncedTokenNonZeroBits_ = std::move(nzAlloc);
                lastSyncedTokenNonZeroWords_ = nzWords;
                lastSyncedTokenNonZeroBitsPtr_.store(nzRaw, std::memory_order_release);
            }
            std::unique_ptr<std::atomic<uint64_t>[]> cbvBoundAlloc0(
                new (std::nothrow) std::atomic<uint64_t>[nzWords]{});
            std::unique_ptr<std::atomic<uint64_t>[]> cbvBoundAlloc1(
                new (std::nothrow) std::atomic<uint64_t>[nzWords]{});
            if (cbvBoundAlloc0 && cbvBoundAlloc1) {
                std::atomic<uint64_t>* raw0 = cbvBoundAlloc0.get();
                std::atomic<uint64_t>* raw1 = cbvBoundAlloc1.get();
                directCbvBoundBits_[0] = std::move(cbvBoundAlloc0);
                directCbvBoundBits_[1] = std::move(cbvBoundAlloc1);
                directCbvBoundWords_ = nzWords;
                directCbvBoundBitsPtr_[0].store(raw0, std::memory_order_release);
                directCbvBoundBitsPtr_[1].store(raw1, std::memory_order_release);
            }
            std::atomic<uint64_t>* raw = alloc.get();
            lastSyncedTokenSig_ = std::move(alloc);
            lastSyncedTokenSigCount_ = count;
            lastSyncedTokenSigPtr_.store(raw, std::memory_order_release);
            return raw;
        }

        bool IsDirectCbvSlotBound(UINT slot) const noexcept
        {
            auto* bits0 = directCbvBoundBitsPtr_[0].load(std::memory_order_acquire);
            auto* bits1 = directCbvBoundBitsPtr_[1].load(std::memory_order_acquire);
            const UINT w = slot >> 6u;
            if (!bits0 || !bits1 || w >= directCbvBoundWords_) {
                // Fail-closed: if the tracking bitmap could not be allocated, conservatively
                // treat the slot as potentially bound so CBV updates use a dynamic lease.
                return true;
            }
            const uint64_t bit = uint64_t{1} << (slot & 63u);
            return ((bits0[w].load(std::memory_order_acquire) |
                     bits1[w].load(std::memory_order_acquire)) & bit) != 0ull;
        }

        void MarkDirectCbvSlotBound(UINT slot) const noexcept
        {
            const uint32_t gen = directCbvActiveGen_.load(std::memory_order_acquire) & 1u;
            auto* bits = directCbvBoundBitsPtr_[gen].load(std::memory_order_acquire);
            const UINT w = slot >> 6u;
            if (!bits || w >= directCbvBoundWords_) {
                return;
            }
            const uint64_t bit = uint64_t{1} << (slot & 63u);
            if ((bits[w].load(std::memory_order_relaxed) & bit) == 0ull) {
                bits[w].fetch_or(bit, std::memory_order_release);
            }
            if (directCbvGenHasBits_[gen].load(std::memory_order_relaxed) == 0u) {
                directCbvGenHasBits_[gen].store(1u, std::memory_order_release);
            }
        }

        void ClearDirectCbvSlotBound(UINT slot) const noexcept
        {
            const UINT w = slot >> 6u;
            if (w >= directCbvBoundWords_) {
                return;
            }
            const uint64_t bit = uint64_t{1} << (slot & 63u);
            for (uint32_t g = 0u; g < 2u; ++g) {
                if (auto* bits = directCbvBoundBitsPtr_[g].load(std::memory_order_acquire)) {
                    if ((bits[w].load(std::memory_order_relaxed) & bit) != 0ull) {
                        bits[w].fetch_and(~bit, std::memory_order_release);
                    }
                }
            }
        }

        void ClearDirectCbvSlotBoundRange(UINT startSlot, UINT count) const noexcept
        {
            if (count == 0u) {
                return;
            }
            auto* bits0 = directCbvBoundBitsPtr_[0].load(std::memory_order_acquire);
            auto* bits1 = directCbvBoundBitsPtr_[1].load(std::memory_order_acquire);
            if (!bits0 || !bits1 || directCbvBoundWords_ == 0u) {
                return;
            }
            const UINT totalBits = directCbvBoundWords_ << 6u;
            if (startSlot >= totalBits) {
                return;
            }
            const UINT clamped = (std::min)(count, totalBits - startSlot);
            const UINT endSlot = startSlot + clamped;
            UINT cur = startSlot;
            while (cur < endSlot) {
                const UINT w = cur >> 6u;
                const UINT bitStart = cur & 63u;
                const UINT run = (std::min)(64u - bitStart, endSlot - cur);
                const uint64_t mask = (run == 64u) ? ~0ull : (((uint64_t{1} << run) - 1ull) << bitStart);
                if ((bits0[w].load(std::memory_order_relaxed) & mask) != 0ull) {
                    bits0[w].fetch_and(~mask, std::memory_order_release);
                }
                if ((bits1[w].load(std::memory_order_relaxed) & mask) != 0ull) {
                    bits1[w].fetch_and(~mask, std::memory_order_release);
                }
                cur += run;
            }
        }

        void ClearDirectCbvBoundGeneration(uint32_t gen) const noexcept
        {
            const uint32_t g = gen & 1u;
            if (directCbvGenHasBits_[g].load(std::memory_order_acquire) == 0u) {
                return;
            }
            auto* bits = directCbvBoundBitsPtr_[g].load(std::memory_order_acquire);
            if (!bits || directCbvBoundWords_ == 0u) {
                directCbvGenHasBits_[g].store(0u, std::memory_order_release);
                return;
            }
            for (UINT w = 0u; w < directCbvBoundWords_; ++w) {
                if (bits[w].load(std::memory_order_relaxed) != 0ull) {
                    bits[w].store(0ull, std::memory_order_release);
                }
            }
            directCbvGenHasBits_[g].store(0u, std::memory_order_release);
        }

        void StoreLastSyncedTokenSig(UINT slot, uint64_t sig, bool markCbvBound = false) const noexcept
        {
            auto* sigs = lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
            if (!sigs || slot >= lastSyncedTokenSigCount_) {
                return;
            }
            if (markCbvBound) {
                MarkDirectCbvSlotBound(slot);
            } else {
                ClearDirectCbvSlotBound(slot);
            }
            sigs[slot].store(sig, std::memory_order_release);
            if (sig != 0ull) {
                if (auto* nz = lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire)) {
                    const UINT w = slot >> 6u;
                    if (w < lastSyncedTokenNonZeroWords_) {
                        const uint64_t bit = uint64_t{1} << (slot & 63u);
                        if ((nz[w].load(std::memory_order_relaxed) & bit) == 0ull) {
                            nz[w].fetch_or(bit, std::memory_order_release);
                        }
                    }
                }
            }
        }

        ScarlettDescriptorBridge* owner_ = nullptr;
        uint64_t heapId_ = 0ull;
        D3D12_DESCRIPTOR_HEAP_TYPE type_{};
        UINT nodeMask_ = 0;
        // CPU aliases, native CPU staging, native shader-visible CPU handles.
        std::array<Range, 3> cpuRanges_{};
        // Xbox GPU aliases cover the logical heap. Native handles cover the host allocation.
        std::array<Range, 2> gpuRanges_{};
        std::shared_ptr<DynamicTablePool> dynamicPool_;
        ComPtr<ID3D12DescriptorHeap> nullHeap_;
        UINT nullHeapCount_ = 0u;
        D3D12_CPU_DESCRIPTOR_HANDLE nullDescriptor_{};
        ComPtr<ID3D12DescriptorHeap> nullRawHeap_;
        UINT nullRawHeapCount_ = 0u;
        D3D12_CPU_DESCRIPTOR_HANDLE nullRawDescriptor_{};
        UINT rawViewsBase_ = 0u;
        UINT translatedViewHeapLimit_ = 0u;
        ComPtr<ID3D12DescriptorHeap> staging_;
        ComPtr<ID3D12DescriptorHeap> rawTwinStaging_;
        UINT64 rawTwinStagingStart_ = 0ull;
        ComPtr<ID3D12DescriptorHeap> visible_;
        HRESULT fullVisibilityResult_ = S_FALSE;
        bool mirrorXboxCpu_ = false;
        bool mirrorRangeValidated_ = false;
        mutable descriptor_bridge_detail::StripedHeapMutex heapMutex_;
        std::unique_ptr<std::atomic<uint8_t>[]> initialized_;
        std::vector<std::atomic<uint32_t>> slotEncodedStrides_;
        std::atomic<uint64_t> strideGeneration_{0};
        std::vector<std::atomic<uint64_t>> dirtySlots_;
        std::vector<std::atomic<uint64_t>> slotQuickKeys_;
        std::unique_ptr<NativeViewStripe[]> viewStripes_;
        UINT initializedCount_ = 0;
        std::unique_ptr<std::atomic<uint64_t>[]> metaBits_;
        UINT metaWordCount_ = 0;
        std::vector<ClearMetadata> clearViews_;
        std::unordered_map<UINT, UavShadowEntry> uavShadowSlots_;
        std::atomic<uint32_t> uavShadowCount_{0};
        // Keep recently replaced/erased UAV shadow resources alive across in-flight frames
        // so overwriting a descriptor slot never destroys a resource mid-GPU execution.
        std::array<ComPtr<ID3D12Resource>, kMaxRetiredUavShadows> retiredUavShadows_{};
        uint32_t retiredUavShadowCursor_ = 0u;
        std::unordered_map<UINT, LazyUavSlot> lazyUavSlots_;
        std::atomic<uint32_t> lazyUavCount_{0};
        std::unordered_map<UINT, LazySrvSlot> lazySrvSlots_;
        std::atomic<uint32_t> lazySrvCount_{0};
        static constexpr uint32_t kLiveStrideTableDwords = 1u << 21u;
        mutable std::mutex liveStrideMutex_;
        mutable ComPtr<ID3D12Resource> liveStrideBuffer_;
        mutable std::atomic<uint32_t*> liveStrideMapped_{nullptr};
        mutable std::mutex lastSyncedSigMutex_;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> lastSyncedTokenSig_;
        mutable std::atomic<std::atomic<uint64_t>*> lastSyncedTokenSigPtr_{nullptr};
        mutable UINT lastSyncedTokenSigCount_ = 0u;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> lastSyncedTokenNonZeroBits_;
        mutable std::atomic<std::atomic<uint64_t>*> lastSyncedTokenNonZeroBitsPtr_{nullptr};
        mutable UINT lastSyncedTokenNonZeroWords_ = 0u;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> directCbvBoundBits_[2]{};
        mutable std::atomic<std::atomic<uint64_t>*> directCbvBoundBitsPtr_[2]{};
        mutable std::atomic<uint8_t> directCbvGenHasBits_[2]{};
        mutable std::atomic<uint32_t> directCbvActiveGen_{0u};
        mutable UINT directCbvBoundWords_ = 0u;
        mutable std::atomic<UINT> bindlessSyncCursor_{0u};
        mutable std::atomic<uint64_t> lastFailedRetryEpoch_{0ull};
        mutable std::atomic<LONGLONG> lastBindlessRollingScanQpc_{0LL};
        mutable std::mutex pendingRawPageAllocMutex_;
        mutable std::unique_ptr<std::atomic<PendingRawSlot*>[]> pendingRawPages_;
        UINT pendingRawPageCount_ = 0u;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> pendingRawDirtyBits_;
        UINT pendingRawDirtyWordCount_ = 0u;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> pendingRawDirtyL0Bits_;
        UINT pendingRawDirtyL0WordCount_ = 0u;
        mutable std::atomic<uint64_t> pendingRawDirtyCount_{0ull};
        mutable std::atomic<uint64_t> directVisiblePendingRawDirtyCount_{0ull};
        std::atomic<uint64_t>* shaderVisibleDirtyCounter_ = nullptr;
        std::atomic<uint64_t>* shaderVisibleDirtyEpoch_ = nullptr;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> deferredTexPendingBits_;
        UINT deferredTexPendingWordCount_ = 0u;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> deferredTexPendingL0Bits_;
        UINT deferredTexPendingL0WordCount_ = 0u;
        mutable std::atomic<uint64_t> deferredTexPendingCount_{0ull};
        mutable std::atomic<UINT> deferredTexDrainCursor_{0u};
        mutable std::atomic<LONGLONG> lastDeferredTexDrainQpc_{0LL};
        std::atomic<uint64_t>* shaderVisibleDeferredTexCounter_ = nullptr;
        mutable std::unique_ptr<PendingStripe[]> pendingRawStripes_;
        mutable std::atomic<uint64_t> lastBindlessBufferRefreshFrame_{0ull};
        static constexpr size_t kBindlessBufDedupSlots = 32768u;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> bindlessBufDedupKeys_;
        mutable std::mutex dirtyDirectBufferMutex_;
        mutable std::vector<UINT> dirtyDirectBufferSlots_;
        mutable std::vector<uint64_t> dirtyDirectBufferBits_;
        mutable std::atomic<uint32_t> dirtyDirectBufferCount_{0u};
        mutable std::atomic<bool> dirtyDirectBufferOverflow_{false};
        std::atomic<uint64_t>* bindlessDirectBufferEpoch_ = nullptr;
        mutable descriptor_bridge_detail::SrwLock vaRebindDirtyMutex_;
        mutable std::vector<UINT> vaRebindDirtySlots_;
        mutable std::atomic<uint32_t> vaRebindDirtyCount_{0u};

        void ClearQueuedDirectBufferSlots() const noexcept
        {
            for (const UINT slot : dirtyDirectBufferSlots_) {
                dirtyDirectBufferBits_[slot / 64u] = 0ull;
            }
            dirtyDirectBufferCount_.store(0u, std::memory_order_release);
        }

        void EnqueueDirectBufferRefreshSlot(UINT slot) const noexcept
        {
            if (!visible_ || type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
                slot >= DirectVisibleCount()) {
                return;
            }
            if (dirtyDirectBufferOverflow_.load(std::memory_order_relaxed)) {
                return;
            }
            try {
                std::lock_guard<std::mutex> lock(dirtyDirectBufferMutex_);
                if (dirtyDirectBufferOverflow_.load(std::memory_order_relaxed)) {
                    return;
                }
                if (dirtyDirectBufferBits_.empty()) {
                    const size_t words = (static_cast<size_t>(DirectVisibleCount()) + 63u) / 64u;
                    dirtyDirectBufferBits_.resize(words, 0ull);
                }
                uint64_t& word = dirtyDirectBufferBits_[slot / 64u];
                const uint64_t bit = uint64_t{1} << (slot % 64u);
                if ((word & bit) != 0ull) {
                    return;
                }
                constexpr size_t kMaxIncrementalSlots = 4096u;
                if (dirtyDirectBufferSlots_.size() >= kMaxIncrementalSlots) {
                    ClearQueuedDirectBufferSlots();
                    dirtyDirectBufferSlots_.clear();
                    dirtyDirectBufferOverflow_.store(true, std::memory_order_release);
                    if (bindlessDirectBufferEpoch_) {
                        bindlessDirectBufferEpoch_->fetch_add(1ull, std::memory_order_release);
                    }
                    return;
                }
                dirtyDirectBufferSlots_.push_back(slot);
                word |= bit;
                dirtyDirectBufferCount_.store(
                    static_cast<uint32_t>(dirtyDirectBufferSlots_.size()), std::memory_order_release);
                if (bindlessDirectBufferEpoch_) {
                    bindlessDirectBufferEpoch_->fetch_add(1ull, std::memory_order_release);
                }
            } catch (const std::bad_alloc&) {
                dirtyDirectBufferOverflow_.store(true, std::memory_order_release);
                if (bindlessDirectBufferEpoch_) {
                    bindlessDirectBufferEpoch_->fetch_add(1ull, std::memory_order_release);
                }
            }
        }
    };

    // A private SRV decoder must also resolve the Xbox resource reference to a
    // real desktop resource. A null resource with an explicit native desc is valid.
    struct NativeSrv {
        ComPtr<ID3D12Resource> resource;
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        bool useDefaultDesc = false;
    };
    using DecodeSrv = HRESULT (*)(void*, const void*, const void*, NativeSrv&);
    using DecodeSampler = HRESULT (*)(void*, const void*, D3D12_SAMPLER_DESC&);

    explicit ScarlettDescriptorBridge(ID3D12Device* device) : device_(device) {}

    void SetCpuCopyMirrorEnabled(bool enabled) noexcept
    {
        if (enabled) {
            if (!EnsureCpuMirrorStore()) {
                return;
            }
            cpuCopyMirrorEnabled_.store(true, std::memory_order_release);
        } else {
            cpuCopyMirrorEnabled_.store(false, std::memory_order_release);
        }
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
    }

    bool CpuCopyMirrorEnabled() const noexcept
    {
        return cpuCopyMirrorEnabled_.load(std::memory_order_acquire);
    }

    uint64_t DirectMirrorCacheEpoch() const noexcept
    {
        return directMirrorCacheEpoch_.load(std::memory_order_acquire);
    }

    void SetCbvRestageCallback(CbvRestageFn fn, void* context) noexcept
    {
        std::unique_lock lock(cbvRestageLock_);
        cbvRestageCtx_ = context;
        cbvRestageFn_.store(fn, std::memory_order_release);
        if (!fn) {
            SetPendingRawMaterializeCallback(nullptr, nullptr);
        }
    }

    void SetDeferredUmaTexMaterializeCallback(DeferredUmaTexMaterializeFn fn, void* context) noexcept
    {
        std::unique_lock lock(deferredTexMatLock_);
        deferredTexMatCtx_ = context;
        deferredTexMatFn_.store(fn, std::memory_order_release);
        if (!fn) {
            SetPendingRawMaterializeCallback(nullptr, nullptr);
        }
    }

    void SetPendingRawMaterializeCallback(PendingRawMaterializeFn fn, void* context) noexcept
    {
        std::unique_lock lock(pendingRawMatLock_);
        pendingRawMatCtx_ = fn ? context : nullptr;
        pendingRawMatFn_.store(fn, std::memory_order_release);
    }

    void SetBindlessBufferUmaFilterCallback(BindlessBufferUmaFilterFn fn, void* context) noexcept
    {
        std::unique_lock lock(bindlessBufFilterLock_);
        bindlessBufFilterCtx_ = fn ? context : nullptr;
        bindlessBufFilterFn_.store(fn, std::memory_order_release);
    }

    void TrackDirectCbvSubmittedFence(ID3D12Fence* fence, UINT64 value) const noexcept
    {
        if (!fence || value == 0ull) {
            return;
        }
        try {
            std::lock_guard<std::mutex> lock(directCbvRetireMutex_);
            for (auto& entry : directCbvLatestFences_) {
                if (entry.fence.Get() == fence) {
                    if (value > entry.value) {
                        entry.value = value;
                    }
                    return;
                }
            }
            if (directCbvLatestFences_.size() >= 32u) {
                directCbvLatestFences_.erase(
                    std::remove_if(directCbvLatestFences_.begin(), directCbvLatestFences_.end(),
                                   [](const DirectCbvQueueFence& e) noexcept {
                                       return !e.fence || e.fence->GetCompletedValue() >= e.value;
                                   }),
                    directCbvLatestFences_.end());
            }
            DirectCbvQueueFence entry{};
            entry.fence = fence;
            entry.value = value;
            directCbvLatestFences_.push_back(std::move(entry));
        } catch (...) {
        }
    }

    void RetireCompletedDirectCbvBounds(bool allowFlip = false) const noexcept
    {
        if (!allowFlip && !directCbvHasDrainingGen_.load(std::memory_order_acquire)) {
            return;
        }
        BridgeSharedLockGuard lock(*this);
        RetireCompletedDirectCbvBoundsLocked(allowFlip);
    }

    bool HasPendingRawMaterializeCallback() const noexcept
    {
        return pendingRawMatFn_.load(std::memory_order_acquire) != nullptr;
    }

    CpuMirrorStats GetCpuMirrorStats() const noexcept
    {
        CpuMirrorStats out{};
        out.tableSyncs = cpuMirrorStats_.tableSyncs.load(std::memory_order_relaxed);
        out.cbvMirrored = cpuMirrorStats_.cbvMirrored.load(std::memory_order_relaxed);
        out.srvMirrored = cpuMirrorStats_.srvMirrored.load(std::memory_order_relaxed);
        out.uavMirrored = cpuMirrorStats_.uavMirrored.load(std::memory_order_relaxed);
        out.lazyMirrored = cpuMirrorStats_.lazyMirrored.load(std::memory_order_relaxed);
        out.nullSlots = cpuMirrorStats_.nullSlots.load(std::memory_order_relaxed);
        out.bindlessPages = cpuMirrorStats_.bindlessPages.load(std::memory_order_relaxed);
        out.bindlessSlots = cpuMirrorStats_.bindlessSlots.load(std::memory_order_relaxed);
        out.writeWatchActive = cpuMirrorStats_.writeWatchActive.load(std::memory_order_relaxed);
        out.resolveOom = cpuMirrorStats_.resolveOom.load(std::memory_order_relaxed);
        out.resolveInv = cpuMirrorStats_.resolveInv.load(std::memory_order_relaxed);
        out.resolveDirectInPlace = cpuMirrorStats_.resolveDirectInPlace.load(std::memory_order_relaxed);
        out.resolveDynLease = cpuMirrorStats_.resolveDynLease.load(std::memory_order_relaxed);
        out.bindlessSweepOverflow = cpuMirrorStats_.bindlessSweepOverflow.load(std::memory_order_relaxed);
        out.bindlessSweepFrame = cpuMirrorStats_.bindlessSweepFrame.load(std::memory_order_relaxed);
        out.bindlessSweepZero = cpuMirrorStats_.bindlessSweepZero.load(std::memory_order_relaxed);
        out.bindlessIncDrains = cpuMirrorStats_.bindlessIncDrains.load(std::memory_order_relaxed);
        return out;
    }

    void ForgetMirroredResource(ID3D12Resource* resource, bool allowComDeref = true) noexcept
    {
        if (!resource) {
            return;
        }
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
        unalignedRawShadows_.ForgetResource(resource, allowComDeref);
        if (CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
            store->ForgetResource(resource, allowComDeref);
        }
        PurgeNativeViewResource(resource, allowComDeref);
    }

    bool RecordUavShadowPreSync(
        ID3D12GraphicsCommandList* list,
        const UavShadowEntry& entry,
        D3D12_RESOURCE_STATES sourceCurrentState = D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATES shadowCurrentState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        std::vector<ComPtr<ID3D12Resource>>* outKeepAlive = nullptr) const noexcept
    {
        return RecordUavShadowSyncImpl(
            list, entry, /*isPreSync=*/true, sourceCurrentState, shadowCurrentState, outKeepAlive);
    }

    bool RecordUavShadowPostSync(
        ID3D12GraphicsCommandList* list,
        const UavShadowEntry& entry,
        D3D12_RESOURCE_STATES sourceCurrentState = D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATES shadowCurrentState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        std::vector<ComPtr<ID3D12Resource>>* outKeepAlive = nullptr,
        bool* outClobberedGraphicsAndHeaps = nullptr) const noexcept
    {
        return RecordUavShadowSyncImpl(
            list, entry, /*isPreSync=*/false, sourceCurrentState, shadowCurrentState,
            outKeepAlive, outClobberedGraphicsAndHeaps);
    }

    UINT RecordUavShadowPreSync(
        ID3D12GraphicsCommandList* list,
        const DynamicTableLease* lease,
        D3D12_RESOURCE_STATES sourceCurrentState = D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATES shadowCurrentState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        std::vector<ComPtr<ID3D12Resource>>* outKeepAlive = nullptr) const noexcept
    {
        if (!list || !lease || lease->uavShadows_.empty()) {
            return 0u;
        }
        UINT synced = 0u;
        for (const UavShadowEntry& entry : lease->uavShadows_) {
            if (RecordUavShadowSyncImpl(
                    list, entry, /*isPreSync=*/true, sourceCurrentState, shadowCurrentState, outKeepAlive)) {
                ++synced;
            }
        }
        return synced;
    }

    UINT RecordUavShadowPostSync(
        ID3D12GraphicsCommandList* list,
        const DynamicTableLease* lease,
        D3D12_RESOURCE_STATES sourceCurrentState = D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATES shadowCurrentState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        std::vector<ComPtr<ID3D12Resource>>* outKeepAlive = nullptr,
        bool* outClobberedGraphicsAndHeaps = nullptr) const noexcept
    {
        if (!list || !lease || lease->uavShadows_.empty()) {
            return 0u;
        }
        UINT synced = 0u;
        for (const UavShadowEntry& entry : lease->uavShadows_) {
            if (RecordUavShadowSyncImpl(
                    list, entry, /*isPreSync=*/false, sourceCurrentState, shadowCurrentState,
                    outKeepAlive, outClobberedGraphicsAndHeaps)) {
                ++synced;
            }
        }
        return synced;
    }

    UINT CollectUavShadowsForGpuRange(
        D3D12_GPU_DESCRIPTOR_HANDLE tableGpu,
        UINT count,
        std::vector<UavShadowEntry>& outEntries) const noexcept
    {
        outEntries.clear();
        if (tableGpu.ptr == 0ull || count == 0u) {
            return 0u;
        }
        BridgeSharedLockGuard lock(*this);
        const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
        for (const Heap* heap : viewHeaps) {
            if (!heap || heap->uavShadowCount_.load(std::memory_order_acquire) == 0u) {
                continue;
            }
            UINT index = 0u;
            bool matched = false;
            for (const Range& range : heap->gpuRanges_) {
                if (range.Index(tableGpu.ptr, 1u, index)) {
                    matched = true;
                    break;
                }
            }
            if (!matched || index >= heap->LogicalCount()) {
                continue;
            }
            const UINT clamped = (std::min)(count, heap->LogicalCount() - index);
            if (!heap->HasAnyMetaBitInRange(index, clamped)) {
                return 0u;
            }
            std::shared_lock heapLock(heap->heapMutex_);
            const UINT last = (std::min)(index + clamped, heap->initializedCount_) - 1u;
            try {
                for (UINT word = index >> 6u; word <= (last >> 6u); ++word) {
                    uint64_t bits = heap->metaBits_[word].load(std::memory_order_acquire);
                    while (bits) {
                        const UINT slot = (word << 6u) + static_cast<UINT>(std::countr_zero(bits));
                        bits &= bits - 1u;
                        if (slot < index || slot > last) {
                            continue;
                        }
                        const auto found = heap->uavShadowSlots_.find(slot);
                        if (found == heap->uavShadowSlots_.end() || !found->second.shadowResource) {
                            continue;
                        }
                        outEntries.push_back(found->second);
                    }
                }
            } catch (const std::bad_alloc&) {
            }
            return static_cast<UINT>(outEntries.size());
        }
        return 0u;
    }

    UINT NotifyTitleVaResourceCreated(UINT64 titleVa, UINT64 titleSizeBytes = 0ull) noexcept
    {
        vaTopologyEpoch_.fetch_add(1ull, std::memory_order_release);
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
        if (titleVa == 0ull || deferredVaSlotCount_.load(std::memory_order_acquire) == 0ull) {
            return 0u;
        }
        std::vector<DeferredVaSlotRef> refs;
        {
            std::unique_lock lock(deferredVaIndexMutex_);
            if (titleSizeBytes == 0ull) {
                const auto it = deferredVaSlotIndex_.find(titleVa);
                if (it != deferredVaSlotIndex_.end()) {
                    refs = std::move(it->second);
                    deferredVaSlotIndex_.erase(it);
                    deferredVaSlotCount_.store(
                        static_cast<uint64_t>(deferredVaSlotIndex_.size()), std::memory_order_release);
                }
            } else {
                const UINT64 endVa = (titleVa <= (std::numeric_limits<UINT64>::max)() - titleSizeBytes)
                    ? (titleVa + titleSizeBytes)
                    : (std::numeric_limits<UINT64>::max)();
                for (auto it = deferredVaSlotIndex_.begin(); it != deferredVaSlotIndex_.end();) {
                    if (it->first >= titleVa && it->first < endVa) {
                        try {
                            refs.insert(refs.end(), it->second.begin(), it->second.end());
                        } catch (const std::bad_alloc&) {
                        }
                        it = deferredVaSlotIndex_.erase(it);
                    } else {
                        ++it;
                    }
                }
                deferredVaSlotCount_.store(
                    static_cast<uint64_t>(deferredVaSlotIndex_.size()), std::memory_order_release);
            }
        }
        if (refs.empty()) {
            return 0u;
        }
        UINT invalidated = 0u;
        BridgeSharedLockGuard lock(*this);
        for (const DeferredVaSlotRef& ref : refs) {
            bool touched = false;
            if (ref.pendingSeq != 0ull && pendingRawHistory_.ResetToPending(ref.pendingSeq)) {
                touched = true;
            }
            if (ref.heapId != 0ull) {
                Heap* heap = FindHeapByIdLocked(ref.heapId);
                if (heap && ref.slot < heap->LogicalCount()) {
                    if (Heap::PendingRawSlot* pslot = heap->GetPendingRawSlot(ref.slot)) {
                        std::unique_lock stripeLock(heap->PendingRawStripe(ref.slot).lock);
                        if (pslot->state != Heap::kPendingStateEmpty &&
                            (ref.pendingSeq == 0ull || pslot->seq == ref.pendingSeq)) {
                            pslot->state = Heap::kPendingStatePending;
                            pslot->cachedMirrorToken = CpuMirrorToken{};
                            heap->SetPendingRawDirty(ref.slot);
                        }
                    }
                    heap->SetDirty(ref.slot, true);
                    heap->StoreLastSyncedTokenSig(ref.slot, 0ull);
                    heap->InvalidateWriteMemo(ref.slot);
                    if (heap->viewStripes_) {
                        std::shared_ptr<const NativeView> displaced;
                        {
                            std::lock_guard viewLock(heap->ViewStripe(ref.slot).mutex);
                            displaced = ResetNativeViewLocked(*heap, ref.slot);
                        }
                        displaced.reset();
                    }
                    if (heap->mirrorXboxCpu_ && ref.slot < heap->DirectVisibleCount()) {
                        heap->EnqueueVaRebindDirtySlot(ref.slot);
                    }
                    touched = true;
                }
            }
            if (touched) {
                ++invalidated;
            }
        }
        return invalidated;
    }

    ~ScarlettDescriptorBridge() noexcept
    {
        descriptor_bridge_detail::g_bridgeHeapGeneration.fetch_add(1ull, std::memory_order_release);
        if (unalignedCbvScratch_ && unalignedCbvScratchMapped_.load(std::memory_order_acquire) != nullptr) {
            unalignedCbvScratchMapped_.store(nullptr, std::memory_order_release);
            unalignedCbvScratch_->Unmap(0u, nullptr);
        }
        unalignedCbvScratch_.Reset();
    }

    void SetTranslatedHeapLayout(UINT viewHeapLimit, UINT rawViewsBase) noexcept
    {
        if (rawViewsBase != 0u) {
            const UINT effectiveLimit = (viewHeapLimit != 0u) ? viewHeapLimit : (rawViewsBase - 1u);
            if (rawViewsBase > (1u << 30u) || rawViewsBase <= effectiveLimit ||
                UINT64{rawViewsBase} + UINT64{effectiveLimit} + 1ull > UINT64{UINT_MAX}) {
                return;
            }
            translatedViewHeapLimit_.store(effectiveLimit, std::memory_order_release);
            translatedRawViewsBase_.store(rawViewsBase, std::memory_order_release);
        } else {
            translatedViewHeapLimit_.store(viewHeapLimit, std::memory_order_release);
            translatedRawViewsBase_.store(0u, std::memory_order_release);
        }
    }

    UINT TranslatedViewHeapLimit() const noexcept
    {
        return translatedViewHeapLimit_.load(std::memory_order_acquire);
    }

    UINT TranslatedRawViewsBase() const noexcept
    {
        return translatedRawViewsBase_.load(std::memory_order_acquire);
    }

    HRESULT CreateHeap(const D3D12_DESCRIPTOR_HEAP_DESC& desc, const HeapOptions& options,
                       std::unique_ptr<Heap>& out)
    {
        out.reset();
        const bool shaderVisible = desc.Flags == D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (!ValidType(desc.Type) || !desc.NumDescriptors ||
            (!shaderVisible && desc.Flags != D3D12_DESCRIPTOR_HEAP_FLAG_NONE) ||
            (shaderVisible && desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
             desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
            return E_INVALIDARG;
        }
        const Range cpuAlias{options.xboxCpu.base, options.xboxCpu.increment, desc.NumDescriptors};
        const Range gpuAlias{options.xboxGpu.base, options.xboxGpu.increment, desc.NumDescriptors};
        if ((HasAlias(options.xboxCpu) && (!cpuAlias.Valid() ||
             cpuAlias.At(cpuAlias.count - 1) > (std::numeric_limits<SIZE_T>::max)())) ||
            (HasAlias(options.xboxGpu) && (!shaderVisible || !gpuAlias.Valid()))) {
            return E_INVALIDARG;
        }

        std::unique_ptr<Heap> heap(new (std::nothrow) Heap);
        if (!heap) {
            return E_OUTOFMEMORY;
        }
        heap->heapId_ = nextHeapId_.fetch_add(1ull, std::memory_order_relaxed);
        heap->type_ = desc.Type;
        heap->nodeMask_ = desc.NodeMask ? desc.NodeMask : 1;
        const UINT increment = device_->GetDescriptorHandleIncrementSize(desc.Type);
        if (options.mirrorXboxCpu &&
            (!cpuAlias.Valid() || cpuAlias.increment != increment ||
             cpuAlias.Bytes() - 1 > (std::numeric_limits<SIZE_T>::max)() - cpuAlias.base)) {
            return E_INVALIDARG;
        }
        heap->mirrorXboxCpu_ = options.mirrorXboxCpu;
        if (shaderVisible) {
            const HRESULT hr = CreateVisibleHeap(desc, options, *heap);
            if (FAILED(hr)) {
                return hr;
            }
            if (heap->visible_) {
                const UINT count = heap->visible_->GetDesc().NumDescriptors;
                const SIZE_T visibleCpu = heap->visible_->GetCPUDescriptorHandleForHeapStart().ptr;
                const UINT maxDirectVisible =
                    (heap->rawViewsBase_ != 0u && heap->translatedViewHeapLimit_ != 0u)
                        ? (std::min)(count, heap->translatedViewHeapLimit_)
                        : count;
                const UINT logicalVisible = (std::min)(desc.NumDescriptors, maxDirectVisible);
                heap->cpuRanges_[2] = {visibleCpu, increment, logicalVisible};
                heap->gpuRanges_[1] = {heap->visible_->GetGPUDescriptorHandleForHeapStart().ptr, increment, count};
                if (HasAlias(options.xboxGpu)) {
                    heap->gpuRanges_[0] = gpuAlias;
                }
                if (!heap->cpuRanges_[2].Valid() || !heap->gpuRanges_[1].Valid() ||
                    heap->gpuRanges_[0].Conflicts(heap->gpuRanges_[1])) {
                    return E_INVALIDARG;
                }

            }
        }

        auto stagingDesc = desc;
        stagingDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        const HRESULT hr = device_->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(heap->staging_.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            (heap->rawViewsBase_ != 0u || translatedRawViewsBase_.load(std::memory_order_acquire) != 0u)) {
            const HRESULT rawStagingHr =
                device_->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(heap->rawTwinStaging_.GetAddressOf()));
            if (FAILED(rawStagingHr)) {
                return rawStagingHr;
            }
            heap->rawTwinStagingStart_ = heap->rawTwinStaging_->GetCPUDescriptorHandleForHeapStart().ptr;
        }
        if (HasAlias(options.xboxCpu)) {
            heap->cpuRanges_[0] = cpuAlias;
        }
        heap->cpuRanges_[1] = {heap->staging_->GetCPUDescriptorHandleForHeapStart().ptr,
                               increment, desc.NumDescriptors};
        if (!heap->cpuRanges_[1].Valid()) {
            return E_FAIL;
        }
        // Even identical starts would be ambiguous between two native allocations.
        if (heap->cpuRanges_[1].Overlaps(heap->cpuRanges_[2]) ||
            heap->cpuRanges_[0].Conflicts(heap->cpuRanges_[1]) ||
            heap->cpuRanges_[0].Conflicts(heap->cpuRanges_[2]) ||
            (heap->mirrorXboxCpu_ && (cpuAlias.Overlaps(heap->cpuRanges_[1]) ||
                                     cpuAlias.Overlaps(heap->cpuRanges_[2])))) {
            return E_INVALIDARG;
        }

        if (heap->mirrorXboxCpu_) {
            heap->mirrorRangeValidated_ =
                Accessible(cpuAlias.base, cpuAlias.Bytes(), true) &&
                Accessible(heap->cpuRanges_[1].base, heap->cpuRanges_[1].Bytes(), false);
        }

        try {
            const HRESULT initHr = InitializeViewHeaps(*heap, increment);
            if (FAILED(initHr)) {
                return initHr;
            }
            const UINT visibleCount = heap->VisibleCount();
            // Translated shaders clamp CBV_SRV_UAV descriptor indices to viewHeapLimit
            // (999,999 = 0xF423F) with slot 999,999 reserved as the NULL clamp slot.
            // Carve out a dynamic slice pool inside [0 .. min(visibleCount, 1,000,000) - 2].
            // Reserve 262,144 (1 << 18) dynamic slots by default on capped 1M heaps so
            // direct-visible slots span [0 .. 737,855), keeping the title's bindless slots
            // (~720,000) intact while leaving room for CBV snapshots and overflow tables.
            constexpr UINT kTranslatedViewHeapLimit =
                D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2 - 1u;
            const UINT configuredLimit = translatedViewHeapLimit_.load(std::memory_order_acquire);
            const UINT effectiveViewLimit =
                (heap->rawViewsBase_ != 0u && heap->translatedViewHeapLimit_ != 0u)
                    ? heap->translatedViewHeapLimit_
                    : (configuredLimit != 0u ? configuredLimit : kTranslatedViewHeapLimit);
            if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && visibleCount > 2u) {
                const UINT translatedCap = (std::min)(visibleCount, effectiveViewLimit + 1u);
                if (translatedCap > 2u &&
                    (desc.NumDescriptors > visibleCount || desc.NumDescriptors > translatedCap - 1u)) {
                    const UINT dynamicCount = ResolveDynamicSlotCount(translatedCap);
                    if (dynamicCount > 0u && dynamicCount < translatedCap - 1u) {
                        heap->dynamicPool_ = std::make_shared<DynamicTablePool>();
                        heap->dynamicPool_->Init(translatedCap - 1u - dynamicCount, dynamicCount);
                        heap->cpuRanges_[2].count = heap->dynamicPool_->base;
                    }
                } else if (heap->rawViewsBase_ != 0u && translatedCap > 2u &&
                           translatedCap - 1u > desc.NumDescriptors) {
                    const UINT spareSlots = (translatedCap - 1u) - desc.NumDescriptors;
                    const UINT dynamicCount = (std::min)(ResolveDynamicSlotCount(translatedCap), spareSlots);
                    if (dynamicCount > 0u) {
                        heap->dynamicPool_ = std::make_shared<DynamicTablePool>();
                        heap->dynamicPool_->Init(translatedCap - 1u - dynamicCount, dynamicCount);
                        heap->cpuRanges_[2].count = (std::min)(desc.NumDescriptors, heap->dynamicPool_->base);
                    }
                }
            }
            heap->initialized_ = std::make_unique<std::atomic<uint8_t>[]>(desc.NumDescriptors);
            heap->initializedCount_ = desc.NumDescriptors;
            const UINT metaWords = ((desc.NumDescriptors - 1u) >> 6u) + 1u;
            heap->metaBits_ = std::make_unique<std::atomic<uint64_t>[]>(metaWords);
            heap->metaWordCount_ = metaWords;
            if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                heap->slotEncodedStrides_ = std::vector<std::atomic<uint32_t>>(desc.NumDescriptors);
                heap->dirtySlots_ = std::vector<std::atomic<uint64_t>>(metaWords);
                heap->slotQuickKeys_ = std::vector<std::atomic<uint64_t>>(desc.NumDescriptors);
                heap->viewStripes_ = std::make_unique<NativeViewStripe[]>(kNativeViewStripeCount);
                const UINT pageCount = ((desc.NumDescriptors - 1u) >> Heap::kPendingPageShift) + 1u;
                heap->pendingRawPages_ = std::make_unique<std::atomic<Heap::PendingRawSlot*>[]>(pageCount);
                heap->pendingRawPageCount_ = pageCount;
                heap->pendingRawDirtyBits_ = std::make_unique<std::atomic<uint64_t>[]>(metaWords);
                heap->pendingRawDirtyWordCount_ = metaWords;
                const UINT pendingL0Words = ((metaWords - 1u) >> 6u) + 1u;
                heap->pendingRawDirtyL0Bits_ = std::make_unique<std::atomic<uint64_t>[]>(pendingL0Words);
                heap->pendingRawDirtyL0WordCount_ = pendingL0Words;
                heap->bindlessBufDedupKeys_ =
                    std::make_unique<std::atomic<uint64_t>[]>(Heap::kBindlessBufDedupSlots);
                heap->deferredTexPendingBits_ = std::make_unique<std::atomic<uint64_t>[]>(metaWords);
                heap->deferredTexPendingWordCount_ = metaWords;
                heap->deferredTexPendingL0Bits_ = std::make_unique<std::atomic<uint64_t>[]>(pendingL0Words);
                heap->deferredTexPendingL0WordCount_ = pendingL0Words;
                heap->pendingRawStripes_ = std::make_unique<Heap::PendingStripe[]>(Heap::kPendingStripeCount);
            }
            if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
                heap->clearViews_.resize(desc.NumDescriptors);
            }
            std::unique_lock lock(mutex_);
            for (const Heap* registered : heaps_) {
                for (const auto& range : heap->cpuRanges_) {
                    for (const auto& other : registered->cpuRanges_) {
                        if (range.Overlaps(other)) {
                            return E_INVALIDARG;
                        }
                    }
                }
                for (const auto& range : heap->gpuRanges_) {
                    for (const auto& other : registered->gpuRanges_) {
                        if (range.Overlaps(other)) {
                            return E_INVALIDARG;
                        }
                    }
                }
            }
            heaps_.reserve(heaps_.size() + 1u);
            auto& typedHeaps = heapsByType_[static_cast<size_t>(desc.Type)];
            typedHeaps.reserve(typedHeaps.size() + 1u);
            heaps_.push_back(heap.get());
            typedHeaps.push_back(heap.get());
            if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                heap->IsShaderVisible() && heap->DirectVisibleCount() > 0u) {
                heap->shaderVisibleDirtyCounter_ = &shaderVisiblePendingRawDirtyCount_;
                heap->shaderVisibleDirtyEpoch_ = &shaderVisiblePendingRawEpoch_;
                heap->shaderVisibleDeferredTexCounter_ = &shaderVisibleDeferredTexPendingCount_;
                heap->bindlessDirectBufferEpoch_ = &bindlessDirectBufferEpoch_;
                heap->directCbvActiveGen_.store(
                    directCbvActiveGen_.load(std::memory_order_acquire), std::memory_order_release);
                shaderVisiblePendingRawEpoch_.fetch_add(1ull, std::memory_order_release);
                bindlessDirectBufferEpoch_.fetch_add(1ull, std::memory_order_release);
            }
            heap->owner_ = this;
            descriptor_bridge_detail::g_bridgeHeapGeneration.fetch_add(1ull, std::memory_order_release);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        out = std::move(heap);
        return S_OK;
    }

    HRESULT ResolveCpu(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T handle, UINT count,
                       D3D12_CPU_DESCRIPTOR_HANDLE& out, bool requireInitialized = false) const
    {
        out = {};
        BridgeSharedLockGuard lock(*this);
        const Span span = FindCpu(type, handle, count);
        if (!span.heap) {
            return E_INVALIDARG;
        }
        if (requireInitialized && !Initialized(*span.heap, span.index, span.count)) {
            return E_NOTIMPL;
        }
        MaterializeRange(*span.heap, span.index, span.count);
        out = span.heap->CpuAt(span.index);
        return S_OK;
    }

    HRESULT ResolveGpu(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                       ID3D12DescriptorHeap** outVisibleHeap = nullptr,
                       bool requireInitialized = false) const
    {
        out = {};
        if (outVisibleHeap) {
            *outVisibleHeap = nullptr;
        }
        if (!count) {
            return E_INVALIDARG;
        }
        BridgeSharedLockGuard lock(*this);
        for (Heap* heap : heaps_) {
            if (!heap->visible_) {
                continue;
            }
            UINT index = 0;
            for (const auto& range : heap->gpuRanges_) {
                if (range.Index(handle, count, index) && index < heap->DirectVisibleCount() &&
                    count <= heap->DirectVisibleCount() - index) {
                    if (requireInitialized && !GpuInitialized(*heap, index, count)) {
                        return E_NOTIMPL;
                    }
                    if (heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                        MaterializeRange(*heap, index, count);
                    }
                    out.ptr = heap->gpuRanges_[1].At(index);
                    if (outVisibleHeap) {
                        *outVisibleHeap = heap->visible_.Get();
                    }
                    return S_OK;
                }
            }
        }
        return E_INVALIDARG;
    }

    ID3D12Resource* AcquireLiveStrideBufferForNativeHeap(ID3D12DescriptorHeap* nativeVisibleHeap) const noexcept
    {
        if (!nativeVisibleHeap || !device_) {
            return nullptr;
        }
        std::shared_lock lock(mutex_);
        for (const Heap* heap : heaps_) {
            if (heap && heap->NativeVisibleHeap() == nativeVisibleHeap) {
                return heap->AcquireLiveStrideBuffer(device_.Get());
            }
        }
        return nullptr;
    }

    // Reserves a persistent contiguous slice inside a shader-visible CBV_SRV_UAV
    // heap's dynamic pool (used by ScarlettTranslatedPageDirectory for SLOT_MEMORY).
    HRESULT AllocateReservedHeapRun(
        ID3D12DescriptorHeap* visibleHeap,
        UINT slotCount,
        D3D12_CPU_DESCRIPTOR_HANDLE& outCpuStart,
        UINT& outIncrement,
        UINT& outBaseSlot,
        ComPtr<IUnknown>& outKeepAlive) const noexcept
    {
        outCpuStart = {};
        outIncrement = 0u;
        outBaseSlot = 0u;
        outKeepAlive.Reset();
        if (!visibleHeap || slotCount < 2u || !device_) {
            return E_INVALIDARG;
        }
        BridgeSharedLockGuard lock(*this);
        const Heap* matchedHeap = nullptr;
        for (const Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
            if (heap && heap->visible_.Get() == visibleHeap) {
                matchedHeap = heap;
                break;
            }
        }
        if (!matchedHeap || !matchedHeap->dynamicPool_ || !matchedHeap->cpuRanges_[2].Valid()) {
            return E_NOTIMPL;
        }
        ComPtr<DynamicTableLease> lease = LeaseDynamicViews(*matchedHeap, slotCount);
        if (!lease || lease->Count() < slotCount) {
            return E_OUTOFMEMORY;
        }
        const UINT baseSlot = lease->BaseIndex();
        const UINT inc = matchedHeap->cpuRanges_[2].increment;
        outCpuStart.ptr = visibleHeap->GetCPUDescriptorHandleForHeapStart().ptr +
            SIZE_T{baseSlot} * inc;
        outIncrement = inc;
        outBaseSlot = baseSlot;
        outKeepAlive = lease;
        return S_OK;
    }

    HRESULT ResolveGpuSlot(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                           ID3D12DescriptorHeap** outVisibleHeap,
                           UINT* outHeapIndex,
                           D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
                           bool requireInitialized = false) const
    {
        out = {};
        if (outVisibleHeap) {
            *outVisibleHeap = nullptr;
        }
        if (outHeapIndex) {
            *outHeapIndex = 0u;
        }
        if (outHeapType) {
            *outHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        }
        if (!count) {
            return E_INVALIDARG;
        }
        BridgeSharedLockGuard lock(*this);
        for (Heap* heap : heaps_) {
            if (!heap->visible_) {
                continue;
            }
            UINT index = 0;
            for (const auto& range : heap->gpuRanges_) {
                if (range.Index(handle, count, index) && index < heap->DirectVisibleCount() &&
                    count <= heap->DirectVisibleCount() - index) {
                    if (requireInitialized && !GpuInitialized(*heap, index, count)) {
                        return E_NOTIMPL;
                    }
                    if (heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                        MaterializeRange(*heap, index, count);
                    }
                    out.ptr = heap->gpuRanges_[1].At(index);
                    if (outVisibleHeap) {
                        *outVisibleHeap = heap->visible_.Get();
                    }
                    if (outHeapIndex) {
                        *outHeapIndex = index;
                    }
                    if (outHeapType) {
                        *outHeapType = heap->type_;
                    }
                    return S_OK;
                }
            }
        }
        return E_INVALIDARG;
    }

    // Resolves a title GPU descriptor table handle for translated Compute/Graphics shaders.
    // Direct-visible tables materialize any deferred staging slots and return with 0 copies
    // and a null lease. Overflow or boundary-straddling CBV_SRV_UAV tables on capped visible
    // heaps (e.g. 1,245,184 logical slots on a 1,000,000-slot host heap) copy into a leased
    // dynamic slice [dynamicBase .. VisibleCount()-2], preserving clamp slot VisibleCount()-1,
    // copying encoded buffer strides into liveStrideMapped_, and returning a fence-retirable
    // DynamicTableLease that scrubs the slice back to NULL descriptors upon release.
    HRESULT ResolveGpuTableForTranslated(UINT64 titleHandle, UINT tableCount,
                                         D3D12_GPU_DESCRIPTOR_HANDLE& outGpu,
                                         ID3D12DescriptorHeap** outVisibleHeap,
                                         UINT* outHeapIndex,
                                         D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
                                         ComPtr<DynamicTableLease>* outLease,
                                         bool requireFullSpan = false,
                                         bool requireCbvSnapshot = false,
                                         std::span<const uint32_t> halfViewRelSlots = {}) const noexcept
    {
        outGpu = {};
        if (outVisibleHeap) {
            *outVisibleHeap = nullptr;
        }
        if (outHeapIndex) {
            *outHeapIndex = 0u;
        }
        if (outHeapType) {
            *outHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        }
        if (outLease) {
            outLease->Reset();
        }
        Heap* matchedHeap = nullptr;
        UINT index = 0u;
        UINT clampedCount = 0u;
        UINT directLimit = 0u;
        const auto recordResolveFailure = [&](const char* reason, HRESULT hr) noexcept -> HRESULT {
            if (hr == E_OUTOFMEMORY) {
                cpuMirrorStats_.resolveOom.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                cpuMirrorStats_.resolveInv.fetch_add(1ull, std::memory_order_relaxed);
            }
            static std::atomic<UINT> s_failLogCount{0u};
            const UINT seq = s_failLogCount.fetch_add(1u, std::memory_order_relaxed);
            const bool logDetail = (seq < 24u);
            const bool logMilestone =
                !logDetail && (seq == 127u || seq == 1023u || seq == 8191u || seq == 32767u);
            if (logDetail || logMilestone) {
                const UINT logCount = matchedHeap ? matchedHeap->LogicalCount() : 0u;
                const bool hasDynPool = (matchedHeap != nullptr && matchedHeap->dynamicPool_ != nullptr);
                const UINT dynFree = hasDynPool
                    ? matchedHeap->dynamicPool_->freeCount.load(std::memory_order_relaxed) : 0u;
                const UINT dynCap = hasDynPool ? matchedHeap->dynamicPool_->capacity : 0u;
                const UINT dynTooLong = hasDynPool
                    ? matchedHeap->dynamicPool_->tooLong.load(std::memory_order_relaxed) : 0u;
                const UINT mirrorOn = (matchedHeap && matchedHeap->mirrorXboxCpu_) ? 1u : 0u;
                const UINT heapTypeVal = matchedHeap ? static_cast<UINT>(matchedHeap->type_) : 99u;
                char buf[384]{};
                std::snprintf(
                    buf, sizeof(buf),
                    "[pc_compat][desc_bridge][resolve_fail #%u] reason=%s hr=0x%08lX handle=0x%llX "
                    "idx=%u req=%u clamp=%u log=%u direct=%u dyn=%u(%u/%u,tl=%u) "
                    "mirror=%u type=%u full=%u cbv=%u outLease=%u oom=%llu inv=%llu\n",
                    seq + 1u,
                    reason ? reason : "unknown",
                    static_cast<unsigned long>(hr),
                    static_cast<unsigned long long>(titleHandle),
                    index, tableCount, clampedCount, logCount, directLimit,
                    hasDynPool ? 1u : 0u, dynFree, dynCap, dynTooLong,
                    mirrorOn, heapTypeVal,
                    requireFullSpan ? 1u : 0u,
                    requireCbvSnapshot ? 1u : 0u,
                    outLease != nullptr ? 1u : 0u,
                    static_cast<unsigned long long>(
                        cpuMirrorStats_.resolveOom.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(
                        cpuMirrorStats_.resolveInv.load(std::memory_order_relaxed)));
                OutputDebugStringA(buf);
            }
            return hr;
        };
        if (titleHandle == 0ull || tableCount == 0u) {
            return recordResolveFailure("null_arg", E_INVALIDARG);
        }
        BridgeSharedLockGuard lock(*this);
        const auto findVisibleHeapInList = [&](const std::vector<Heap*>& list) noexcept {
            for (Heap* heap : list) {
                if (!heap || !heap->visible_) {
                    continue;
                }
                for (const auto& range : heap->gpuRanges_) {
                    if (range.Index(titleHandle, 1u, index)) {
                        matchedHeap = heap;
                        break;
                    }
                }
                if (matchedHeap) {
                    break;
                }
            }
        };
        findVisibleHeapInList(
            heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]);
        if (!matchedHeap) {
            findVisibleHeapInList(
                heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)]);
        }
        if (!matchedHeap || index >= matchedHeap->LogicalCount()) {
            return recordResolveFailure(matchedHeap ? "index_oob" : "no_matching_heap", E_INVALIDARG);
        }
        const UINT logicalRemaining = matchedHeap->LogicalCount() - index;
        // Title root signatures often declare wide bounded tables while the ring buffer
        // allocates only the active suffix right up to LogicalCount() (and sampler heaps
        // allocate 128 logical slots inside a 2048-slot visible heap). Clamp to the
        // remaining logical slots instead of rejecting valid tail tables with E_INVALIDARG.
        clampedCount = (std::min)(tableCount, logicalRemaining);
        directLimit = matchedHeap->DirectVisibleCount();

        const auto returnDirectVisible = [&](UINT directSyncCount,
                                             bool allowPartialDirect = false) noexcept -> HRESULT {
            if (!allowPartialDirect && requireFullSpan && directSyncCount != clampedCount) {
                return recordResolveFailure("direct_partial_oom", E_OUTOFMEMORY);
            }
            if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && directSyncCount > 0u) {
                MaterializeRange(*matchedHeap, index, directSyncCount);
            }
            outGpu.ptr = matchedHeap->gpuRanges_[1].At(index);
            if (outVisibleHeap) {
                *outVisibleHeap = matchedHeap->visible_.Get();
            }
            if (outHeapIndex) {
                *outHeapIndex = index;
            }
            if (outHeapType) {
                *outHeapType = matchedHeap->type_;
            }
            cpuMirrorStats_.resolveDirectInPlace.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        };

        const auto leaseWithProgressiveCap =
            [&](UINT desiredCount, UINT& outLeasedCount, bool allowFullSpanStepDown = false) noexcept
                -> ComPtr<DynamicTableLease> {
            outLeasedCount = 0u;
            if (desiredCount == 0u || !matchedHeap->dynamicPool_) {
                return {};
            }
            const UINT poolCap = matchedHeap->dynamicPool_->capacity;
            const UINT freeSlots = matchedHeap->dynamicPool_->freeCount.load(std::memory_order_relaxed);
            UINT initialCount = desiredCount;
            if (!requireFullSpan) {
                UINT adaptiveMax = 1024u;
                if (freeSlots < poolCap / 2u) {
                    adaptiveMax = 256u;
                }
                if (freeSlots < poolCap / 8u) {
                    adaptiveMax = 64u;
                }
                initialCount = (std::min)(desiredCount, adaptiveMax);
            }
            if (initialCount <= poolCap) {
                if (auto lease = LeaseDynamicViews(*matchedHeap, initialCount)) {
                    outLeasedCount = initialCount;
                    return lease;
                }
            }
            if (!requireFullSpan || allowFullSpanStepDown || desiredCount > poolCap) {
                constexpr std::array<UINT, 6u> kFallbackCaps{1024u, 512u, 256u, 128u, 64u, 32u};
                for (const UINT cap : kFallbackCaps) {
                    if (cap >= initialCount || cap > poolCap) {
                        continue;
                    }
                    if (auto lease = LeaseDynamicViews(*matchedHeap, cap)) {
                        outLeasedCount = cap;
                        return lease;
                    }
                }
            }
            return {};
        };

        struct PreRestagedCbvSlot {
            UINT relIdx = 0u;
            D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
            bool valid = false;
            uint64_t sig = 0ull;
            uint64_t baseSig = 0ull;
        };

        const auto findPreRestagedCbv = [](const PreRestagedCbvSlot* arr, UINT count,
                                           UINT relIdx) noexcept -> const PreRestagedCbvSlot* {
            if (!arr || count == 0u) {
                return nullptr;
            }
            for (UINT k = 0u; k < count; ++k) {
                if (arr[k].relIdx == relIdx) {
                    return &arr[k];
                }
            }
            return nullptr;
        };

        const auto isDirectCbvUpdateSafe = [](uint64_t prevSig,
                                              bool slotNative,
                                              bool slotBound,
                                              uint64_t baseSig,
                                              uint64_t fullCbvSig) noexcept -> bool {
            if (prevSig == fullCbvSig && slotNative) {
                return true;
            }
            if (prevSig == 0ull) {
                return true;
            }
            if ((prevSig & kCbvBaseSigMask) != (baseSig & kCbvBaseSigMask)) {
                // Title wrote a distinct CBV token into this shader-visible slot (for example
                // after its ring buffer wrapped past GPU completion). Updating in-place preserves
                // title-fenced descriptor lifetime without leasing a dynamic slice.
                return true;
            }
            // Same CBV token was published or pre-synced into this slot, but no direct draw or
            // dispatch has bound it yet; safe to materialize the current payload in-place.
            return !slotBound;
        };

        const auto tryPrepareDirectCbvs = [&](const CpuMirrorToken* toks, UINT count, UINT baseRelIdx,
                                              PreRestagedCbvSlot* outBuf, UINT maxBuf,
                                              UINT& ioCount) noexcept -> bool {
            CbvRestageFn fn = nullptr;
            void* ctx = nullptr;
            if (cbvRestageFn_.load(std::memory_order_acquire) != nullptr) {
                std::shared_lock cbvLock(cbvRestageLock_);
                fn = cbvRestageFn_.load(std::memory_order_relaxed);
                ctx = cbvRestageCtx_;
            }
            std::atomic<uint64_t>* const directSigs = matchedHeap->EnsureLastSyncedTokenSigs();
            const UINT directSigCount = directSigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
            for (UINT i = 0u; i < count; ++i) {
                const CpuMirrorToken& tok = toks[i];
                if (tok.magic != kCpuMirrorTokenMagic ||
                    UnpackKind(tok.kindAndGen) != kCpuMirrorKindCbv ||
                    tok.cbv.titleAddr == 0ull) {
                    continue;
                }
                const uint32_t gen = UnpackGen(tok.kindAndGen);
                if (gen == 0u || gen != CbvTokenCheck(tok)) {
                    return false;
                }
                if (!fn || tok.cbv.titleSize == 0u) {
                    const D3D12_CONSTANT_BUFFER_VIEW_DESC fixedDesc{tok.cbv.gpuVa, tok.cbv.alignedSize};
                    if (!IsValidCbvDesc(fixedDesc)) {
                        return false;
                    }
                    continue;
                }
                if (ioCount >= maxBuf) {
                    return false;
                }
                D3D12_CONSTANT_BUFFER_VIEW_DESC refreshed{};
                const bool ok =
                    SUCCEEDED(fn(ctx, tok.cbv.titleAddr, tok.cbv.titleSize, refreshed)) &&
                    IsValidCbvDesc(refreshed);
                if (!ok) {
                    outBuf[ioCount++] = PreRestagedCbvSlot{baseRelIdx + i, refreshed, false, 0ull, 0ull};
                    return false;
                }
                const uint64_t baseSig = ComputeCpuMirrorTokenSig(tok);
                const uint64_t fullCbvSig = ComputeCbvStateSig(tok, refreshed);
                outBuf[ioCount++] =
                    PreRestagedCbvSlot{baseRelIdx + i, refreshed, true, fullCbvSig, baseSig};
                const UINT slot = index + baseRelIdx + i;
                if (!directSigs || slot >= directLimit || slot >= directSigCount) {
                    return false;
                }
                const uint64_t prevSig = directSigs[slot].load(std::memory_order_acquire);
                const bool slotNative =
                    matchedHeap->initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative;
                bool slotBound = matchedHeap->IsDirectCbvSlotBound(slot);
                if (isDirectCbvUpdateSafe(prevSig, slotNative, slotBound, baseSig, fullCbvSig)) {
                    continue;
                }
                if (slotBound && directCbvHasDrainingGen_.load(std::memory_order_acquire)) {
                    RetireCompletedDirectCbvBoundsLocked(/*allowFlip=*/false);
                    slotBound = matchedHeap->IsDirectCbvSlotBound(slot);
                    if (isDirectCbvUpdateSafe(prevSig, slotNative, slotBound, baseSig, fullCbvSig)) {
                        continue;
                    }
                }
                return false;
            }
            return true;
        };

        enum class DirectCbvSyncStatus : uint8_t {
            Unchanged = 0u,
            Synced = 1u,
            Conflict = 2u,
        };

        const auto syncDirectPreRestagedCbv = [&](UINT slot,
                                                  const D3D12_CONSTANT_BUFFER_VIEW_DESC& cbvDesc,
                                                  uint64_t sig,
                                                  uint64_t baseSig) noexcept -> DirectCbvSyncStatus {
            if (slot >= directLimit || matchedHeap->type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                return DirectCbvSyncStatus::Conflict;
            }
            std::atomic<uint64_t>* const sigs = matchedHeap->EnsureLastSyncedTokenSigs();
            if (sigs && slot < matchedHeap->lastSyncedTokenSigCount_ &&
                matchedHeap->initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative &&
                sigs[slot].load(std::memory_order_acquire) == sig) {
                matchedHeap->MarkDirectCbvSlotBound(slot);
                return DirectCbvSyncStatus::Unchanged;
            }
            std::shared_ptr<const NativeView> displacedView;
            {
                std::lock_guard viewLock(matchedHeap->ViewStripe(slot).mutex);
                const uint64_t curSig =
                    (sigs && slot < matchedHeap->lastSyncedTokenSigCount_)
                        ? sigs[slot].load(std::memory_order_acquire)
                        : 0ull;
                const bool curNative =
                    matchedHeap->initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative;
                if (curSig == sig && curNative) {
                    matchedHeap->MarkDirectCbvSlotBound(slot);
                    return DirectCbvSyncStatus::Unchanged;
                }
                const bool curBound = matchedHeap->IsDirectCbvSlotBound(slot);
                if (!sigs || slot >= matchedHeap->lastSyncedTokenSigCount_ ||
                    !isDirectCbvUpdateSafe(curSig, curNative, curBound, baseSig, sig)) {
                    // Another concurrent recording bound a different CBV payload for this same
                    // token in this slot; preserve it and let the caller fall back to a lease.
                    return DirectCbvSyncStatus::Conflict;
                }
                const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = matchedHeap->CpuAt(slot);
                const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(slot))};
                if (dstStaging.ptr != 0u) {
                    device_->CreateConstantBufferView(&cbvDesc, dstStaging);
                    device_->CopyDescriptorsSimple(
                        1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                } else {
                    device_->CreateConstantBufferView(&cbvDesc, dstVis);
                }
                if (matchedHeap->HasRawTwinStaging() || matchedHeap->HasRawTwinSlot(slot)) {
                    WriteRawTwinCbvToHandles(
                        *matchedHeap, &cbvDesc,
                        matchedHeap->RawTwinStagingCpuAt(slot),
                        matchedHeap->RawTwinVisibleCpuAt(slot));
                }
                if (matchedHeap->HasMetaBit(slot) &&
                    matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                    std::unique_lock heapLock(matchedHeap->heapMutex_);
                    if (!matchedHeap->uavShadowSlots_.empty() && matchedHeap->EraseUavShadowLocked(slot)) {
                        matchedHeap->uavShadowCount_.store(
                            static_cast<uint32_t>(matchedHeap->uavShadowSlots_.size()),
                            std::memory_order_release);
                        const bool stillHasMeta =
                            (!matchedHeap->lazyUavSlots_.empty() &&
                             matchedHeap->lazyUavSlots_.find(slot) != matchedHeap->lazyUavSlots_.end()) ||
                            (!matchedHeap->lazySrvSlots_.empty() &&
                             matchedHeap->lazySrvSlots_.find(slot) != matchedHeap->lazySrvSlots_.end());
                        if (!stillHasMeta) {
                            matchedHeap->ClearMetaBit(slot);
                        }
                    }
                }
                displacedView = ResetNativeViewLocked(*matchedHeap, slot);
                matchedHeap->SetEncodedStride(slot, 0u);
                matchedHeap->initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                matchedHeap->StoreLastSyncedTokenSig(slot, sig, /*markCbvBound=*/true);
                cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
            }
            displacedView.reset();
            return DirectCbvSyncStatus::Synced;
        };

        const auto populateMirroredLease = [&](ComPtr<DynamicTableLease>& lease,
                                               UINT leaseCount,
                                               const CpuMirrorToken* preReadTokens,
                                               UINT preReadCount,
                                               const PreRestagedCbvSlot* preRestagedCbvs = nullptr,
                                               UINT preRestagedCbvCount = 0u) noexcept -> HRESULT {
            const UINT dynBase = lease->BaseIndex();
            const UINT slotStride = matchedHeap->cpuRanges_[0].increment;
            bool anyNonZeroStride = false;
            std::array<CpuMirrorToken, 256u> chunkTokens{};
            std::array<uint32_t, 256u> chunkStrides{};
            uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
            ID3D12Resource* strideRes = nullptr;
            std::atomic<uint64_t>* const directSigs =
                matchedHeap->EnsureLastSyncedTokenSigs();
            const UINT directSigCount = directSigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
            cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
            try {
                for (UINT chunkBase = 0u; chunkBase < leaseCount; chunkBase += 256u) {
                    const UINT chunkLen = (std::min)(256u, leaseCount - chunkBase);
                    const CpuMirrorToken* curTokens = nullptr;
                    if (preReadTokens != nullptr && chunkBase == 0u && chunkLen <= preReadCount) {
                        curTokens = preReadTokens;
                    } else {
                        chunkTokens.fill(CpuMirrorToken{});
                        bool chunkReadOk = true;
                        if (slotStride == sizeof(CpuMirrorToken)) {
                            const void* srcPtr = reinterpret_cast<const void*>(
                                static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].At(index + chunkBase)));
                            const SIZE_T copyBytes = SIZE_T{chunkLen} * sizeof(CpuMirrorToken);
                            if (matchedHeap->mirrorRangeValidated_) {
                                std::memcpy(chunkTokens.data(), srcPtr, copyBytes);
                            } else {
                                chunkReadOk = descriptor_bridge_detail::SehCopyMemory(
                                    chunkTokens.data(), srcPtr, copyBytes);
                            }
                        } else {
                            for (UINT i = 0u; i < chunkLen; ++i) {
                                const void* srcPtr = reinterpret_cast<const void*>(
                                    static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].At(index + chunkBase + i)));
                                if (matchedHeap->mirrorRangeValidated_) {
                                    std::memcpy(&chunkTokens[i], srcPtr, sizeof(CpuMirrorToken));
                                } else if (!descriptor_bridge_detail::SehCopyMemory(
                                               &chunkTokens[i], srcPtr, sizeof(CpuMirrorToken))) {
                                    chunkReadOk = false;
                                    break;
                                }
                            }
                        }
                        curTokens = chunkReadOk ? chunkTokens.data() : nullptr;
                    }
                    bool chunkHasNonZeroStride = false;
                    UINT copyRunStartRel = 0u;
                    UINT copyRunLen = 0u;
                    UINT64 chunkSrvHits = 0ull;
                    UINT64 chunkUavHits = 0ull;
                    UINT64 chunkLazyHits = 0ull;
                    const auto flushCopyRun = [&]() noexcept {
                        if (copyRunLen > 0u) {
                            const D3D12_CPU_DESCRIPTOR_HANDLE runDst{
                                static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + copyRunStartRel))};
                            device_->CopyDescriptorsSimple(
                                copyRunLen, runDst, matchedHeap->CpuAt(index + copyRunStartRel),
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            if (matchedHeap->HasRawTwins() && matchedHeap->HasRawTwinStaging() &&
                                matchedHeap->HasRawTwinSlot(dynBase + copyRunStartRel + copyRunLen - 1u)) {
                                device_->CopyDescriptorsSimple(
                                    copyRunLen,
                                    matchedHeap->RawTwinVisibleCpuAt(dynBase + copyRunStartRel),
                                    matchedHeap->RawTwinStagingCpuAt(index + copyRunStartRel),
                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            }
                            copyRunLen = 0u;
                        }
                    };
                    const auto queueStagingCopy = [&](UINT rIdx) noexcept {
                        if (copyRunLen > 0u && (copyRunStartRel + copyRunLen) == rIdx) {
                            ++copyRunLen;
                        } else {
                            flushCopyRun();
                            copyRunStartRel = rIdx;
                            copyRunLen = 1u;
                        }
                    };
                    for (UINT i = 0u; i < chunkLen; ++i) {
                        chunkStrides[i] = 0u;
                        const UINT relIdx = chunkBase + i;
                        const UINT srcSlot = index + relIdx;
                        const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
                            static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + relIdx))};
                        const bool isHalfSlot =
                            !halfViewRelSlots.empty() &&
                            IsRelativeSlotHalfView(halfViewRelSlots, relIdx);
                        if (curTokens != nullptr && curTokens[i].magic == kCpuMirrorTokenMagic) {
                            const bool useStagingCache =
                                !isHalfSlot &&
                                (directSigs != nullptr && srcSlot < directSigCount &&
                                 !IsRestageableCbvToken(curTokens[i]));
                            if (useStagingCache) {
                                const uint64_t sig = ComputeCpuMirrorTokenSig(curTokens[i]);
                                const bool wasAlreadySynced =
                                    (directSigs[srcSlot].load(std::memory_order_acquire) == sig &&
                                     matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) ==
                                         Heap::kSlotStateNative);
                                bool readyInStaging = wasAlreadySynced;
                                if (!readyInStaging) {
                                    flushCopyRun();
                                    (void)SyncDirectMirroredSlot(
                                        *matchedHeap, srcSlot, curTokens[i],
                                        /*allowForceCbvRestage=*/false, sig, 0ull,
                                        /*rematerializeIfUninit=*/true);
                                    readyInStaging =
                                        (directSigs[srcSlot].load(std::memory_order_acquire) == sig &&
                                         matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) ==
                                             Heap::kSlotStateNative);
                                }
                                if (readyInStaging) {
                                    if (matchedHeap->viewStripes_) {
                                        const uint64_t key =
                                            matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                                        if (key != 0ull) {
                                            auto& stripe = matchedHeap->ViewStripe(srcSlot);
                                            std::lock_guard stripeLock(stripe.mutex);
                                            const auto found = stripe.views.find(srcSlot);
                                            if (found != stripe.views.end() && found->second) {
                                                lease->views_.push_back(found->second);
                                            }
                                        }
                                    }
                                    if (matchedHeap->HasMetaBit(srcSlot) &&
                                        matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                                        std::shared_lock heapLock(matchedHeap->heapMutex_);
                                        const auto found = matchedHeap->uavShadowSlots_.find(srcSlot);
                                        if (found != matchedHeap->uavShadowSlots_.end() &&
                                            found->second.shadowResource) {
                                            lease->resources_.push_back(found->second.shadowResource);
                                            if (found->second.sourceNativeResource) {
                                                lease->resources_.push_back(found->second.sourceNativeResource);
                                            }
                                            lease->uavShadows_.push_back(found->second);
                                        }
                                    }
                                    const UINT s = matchedHeap->GetSlotEncodedStride(srcSlot);
                                    chunkStrides[i] = s;
                                    if (s != 0u) {
                                        anyNonZeroStride = true;
                                        chunkHasNonZeroStride = true;
                                    }
                                    queueStagingCopy(relIdx);
                                    if (wasAlreadySynced) {
                                        const uint8_t tokKind = UnpackKind(curTokens[i].kindAndGen);
                                        if (tokKind == kCpuMirrorKindSrv) {
                                            ++chunkSrvHits;
                                        } else if (tokKind == kCpuMirrorKindUav) {
                                            ++chunkUavHits;
                                        } else if (tokKind == kCpuMirrorKindLazySrv ||
                                                   tokKind == kCpuMirrorKindLazyUav ||
                                                   tokKind == kCpuMirrorKindDeferredUmaTex) {
                                            ++chunkLazyHits;
                                        }
                                    }
                                } else {
                                    flushCopyRun();
                                }
                            } else {
                                flushCopyRun();
                                const PreRestagedCbvSlot* preCbv =
                                    (UnpackKind(curTokens[i].kindAndGen) == kCpuMirrorKindCbv)
                                        ? findPreRestagedCbv(preRestagedCbvs, preRestagedCbvCount, relIdx)
                                        : nullptr;
                                if (preCbv != nullptr) {
                                    if (preCbv->valid) {
                                        device_->CreateConstantBufferView(&preCbv->desc, dstVis);
                                        if (matchedHeap->HasRawTwinSlot(dynBase + relIdx)) {
                                            WriteRawTwinCbvToHandles(
                                                *matchedHeap, &preCbv->desc, {},
                                                matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx));
                                        }
                                        cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
                                    } else {
                                        cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                                    }
                                } else {
                                    ComPtr<ID3D12Resource> retainedRes;
                                    ComPtr<ID3D12Resource> retainedCounter;
                                    ComPtr<ID3D12Resource> extraRawShadowRes;
                                    uint32_t encodedStride = 0u;
                                    UavShadowEntry shadowEntry{};
                                    const Heap* rawTwinHeap =
                                        matchedHeap->HasRawTwinSlot(dynBase + relIdx) ? matchedHeap : nullptr;
                                    const D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis =
                                        rawTwinHeap ? matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx)
                                                    : D3D12_CPU_DESCRIPTOR_HANDLE{};
                                    if (MaterializeCpuMirrorTokenIntoSlot(
                                            curTokens[i], dstVis, D3D12_CPU_DESCRIPTOR_HANDLE{},
                                            retainedRes, retainedCounter, encodedStride, &shadowEntry,
                                            nullptr, isHalfSlot,
                                            rawTwinHeap, dstRawVis, D3D12_CPU_DESCRIPTOR_HANDLE{},
                                            &extraRawShadowRes)) {
                                        if (retainedRes) {
                                            lease->resources_.push_back(std::move(retainedRes));
                                        }
                                        if (retainedCounter) {
                                            lease->resources_.push_back(std::move(retainedCounter));
                                        }
                                        if (extraRawShadowRes) {
                                            lease->resources_.push_back(std::move(extraRawShadowRes));
                                        }
                                        if (shadowEntry.shadowResource) {
                                            if (shadowEntry.sourceNativeResource) {
                                                lease->resources_.push_back(shadowEntry.sourceNativeResource);
                                            }
                                            lease->uavShadows_.push_back(std::move(shadowEntry));
                                        }
                                        chunkStrides[i] = encodedStride;
                                        if (encodedStride != 0u) {
                                            anyNonZeroStride = true;
                                            chunkHasNonZeroStride = true;
                                        }
                                    } else {
                                        cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                                    }
                                }
                            }
                        } else if (matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) != 0u) {
                            if (matchedHeap->IsDirty(srcSlot) ||
                                ((matchedHeap->lazySrvCount_.load(std::memory_order_acquire) != 0u ||
                                  matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) &&
                                 matchedHeap->HasMetaBit(srcSlot))) {
                                flushCopyRun();
                                MaterializeRange(*matchedHeap, srcSlot, 1u);
                            }
                            std::shared_ptr<const NativeView> slotNativeView;
                            if (matchedHeap->viewStripes_) {
                                const uint64_t key =
                                    matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                                if (key != 0ull) {
                                    auto& stripe = matchedHeap->ViewStripe(srcSlot);
                                    std::lock_guard stripeLock(stripe.mutex);
                                    const auto found = stripe.views.find(srcSlot);
                                    if (found != stripe.views.end() && found->second) {
                                        slotNativeView = found->second;
                                        lease->views_.push_back(found->second);
                                    }
                                }
                            }
                            if (matchedHeap->HasMetaBit(srcSlot)) {
                                if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                                    std::shared_lock heapLock(matchedHeap->heapMutex_);
                                    const auto found = matchedHeap->uavShadowSlots_.find(srcSlot);
                                    if (found != matchedHeap->uavShadowSlots_.end() && found->second.shadowResource) {
                                        lease->resources_.push_back(found->second.shadowResource);
                                        if (found->second.sourceNativeResource) {
                                            lease->resources_.push_back(found->second.sourceNativeResource);
                                        }
                                        lease->uavShadows_.push_back(found->second);
                                    }
                                }
                                if (matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) {
                                    if (ID3D12Resource* tagBuf =
                                            lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
                                        lease->resources_.emplace_back(tagBuf);
                                    }
                                }
                            }
                            bool reinterpretedNativeHalf = false;
                            UINT s = matchedHeap->GetSlotEncodedStride(srcSlot);
                            if (isHalfSlot && slotNativeView && slotNativeView->resource) {
                                HalfViewReinterpretInfo halfInfo{};
                                if (!slotNativeView->unordered) {
                                    D3D12_SHADER_RESOURCE_VIEW_DESC twinSrv = slotNativeView->srv;
                                    if (TryReinterpretBufferSrvForHalfView(twinSrv, &halfInfo)) {
                                        flushCopyRun();
                                        device_->CreateShaderResourceView(
                                            slotNativeView->resource.Get(), &twinSrv, dstVis);
                                        if (matchedHeap->HasRawTwinSlot(dynBase + relIdx)) {
                                            ComPtr<ID3D12Resource> rawShadowRes;
                                            UavShadowEntry rawShadowEntry{};
                                            WriteRawTwinSrvToHandles(
                                                *matchedHeap, slotNativeView->resource.Get(), &twinSrv, {},
                                                matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx),
                                                &rawShadowRes, &rawShadowEntry);
                                            if (rawShadowRes) {
                                                lease->resources_.push_back(std::move(rawShadowRes));
                                            }
                                            if (rawShadowEntry.shadowResource) {
                                                lease->uavShadows_.push_back(std::move(rawShadowEntry));
                                            }
                                        }
                                        s = halfInfo.encodedStride;
                                        reinterpretedNativeHalf = true;
                                    }
                                } else {
                                    D3D12_UNORDERED_ACCESS_VIEW_DESC twinUav = slotNativeView->uav;
                                    if (TryReinterpretBufferUavForHalfView(twinUav, &halfInfo)) {
                                        flushCopyRun();
                                        device_->CreateUnorderedAccessView(
                                            slotNativeView->resource.Get(),
                                            slotNativeView->counter.Get(), &twinUav, dstVis);
                                        if (matchedHeap->HasRawTwinSlot(dynBase + relIdx)) {
                                            ComPtr<ID3D12Resource> rawShadowRes;
                                            UavShadowEntry rawShadowEntry{};
                                            WriteRawTwinUavToHandles(
                                                *matchedHeap, slotNativeView->resource.Get(), &twinUav, {},
                                                matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx),
                                                &rawShadowRes, &rawShadowEntry);
                                            if (rawShadowRes) {
                                                lease->resources_.push_back(std::move(rawShadowRes));
                                            }
                                            if (rawShadowEntry.shadowResource) {
                                                lease->uavShadows_.push_back(std::move(rawShadowEntry));
                                            }
                                        }
                                        s = halfInfo.encodedStride;
                                        reinterpretedNativeHalf = true;
                                    }
                                }
                            }
                            if (!reinterpretedNativeHalf) {
                                queueStagingCopy(relIdx);
                            }
                            chunkStrides[i] = s;
                            if (s != 0u) {
                                anyNonZeroStride = true;
                                chunkHasNonZeroStride = true;
                            }
                        } else {
                            flushCopyRun();
                            cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                        }
                    }
                    flushCopyRun();
                    if (chunkSrvHits != 0ull) {
                        cpuMirrorStats_.srvMirrored.fetch_add(chunkSrvHits, std::memory_order_relaxed);
                    }
                    if (chunkUavHits != 0ull) {
                        cpuMirrorStats_.uavMirrored.fetch_add(chunkUavHits, std::memory_order_relaxed);
                    }
                    if (chunkLazyHits != 0ull) {
                        cpuMirrorStats_.lazyMirrored.fetch_add(chunkLazyHits, std::memory_order_relaxed);
                    }
                    if (!mapped && chunkHasNonZeroStride) {
                        strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
                        mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
                    }
                    if (mapped) {
                        for (UINT i = 0u; i < chunkLen; ++i) {
                            const UINT dstSlot = dynBase + chunkBase + i;
                            if (dstSlot < Heap::kLiveStrideTableDwords) {
                                mapped[dstSlot] = chunkStrides[i];
                            }
                        }
                    }
                }
            } catch (const std::bad_alloc&) {
                return recordResolveFailure("populate_bad_alloc", E_OUTOFMEMORY);
            }
            if (!mapped && anyNonZeroStride) {
                strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
                mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
            }
            if (mapped) {
                if (!strideRes) {
                    strideRes = matchedHeap->liveStrideBuffer_.Get();
                }
                if (strideRes) {
                    lease->strides_ = strideRes;
                }
            }
            outGpu.ptr = matchedHeap->gpuRanges_[1].At(dynBase);
            if (outVisibleHeap) {
                *outVisibleHeap = matchedHeap->visible_.Get();
            }
            if (outHeapIndex) {
                *outHeapIndex = dynBase;
            }
            if (outHeapType) {
                *outHeapType = matchedHeap->type_;
            }
            *outLease = std::move(lease);
            cpuMirrorStats_.resolveDynLease.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        };

        const auto syncDirectMirroredRange = [&](UINT syncCount,
                                                 const PreRestagedCbvSlot* preRestagedCbvs = nullptr,
                                                 UINT preRestagedCbvCount = 0u,
                                                 bool allowForceCbvRestage = false) noexcept -> bool {
            if (syncCount == 0u || index >= directLimit) {
                return true;
            }
            const UINT slotStride = matchedHeap->cpuRanges_[0].increment;
            const uint8_t* const basePtr = reinterpret_cast<const uint8_t*>(
                static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].base));
            auto* const sigs = matchedHeap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
            const UINT sigCount = sigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
            auto* const nzBits = matchedHeap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
            const UINT nzWords = nzBits ? matchedHeap->lastSyncedTokenNonZeroWords_ : 0u;
            const bool validated = matchedHeap->mirrorRangeValidated_;
            bool anySynced = false;
            if (!validated && slotStride == sizeof(CpuMirrorToken)) {
                std::array<CpuMirrorToken, 128u> chunk{};
                for (UINT off = 0u; off < syncCount; off += 128u) {
                    const UINT chunkLen = (std::min)(128u, syncCount - off);
                    if (!descriptor_bridge_detail::SehCopyMemory(
                            chunk.data(),
                            basePtr + SIZE_T{index + off} * slotStride,
                            SIZE_T{chunkLen} * sizeof(CpuMirrorToken))) {
                        break;
                    }
                    for (UINT i = 0u; i < chunkLen; ++i) {
                        const UINT slot = index + off + i;
                        const bool isTok = (chunk[i].magic == kCpuMirrorTokenMagic);
                        if (!isTok) {
                            const UINT w = slot >> 6u;
                            if (nzBits && w < nzWords &&
                                (nzBits[w].load(std::memory_order_acquire) & (uint64_t{1} << (slot & 63u))) == 0ull) {
                                continue;
                            }
                            if (!sigs || slot >= sigCount || sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                                continue;
                            }
                            if (SyncDirectMirroredSlot(*matchedHeap, slot, chunk[i], false, 0ull)) {
                                anySynced = true;
                            }
                            continue;
                        }
                        const uint64_t sig = ComputeCpuMirrorTokenSig(chunk[i]);
                        if (const PreRestagedCbvSlot* preCbv =
                                findPreRestagedCbv(preRestagedCbvs, preRestagedCbvCount, off + i)) {
                            const uint64_t cbvSig = (preCbv->sig != 0ull) ? preCbv->sig : sig;
                            const uint64_t cbvBaseSig = (preCbv->baseSig != 0ull) ? preCbv->baseSig : sig;
                            if (preCbv->valid) {
                                const DirectCbvSyncStatus st =
                                    syncDirectPreRestagedCbv(slot, preCbv->desc, cbvSig, cbvBaseSig);
                                if (st == DirectCbvSyncStatus::Conflict) {
                                    if (anySynced) {
                                        cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
                                    }
                                    return false;
                                }
                                if (st == DirectCbvSyncStatus::Synced) {
                                    anySynced = true;
                                }
                            }
                            continue;
                        }
                        const bool forceRestage =
                            allowForceCbvRestage && IsRestageableCbvToken(chunk[i]);
                        const bool slotNative =
                            !requireFullSpan ||
                            matchedHeap->initialized_[slot].load(std::memory_order_acquire) ==
                                Heap::kSlotStateNative;
                        if (!forceRestage && slotNative && sigs && slot < sigCount) {
                            const uint64_t curSig = sigs[slot].load(std::memory_order_acquire);
                            if (curSig == sig ||
                                (UnpackKind(chunk[i].kindAndGen) == kCpuMirrorKindCbv &&
                                 curSig != 0ull && curSig != ComputeFailedTokenSig(sig) &&
                                 (curSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask))) {
                                continue;
                            }
                        }
                        if (SyncDirectMirroredSlot(
                                *matchedHeap, slot, chunk[i], forceRestage, sig, 0ull,
                                /*rematerializeIfUninit=*/requireFullSpan)) {
                            anySynced = true;
                        }
                    }
                }
                if (anySynced) {
                    cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
                }
                return true;
            }
            for (UINT i = 0u; i < syncCount; ++i) {
                const UINT slot = index + i;
                const uint8_t* const srcPtr = basePtr + SIZE_T{slot} * slotStride;
                uint32_t magic = 0u;
                if (validated) {
                    std::memcpy(&magic, srcPtr, sizeof(magic));
                } else if (!descriptor_bridge_detail::SehCopyMemory(&magic, srcPtr, sizeof(magic))) {
                    break;
                }
                if (magic != kCpuMirrorTokenMagic) {
                    const UINT w = slot >> 6u;
                    if (nzBits && w < nzWords &&
                        (nzBits[w].load(std::memory_order_acquire) & (uint64_t{1} << (slot & 63u))) == 0ull) {
                        continue;
                    }
                    if (!sigs || slot >= sigCount || sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                        continue;
                    }
                    CpuMirrorToken emptyTok{};
                    if (SyncDirectMirroredSlot(*matchedHeap, slot, emptyTok, false, 0ull)) {
                        anySynced = true;
                    }
                    continue;
                }
                CpuMirrorToken tok{};
                if (validated) {
                    std::memcpy(&tok, srcPtr, sizeof(CpuMirrorToken));
                } else if (!descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(CpuMirrorToken))) {
                    break;
                }
                const uint64_t sig = ComputeCpuMirrorTokenSig(tok);
                if (const PreRestagedCbvSlot* preCbv =
                        findPreRestagedCbv(preRestagedCbvs, preRestagedCbvCount, i)) {
                    const uint64_t cbvSig = (preCbv->sig != 0ull) ? preCbv->sig : sig;
                    const uint64_t cbvBaseSig = (preCbv->baseSig != 0ull) ? preCbv->baseSig : sig;
                    if (preCbv->valid) {
                        const DirectCbvSyncStatus st =
                            syncDirectPreRestagedCbv(slot, preCbv->desc, cbvSig, cbvBaseSig);
                        if (st == DirectCbvSyncStatus::Conflict) {
                            if (anySynced) {
                                cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
                            }
                            return false;
                        }
                        if (st == DirectCbvSyncStatus::Synced) {
                            anySynced = true;
                        }
                    }
                    continue;
                }
                const bool forceRestage =
                    allowForceCbvRestage && IsRestageableCbvToken(tok);
                const bool slotNative =
                    !requireFullSpan ||
                    matchedHeap->initialized_[slot].load(std::memory_order_acquire) ==
                        Heap::kSlotStateNative;
                if (!forceRestage && slotNative && sigs && slot < sigCount) {
                    const uint64_t curSig = sigs[slot].load(std::memory_order_acquire);
                    if (curSig == sig ||
                        (UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv &&
                         curSig != 0ull && curSig != ComputeFailedTokenSig(sig) &&
                         (curSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask))) {
                        continue;
                    }
                }
                if (SyncDirectMirroredSlot(
                        *matchedHeap, slot, tok, forceRestage, sig, 0ull,
                        /*rematerializeIfUninit=*/requireFullSpan)) {
                    anySynced = true;
                }
            }
            if (anySynced) {
                cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
            }
            return true;
        };

        if (!halfViewRelSlots.empty() &&
            matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            const bool useMirror =
                cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
                matchedHeap->mirrorXboxCpu_ &&
                matchedHeap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken);
            const UINT mirrorSlotStride = matchedHeap->cpuRanges_[0].increment;
            CpuMirrorRecordStore* const mirrorStore =
                useMirror ? cpuMirrorStorePtr_.load(std::memory_order_acquire) : nullptr;
            bool needsHalfViewLease = false;
            UINT requiredHalfLeaseSpan = clampedCount;
            for (const uint32_t relIdx : halfViewRelSlots) {
                if (relIdx >= logicalRemaining) {
                    continue;
                }
                const UINT srcSlot = index + relIdx;
                bool slotNeedsTwin = false;
                if (useMirror && srcSlot < matchedHeap->cpuRanges_[0].count) {
                    CpuMirrorToken tok{};
                    const void* srcPtr = reinterpret_cast<const void*>(
                        static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].At(srcSlot)));
                    const bool tokReadOk = matchedHeap->mirrorRangeValidated_
                        ? (std::memcpy(&tok, srcPtr, sizeof(tok)), true)
                        : descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(tok));
                    if (tokReadOk && tok.magic == kCpuMirrorTokenMagic) {
                        CpuMirrorToken effTok = tok;
                        bool tokValid = true;
                        if (IsPendingRawToken(tok)) {
                            tokValid = ResolvePendingRawToken(tok, true, effTok, nullptr) &&
                                       effTok.magic == kCpuMirrorTokenMagic;
                        }
                        if (tokValid && mirrorStore) {
                            const uint8_t kind = UnpackKind(effTok.kindAndGen);
                            const uint32_t gen = UnpackGen(effTok.kindAndGen);
                            if (gen != 0u &&
                                (kind == kCpuMirrorKindSrv || kind == kCpuMirrorKindUav ||
                                 kind == kCpuMirrorKindLazySrv || kind == kCpuMirrorKindLazyUav)) {
                                const auto rec = mirrorStore->Lookup(effTok.view.recordId, gen);
                                if (rec && rec->kind == kind && !rec->useDefaultDesc) {
                                    if (kind == kCpuMirrorKindSrv || kind == kCpuMirrorKindLazySrv) {
                                        D3D12_SHADER_RESOURCE_VIEW_DESC probeSrv = rec->srv;
                                        slotNeedsTwin = TryReinterpretBufferSrvForHalfView(probeSrv);
                                    } else {
                                        D3D12_UNORDERED_ACCESS_VIEW_DESC probeUav = rec->uav;
                                        slotNeedsTwin = TryReinterpretBufferUavForHalfView(probeUav);
                                    }
                                }
                            }
                        }
                    }
                }
                if (!slotNeedsTwin && matchedHeap->viewStripes_) {
                    const uint64_t key =
                        matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                    if (key != 0ull) {
                        auto& stripe = matchedHeap->ViewStripe(srcSlot);
                        std::lock_guard stripeLock(stripe.mutex);
                        const auto found = stripe.views.find(srcSlot);
                        if (found != stripe.views.end() && found->second && found->second->resource) {
                            if (!found->second->unordered) {
                                D3D12_SHADER_RESOURCE_VIEW_DESC probeSrv = found->second->srv;
                                slotNeedsTwin = TryReinterpretBufferSrvForHalfView(probeSrv);
                            } else {
                                D3D12_UNORDERED_ACCESS_VIEW_DESC probeUav = found->second->uav;
                                slotNeedsTwin = TryReinterpretBufferUavForHalfView(probeUav);
                            }
                        }
                    }
                }
                if (slotNeedsTwin) {
                    needsHalfViewLease = true;
                    if (relIdx + 1u > requiredHalfLeaseSpan) {
                        requiredHalfLeaseSpan = (std::min)(logicalRemaining, relIdx + 1u);
                    }
                }
            }
            if (needsHalfViewLease) {
                if (!matchedHeap->dynamicPool_ || !outLease) {
                    return recordResolveFailure("half_view_no_lease", E_OUTOFMEMORY);
                }
                if (requiredHalfLeaseSpan > matchedHeap->dynamicPool_->capacity) {
                    return recordResolveFailure("half_view_span_too_large", E_OUTOFMEMORY);
                }
                ComPtr<DynamicTableLease> halfLease =
                    LeaseDynamicViews(*matchedHeap, requiredHalfLeaseSpan);
                if (!halfLease) {
                    return recordResolveFailure("half_view_lease_oom", E_OUTOFMEMORY);
                }
                if (useMirror && mirrorSlotStride >= sizeof(CpuMirrorToken)) {
                    return populateMirroredLease(halfLease, requiredHalfLeaseSpan, nullptr, 0u);
                }
                MaterializeRange(*matchedHeap, index, requiredHalfLeaseSpan);
                const UINT dynBase = halfLease->BaseIndex();
                const D3D12_CPU_DESCRIPTOR_HANDLE dstVisBase{
                    static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase))};
                device_->CopyDescriptorsSimple(
                    requiredHalfLeaseSpan, dstVisBase, matchedHeap->CpuAt(index),
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                if (matchedHeap->HasRawTwins() && matchedHeap->HasRawTwinStaging() &&
                    matchedHeap->HasRawTwinSlot(dynBase + requiredHalfLeaseSpan - 1u)) {
                    device_->CopyDescriptorsSimple(
                        requiredHalfLeaseSpan,
                        matchedHeap->RawTwinVisibleCpuAt(dynBase),
                        matchedHeap->RawTwinStagingCpuAt(index),
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                }
                bool anyNonZeroStride = false;
                std::vector<uint32_t> leaseStrides;
                try {
                    leaseStrides.resize(requiredHalfLeaseSpan, 0u);
                    for (UINT i = 0u; i < requiredHalfLeaseSpan; ++i) {
                        const UINT srcSlot = index + i;
                        std::shared_ptr<const NativeView> slotView;
                        if (matchedHeap->viewStripes_) {
                            const uint64_t key =
                                matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                            if (key != 0ull) {
                                auto& stripe = matchedHeap->ViewStripe(srcSlot);
                                std::lock_guard stripeLock(stripe.mutex);
                                const auto found = stripe.views.find(srcSlot);
                                if (found != stripe.views.end() && found->second) {
                                    slotView = found->second;
                                    halfLease->views_.push_back(found->second);
                                }
                            }
                        }
                        UINT strideVal = matchedHeap->GetSlotEncodedStride(srcSlot);
                        if (IsRelativeSlotHalfView(halfViewRelSlots, i) &&
                            slotView && slotView->resource) {
                            const D3D12_CPU_DESCRIPTOR_HANDLE dstSlot{
                                static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + i))};
                            HalfViewReinterpretInfo halfInfo{};
                            if (!slotView->unordered) {
                                D3D12_SHADER_RESOURCE_VIEW_DESC twinSrv = slotView->srv;
                                if (TryReinterpretBufferSrvForHalfView(twinSrv, &halfInfo)) {
                                    device_->CreateShaderResourceView(
                                        slotView->resource.Get(), &twinSrv, dstSlot);
                                    if (matchedHeap->HasRawTwinSlot(dynBase + i)) {
                                        ComPtr<ID3D12Resource> rawShadowRes;
                                        UavShadowEntry rawShadowEntry{};
                                        WriteRawTwinSrvToHandles(
                                            *matchedHeap, slotView->resource.Get(), &twinSrv, {},
                                            matchedHeap->RawTwinVisibleCpuAt(dynBase + i),
                                            &rawShadowRes, &rawShadowEntry);
                                        if (rawShadowRes) {
                                            halfLease->resources_.push_back(std::move(rawShadowRes));
                                        }
                                        if (rawShadowEntry.shadowResource) {
                                            halfLease->uavShadows_.push_back(std::move(rawShadowEntry));
                                        }
                                    }
                                    strideVal = halfInfo.encodedStride;
                                }
                            } else {
                                D3D12_UNORDERED_ACCESS_VIEW_DESC twinUav = slotView->uav;
                                if (TryReinterpretBufferUavForHalfView(twinUav, &halfInfo)) {
                                    device_->CreateUnorderedAccessView(
                                        slotView->resource.Get(), slotView->counter.Get(),
                                        &twinUav, dstSlot);
                                    if (matchedHeap->HasRawTwinSlot(dynBase + i)) {
                                        ComPtr<ID3D12Resource> rawShadowRes;
                                        UavShadowEntry rawShadowEntry{};
                                        WriteRawTwinUavToHandles(
                                            *matchedHeap, slotView->resource.Get(), &twinUav, {},
                                            matchedHeap->RawTwinVisibleCpuAt(dynBase + i),
                                            &rawShadowRes, &rawShadowEntry);
                                        if (rawShadowRes) {
                                            halfLease->resources_.push_back(std::move(rawShadowRes));
                                        }
                                        if (rawShadowEntry.shadowResource) {
                                            halfLease->uavShadows_.push_back(std::move(rawShadowEntry));
                                        }
                                    }
                                    strideVal = halfInfo.encodedStride;
                                }
                            }
                        }
                        leaseStrides[i] = strideVal;
                        if (strideVal != 0u) {
                            anyNonZeroStride = true;
                        }
                    }
                    if (matchedHeap->HasAnyMetaBitInRange(index, requiredHalfLeaseSpan)) {
                        if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                            std::shared_lock heapLock(matchedHeap->heapMutex_);
                            for (UINT i = 0u; i < requiredHalfLeaseSpan; ++i) {
                                const UINT srcSlot = index + i;
                                if (!matchedHeap->HasMetaBit(srcSlot)) {
                                    continue;
                                }
                                const auto found = matchedHeap->uavShadowSlots_.find(srcSlot);
                                if (found != matchedHeap->uavShadowSlots_.end() &&
                                    found->second.shadowResource) {
                                    halfLease->resources_.push_back(found->second.shadowResource);
                                    if (found->second.sourceNativeResource) {
                                        halfLease->resources_.push_back(found->second.sourceNativeResource);
                                    }
                                    halfLease->uavShadows_.push_back(found->second);
                                }
                            }
                        }
                        if (matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) {
                            if (ID3D12Resource* tagBuf =
                                    lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
                                halfLease->resources_.emplace_back(tagBuf);
                            }
                        }
                    }
                } catch (const std::bad_alloc&) {
                    return recordResolveFailure("half_view_bad_alloc", E_OUTOFMEMORY);
                }
                uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
                ID3D12Resource* strideRes = nullptr;
                if (!mapped && anyNonZeroStride) {
                    strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
                    mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
                }
                if (mapped) {
                    for (UINT i = 0u; i < requiredHalfLeaseSpan; ++i) {
                        const UINT dstSlot = dynBase + i;
                        if (dstSlot < Heap::kLiveStrideTableDwords) {
                            mapped[dstSlot] = leaseStrides[i];
                        }
                    }
                    if (!strideRes) {
                        strideRes = matchedHeap->liveStrideBuffer_.Get();
                    }
                    if (strideRes) {
                        halfLease->strides_ = strideRes;
                    }
                }
                outGpu.ptr = matchedHeap->gpuRanges_[1].At(dynBase);
                if (outVisibleHeap) {
                    *outVisibleHeap = matchedHeap->visible_.Get();
                }
                if (outHeapIndex) {
                    *outHeapIndex = dynBase;
                }
                if (outHeapType) {
                    *outHeapType = matchedHeap->type_;
                }
                *outLease = std::move(halfLease);
                cpuMirrorStats_.resolveDynLease.fetch_add(1ull, std::memory_order_relaxed);
                return S_OK;
            }
        }

        if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
            matchedHeap->mirrorXboxCpu_ &&
            matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            matchedHeap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
            const UINT slotStride = matchedHeap->cpuRanges_[0].increment;
            if (requireCbvSnapshot && (clampedCount > 256u || !matchedHeap->dynamicPool_ || !outLease)) {
                if (!matchedHeap->dynamicPool_ || !outLease) {
                    if (index < directLimit) {
                        const UINT syncCount = (std::min)(clampedCount, directLimit - index);
                        (void)syncDirectMirroredRange(
                            syncCount, nullptr, 0u, /*allowForceCbvRestage=*/true);
                        return returnDirectVisible(syncCount, /*allowPartialDirect=*/true);
                    }
                    return recordResolveFailure("cbv_no_dynpool_overflow", E_OUTOFMEMORY);
                }
                const bool canWideDirectCheck =
                    (requireFullSpan && clampedCount <= 4096u &&
                     index < directLimit && clampedCount <= directLimit - index);
                if (canWideDirectCheck ||
                    (clampedCount <= 1024u && (requireFullSpan || index >= directLimit))) {
                    bool wideNeedsLease = (index >= directLimit || clampedCount > directLimit - index);
                    std::array<PreRestagedCbvSlot, 64u> widePreCbvs{};
                    UINT widePreCbvCount = 0u;
                    if (!wideNeedsLease) {
                        std::array<CpuMirrorToken, 256u> scanChunk{};
                        bool scanOk = true;
                        for (UINT off = 0u; off < clampedCount && !wideNeedsLease; off += 256u) {
                            const UINT n = (std::min)(256u, clampedCount - off);
                            if (slotStride == sizeof(CpuMirrorToken)) {
                                const void* srcPtr = reinterpret_cast<const void*>(
                                    static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].At(index + off)));
                                const SIZE_T copyBytes = SIZE_T{n} * sizeof(CpuMirrorToken);
                                if (matchedHeap->mirrorRangeValidated_) {
                                    std::memcpy(scanChunk.data(), srcPtr, copyBytes);
                                } else if (!descriptor_bridge_detail::SehCopyMemory(
                                               scanChunk.data(), srcPtr, copyBytes)) {
                                    scanOk = false;
                                    break;
                                }
                            } else {
                                for (UINT i = 0u; i < n; ++i) {
                                    const void* srcPtr = reinterpret_cast<const void*>(
                                        static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].At(index + off + i)));
                                    if (matchedHeap->mirrorRangeValidated_) {
                                        std::memcpy(&scanChunk[i], srcPtr, sizeof(CpuMirrorToken));
                                    } else if (!descriptor_bridge_detail::SehCopyMemory(
                                                   &scanChunk[i], srcPtr, sizeof(CpuMirrorToken))) {
                                        scanOk = false;
                                        break;
                                    }
                                }
                                if (!scanOk) {
                                    break;
                                }
                            }
                            if (!tryPrepareDirectCbvs(
                                    scanChunk.data(), n, off,
                                    widePreCbvs.data(), static_cast<UINT>(widePreCbvs.size()),
                                    widePreCbvCount)) {
                                wideNeedsLease = true;
                            }
                        }
                        if (scanOk && !wideNeedsLease) {
                            if (syncDirectMirroredRange(
                                    clampedCount, widePreCbvs.data(), widePreCbvCount,
                                    /*allowForceCbvRestage=*/false)) {
                                return returnDirectVisible(clampedCount);
                            }
                            wideNeedsLease = true;
                        }
                        if (!scanOk) {
                            wideNeedsLease = true;
                        }
                    }
                    if (clampedCount <= matchedHeap->dynamicPool_->capacity) {
                        if (auto lease = LeaseDynamicViews(*matchedHeap, clampedCount)) {
                            return populateMirroredLease(
                                lease, clampedCount, nullptr, 0u, widePreCbvs.data(), widePreCbvCount);
                        }
                    }
                }
                if (index < directLimit) {
                    const UINT syncCount = (std::min)(clampedCount, directLimit - index);
                    std::array<PreRestagedCbvSlot, 64u> peekPreCbvs{};
                    UINT peekPreCbvCount = 0u;
                    std::array<CpuMirrorToken, 64u> peekTokens{};
                    UINT peekTokenCount = 0u;
                    UINT peekLastValidSpan = 0u;
                    bool peekTokensValid = false;
                    if (index > 0u && !requireFullSpan) {
                        const UINT availMirror =
                            (index < matchedHeap->cpuRanges_[0].count)
                                ? (matchedHeap->cpuRanges_[0].count - index)
                                : 0u;
                        const UINT peekCount = (std::min)((std::min)(clampedCount, availMirror), 64u);
                        if (peekCount > 0u) {
                            bool peekOk = true;
                            if (slotStride == sizeof(CpuMirrorToken)) {
                                const void* srcPtr = reinterpret_cast<const void*>(
                                    static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].At(index)));
                                const SIZE_T copyBytes = SIZE_T{peekCount} * sizeof(CpuMirrorToken);
                                if (matchedHeap->mirrorRangeValidated_) {
                                    std::memcpy(peekTokens.data(), srcPtr, copyBytes);
                                } else {
                                    peekOk = descriptor_bridge_detail::SehCopyMemory(
                                        peekTokens.data(), srcPtr, copyBytes);
                                }
                            } else {
                                for (UINT i = 0u; i < peekCount; ++i) {
                                    const void* srcPtr = reinterpret_cast<const void*>(
                                        static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].At(index + i)));
                                    if (matchedHeap->mirrorRangeValidated_) {
                                        std::memcpy(&peekTokens[i], srcPtr, sizeof(CpuMirrorToken));
                                    } else if (!descriptor_bridge_detail::SehCopyMemory(
                                                   &peekTokens[i], srcPtr, sizeof(CpuMirrorToken))) {
                                        peekOk = false;
                                        break;
                                    }
                                }
                            }
                            if (peekOk) {
                                peekTokenCount = peekCount;
                                peekTokensValid = true;
                                bool hasRestageableCbv = false;
                                UINT lastValidPeekSlot = 0u;
                                for (UINT i = 0u; i < peekCount; ++i) {
                                    if (peekTokens[i].magic == kCpuMirrorTokenMagic) {
                                        lastValidPeekSlot = i;
                                        if (UnpackKind(peekTokens[i].kindAndGen) == kCpuMirrorKindCbv &&
                                            peekTokens[i].cbv.titleAddr != 0ull) {
                                            hasRestageableCbv = true;
                                        }
                                    }
                                }
                                peekLastValidSpan = lastValidPeekSlot + 1u;
                                if (hasRestageableCbv) {
                                    const bool peekDirectSafe =
                                        (peekCount <= directLimit - index) &&
                                        tryPrepareDirectCbvs(
                                            peekTokens.data(), peekCount, 0u,
                                            peekPreCbvs.data(), static_cast<UINT>(peekPreCbvs.size()),
                                            peekPreCbvCount);
                                    if (!peekDirectSafe) {
                                        const UINT boundedCbvSpan = (std::min)(clampedCount, lastValidPeekSlot + 1u);
                                        UINT leasedCount = 0u;
                                        ComPtr<DynamicTableLease> lease =
                                            leaseWithProgressiveCap(boundedCbvSpan, leasedCount);
                                        if (lease && leasedCount > 0u) {
                                            return populateMirroredLease(
                                                lease, leasedCount, peekTokens.data(), peekCount,
                                                peekPreCbvs.data(), peekPreCbvCount);
                                        }
                                    }
                                }
                            }
                        }
                    }
                    const UINT poolCap = matchedHeap->dynamicPool_->capacity;
                    if (clampedCount > 1024u && clampedCount <= poolCap &&
                        requireFullSpan && clampedCount > directLimit - index && syncCount < 64u) {
                        if (auto lease = LeaseDynamicViews(*matchedHeap, clampedCount)) {
                            return populateMirroredLease(lease, clampedCount, nullptr, 0u);
                        }
                    }
                    if (!syncDirectMirroredRange(
                            syncCount, peekPreCbvs.data(), peekPreCbvCount,
                            /*allowForceCbvRestage=*/false)) {
                        const UINT conflictSpan = requireFullSpan
                            ? clampedCount
                            : (std::min)(clampedCount, peekLastValidSpan > 0u ? peekLastValidSpan : 64u);
                        UINT leasedCount = 0u;
                        ComPtr<DynamicTableLease> lease =
                            leaseWithProgressiveCap(conflictSpan, leasedCount);
                        if (lease && leasedCount > 0u) {
                            return populateMirroredLease(
                                lease, leasedCount,
                                peekTokensValid ? peekTokens.data() : nullptr,
                                peekTokensValid ? peekTokenCount : 0u,
                                peekPreCbvs.data(), peekPreCbvCount);
                        }
                    }
                    if (clampedCount <= directLimit - index || !requireFullSpan ||
                        clampedCount > poolCap || syncCount >= 64u) {
                        return returnDirectVisible(syncCount, /*allowPartialDirect=*/true);
                    }
                    return recordResolveFailure("cbv_wide_straddle_oom", E_OUTOFMEMORY);
                }
                UINT leasedCount = 0u;
                ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(
                    clampedCount, leasedCount, /*allowFullSpanStepDown=*/(clampedCount > 1024u));
                if (lease && leasedCount > 0u) {
                    return populateMirroredLease(lease, leasedCount, nullptr, 0u);
                }
                return recordResolveFailure("cbv_wide_overflow_oom", E_OUTOFMEMORY);
            }
            if (clampedCount <= 256u && matchedHeap->dynamicPool_ != nullptr && outLease != nullptr) {
                std::array<CpuMirrorToken, 256u> tokens{};
                bool readOk = true;
                if (slotStride == sizeof(CpuMirrorToken)) {
                    const void* srcPtr = reinterpret_cast<const void*>(
                        static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].At(index)));
                    const SIZE_T copyBytes = SIZE_T{clampedCount} * sizeof(CpuMirrorToken);
                    if (matchedHeap->mirrorRangeValidated_) {
                        std::memcpy(tokens.data(), srcPtr, copyBytes);
                    } else {
                        readOk = descriptor_bridge_detail::SehCopyMemory(tokens.data(), srcPtr, copyBytes);
                    }
                } else {
                    for (UINT i = 0u; i < clampedCount; ++i) {
                        const void* srcPtr = reinterpret_cast<const void*>(
                            static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].At(index + i)));
                        if (matchedHeap->mirrorRangeValidated_) {
                            std::memcpy(&tokens[i], srcPtr, sizeof(CpuMirrorToken));
                        } else if (!descriptor_bridge_detail::SehCopyMemory(&tokens[i], srcPtr, sizeof(CpuMirrorToken))) {
                            readOk = false;
                            break;
                        }
                    }
                }
                if (readOk) {
                    bool hasAnyToken = false;
                    bool hasCbvToken = false;
                    for (UINT i = 0u; i < clampedCount; ++i) {
                        if (tokens[i].magic == kCpuMirrorTokenMagic) {
                            hasAnyToken = true;
                            if (UnpackKind(tokens[i].kindAndGen) == kCpuMirrorKindCbv &&
                                tokens[i].cbv.titleAddr != 0ull) {
                                hasCbvToken = true;
                                break;
                            }
                        }
                    }
                    const bool overflowsDirect = (index >= directLimit || clampedCount > directLimit - index);
                    const bool needCbvCheck = hasCbvToken && !(requireFullSpan && !requireCbvSnapshot);
                    std::array<PreRestagedCbvSlot, 64u> smallPreCbvs{};
                    UINT smallPreCbvCount = 0u;
                    bool needsDynamicLease = overflowsDirect;
                    if (!needsDynamicLease && needCbvCheck) {
                        needsDynamicLease = !tryPrepareDirectCbvs(
                            tokens.data(), clampedCount, 0u,
                            smallPreCbvs.data(), static_cast<UINT>(smallPreCbvs.size()),
                            smallPreCbvCount);
                    }
                    // Only lease a dynamic snapshot slice when the table overflows directLimit
                    // or contains a CBV whose staged contents diverged from CreateConstantBufferView.
                    // Tables inside [0 .. directLimit) with unchanged CBVs stay 1:1 direct-visible.
                    if (needsDynamicLease) {
                        ComPtr<DynamicTableLease> lease = LeaseDynamicViews(*matchedHeap, clampedCount);
                        if (lease) {
                            return populateMirroredLease(
                                lease, clampedCount, tokens.data(), clampedCount,
                                smallPreCbvs.data(), smallPreCbvCount);
                        }
                        // Dynamic pool temporarily exhausted: fall back to direct-visible in-place sync
                        // (with forced CBV restaging when needed) whenever the table starts inside
                        // [0 .. directLimit) instead of dropping the draw/dispatch.
                        if (index < directLimit) {
                            const UINT directSync = (std::min)(clampedCount, directLimit - index);
                            if (requireFullSpan && directSync != clampedCount) {
                                return recordResolveFailure("small_straddle_oom", E_OUTOFMEMORY);
                            }
                            const bool needCbvRestage = needCbvCheck;
                            auto* const sigs = matchedHeap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
                            const UINT sigCount = sigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
                            auto* const nzBits = matchedHeap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
                            const UINT nzWords = nzBits ? matchedHeap->lastSyncedTokenNonZeroWords_ : 0u;
                            bool anySynced = false;
                            for (UINT i = 0u; i < directSync; ++i) {
                                const UINT slot = index + i;
                                if (tokens[i].magic == kCpuMirrorTokenMagic) {
                                    const uint64_t sig = ComputeCpuMirrorTokenSig(tokens[i]);
                                    const bool forceRestage = needCbvRestage && IsRestageableCbvToken(tokens[i]);
                                    if (!forceRestage && sigs && slot < sigCount) {
                                        const uint64_t curSig = sigs[slot].load(std::memory_order_acquire);
                                        if (curSig == sig ||
                                            (UnpackKind(tokens[i].kindAndGen) == kCpuMirrorKindCbv &&
                                             curSig != 0ull && curSig != ComputeFailedTokenSig(sig) &&
                                             (curSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask))) {
                                            continue;
                                        }
                                    }
                                    if (SyncDirectMirroredSlot(
                                            *matchedHeap, slot, tokens[i],
                                            /*allowForceCbvRestage=*/forceRestage, sig)) {
                                        anySynced = true;
                                    }
                                } else {
                                    const UINT w = slot >> 6u;
                                    if (nzBits && w < nzWords &&
                                        (nzBits[w].load(std::memory_order_acquire) & (uint64_t{1} << (slot & 63u))) == 0ull) {
                                        continue;
                                    }
                                    if (sigs && slot < sigCount &&
                                        sigs[slot].load(std::memory_order_acquire) != 0ull) {
                                        if (SyncDirectMirroredSlot(
                                                *matchedHeap, slot, tokens[i],
                                                /*allowForceCbvRestage=*/false, 0ull)) {
                                            anySynced = true;
                                        }
                                    }
                                }
                            }
                            if (anySynced) {
                                cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
                            }
                            return returnDirectVisible(directSync, /*allowPartialDirect=*/true);
                        }
                        if (!requireFullSpan && clampedCount > 32u) {
                            UINT leasedCount = 0u;
                            ComPtr<DynamicTableLease> stepLease =
                                leaseWithProgressiveCap(clampedCount, leasedCount);
                            if (stepLease && leasedCount > 0u) {
                                return populateMirroredLease(
                                    stepLease, leasedCount, tokens.data(), clampedCount,
                                    smallPreCbvs.data(), smallPreCbvCount);
                            }
                        }
                        return recordResolveFailure(
                            hasCbvToken ? "small_cbv_overflow_oom" : "small_overflow_oom",
                            E_OUTOFMEMORY);
                    }
                    // Table lies completely inside [0 .. directLimit) with no diverged CBVs:
                    // sync changed mirrored slots (including unchanged CBVs) in-place without leasing dynamicPool_.
                    auto* const sigs = matchedHeap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
                    const UINT sigCount = sigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
                    auto* const nzBits = matchedHeap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
                    const UINT nzWords = nzBits ? matchedHeap->lastSyncedTokenNonZeroWords_ : 0u;
                    bool anySynced = false;
                    if (hasAnyToken) {
                        for (UINT i = 0u; i < clampedCount; ++i) {
                            const UINT slot = index + i;
                            if (tokens[i].magic == kCpuMirrorTokenMagic) {
                                const uint64_t sig = ComputeCpuMirrorTokenSig(tokens[i]);
                                if (const PreRestagedCbvSlot* preCbv =
                                        findPreRestagedCbv(smallPreCbvs.data(), smallPreCbvCount, i)) {
                                    const uint64_t cbvSig = (preCbv->sig != 0ull) ? preCbv->sig : sig;
                                    const uint64_t cbvBaseSig =
                                        (preCbv->baseSig != 0ull) ? preCbv->baseSig : sig;
                                    if (preCbv->valid) {
                                        const DirectCbvSyncStatus st =
                                            syncDirectPreRestagedCbv(slot, preCbv->desc, cbvSig, cbvBaseSig);
                                        if (st == DirectCbvSyncStatus::Conflict) {
                                            if (anySynced) {
                                                cpuMirrorStats_.tableSyncs.fetch_add(
                                                    1ull, std::memory_order_relaxed);
                                            }
                                            if (auto lease = LeaseDynamicViews(*matchedHeap, clampedCount)) {
                                                return populateMirroredLease(
                                                    lease, clampedCount, tokens.data(), clampedCount,
                                                    smallPreCbvs.data(), smallPreCbvCount);
                                            }
                                            if (SyncDirectMirroredSlot(
                                                    *matchedHeap, slot, tokens[i],
                                                    /*allowForceCbvRestage=*/true, sig, 0ull,
                                                    /*rematerializeIfUninit=*/true)) {
                                                anySynced = true;
                                            }
                                        } else if (st == DirectCbvSyncStatus::Synced) {
                                            anySynced = true;
                                        }
                                    }
                                    continue;
                                }
                                const bool slotNative =
                                    matchedHeap->initialized_[slot].load(std::memory_order_acquire) ==
                                        Heap::kSlotStateNative;
                                if (slotNative && sigs && slot < sigCount) {
                                    const uint64_t curSig = sigs[slot].load(std::memory_order_acquire);
                                    if (curSig == sig ||
                                        (UnpackKind(tokens[i].kindAndGen) == kCpuMirrorKindCbv &&
                                         curSig != 0ull && curSig != ComputeFailedTokenSig(sig) &&
                                         (curSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask))) {
                                        continue;
                                    }
                                }
                                if (SyncDirectMirroredSlot(
                                        *matchedHeap, slot, tokens[i],
                                        /*allowForceCbvRestage=*/false, sig, 0ull,
                                        /*rematerializeIfUninit=*/true)) {
                                    anySynced = true;
                                }
                            } else {
                                const UINT w = slot >> 6u;
                                if (nzBits && w < nzWords &&
                                    (nzBits[w].load(std::memory_order_acquire) & (uint64_t{1} << (slot & 63u))) == 0ull) {
                                    continue;
                                }
                                if (sigs && slot < sigCount &&
                                    sigs[slot].load(std::memory_order_acquire) != 0ull) {
                                    if (SyncDirectMirroredSlot(
                                            *matchedHeap, slot, tokens[i],
                                            /*allowForceCbvRestage=*/false, 0ull)) {
                                        anySynced = true;
                                    }
                                }
                            }
                        }
                    } else if (sigs) {
                        for (UINT i = 0u; i < clampedCount; ++i) {
                            const UINT slot = index + i;
                            const UINT w = slot >> 6u;
                            if (nzBits && w < nzWords &&
                                (nzBits[w].load(std::memory_order_acquire) & (uint64_t{1} << (slot & 63u))) == 0ull) {
                                continue;
                            }
                            if (slot < sigCount &&
                                sigs[slot].load(std::memory_order_acquire) != 0ull) {
                                if (SyncDirectMirroredSlot(
                                        *matchedHeap, slot, tokens[i],
                                        /*allowForceCbvRestage=*/false, 0ull)) {
                                    anySynced = true;
                                }
                            }
                        }
                    }
                    if (anySynced) {
                        cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    return returnDirectVisible(clampedCount);
                }
            } else if (index < directLimit) {
                const UINT syncCount = (std::min)(clampedCount, directLimit - index);
                std::array<PreRestagedCbvSlot, 64u> peekPreCbvs{};
                UINT peekPreCbvCount = 0u;
                std::array<CpuMirrorToken, 64u> peekTokens{};
                UINT peekTokenCount = 0u;
                UINT peekLastValidSpan = 0u;
                bool peekTokensValid = false;
                if (index > 0u &&
                    !requireFullSpan &&
                    matchedHeap->dynamicPool_ != nullptr &&
                    outLease != nullptr) {
                    const UINT availMirror =
                        (index < matchedHeap->cpuRanges_[0].count)
                            ? (matchedHeap->cpuRanges_[0].count - index)
                            : 0u;
                    const UINT peekCount = (std::min)((std::min)(clampedCount, availMirror), 64u);
                    bool hasRestageableCbv = false;
                    if (peekCount > 0u) {
                        bool peekOk = true;
                        if (slotStride == sizeof(CpuMirrorToken)) {
                            const void* srcPtr = reinterpret_cast<const void*>(
                                static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].At(index)));
                            const SIZE_T copyBytes = SIZE_T{peekCount} * sizeof(CpuMirrorToken);
                            if (matchedHeap->mirrorRangeValidated_) {
                                std::memcpy(peekTokens.data(), srcPtr, copyBytes);
                            } else {
                                peekOk = descriptor_bridge_detail::SehCopyMemory(
                                    peekTokens.data(), srcPtr, copyBytes);
                            }
                        } else {
                            for (UINT i = 0u; i < peekCount; ++i) {
                                const void* srcPtr = reinterpret_cast<const void*>(
                                    static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].At(index + i)));
                                if (matchedHeap->mirrorRangeValidated_) {
                                    std::memcpy(&peekTokens[i], srcPtr, sizeof(CpuMirrorToken));
                                } else if (!descriptor_bridge_detail::SehCopyMemory(
                                               &peekTokens[i], srcPtr, sizeof(CpuMirrorToken))) {
                                    peekOk = false;
                                    break;
                                }
                            }
                        }
                        if (peekOk) {
                            peekTokenCount = peekCount;
                            peekTokensValid = true;
                            UINT lastValidPeekSlot = 0u;
                            for (UINT i = 0u; i < peekCount; ++i) {
                                if (peekTokens[i].magic == kCpuMirrorTokenMagic) {
                                    lastValidPeekSlot = i;
                                    if (UnpackKind(peekTokens[i].kindAndGen) == kCpuMirrorKindCbv &&
                                        peekTokens[i].cbv.titleAddr != 0ull) {
                                        hasRestageableCbv = true;
                                    }
                                }
                            }
                            peekLastValidSpan = lastValidPeekSlot + 1u;
                            if (hasRestageableCbv) {
                                const bool peekDirectSafe =
                                    (peekCount <= directLimit - index) &&
                                    tryPrepareDirectCbvs(
                                        peekTokens.data(), peekCount, 0u,
                                        peekPreCbvs.data(), static_cast<UINT>(peekPreCbvs.size()),
                                        peekPreCbvCount);
                                if (!peekDirectSafe) {
                                    const UINT boundedCbvSpan = (std::min)(clampedCount, lastValidPeekSlot + 1u);
                                    UINT leasedCount = 0u;
                                    ComPtr<DynamicTableLease> lease =
                                        leaseWithProgressiveCap(boundedCbvSpan, leasedCount);
                                    if (lease && leasedCount > 0u) {
                                        return populateMirroredLease(
                                            lease, leasedCount, peekTokens.data(), peekCount,
                                            peekPreCbvs.data(), peekPreCbvCount);
                                    }
                                }
                            }
                        }
                    }
                }
                if (!syncDirectMirroredRange(
                        syncCount, peekPreCbvs.data(), peekPreCbvCount,
                        /*allowForceCbvRestage=*/false) &&
                    matchedHeap->dynamicPool_ != nullptr &&
                    outLease != nullptr) {
                    const UINT conflictSpan = requireFullSpan
                        ? clampedCount
                        : (std::min)(clampedCount, peekLastValidSpan > 0u ? peekLastValidSpan : 64u);
                    UINT leasedCount = 0u;
                    ComPtr<DynamicTableLease> lease =
                        leaseWithProgressiveCap(conflictSpan, leasedCount);
                    if (lease && leasedCount > 0u) {
                        return populateMirroredLease(
                            lease, leasedCount,
                            peekTokensValid ? peekTokens.data() : nullptr,
                            peekTokensValid ? peekTokenCount : 0u,
                            peekPreCbvs.data(), peekPreCbvCount);
                    }
                }
                // Unbounded or large bindless tables starting inside the direct-visible heap
                // should stay direct-visible rather than leasing thousands of dynamicPool_ slots.
                const UINT poolCap = matchedHeap->dynamicPool_ ? matchedHeap->dynamicPool_->capacity : 0u;
                if (clampedCount <= directLimit - index ||
                    (!requireFullSpan && clampedCount > 256u && (directLimit - index) >= 64u) ||
                    matchedHeap->dynamicPool_ == nullptr ||
                    outLease == nullptr ||
                    clampedCount > poolCap) {
                    return returnDirectVisible(syncCount, /*allowPartialDirect=*/true);
                }
                UINT leasedCount = 0u;
                ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(
                    clampedCount, leasedCount, /*allowFullSpanStepDown=*/(clampedCount > 1024u));
                if (lease && leasedCount > 0u) {
                    return populateMirroredLease(lease, leasedCount, nullptr, 0u);
                }
                return returnDirectVisible(syncCount, /*allowPartialDirect=*/(syncCount >= 64u));
            } else if (matchedHeap->dynamicPool_ != nullptr && outLease != nullptr) {
                // Overflow mirrored table (index >= directLimit, clampedCount > 256u):
                // lease with progressive cap and materialize CpuMirrorTokens directly into the slice.
                UINT leasedCount = 0u;
                ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(
                    clampedCount, leasedCount, /*allowFullSpanStepDown=*/(clampedCount > 1024u));
                if (!lease || leasedCount == 0u) {
                    return recordResolveFailure("wide_overflow_oom", E_OUTOFMEMORY);
                }
                return populateMirroredLease(lease, leasedCount, nullptr, 0u);
            }
        }
        if (matchedHeap->type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !matchedHeap->dynamicPool_) {
            if (index >= directLimit) {
                return recordResolveFailure("nonmirror_no_dynpool_oob", E_INVALIDARG);
            }
            const UINT directCount = (std::min)(clampedCount, directLimit - index);
            if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER &&
                cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
                matchedHeap->mirrorXboxCpu_ &&
                matchedHeap->cpuRanges_[0].increment >= sizeof(SamplerMirrorToken)) {
                SyncDirectMirroredSamplerRange(*matchedHeap, index, directCount);
            }
            return returnDirectVisible(directCount, /*allowPartialDirect=*/true);
        }
        if (index < directLimit && clampedCount <= directLimit - index) {
            return returnDirectVisible(clampedCount);
        }
        if (index < directLimit &&
            (clampedCount > matchedHeap->dynamicPool_->capacity ||
             (!requireFullSpan && clampedCount > 256u && (directLimit - index) >= 64u))) {
            return returnDirectVisible(directLimit - index, /*allowPartialDirect=*/true);
        }
        if (!outLease) {
            if (index < directLimit) {
                return returnDirectVisible(directLimit - index, /*allowPartialDirect=*/true);
            }
            return recordResolveFailure("nonmirror_no_outlease_oob", E_INVALIDARG);
        }
        UINT leaseCount = 0u;
        ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(
            clampedCount, leaseCount, /*allowFullSpanStepDown=*/(clampedCount > 1024u));
        if (!lease || leaseCount == 0u) {
            if (index < directLimit) {
                return returnDirectVisible(directLimit - index, /*allowPartialDirect=*/((directLimit - index) >= 64u));
            }
            return recordResolveFailure("nonmirror_overflow_oom", E_OUTOFMEMORY);
        }
        MaterializeRange(*matchedHeap, index, leaseCount);
        const UINT dynBase = lease->BaseIndex();

        std::array<uint64_t, 256> beforeKeys{};
        const bool trackKeys = (matchedHeap->viewStripes_ != nullptr && leaseCount <= beforeKeys.size());
        try {
            if (matchedHeap->viewStripes_) {
                for (UINT i = 0u; i < leaseCount; ++i) {
                    const UINT slot = index + i;
                    const uint64_t key = matchedHeap->slotQuickKeys_[slot].load(std::memory_order_acquire);
                    if (trackKeys) {
                        beforeKeys[i] = key;
                    }
                    if (key != 0ull) {
                        auto& stripe = matchedHeap->ViewStripe(slot);
                        std::lock_guard stripeLock(stripe.mutex);
                        const auto found = stripe.views.find(slot);
                        if (found != stripe.views.end() && found->second) {
                            lease->views_.push_back(found->second);
                        }
                    }
                }
            }
            if (matchedHeap->HasAnyMetaBitInRange(index, leaseCount)) {
                if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                    std::shared_lock heapLock(matchedHeap->heapMutex_);
                    for (UINT i = 0u; i < leaseCount; ++i) {
                        const UINT slot = index + i;
                        if (!matchedHeap->HasMetaBit(slot)) {
                            continue;
                        }
                        const auto found = matchedHeap->uavShadowSlots_.find(slot);
                        if (found != matchedHeap->uavShadowSlots_.end() && found->second.shadowResource) {
                            lease->resources_.push_back(found->second.shadowResource);
                            if (found->second.sourceNativeResource) {
                                lease->resources_.push_back(found->second.sourceNativeResource);
                            }
                            lease->uavShadows_.push_back(found->second);
                        }
                    }
                }
                if (matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) {
                    if (ID3D12Resource* tagBuf = lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
                        lease->resources_.emplace_back(tagBuf);
                    }
                }
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
                static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase))};
            device_->CopyDescriptorsSimple(
                leaseCount, dstVis, matchedHeap->CpuAt(index),
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (matchedHeap->HasRawTwins() && matchedHeap->HasRawTwinStaging() &&
                matchedHeap->HasRawTwinSlot(dynBase + leaseCount - 1u)) {
                device_->CopyDescriptorsSimple(
                    leaseCount,
                    matchedHeap->RawTwinVisibleCpuAt(dynBase),
                    matchedHeap->RawTwinStagingCpuAt(index),
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            if (trackKeys) {
                for (UINT i = 0u; i < leaseCount; ++i) {
                    const UINT slot = index + i;
                    const uint64_t afterKey = matchedHeap->slotQuickKeys_[slot].load(std::memory_order_acquire);
                    if (afterKey != beforeKeys[i]) {
                        auto& stripe = matchedHeap->ViewStripe(slot);
                        std::lock_guard stripeLock(stripe.mutex);
                        if (matchedHeap->IsDirty(slot)) {
                            const auto found = stripe.views.find(slot);
                            if (found != stripe.views.end() && found->second) {
                                const auto& view = *found->second;
                                if (view.unordered) {
                                    device_->CreateUnorderedAccessView(
                                        view.resource.Get(), view.counter.Get(),
                                        &view.uav, matchedHeap->CpuAt(slot));
                                } else {
                                    device_->CreateShaderResourceView(
                                        view.resource.Get(), &view.srv, matchedHeap->CpuAt(slot));
                                }
                                if (slot < directLimit) {
                                    device_->CopyDescriptorsSimple(
                                        1u, {static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(slot))},
                                        matchedHeap->CpuAt(slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                                }
                                if (matchedHeap->HasRawTwinStaging() ||
                                    (slot < directLimit && matchedHeap->HasRawTwinSlot(slot))) {
                                    const D3D12_CPU_DESCRIPTOR_HANDLE rawStg = matchedHeap->RawTwinStagingCpuAt(slot);
                                    const D3D12_CPU_DESCRIPTOR_HANDLE rawVis =
                                        (slot < directLimit) ? matchedHeap->RawTwinVisibleCpuAt(slot)
                                                             : D3D12_CPU_DESCRIPTOR_HANDLE{};
                                    if (view.unordered) {
                                        WriteRawTwinUavToHandles(
                                            *matchedHeap, view.resource.Get(), &view.uav, rawStg, rawVis);
                                    } else {
                                        WriteRawTwinSrvToHandles(
                                            *matchedHeap, view.resource.Get(), &view.srv, rawStg, rawVis);
                                    }
                                }
                                matchedHeap->SetDirty(slot, false);
                            }
                        }
                        const auto found = stripe.views.find(slot);
                        if (found != stripe.views.end() && found->second) {
                            lease->views_.push_back(found->second);
                        }
                        const D3D12_CPU_DESCRIPTOR_HANDLE dstSlot{
                            static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + i))};
                        device_->CopyDescriptorsSimple(
                            1u, dstSlot, matchedHeap->CpuAt(slot),
                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        if (matchedHeap->HasRawTwinStaging() && matchedHeap->HasRawTwinSlot(dynBase + i)) {
                            device_->CopyDescriptorsSimple(
                                1u, matchedHeap->RawTwinVisibleCpuAt(dynBase + i),
                                matchedHeap->RawTwinStagingCpuAt(slot),
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        }
                    }
                }
            }
        } catch (const std::bad_alloc&) {
            return recordResolveFailure("copy_bad_alloc", E_OUTOFMEMORY);
        }

        uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
        ID3D12Resource* strideRes = nullptr;
        if (!mapped && !matchedHeap->slotEncodedStrides_.empty()) {
            bool anyNonZeroStride = false;
            for (UINT i = 0u; i < leaseCount; ++i) {
                if (matchedHeap->GetSlotEncodedStride(index + i) != 0u) {
                    anyNonZeroStride = true;
                    break;
                }
            }
            if (anyNonZeroStride) {
                strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
                mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
            }
        }
        if (mapped) {
            for (UINT i = 0u; i < leaseCount; ++i) {
                const UINT dstSlot = dynBase + i;
                if (dstSlot < Heap::kLiveStrideTableDwords) {
                    mapped[dstSlot] = matchedHeap->GetSlotEncodedStride(index + i);
                }
            }
            if (!strideRes) {
                strideRes = matchedHeap->liveStrideBuffer_.Get();
            }
            if (strideRes) {
                lease->strides_ = strideRes;
            }
        }

        outGpu.ptr = matchedHeap->gpuRanges_[1].At(dynBase);
        if (outVisibleHeap) {
            *outVisibleHeap = matchedHeap->visible_.Get();
        }
        if (outHeapIndex) {
            *outHeapIndex = dynBase;
        }
        if (outHeapType) {
            *outHeapType = matchedHeap->type_;
        }
        *outLease = std::move(lease);
        cpuMirrorStats_.resolveDynLease.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    }

    // Allocate from the same non-title heap region used by translated tables.
    // The command list and its submission fence retain the returned lease.
    HRESULT CreateTranslatedRawRootView(ID3D12DescriptorHeap* visibleHeap,
        ID3D12Resource* resource, UINT64 offset, UINT64 bytes, bool unordered,
        D3D12_GPU_DESCRIPTOR_HANDLE& outGpu, ComPtr<DynamicTableLease>& outLease,
        UINT* outByteBias = nullptr, bool allowUnalignedBias = true) const noexcept
    {
        static_assert(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT == 16u);
        outGpu = {};
        outLease.Reset();
        if (outByteBias) {
            *outByteBias = 0u;
        }
        if (!visibleHeap || !resource || bytes == 0u) {
            return E_INVALIDARG;
        }
        const UINT64 alignBias = offset & 15ull;
        const bool bindNullUnaligned = (alignBias != 0ull && !allowUnalignedBias);
        const UINT64 alignedOffset = offset & ~15ull;
        if (bytes > (std::numeric_limits<UINT64>::max)() - alignBias - 3ull) {
            return E_INVALIDARG;
        }
        UINT64 alignedBytes = (bytes + alignBias + 3ull) & ~3ull;
        const auto resourceDesc = resource->GetDesc();
        if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            offset > resourceDesc.Width || bytes > resourceDesc.Width - offset ||
            (unordered ? !(resourceDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                       : (resourceDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0)) {
            return E_INVALIDARG;
        }
        const UINT64 maxAvail = resourceDesc.Width - alignedOffset;
        if (alignedBytes > maxAvail) {
            alignedBytes = maxAvail & ~3ull;
        }
        const UINT64 dwordCount = alignedBytes / sizeof(UINT);
        if (!bindNullUnaligned && (dwordCount == 0u || dwordCount > UINT_MAX)) {
            return E_INVALIDARG;
        }
        std::shared_lock lock(mutex_);
        for (const auto* heap : heapsByType_[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV]) {
            if (heap->visible_.Get() != visibleHeap) {
                continue;
            }
            auto lease = LeaseDynamicViews(*heap, 1u);
            if (!lease) {
                return E_OUTOFMEMORY;
            }
            const UINT index = lease->BaseIndex();
            const D3D12_CPU_DESCRIPTOR_HANDLE dst{static_cast<SIZE_T>(heap->cpuRanges_[2].At(index))};
            const D3D12_CPU_DESCRIPTOR_HANDLE dstRaw = heap->RawTwinVisibleCpuAt(index);
            if (bindNullUnaligned) {
                if (unordered) {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                    desc.Format = DXGI_FORMAT_R32_TYPELESS;
                    desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    desc.Buffer.FirstElement = 0u;
                    desc.Buffer.NumElements = 1u;
                    desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    device_->CreateUnorderedAccessView(nullptr, nullptr, &desc, dst);
                    if (dstRaw.ptr != 0u) {
                        device_->CreateUnorderedAccessView(nullptr, nullptr, &desc, dstRaw);
                    }
                } else {
                    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                    desc.Format = DXGI_FORMAT_R32_TYPELESS;
                    desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    desc.Buffer.FirstElement = 0u;
                    desc.Buffer.NumElements = 1u;
                    desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                    device_->CreateShaderResourceView(nullptr, &desc, dst);
                    if (dstRaw.ptr != 0u) {
                        device_->CreateShaderResourceView(nullptr, &desc, dstRaw);
                    }
                }
            } else {
                const UINT count = static_cast<UINT>(dwordCount);
                if (unordered) {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                    desc.Format = DXGI_FORMAT_R32_TYPELESS;
                    desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    desc.Buffer.FirstElement = alignedOffset / sizeof(UINT);
                    desc.Buffer.NumElements = count;
                    desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    device_->CreateUnorderedAccessView(resource, nullptr, &desc, dst);
                    if (dstRaw.ptr != 0u) {
                        device_->CreateUnorderedAccessView(resource, nullptr, &desc, dstRaw);
                    }
                } else {
                    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                    desc.Format = DXGI_FORMAT_R32_TYPELESS;
                    desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    desc.Buffer.FirstElement = alignedOffset / sizeof(UINT);
                    desc.Buffer.NumElements = count;
                    desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                    device_->CreateShaderResourceView(resource, &desc, dst);
                    if (dstRaw.ptr != 0u) {
                        device_->CreateShaderResourceView(resource, &desc, dstRaw);
                    }
                }
            }
            const UINT rawStride = bindNullUnaligned
                ? 0u
                : EncodeBufferStride(DXGI_FORMAT_R32_TYPELESS, 0u, true);
            uint32_t* mapped = heap->liveStrideMapped_.load(std::memory_order_acquire);
            ID3D12Resource* strideRes = nullptr;
            if (!mapped) {
                strideRes = heap->AcquireLiveStrideBuffer(device_.Get());
                mapped = heap->liveStrideMapped_.load(std::memory_order_acquire);
            }
            if (mapped && index < Heap::kLiveStrideTableDwords) {
                mapped[index] = rawStride;
                if (!strideRes) {
                    strideRes = heap->liveStrideBuffer_.Get();
                }
                if (strideRes) {
                    lease->strides_ = strideRes;
                }
            }
            if (!bindNullUnaligned) {
                try {
                    lease->resources_.emplace_back(resource);
                } catch (const std::bad_alloc&) {
                    return E_OUTOFMEMORY;
                }
            }
            outGpu.ptr = heap->gpuRanges_[1].At(index);
            outLease = std::move(lease);
            if (outByteBias) {
                *outByteBias = bindNullUnaligned ? 0u : static_cast<UINT>(alignBias);
            }
            return S_OK;
        }
        return E_INVALIDARG;
    }

    // Collects materialized direct-visible BUFFER SRV views in visibleHeap for bindless
    // UMA buffer refresh (shaders carrying kFeatSlotStrides / dynamic heap buffer indexing).
    // Performs at most one full non-empty-stripe sweep per (heap, frameKey), plus incremental
    // drains of direct-visible buffer SRVs newly materialized within the same frame.
    UINT CollectDirectBufferSrvViewsForFrame(
        ID3D12DescriptorHeap* visibleHeap,
        UINT64 frameKey,
        std::vector<DirectBufferSrvEntry>& outEntries) const noexcept
    try
    {
        outEntries.clear();
        if (!visibleHeap) {
            return 0u;
        }
        const uint64_t startBindlessEpoch = bindlessDirectBufferEpoch_.load(std::memory_order_acquire);
        if (frameKey != 0ull &&
            lastBindlessCleanEpoch_.load(std::memory_order_acquire) == startBindlessEpoch &&
            lastBindlessCleanHeap_.load(std::memory_order_acquire) == visibleHeap &&
            lastBindlessCleanFrame_.load(std::memory_order_acquire) == frameKey &&
            bindlessDirectBufferEpoch_.load(std::memory_order_acquire) == startBindlessEpoch) {
            return 0u;
        }
        BridgeSharedLockGuard lock(*this);
        const Heap* matchedHeap = nullptr;
        for (const Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
            if (heap && heap->visible_.Get() == visibleHeap) {
                matchedHeap = heap;
                break;
            }
        }
        if (!matchedHeap || !matchedHeap->viewStripes_) {
            return 0u;
        }
        const UINT directSlots = matchedHeap->DirectVisibleCount();
        if (directSlots == 0u) {
            return 0u;
        }
        bool runFullSweep = false;
        if (matchedHeap->dirtyDirectBufferOverflow_.exchange(false, std::memory_order_acq_rel)) {
            runFullSweep = true;
            cpuMirrorStats_.bindlessSweepOverflow.fetch_add(1ull, std::memory_order_relaxed);
            if (frameKey != 0ull) {
                matchedHeap->lastBindlessBufferRefreshFrame_.store(frameKey, std::memory_order_release);
            }
        } else if (frameKey == 0ull) {
            runFullSweep = true;
            cpuMirrorStats_.bindlessSweepZero.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            const uint64_t prevFrame =
                matchedHeap->lastBindlessBufferRefreshFrame_.load(std::memory_order_acquire);
            if (prevFrame != frameKey &&
                matchedHeap->lastBindlessBufferRefreshFrame_.exchange(
                    frameKey, std::memory_order_acq_rel) != frameKey) {
                runFullSweep = true;
                cpuMirrorStats_.bindlessSweepFrame.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (runFullSweep) {
            {
                std::lock_guard<std::mutex> dirtyLock(matchedHeap->dirtyDirectBufferMutex_);
                matchedHeap->ClearQueuedDirectBufferSlots();
                matchedHeap->dirtyDirectBufferSlots_.clear();
            }
            constexpr size_t kSweepDedupSize = 16384u;
            struct SweepDedupCache {
                std::array<uint64_t, kSweepDedupSize> keys{};
                std::array<uint32_t, kSweepDedupSize> gens{};
                uint32_t gen = 0u;
            };
            thread_local SweepDedupCache tlsSweepDedup;
            uint32_t sweepGen = ++tlsSweepDedup.gen;
            if (sweepGen == 0u) {
                tlsSweepDedup.gens.fill(0u);
                sweepGen = ++tlsSweepDedup.gen;
            }
            for (UINT s = 0u; s < kNativeViewStripeCount; ++s) {
                auto& stripe = matchedHeap->viewStripes_[s];
                if (stripe.bufferSrvCount.load(std::memory_order_acquire) == 0u) {
                    continue;
                }
                std::lock_guard<std::recursive_mutex> stripeLock(stripe.mutex);
                for (const auto& kv : stripe.views) {
                    if (kv.first >= directSlots || !kv.second) {
                        continue;
                    }
                    const NativeView& view = *kv.second;
                    if (view.isBindlessUmaCandidate && IsDirectBufferSrvView(view) &&
                        !GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(view.resource.Get())) {
                        uint64_t h = reinterpret_cast<uintptr_t>(view.resource.Get());
                        h ^= view.srv.Buffer.FirstElement * 0x9E3779B97F4A7C15ull;
                        h ^= (static_cast<uint64_t>(view.srv.Buffer.NumElements) << 32u) |
                             static_cast<uint64_t>(view.srv.Buffer.StructureByteStride);
                        h ^= (static_cast<uint64_t>(view.srv.Format) << 8u) |
                             static_cast<uint64_t>(view.srv.Buffer.Flags);
                        h ^= h >> 30u;
                        h *= 0xBF58476D1CE4E5B9ull;
                        h ^= h >> 27u;
                        h *= 0x94D049BB133111EBull;
                        h ^= h >> 31u;
                        if (h == 0ull) {
                            h = 1ull;
                        }
                        const size_t bucket = static_cast<size_t>(h) & (kSweepDedupSize - 1u);
                        if (tlsSweepDedup.gens[bucket] == sweepGen && tlsSweepDedup.keys[bucket] == h) {
                            continue;
                        }
                        tlsSweepDedup.gens[bucket] = sweepGen;
                        tlsSweepDedup.keys[bucket] = h;
                        outEntries.push_back(DirectBufferSrvEntry{kv.first, view.resource, view.srv});
                    }
                }
            }
            if (frameKey != 0ull &&
                bindlessDirectBufferEpoch_.load(std::memory_order_acquire) == startBindlessEpoch) {
                lastBindlessCleanHeap_.store(visibleHeap, std::memory_order_relaxed);
                lastBindlessCleanFrame_.store(frameKey, std::memory_order_relaxed);
                lastBindlessCleanEpoch_.store(startBindlessEpoch, std::memory_order_release);
            }
            return static_cast<UINT>(outEntries.size());
        }
        if (matchedHeap->dirtyDirectBufferCount_.load(std::memory_order_acquire) == 0u) {
            if (frameKey != 0ull &&
                bindlessDirectBufferEpoch_.load(std::memory_order_acquire) == startBindlessEpoch) {
                lastBindlessCleanHeap_.store(visibleHeap, std::memory_order_relaxed);
                lastBindlessCleanFrame_.store(frameKey, std::memory_order_relaxed);
                lastBindlessCleanEpoch_.store(startBindlessEpoch, std::memory_order_release);
            }
            return 0u;
        }
        std::vector<UINT> dirtySlots;
        {
            std::lock_guard<std::mutex> dirtyLock(matchedHeap->dirtyDirectBufferMutex_);
            matchedHeap->ClearQueuedDirectBufferSlots();
            dirtySlots.swap(matchedHeap->dirtyDirectBufferSlots_);
        }
        if (dirtySlots.empty()) {
            return 0u;
        }
        cpuMirrorStats_.bindlessIncDrains.fetch_add(1ull, std::memory_order_relaxed);
        constexpr size_t kIncDedupSize = 4096u;
        struct IncDedupCache {
            std::array<uint64_t, kIncDedupSize> keys{};
            std::array<uint32_t, kIncDedupSize> gens{};
            uint32_t gen = 0u;
        };
        thread_local IncDedupCache tlsIncDedup;
        uint32_t incGen = ++tlsIncDedup.gen;
        if (incGen == 0u) {
            tlsIncDedup.gens.fill(0u);
            incGen = ++tlsIncDedup.gen;
        }
        for (UINT slot : dirtySlots) {
            if (slot >= directSlots) {
                continue;
            }
            auto& stripe = matchedHeap->ViewStripe(slot);
            if (stripe.bufferSrvCount.load(std::memory_order_acquire) == 0u) {
                continue;
            }
            std::lock_guard<std::recursive_mutex> stripeLock(stripe.mutex);
            const auto it = stripe.views.find(slot);
            if (it != stripe.views.end() && it->second &&
                it->second->isBindlessUmaCandidate && IsDirectBufferSrvView(*it->second) &&
                !GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(it->second->resource.Get())) {
                const NativeView& view = *it->second;
                uint64_t h = reinterpret_cast<uintptr_t>(view.resource.Get());
                h ^= view.srv.Buffer.FirstElement * 0x9E3779B97F4A7C15ull;
                h ^= (static_cast<uint64_t>(view.srv.Buffer.NumElements) << 32u) |
                     static_cast<uint64_t>(view.srv.Buffer.StructureByteStride);
                h ^= (static_cast<uint64_t>(view.srv.Format) << 8u) |
                     static_cast<uint64_t>(view.srv.Buffer.Flags);
                h ^= h >> 30u;
                h *= 0xBF58476D1CE4E5B9ull;
                h ^= h >> 27u;
                h *= 0x94D049BB133111EBull;
                h ^= h >> 31u;
                if (h == 0ull) {
                    h = 1ull;
                }
                const size_t bucket = static_cast<size_t>(h) & (kIncDedupSize - 1u);
                if (tlsIncDedup.gens[bucket] == incGen && tlsIncDedup.keys[bucket] == h) {
                    continue;
                }
                tlsIncDedup.gens[bucket] = incGen;
                tlsIncDedup.keys[bucket] = h;
                outEntries.push_back(DirectBufferSrvEntry{slot, view.resource, view.srv});
            }
        }
        if (frameKey != 0ull &&
            bindlessDirectBufferEpoch_.load(std::memory_order_acquire) == startBindlessEpoch) {
            lastBindlessCleanHeap_.store(visibleHeap, std::memory_order_relaxed);
            lastBindlessCleanFrame_.store(frameKey, std::memory_order_relaxed);
            lastBindlessCleanEpoch_.store(startBindlessEpoch, std::memory_order_release);
        }
        return static_cast<UINT>(outEntries.size());
    }
    catch (...)
    {
        outEntries.clear();
        return 0u;
    }

    UINT SyncPlacedMirroredHeaps(QueryWriteWatchFn queryFn, HasWriteWatchFn hasFn,
                                 UINT maxFallbackPrefixSlots = 65536u,
                                 bool allowDeferredUmaTex = true) const noexcept
    {
        if (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
            return 0u;
        }
        UINT totalSynced = 0u;
        UINT64 activeWatchHeaps = 0ull;
        BridgeSharedLockGuard lock(*this);
        const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
        for (Heap* heap : viewHeaps) {
            if (!heap || !heap->visible_ || !heap->mirrorXboxCpu_) {
                continue;
            }
            const UINT directSlots = heap->DirectVisibleCount();
            const UINT slotStride = heap->cpuRanges_[0].increment;
            const UINT64 baseAddr = heap->cpuRanges_[0].base;
            if (directSlots == 0u || slotStride < sizeof(CpuMirrorToken) || baseAddr == 0ull) {
                continue;
            }
            const UINT64 directBytes64 = UINT64{directSlots} * slotStride;
            if (directBytes64 > (std::numeric_limits<SIZE_T>::max)()) {
                continue;
            }
            const SIZE_T directBytes = static_cast<SIZE_T>(directBytes64);
            if (heap->vaRebindDirtyCount_.load(std::memory_order_acquire) != 0u) {
                std::vector<UINT> rebindSlots;
                heap->DrainVaRebindDirtySlots(rebindSlots);
                for (UINT slot : rebindSlots) {
                    if (slot >= directSlots) {
                        continue;
                    }
                    CpuMirrorToken tok{};
                    const void* srcPtr = reinterpret_cast<const void*>(
                        static_cast<SIZE_T>(heap->cpuRanges_[0].At(slot)));
                    const bool readOk = heap->mirrorRangeValidated_
                        ? (std::memcpy(&tok, srcPtr, sizeof(CpuMirrorToken)), true)
                        : descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(CpuMirrorToken));
                    if (!readOk) {
                        continue;
                    }
                    const uint64_t sig =
                        (tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                    const uint64_t pendingSeq = IsPendingRawToken(tok) ? tok.view.reserved : 0ull;
                    CpuMirrorToken effectiveTok = tok;
                    if (pendingSeq != 0ull) {
                        CpuMirrorToken resolved{};
                        if (ResolvePendingRawToken(tok, true, resolved, nullptr)) {
                            effectiveTok = resolved;
                        } else {
                            effectiveTok = CpuMirrorToken{};
                        }
                    }
                    if (SyncDirectMirroredSlot(*heap, slot, effectiveTok, /*allowForceCbvRestage=*/false, sig, pendingSeq)) {
                        ++totalSynced;
                        cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
            }
            const uint64_t curTopoEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
            const bool retryFailedSlots =
                (heap->lastFailedRetryEpoch_.load(std::memory_order_acquire) != curTopoEpoch);
            const bool useWatch =
                (hasFn != nullptr && queryFn != nullptr &&
                 hasFn(reinterpret_cast<LPCVOID>(static_cast<SIZE_T>(baseAddr)), directBytes) != FALSE);
            if (useWatch) {
                ++activeWatchHeaps;
                std::atomic<uint64_t>* const sigs = heap->EnsureLastSyncedTokenSigs();
                const UINT sigCount = sigs ? heap->lastSyncedTokenSigCount_ : 0u;
                std::array<PVOID, 1024u> pages{};
                const UINT maxBatches = static_cast<UINT>(((directBytes + 4095u) / 4096u) / 1024u) + 4u;
                for (UINT batch = 0u; batch < maxBatches; ++batch) {
                    ULONG_PTR pageCount = pages.size();
                    DWORD granularity = 4096u;
                    const BOOL ok = queryFn(
                        reinterpret_cast<PVOID>(static_cast<SIZE_T>(baseAddr)),
                        directBytes, pages.data(), &pageCount, &granularity, TRUE);
                    if (!ok || pageCount == 0u) {
                        break;
                    }
                    if (granularity == 0u) {
                        granularity = 4096u;
                    }
                    cpuMirrorStats_.bindlessPages.fetch_add(static_cast<UINT64>(pageCount), std::memory_order_relaxed);
                    const uintptr_t heapBase = static_cast<uintptr_t>(baseAddr);
                    const uintptr_t heapEnd = heapBase + directBytes;
                    for (ULONG_PTR p = 0u; p < pageCount; ++p) {
                        const uintptr_t pageStart = reinterpret_cast<uintptr_t>(pages[p]);
                        const uintptr_t pageEnd = pageStart + granularity;
                        if (pageEnd <= heapBase || pageStart >= heapEnd) {
                            continue;
                        }
                        const uintptr_t clampedStart = (std::max)(pageStart, heapBase);
                        const uintptr_t clampedEnd = (std::min)(pageEnd, heapEnd);
                        const UINT firstSlot = static_cast<UINT>((clampedStart - heapBase) / slotStride);
                        const UINT lastSlotExcl = (std::min)(
                            directSlots,
                            static_cast<UINT>(((clampedEnd - heapBase) + slotStride - 1u) / slotStride));
                        for (UINT slot = firstSlot; slot < lastSlotExcl; ++slot) {
                            CpuMirrorToken tok{};
                            const void* srcPtr = reinterpret_cast<const void*>(
                                static_cast<SIZE_T>(heap->cpuRanges_[0].At(slot)));
                            bool readOk = true;
                            if (heap->mirrorRangeValidated_) {
                                std::memcpy(&tok, srcPtr, sizeof(CpuMirrorToken));
                            } else {
                                readOk = descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(CpuMirrorToken));
                            }
                            if (!readOk) {
                                break;
                            }
                            const uint64_t sig =
                                (tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                            if (sigs && slot < sigCount &&
                                sigs[slot].load(std::memory_order_acquire) == sig) {
                                continue;
                            }
                            const uint64_t pendingSeq = IsPendingRawToken(tok) ? tok.view.reserved : 0ull;
                            CpuMirrorToken effectiveTok = tok;
                            if (pendingSeq != 0ull) {
                                CpuMirrorToken resolved{};
                                if (ResolvePendingRawToken(tok, true, resolved, nullptr)) {
                                    effectiveTok = resolved;
                                } else {
                                    effectiveTok = CpuMirrorToken{};
                                }
                            }
                            if (SyncDirectMirroredSlot(*heap, slot, effectiveTok, /*allowForceCbvRestage=*/false, sig, pendingSeq)) {
                                ++totalSynced;
                                cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                            }
                        }
                    }
                    if (pageCount < pages.size()) {
                        break;
                    }
                }
            } else {
                // Always drain direct WriteShaderResourceViewX/WriteUnorderedAccessViewX
                // pending-raw dirty slots across the full [0 .. directSlots) bindless heap
                // before speculative CPU-copy scanning (bounded per-call to avoid stalls).
                static const LONGLONG kBindlessPendingDrainTicks = []() noexcept {
                    LARGE_INTEGER freq{};
                    QueryPerformanceFrequency(&freq);
                    // 0.5 ms cap for immediate pending-raw dirty drain per ExecuteCommandListsX.
                    return (freq.QuadPart > 0) ? ((freq.QuadPart * 5LL) / 10000LL) : 5000LL;
                }();
                if (heap->directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull &&
                    heap->pendingRawDirtyBits_ != nullptr && directSlots > 0u) {
                    LARGE_INTEGER drainStartQpc{};
                    QueryPerformanceCounter(&drainStartQpc);
                    const UINT lastWord = (directSlots - 1u) >> 6u;
                    UINT drained = 0u;
                    bool drainBudgetHit = false;
                    const auto drainWord = [&](UINT w) noexcept {
                        const UINT wordBase = w << 6u;
                        if (wordBase >= directSlots) {
                            return;
                        }
                        const UINT rem = directSlots - wordBase;
                        const uint64_t mask = (rem >= 64u) ? ~0ull : ((uint64_t{1} << rem) - 1ull);
                        uint64_t claimed = heap->ClaimPendingRawDirtyWord(w, mask);
                        while (claimed != 0ull) {
                            const UINT slot = wordBase + static_cast<UINT>(std::countr_zero(claimed));
                            claimed &= claimed - 1ull;
                            const bool allowTexCreate = allowDeferredUmaTex && !drainBudgetHit;
                            if (MaterializePendingRawSlotLocked(
                                    *heap, slot, true, nullptr, nullptr, allowTexCreate, nullptr)) {
                                ++totalSynced;
                                cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                            }
                            ++drained;
                            if (!drainBudgetHit && (drained & 15u) == 0u) {
                                LARGE_INTEGER nowQpc{};
                                QueryPerformanceCounter(&nowQpc);
                                if (nowQpc.QuadPart - drainStartQpc.QuadPart >= kBindlessPendingDrainTicks) {
                                    drainBudgetHit = true;
                                }
                            }
                        }
                    };
                    if (heap->pendingRawDirtyL0Bits_ != nullptr && heap->pendingRawDirtyL0WordCount_ > 0u) {
                        const UINT lastL0 = (std::min)(lastWord >> 6u, heap->pendingRawDirtyL0WordCount_ - 1u);
                        for (UINT l0 = 0u; l0 <= lastL0 && !drainBudgetHit; ++l0) {
                            uint64_t l0Bits = heap->pendingRawDirtyL0Bits_[l0].load(std::memory_order_acquire);
                            while (l0Bits != 0ull && !drainBudgetHit) {
                                const UINT w = (l0 << 6u) + static_cast<UINT>(std::countr_zero(l0Bits));
                                l0Bits &= l0Bits - 1ull;
                                if (w <= lastWord) {
                                    drainWord(w);
                                }
                            }
                        }
                    } else {
                        for (UINT w = 0u; w <= lastWord && !drainBudgetHit; ++w) {
                            drainWord(w);
                        }
                    }
                }
                if (allowDeferredUmaTex &&
                    heap->deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull &&
                    directSlots > 0u) {
                    static const LONGLONG kBindlessDeferredDrainTicks = []() noexcept {
                        LARGE_INTEGER freq{};
                        QueryPerformanceFrequency(&freq);
                        // 2.2 ms budget per SyncPlacedMirroredHeaps stays below the 3.0 ms backoff threshold.
                        return (freq.QuadPart > 0) ? ((freq.QuadPart * 22LL) / 10000LL) : 22000LL;
                    }();
                    UINT defSynced = 0u;
                    (void)DrainDeferredTexPendingLocked(
                        *heap, 256u, kBindlessDeferredDrainTicks, &defSynced);
                    totalSynced += defSynced;
                }
                if (maxFallbackPrefixSlots == 0u) {
                    continue;
                }
                // Scan the entire direct-visible bindless range [0 .. directSlots) via a
                // rolling cursor rather than truncating at maxFallbackPrefixSlots (16k-65k),
                // because title bindless slots span up to ~720,000.
                const UINT scanSlots = directSlots;
                if (scanSlots == 0u) {
                    continue;
                }
                static const LONGLONG kBindlessRollingMinIntervalTicks = []() noexcept {
                    LARGE_INTEGER freq{};
                    QueryPerformanceFrequency(&freq);
                    // Rate-limit large !useWatch rolling scans to at most once every 8.0 ms per heap.
                    return (freq.QuadPart > 0) ? ((freq.QuadPart * 80LL) / 10000LL) : 80000LL;
                }();
                LARGE_INTEGER totalStartQpc{};
                QueryPerformanceCounter(&totalStartQpc);
                if (scanSlots > 4096u) {
                    const LONGLONG prevScanQpc =
                        heap->lastBindlessRollingScanQpc_.load(std::memory_order_relaxed);
                    if (prevScanQpc != 0LL &&
                        (totalStartQpc.QuadPart - prevScanQpc) < kBindlessRollingMinIntervalTicks) {
                        continue;
                    }
                    heap->lastBindlessRollingScanQpc_.store(
                        totalStartQpc.QuadPart, std::memory_order_relaxed);
                }
                std::atomic<uint64_t>* const sigs = heap->EnsureLastSyncedTokenSigs();
                const UINT sigCount = sigs ? heap->lastSyncedTokenSigCount_ : 0u;
                std::atomic<uint64_t>* const nzBits =
                    heap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
                const UINT nzWords = nzBits ? heap->lastSyncedTokenNonZeroWords_ : 0u;
                const uint8_t* const basePtr = reinterpret_cast<const uint8_t*>(static_cast<SIZE_T>(baseAddr));
                const bool validated = heap->mirrorRangeValidated_;
                constexpr UINT kMaxBindlessDeferredPerFrame = 64u;
                constexpr UINT kMinTotalSyncedBeforeBudgetCheck = 16u;
                static const LONGLONG kBindlessQpcBudgetTicks = []() noexcept {
                    LARGE_INTEGER freq{};
                    QueryPerformanceFrequency(&freq);
                    // 0.5 ms budget per scan for speculative bindless deferred UMA texture materialization.
                    return (freq.QuadPart > 0) ? ((freq.QuadPart * 5LL) / 10000LL) : 5000LL;
                }();
                static const LONGLONG kBindlessTotalQpcBudgetTicks = []() noexcept {
                    LARGE_INTEGER freq{};
                    QueryPerformanceFrequency(&freq);
                    // 1.0 ms overall cap for rolling bindless scan + syncing per ExecuteCommandListsX.
                    return (freq.QuadPart > 0) ? ((freq.QuadPart * 10LL) / 10000LL) : 10000LL;
                }();
                LARGE_INTEGER syncStartQpc{};
                bool hasStartQpc = false;
                UINT deferredSyncedThisFrame = 0u;
                UINT heapSyncedThisScan = 0u;
                bool deferredBudgetHit = !allowDeferredUmaTex;
                bool totalBudgetHit = false;
                bool hasDeferredNextCursor = false;
                UINT nextCursor = 0u;
                const UINT startCursor = heap->bindlessSyncCursor_.load(std::memory_order_relaxed) % scanSlots;
                const auto checkTotalRollingBudget = [&](UINT curSlot) noexcept -> bool {
                    LARGE_INTEGER nowQpc{};
                    QueryPerformanceCounter(&nowQpc);
                    if (nowQpc.QuadPart - totalStartQpc.QuadPart >= kBindlessTotalQpcBudgetTicks) {
                        if (!hasDeferredNextCursor) {
                            nextCursor = curSlot;
                            hasDeferredNextCursor = true;
                        }
                        totalBudgetHit = true;
                        return true;
                    }
                    return false;
                };

                const auto processCandidateSlot = [&](UINT slot, const CpuMirrorToken* preReadTok) noexcept -> bool {
                    const uint64_t prevSig =
                        (slot < sigCount)
                            ? sigs[slot].load(std::memory_order_relaxed)
                            : 0ull;
                    CpuMirrorToken tok{};
                    uint64_t sig = 0ull;
                    if (preReadTok != nullptr) {
                        tok = *preReadTok;
                        if (tok.magic == kCpuMirrorTokenMagic) {
                            sig = ComputeCpuMirrorTokenSig(tok);
                        }
                    } else {
                        const uint8_t* const slotPtr = basePtr + SIZE_T{slot} * slotStride;
                        if (validated) {
                            std::memcpy(&tok, slotPtr, sizeof(CpuMirrorToken));
                        } else if (!descriptor_bridge_detail::SehCopyMemory(&tok, slotPtr, sizeof(CpuMirrorToken))) {
                            return false;
                        }
                        if (tok.magic == kCpuMirrorTokenMagic) {
                            sig = ComputeCpuMirrorTokenSig(tok);
                        }
                    }
                    if (sig == prevSig) {
                        return true;
                    }
                    if (sig != 0ull &&
                        UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv &&
                        prevSig != 0ull &&
                        prevSig != ComputeFailedTokenSig(sig) &&
                        (prevSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask)) {
                        return true;
                    }
                    if (sig != 0ull && !retryFailedSlots && prevSig == ComputeFailedTokenSig(sig)) {
                        return true;
                    }
                    CpuMirrorToken effectiveTok = tok;
                    const uint64_t pendingSeq = (sig != 0ull && IsPendingRawToken(tok)) ? tok.view.reserved : 0ull;
                    if (pendingSeq != 0ull) {
                        CpuMirrorToken resolved{};
                        if (ResolvePendingRawToken(tok, true, resolved, nullptr)) {
                            effectiveTok = resolved;
                        } else {
                            effectiveTok = CpuMirrorToken{};
                        }
                    }
                    const bool isNewDeferredTex =
                        (sig != 0ull) &&
                        (effectiveTok.magic == kCpuMirrorTokenMagic) &&
                        (UnpackKind(effectiveTok.kindAndGen) == kCpuMirrorKindDeferredUmaTex);
                    if (isNewDeferredTex) {
                        if (!deferredBudgetHit) {
                            if (!hasStartQpc) {
                                QueryPerformanceCounter(&syncStartQpc);
                                hasStartQpc = true;
                            }
                            if (deferredSyncedThisFrame >= kMaxBindlessDeferredPerFrame) {
                                deferredBudgetHit = true;
                            } else if (deferredSyncedThisFrame > 0u) {
                                LARGE_INTEGER nowQpc{};
                                QueryPerformanceCounter(&nowQpc);
                                if (nowQpc.QuadPart - syncStartQpc.QuadPart >= kBindlessQpcBudgetTicks) {
                                    deferredBudgetHit = true;
                                }
                            }
                        }
                        if (deferredBudgetHit) {
                            if (!hasDeferredNextCursor) {
                                nextCursor = slot;
                                hasDeferredNextCursor = true;
                            }
                            return true;
                        }
                    }
                    if (heapSyncedThisScan >= kMinTotalSyncedBeforeBudgetCheck &&
                        (heapSyncedThisScan & 15u) == 0u &&
                        checkTotalRollingBudget(slot)) {
                        return false;
                    }
                    if (SyncDirectMirroredSlot(*heap, slot, effectiveTok, /*allowForceCbvRestage=*/false, sig, pendingSeq)) {
                        ++totalSynced;
                        ++heapSyncedThisScan;
                        cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                        if (isNewDeferredTex) {
                            ++deferredSyncedThisFrame;
                        }
                    }
                    return true;
                };

                const auto scanRange = [&](UINT rangeBegin, UINT rangeEnd) noexcept -> bool {
                    if (rangeBegin >= rangeEnd) {
                        return true;
                    }
                    UINT slotsSinceBudgetCheck = 0u;
                    if (!validated && slotStride == sizeof(CpuMirrorToken)) {
                        std::array<CpuMirrorToken, 128u> chunk{};
                        for (UINT pos = rangeBegin; pos < rangeEnd; pos += 128u) {
                            if (slotsSinceBudgetCheck >= 4096u) {
                                slotsSinceBudgetCheck = 0u;
                                if (checkTotalRollingBudget(pos)) {
                                    return false;
                                }
                            }
                            const UINT chunkLen = (std::min)(128u, rangeEnd - pos);
                            slotsSinceBudgetCheck += chunkLen;
                            if (!descriptor_bridge_detail::SehCopyMemory(
                                    chunk.data(),
                                    basePtr + SIZE_T{pos} * slotStride,
                                    SIZE_T{chunkLen} * sizeof(CpuMirrorToken))) {
                                return false;
                            }
                            for (UINT i = 0u; i < chunkLen; ++i) {
                                const UINT slot = pos + i;
                                const bool isTok = (chunk[i].magic == kCpuMirrorTokenMagic);
                                if (!isTok) {
                                    const UINT w = slot >> 6u;
                                    if (nzBits && w < nzWords &&
                                        (nzBits[w].load(std::memory_order_acquire) &
                                         (uint64_t{1} << (slot & 63u))) == 0ull) {
                                        continue;
                                    }
                                    if (!sigs || slot >= sigCount ||
                                        sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                                        continue;
                                    }
                                }
                                if (!processCandidateSlot(slot, &chunk[i])) {
                                    return false;
                                }
                            }
                        }
                        return true;
                    }
                    UINT slot = rangeBegin;
                    while (slot < rangeEnd) {
                        if (slotsSinceBudgetCheck >= 4096u) {
                            slotsSinceBudgetCheck = 0u;
                            if (checkTotalRollingBudget(slot)) {
                                return false;
                            }
                        }
                        const UINT wordIdx = slot >> 6u;
                        const UINT blockEnd = (std::min)(rangeEnd, (wordIdx + 1u) << 6u);
                        slotsSinceBudgetCheck += (blockEnd - slot);
                        const uint64_t nzWord =
                            (nzBits && wordIdx < nzWords)
                                ? nzBits[wordIdx].load(std::memory_order_acquire)
                                : ~uint64_t{0};
                        if (validated && nzWord == 0ull && slotStride == sizeof(CpuMirrorToken)) {
                            const uint8_t* p = basePtr + SIZE_T{slot} * sizeof(CpuMirrorToken);
                            while (slot + 4u <= blockEnd) {
                                uint32_t m0 = 0u, m1 = 0u, m2 = 0u, m3 = 0u;
                                std::memcpy(&m0, p + 0u, 4u);
                                std::memcpy(&m1, p + 32u, 4u);
                                std::memcpy(&m2, p + 64u, 4u);
                                std::memcpy(&m3, p + 96u, 4u);
                                if (((m0 == kCpuMirrorTokenMagic) | (m1 == kCpuMirrorTokenMagic) |
                                     (m2 == kCpuMirrorTokenMagic) | (m3 == kCpuMirrorTokenMagic)) != 0) {
                                    if (m0 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 0u, nullptr)) {
                                        return false;
                                    }
                                    if (m1 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 1u, nullptr)) {
                                        return false;
                                    }
                                    if (m2 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 2u, nullptr)) {
                                        return false;
                                    }
                                    if (m3 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 3u, nullptr)) {
                                        return false;
                                    }
                                }
                                p += 128u;
                                slot += 4u;
                            }
                            while (slot < blockEnd) {
                                uint32_t m = 0u;
                                std::memcpy(&m, p, 4u);
                                if (m == kCpuMirrorTokenMagic && !processCandidateSlot(slot, nullptr)) {
                                    return false;
                                }
                                p += 32u;
                                ++slot;
                            }
                            continue;
                        }
                        for (; slot < blockEnd; ++slot) {
                            const uint8_t* const slotPtr = basePtr + SIZE_T{slot} * slotStride;
                            uint32_t magic = 0u;
                            if (validated) {
                                std::memcpy(&magic, slotPtr, sizeof(magic));
                            } else if (!descriptor_bridge_detail::SehCopyMemory(&magic, slotPtr, sizeof(magic))) {
                                return false;
                            }
                            if (magic != kCpuMirrorTokenMagic) {
                                if ((nzWord & (uint64_t{1} << (slot & 63u))) == 0ull) {
                                    continue;
                                }
                                if (!sigs || slot >= sigCount ||
                                    sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                                    continue;
                                }
                                CpuMirrorToken emptyTok{};
                                if (!processCandidateSlot(slot, &emptyTok)) {
                                    return false;
                                }
                                continue;
                            }
                            if (!processCandidateSlot(slot, nullptr)) {
                                return false;
                            }
                        }
                    }
                    return true;
                };

                if (scanRange(startCursor, scanSlots) && !totalBudgetHit && startCursor > 0u) {
                    static_cast<void>(scanRange(0u, startCursor));
                }
                if (!totalBudgetHit && !hasDeferredNextCursor) {
                    heap->lastFailedRetryEpoch_.store(curTopoEpoch, std::memory_order_release);
                    heap->bindlessSyncCursor_.store(0u, std::memory_order_relaxed);
                } else {
                    heap->bindlessSyncCursor_.store(nextCursor % scanSlots, std::memory_order_relaxed);
                }
            }
        }
        // Sync mirrored shader-visible SAMPLER heaps (max 2048 slots; fast full sweep).
        const auto& samplerHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)];
        for (Heap* heap : samplerHeaps) {
            if (!heap || !heap->visible_ || !heap->mirrorXboxCpu_) {
                continue;
            }
            const UINT directSlots = heap->DirectVisibleCount();
            const UINT slotStride = heap->cpuRanges_[0].increment;
            if (directSlots == 0u || slotStride < sizeof(SamplerMirrorToken) || heap->cpuRanges_[0].base == 0ull) {
                continue;
            }
            const UINT syncedSamplers = SyncDirectMirroredSamplerRange(*heap, 0u, directSlots);
            if (syncedSamplers > 0u) {
                totalSynced += syncedSamplers;
                cpuMirrorStats_.bindlessSlots.fetch_add(syncedSamplers, std::memory_order_relaxed);
            }
        }
        cpuMirrorStats_.writeWatchActive.store(activeWatchHeaps, std::memory_order_relaxed);
        return totalSynced;
    }

    // Write-time zero-decode staging for WriteShaderResourceViewX (0x230) and
    // WriteUnorderedAccessViewX (0x238). Records the raw Scarlett descriptor bytes into the
    // heap's paged slot array, sets the per-heap AtomicU64 dirty bit, and stamps a 32-byte
    // PendingRaw CpuMirrorToken into mirrored Xbox CPU memory so raw CPU memcpy copies
    // remain resolvable even if this source slot is later overwritten.
    HRESULT StagePendingRawWrite(SIZE_T destination,
                                 bool isUav,
                                 const void* resBytes,
                                 uint8_t resLen,
                                 const void* viewBytes,
                                 uint8_t viewLen,
                                 uint64_t* outSeq = nullptr,
                                 bool* outDeduplicated = nullptr) noexcept
    {
        if (outSeq) {
            *outSeq = 0ull;
        }
        if (outDeduplicated) {
            *outDeduplicated = false;
        }
        if (!destination || !resBytes || !viewBytes || resLen == 0u || resLen > 56u ||
            viewLen == 0u || viewLen > 64u) {
            return E_INVALIDARG;
        }
        BridgeSharedLockGuard lock(*this);
        const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1u);
        if (!span.heap) {
            return E_INVALIDARG;
        }
        Heap& heap = *span.heap;
        if (!heap.pendingRawPages_ || !heap.pendingRawDirtyBits_ || !heap.pendingRawStripes_) {
            return E_NOTIMPL;
        }
        const bool mirrorToken =
            heap.mirrorXboxCpu_ &&
            heap.cpuRanges_[0].increment >= sizeof(CpuMirrorToken);
        if (!mirrorToken && !CanMirror(span)) {
            return E_ACCESSDENIED;
        }
        if (Heap::PendingRawSlot* existing = heap.GetPendingRawSlot(span.index)) {
            const uint32_t curTopoEpochLow =
                static_cast<uint32_t>(vaTopologyEpoch_.load(std::memory_order_acquire) & 0xFFFFFFFFull);
            std::shared_lock stripeLock(heap.PendingRawStripe(span.index).lock);
            const uint8_t uavFlag = isUav ? 1u : 0u;
            if (existing->state != Heap::kPendingStateEmpty &&
                existing->isUav == uavFlag &&
                existing->resLen == resLen &&
                existing->viewLen == viewLen &&
                std::memcmp(existing->resBytes, resBytes, resLen) == 0 &&
                std::memcmp(existing->viewBytes, viewBytes, viewLen) == 0) {
                bool stateReusable = false;
                if (existing->state == Heap::kPendingStatePending) {
                    stateReusable = heap.IsPendingRawDirty(span.index);
                } else if (existing->state == Heap::kPendingStateMaterializedOk) {
                    stateReusable = !cpuCopyMirrorEnabled_.load(std::memory_order_acquire) ||
                                    IsCpuMirrorTokenLive(existing->cachedMirrorToken);
                } else if (existing->state == Heap::kPendingStateMaterializedNull) {
                    stateReusable = (existing->reserved == curTopoEpochLow);
                }
                if (stateReusable && mirrorToken) {
                    const auto& alias = heap.cpuRanges_[0];
                    const void* aliasSrc = reinterpret_cast<const void*>(
                        static_cast<SIZE_T>(alias.At(span.index)));
                    CpuMirrorToken curTok{};
                    bool readOk = false;
                    if (heap.mirrorRangeValidated_ &&
                        ((static_cast<UINT64>(reinterpret_cast<uintptr_t>(aliasSrc)) & 4095ull) +
                         sizeof(CpuMirrorToken) <= 4096ull)) {
                        std::memcpy(&curTok, aliasSrc, sizeof(CpuMirrorToken));
                        readOk = true;
                    } else {
                        readOk = descriptor_bridge_detail::SehCopyMemory(
                            &curTok, aliasSrc, sizeof(CpuMirrorToken));
                    }
                    stateReusable = readOk &&
                                    curTok.magic == kCpuMirrorTokenMagic &&
                                    IsPendingRawToken(curTok) &&
                                    curTok.view.reserved == existing->seq;
                }
                if (stateReusable) {
                    const uint64_t existingSeq = existing->seq;
                    stripeLock.unlock();
                    if (outSeq) {
                        *outSeq = existingSeq;
                    }
                    if (outDeduplicated) {
                        *outDeduplicated = true;
                    }
                    return S_OK;
                }
            }
        }
        Heap::PendingRawSlot* slot = heap.EnsurePendingRawSlot(span.index);
        if (!slot) {
            return E_OUTOFMEMORY;
        }
        const uint32_t localSeq = AllocatePendingRawLocalSeq();
        const uint64_t contentHash = mirrorToken
            ? HashPendingRawBytes(isUav, resBytes, resLen, viewBytes, viewLen)
            : 0ull;
        const uint32_t contentId = mirrorToken
            ? pendingRawHistory_.InternContent(isUav, resBytes, resLen, viewBytes, viewLen, contentHash)
            : 0u;
        const uint64_t seq = (uint64_t{contentId} << 32u) | uint64_t{localSeq};
        CpuMirrorToken pendingTok{};
        if (mirrorToken) {
            pendingTok = BuildPendingRawMirrorToken(
                heap.heapId_, span.index, seq, isUav, contentHash);
        }
        uint64_t spilledSeq = 0ull;
        CpuMirrorToken spilledTok{};
        {
            std::unique_lock stripeLock(heap.PendingRawStripe(span.index).lock);
            if (slot->state == Heap::kPendingStateMaterializedOk && slot->seq != 0ull && mirrorToken) {
                spilledSeq = slot->seq;
                spilledTok = slot->cachedMirrorToken;
            }
            std::memcpy(slot->resBytes, resBytes, resLen);
            if (resLen < sizeof(slot->resBytes)) {
                std::memset(slot->resBytes + resLen, 0, sizeof(slot->resBytes) - resLen);
            }
            std::memcpy(slot->viewBytes, viewBytes, viewLen);
            if (viewLen < sizeof(slot->viewBytes)) {
                std::memset(slot->viewBytes + viewLen, 0, sizeof(slot->viewBytes) - viewLen);
            }
            slot->resLen = resLen;
            slot->viewLen = viewLen;
            slot->isUav = isUav ? 1u : 0u;
            slot->state = Heap::kPendingStatePending;
            slot->reserved = 0u;
            std::atomic_ref<uint64_t>(slot->seq).store(seq, std::memory_order_release);
            slot->cachedMirrorToken = CpuMirrorToken{};
            if (mirrorToken) {
                const auto& alias = heap.cpuRanges_[0];
                void* aliasDst = reinterpret_cast<void*>(static_cast<SIZE_T>(alias.At(span.index)));
                bool writeOk = false;
                if (heap.mirrorRangeValidated_ &&
                    ((static_cast<UINT64>(reinterpret_cast<uintptr_t>(aliasDst)) & 4095ull) +
                     alias.increment <= 4096ull)) {
                    std::memcpy(aliasDst, &pendingTok, sizeof(CpuMirrorToken));
                    if (alias.increment > sizeof(CpuMirrorToken)) {
                        std::memset(static_cast<uint8_t*>(aliasDst) + sizeof(CpuMirrorToken), 0,
                                    alias.increment - sizeof(CpuMirrorToken));
                    }
                    writeOk = true;
                } else {
                    writeOk = descriptor_bridge_detail::SehCopyMemory(
                        aliasDst, &pendingTok, sizeof(CpuMirrorToken));
                    if (writeOk && alias.increment > sizeof(CpuMirrorToken)) {
                        writeOk = descriptor_bridge_detail::SehZeroMemory(
                            static_cast<uint8_t*>(aliasDst) + sizeof(CpuMirrorToken),
                            alias.increment - sizeof(CpuMirrorToken));
                    }
                }
                if (!writeOk) {
                    slot->state = Heap::kPendingStateEmpty;
                    std::atomic_ref<uint64_t>(slot->seq).store(0ull, std::memory_order_release);
                    return E_ACCESSDENIED;
                }
            }
            heap.SetPendingRawDirty(span.index);
            heap.ClearDeferredTexPending(span.index);
            heap.initialized_[span.index].store(Heap::kSlotStatePendingRaw, std::memory_order_release);
            heap.slotQuickKeys_[span.index].store(0ull, std::memory_order_release);
            heap.InvalidateWriteMemo(span.index);
        }
        if (spilledSeq != 0ull) {
            pendingRawHistory_.UpdateMaterialized(spilledSeq, true, spilledTok, 0u);
        }
        if (outSeq) {
            *outSeq = seq;
        }
        return S_OK;
    }

    UINT EnsureGpuRangeMaterialized(UINT64 gpuHandle, UINT count) const noexcept
    {
        if (!gpuHandle || count == 0u) {
            return 0u;
        }
        BridgeSharedLockGuard lock(*this);
        for (Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
            if (!heap || !heap->visible_) {
                continue;
            }
            UINT index = 0u;
            for (const auto& range : heap->gpuRanges_) {
                if (range.Index(gpuHandle, 1u, index) && index < heap->LogicalCount()) {
                    const UINT clamped = (std::min)(count, heap->LogicalCount() - index);
                    return MaterializePendingRawRangeLocked(*heap, index, clamped);
                }
            }
        }
        return 0u;
    }

    bool HasAnyShaderVisiblePendingRawDirty() const noexcept
    {
        return shaderVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull;
    }

    bool HasAnyShaderVisibleDeferredTexPending() const noexcept
    {
        return shaderVisibleDeferredTexPendingCount_.load(std::memory_order_acquire) != 0ull;
    }

    UINT MaterializeDirtyForVisibleHeap(ID3D12DescriptorHeap* visibleHeap) const noexcept
    try
    {
        // Lock-free fast path: GPU ResourceDescriptorHeap[] can only index direct-visible
        // slots of shader-visible heaps; never scan or materialize CPU-staging heaps here.
        const bool hasPendingRaw =
            shaderVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull;
        if (!visibleHeap || !hasPendingRaw) {
            return 0u;
        }
        const uint64_t startEpoch = shaderVisiblePendingRawEpoch_.load(std::memory_order_acquire);
        if (lastMatCleanEpoch_.load(std::memory_order_acquire) == startEpoch &&
            lastMatCleanHeap_.load(std::memory_order_acquire) == visibleHeap &&
            shaderVisiblePendingRawEpoch_.load(std::memory_order_acquire) == startEpoch) {
            return 0u;
        }
        // Buffers, UAVs, and already-cached textures materialize immediately from
        // pendingRawDirtyBits_. Uncreated deferred UMA textures stay queued in
        // deferredTexPendingBits_ and are drained by SyncPlacedMirroredHeaps at
        // submission time so compute/draw recording threads never stall on
        // synchronous D3D12 texture creation and detile submission.
        BridgeSharedLockGuard lock(*this);
        Heap* boundHeap = nullptr;
        for (Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
            if (heap && heap->visible_.Get() == visibleHeap) {
                boundHeap = heap;
                break;
            }
        }
        if (!boundHeap || boundHeap->DirectVisibleCount() == 0u) {
            return 0u;
        }
        UINT total = 0u;
        if (boundHeap->directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
            total += MaterializePendingRawRangeLocked(
                *boundHeap, 0u, boundHeap->DirectVisibleCount(), false, 0LL, 0u);
        }
        if (boundHeap->directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) == 0ull &&
            shaderVisiblePendingRawEpoch_.load(std::memory_order_acquire) == startEpoch) {
            lastMatCleanHeap_.store(visibleHeap, std::memory_order_relaxed);
            lastMatCleanEpoch_.store(startEpoch, std::memory_order_release);
        }
        return total;
    }
    catch (...) {
        return 0u;
    }

    bool ResolvePendingRawTokenForExternal(const CpuMirrorToken& tok,
                                           CpuMirrorToken& outRealToken,
                                           PendingRawMaterializeResult* outResult = nullptr) const noexcept
    {
        return ResolvePendingRawToken(tok, true, outRealToken, outResult);
    }

    bool TryResolveGpuToStagingCpu(UINT64 handle, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE& outStagingCpu) const noexcept
    {
        outStagingCpu = {};
        if (!count || handle == 0ull) {
            return false;
        }
        BridgeSharedLockGuard lock(*this);
        for (Heap* heap : heaps_) {
            if (!heap->visible_) {
                continue;
            }
            UINT index = 0;
            for (const auto& range : heap->gpuRanges_) {
                if (range.Index(handle, count, index)) {
                    if (index < heap->LogicalCount() && count <= heap->LogicalCount() - index) {
                        if (heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                            heap->pendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
                            (void)MaterializePendingRawRangeLocked(*heap, index, count);
                        }
                        outStagingCpu = heap->CpuAt(index);
                        return outStagingCpu.ptr != 0u;
                    }
                    return false;
                }
            }
        }
        return false;
    }

    HRESULT CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
    {
        return CreateConstantBufferViewWithNativeCpu(desc, dest, nullptr);
    }

    HRESULT CreateConstantBufferViewWithNativeCpu(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
                                                  void* outDescBytes = nullptr,
                                                  UINT outDescMaxBytes = 0u,
                                                  UINT* outDescBytesLen = nullptr,
                                                  bool* outMirrored = nullptr,
                                                  UINT64 cbvTitleAddr = 0ull,
                                                  UINT cbvTitleSize = 0u)
    {
        if (outNativeCpu) {
            *outNativeCpu = {};
        }
        if (outDescBytesLen) {
            *outDescBytesLen = 0u;
        }
        if (outMirrored) {
            *outMirrored = false;
        }
        D3D12_CONSTANT_BUFFER_VIEW_DESC stagedDesc{};
        const D3D12_CONSTANT_BUFFER_VIEW_DESC* effectiveDesc = desc;
        UINT64 effectiveTitleAddr = cbvTitleAddr;
        UINT effectiveTitleSize = cbvTitleSize;
        if (desc && !IsValidCbvDesc(*desc)) {
            if (!IsStageableUnalignedCbvDesc(*desc)) {
                Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
                return E_INVALIDARG;
            }
            constexpr UINT kMaxCbvBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
            const UINT64 srcAddr = (cbvTitleAddr != 0ull) ? cbvTitleAddr : desc->BufferLocation;
            const UINT rawSrcSize = (cbvTitleSize != 0u) ? cbvTitleSize : desc->SizeInBytes;
            const UINT cappedSize = (std::min)(rawSrcSize, kMaxCbvBytes);
            bool stagedOk = false;
            if (cbvRestageFn_.load(std::memory_order_acquire) != nullptr && srcAddr != 0ull && cappedSize != 0u) {
                CbvRestageFn fn = nullptr;
                void* ctx = nullptr;
                {
                    std::shared_lock cbvLock(cbvRestageLock_);
                    fn = cbvRestageFn_.load(std::memory_order_relaxed);
                    ctx = cbvRestageCtx_;
                }
                if (fn && SUCCEEDED(fn(ctx, srcAddr, cappedSize, stagedDesc)) && IsValidCbvDesc(stagedDesc)) {
                    stagedOk = true;
                }
            }
            if (!stagedOk) {
                stagedOk = StageUnalignedCbvToScratch(srcAddr, cappedSize, stagedDesc, nullptr);
            }
            if (!stagedOk) {
                Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
                return E_INVALIDARG;
            }
            effectiveDesc = &stagedDesc;
            if (effectiveTitleAddr == 0ull) {
                effectiveTitleAddr = srcAddr;
            }
            if (effectiveTitleSize == 0u) {
                effectiveTitleSize = cappedSize;
            }
        }
        return WriteConstantBufferViewImpl(
            effectiveDesc, dest, outNativeCpu, outDescBytes, outDescMaxBytes, outDescBytesLen,
            outMirrored, effectiveTitleAddr, effectiveTitleSize);
    }

    HRESULT CreateShaderResourceView(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                     D3D12_CPU_DESCRIPTOR_HANDLE dest)
    {
        return CreateShaderResourceViewWithNativeCpu(resource, desc, dest, nullptr);
    }

    // Fast path for repeated identical descriptor writes (e.g. from WriteShaderResourceViewX
    // input-content cache): if the destination slot is already initialized, has no lazy/shadow
    // metadata, and its native staging descriptor bytes already match expectedBytes verbatim,
    // skip both ID3D12Device::CreateShaderResourceView and CopyDescriptorsSimple (only
    // refreshing the Xbox CPU mirror if needed).
    bool TryReuseIdenticalSrvSlot(SIZE_T destination,
                                  const void* expectedBytes,
                                  UINT expectedBytesLen,
                                  D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu = nullptr,
                                  bool* outMirrored = nullptr) const
    {
        if (outNativeCpu) {
            *outNativeCpu = {};
        }
        if (outMirrored) {
            *outMirrored = false;
        }
        if (!expectedBytes || expectedBytesLen == 0u || expectedBytesLen > 64u) {
            return false;
        }
        BridgeSharedLockGuard lock(*this);
        const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
        if (!span.heap) {
            return false;
        }
        const Heap& heap = *span.heap;
        if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && heap.mirrorXboxCpu_) {
            return false;
        }
        if (heap.initialized_[span.index].load(std::memory_order_acquire) != Heap::kSlotStateNative ||
            heap.HasMetaBit(span.index) || heap.IsDirty(span.index) || heap.IsPendingRawDirty(span.index)) {
            return false;
        }
        const UINT descBytes = heap.cpuRanges_[1].increment;
        if (descBytes == 0u || descBytes > 64u || expectedBytesLen != descBytes) {
            return false;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = heap.CpuAt(span.index);
        uint8_t curNative[64]{};
        if (!descriptor_bridge_detail::SehCopyMemory(
                curNative, reinterpret_cast<const void*>(nativeSlot.ptr), descBytes)) {
            return false;
        }
        if (std::memcmp(curNative, expectedBytes, descBytes) != 0) {
            return false;
        }
        if (heap.mirrorXboxCpu_) {
            if (!CanMirror(span)) {
                return false;
            }
            void* aliasDst = reinterpret_cast<void*>(static_cast<SIZE_T>(heap.cpuRanges_[0].At(span.index)));
            uint8_t curAlias[64]{};
            if (!descriptor_bridge_detail::SehCopyMemory(curAlias, aliasDst, descBytes)) {
                return false;
            }
            if (std::memcmp(curAlias, expectedBytes, descBytes) != 0) {
                if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, expectedBytes, descBytes)) {
                    return false;
                }
            }
            if (outMirrored) {
                *outMirrored = true;
            }
        }
        if (outNativeCpu) {
            *outNativeCpu = nativeSlot;
        }
        return true;
    }

    // Driver-free fast path for mock-mode tagged SRVs (e.g. lazy buffer SRVs and
    // deferred UMA texture SRVs). Stamps a unique synthetic token directly into
    // the Xbox CPU mirror without calling ID3D12Device::CreateShaderResourceView
    // or CopyDescriptorsSimple, and marks the slot kSlotStateSynthetic so any
    // subsequent CopyDescriptors* preserves the synthetic token in Xbox mirrors
    // while placing a valid NULL SRV into any shader-visible desktop destination.
    // Returns S_FALSE when the target heap is not Xbox-CPU-mirrored or has an
    // incompatible stride so callers can cleanly fall back to the native path.
    HRESULT WriteSyntheticDescriptor(SIZE_T destination,
                                     const void* tokenBytes,
                                     UINT tokenBytesLen,
                                     D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu = nullptr,
                                     bool* outMirrored = nullptr,
                                     UINT encodedStride = 0u) noexcept
    {
        if (outNativeCpu) {
            *outNativeCpu = {};
        }
        if (outMirrored) {
            *outMirrored = false;
        }
        if (!tokenBytes || tokenBytesLen < synthetic_descriptor::kMinSyntheticBytes) {
            return E_INVALIDARG;
        }
        BridgeSharedLockGuard lock(*this);
        const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
        if (!span.heap) {
            return E_INVALIDARG;
        }
        Heap& heap = *span.heap;
        ClearPendingRawSlot(heap, span.index);
        if (!heap.mirrorXboxCpu_) {
            return S_FALSE;
        }
        const UINT stride = heap.cpuRanges_[0].increment;
        if (stride < synthetic_descriptor::kMinSyntheticBytes || stride > 64u || tokenBytesLen < stride) {
            return S_FALSE;
        }
        if (!CanMirror(span)) {
            return E_ACCESSDENIED;
        }
        std::lock_guard viewLock(heap.ViewStripe(span.index).mutex);
        ClearNativeViewSlot(heap, span.index);
        (void)ResetNativeViewLocked(heap, span.index);
        heap.initialized_[span.index].store(Heap::kSlotStateUninitialized, std::memory_order_release);
        heap.SetEncodedStride(span.index, 0u);
        if (heap.HasMetaBit(span.index)) {
            std::unique_lock heapLock(heap.heapMutex_);
            if (!heap.uavShadowSlots_.empty() && heap.EraseUavShadowLocked(span.index)) {
                heap.uavShadowCount_.store(
                    static_cast<uint32_t>(heap.uavShadowSlots_.size()), std::memory_order_release);
            }
            if (!heap.lazyUavSlots_.empty() && heap.lazyUavSlots_.erase(span.index) != 0u) {
                heap.lazyUavCount_.store(
                    static_cast<uint32_t>(heap.lazyUavSlots_.size()), std::memory_order_release);
            }
            if (!heap.lazySrvSlots_.empty() && heap.lazySrvSlots_.erase(span.index) != 0u) {
                heap.lazySrvCount_.store(
                    static_cast<uint32_t>(heap.lazySrvSlots_.size()), std::memory_order_release);
            }
            heap.ClearMetaBit(span.index);
        }
        void* aliasDst = reinterpret_cast<void*>(static_cast<SIZE_T>(heap.cpuRanges_[0].At(span.index)));
        if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, tokenBytes, stride)) {
            return E_ACCESSDENIED;
        }
        heap.initialized_[span.index].store(Heap::kSlotStateSynthetic, std::memory_order_release);
        heap.SetEncodedStride(span.index, encodedStride);
        if (auto* sigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire)) {
            if (span.index < heap.lastSyncedTokenSigCount_) {
                sigs[span.index].store(0ull, std::memory_order_release);
            }
        }
        heap.ClearDirectCbvSlotBound(span.index);
        if (outNativeCpu) {
            *outNativeCpu = heap.CpuAt(span.index);
        }
        if (outMirrored) {
            *outMirrored = true;
        }
        return S_OK;
    }

    HRESULT CreateShaderResourceViewWithNativeCpu(ID3D12Resource* resource,
                                                  const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
                                                  void* outDescBytes = nullptr,
                                                  UINT outDescMaxBytes = 0u,
                                                  UINT* outDescBytesLen = nullptr,
                                                  bool* outMirrored = nullptr,
                                                  bool skipReconcileForTrustedBuffer = false)
    {
        if (outNativeCpu) {
            *outNativeCpu = {};
        }
        if (outDescBytesLen) {
            *outDescBytesLen = 0u;
        }
        if (outMirrored) {
            *outMirrored = false;
        }
        if (skipReconcileForTrustedBuffer && resource && desc) {
            return WriteWithNativeOutput<&ID3D12Device::CreateShaderResourceView>(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, outNativeCpu,
                outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored, resource, desc);
        }
        if (auto* sr = ScarlettResource::TryFromResource(resource); sr && !sr->IsMaterialized()) {
            const D3D12_RESOURCE_DESC& plannedDesc = sr->PlannedNativeDesc();
            const D3D12_RESOURCE_DESC& scarlettDesc = sr->ScarlettDesc();
            constexpr D3D12_RESOURCE_FLAGS kNativeRtDsFlags =
                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            constexpr D3D12_RESOURCE_FLAGS kTitleGpuWriteFlags =
                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            const bool shouldDefer =
                ((plannedDesc.Flags & kNativeRtDsFlags) != 0) ||
                ((scarlettDesc.Flags & kTitleGpuWriteFlags) != 0) ||
                (plannedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                 sr->EstimatedBytes() >= 256ull * 1024ull);
            if (shouldDefer) {
                return RecordLazyShaderResourceView(
                    sr, desc, dest, outNativeCpu, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored);
            }
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
        ScarlettViewReconcileResult result{};
        desc = ReconcileDesktopSrvDesc(
            *device_.Get(), resource, desc, reconciled, DXGI_FORMAT_UNKNOWN, &result);
        if (result.descReadFailed || (!resource && !desc)) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return E_INVALIDARG;
        }
        if (result.unsupportedOnDevice) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return DXGI_ERROR_UNSUPPORTED;
        }
        const bool hadInputResource = (resource != nullptr);
        resource = ScarlettResource::Unwrap(resource);
        if (hadInputResource && !resource) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return E_OUTOFMEMORY;
        }
        return WriteWithNativeOutput<&ID3D12Device::CreateShaderResourceView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, outNativeCpu,
            outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored, resource, desc);
    }

    HRESULT CreateUnorderedAccessView(ID3D12Resource* resource, ID3D12Resource* counter,
                                      const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
    {
        return CreateUnorderedAccessViewWithNativeCpu(resource, counter, desc, dest, nullptr);
    }

    HRESULT CreateUnorderedAccessViewWithNativeCpu(ID3D12Resource* resource, ID3D12Resource* counter,
                                                   const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                                   D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                   D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
                                                   const D3D12_RESOURCE_DESC* knownNativeDesc = nullptr)
    {
        if (outNativeCpu) {
            *outNativeCpu = {};
        }
        if (auto* sr = ScarlettResource::TryFromResource(resource); sr && !sr->IsMaterialized()) {
            return RecordLazyUnorderedAccessView(sr, counter, desc, dest, outNativeCpu);
        }
        auto* original = resource;
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc = desc;
        resource = ScarlettResource::Unwrap(resource);
        counter = ScarlettResource::Unwrap(counter);
        if (!resource && (!desc || counter)) {
            return E_INVALIDARG;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
        ScarlettViewReconcileResult uavDiag{};
        desc = ReconcileDesktopUavDesc(*device_.Get(), original, rawDesc, reconciled, DXGI_FORMAT_UNKNOWN, &uavDiag);
        if (uavDiag.descReadFailed || (!resource && !desc)) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return E_INVALIDARG;
        }
        if (!resource) {
            return WriteWithNativeCpu<&ID3D12Device::CreateUnorderedAccessView>(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, outNativeCpu, resource, counter, desc);
        }

        const D3D12_RESOURCE_DESC resDesc = knownNativeDesc ? *knownNativeDesc : resource->GetDesc();
        const bool needsShadow =
            !(resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
            uavDiag.requiresTypelessResource ||
            uavDiag.unsupportedOnDevice ||
            resDesc.SampleDesc.Count > 1u ||
            (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
             desc && desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
             desc->Texture2DArray.ArraySize != UINT_MAX &&
             (UINT64{desc->Texture2DArray.FirstArraySlice} + UINT64{desc->Texture2DArray.ArraySize}) >
                 resDesc.DepthOrArraySize);

        if (!needsShadow) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC clampedDesc{};
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* effectiveDesc =
                ClampUavDescToResource(resDesc, desc, clampedDesc);
            return WriteWithNativeCpu<&ID3D12Device::CreateUnorderedAccessView>(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, outNativeCpu, resource, counter, effectiveDesc);
        }

        D3D12_UNORDERED_ACCESS_VIEW_DESC rawSnapshot{};
        const bool hasRawSnapshot = rawDesc && view_reconcile_detail::ReadDescSafe(rawDesc, rawSnapshot);
        const DXGI_FORMAT requestedViewFmt = hasRawSnapshot
            ? TranslateScarlettFormatToDesktop(rawSnapshot.Format, ScarlettFormatUse::UnorderedAccess)
            : DXGI_FORMAT_UNKNOWN;

        D3D12_RESOURCE_DESC shadowDesc = resDesc;
        shadowDesc.Alignment = 0;
        shadowDesc.SampleDesc = {1u, 0u};
        shadowDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            shadowDesc.Format = DXGI_FORMAT_UNKNOWN;
            shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        } else {
            shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            shadowDesc.Format = MapShadowUavResourceFormat(shadowDesc.Format, requestedViewFmt);
            if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                desc && desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
                const UINT64 requestedCount = desc->Texture2DArray.ArraySize == UINT_MAX
                    ? 1ull
                    : (std::max)(UINT64{1u}, UINT64{desc->Texture2DArray.ArraySize});
                const UINT64 slices = UINT64{desc->Texture2DArray.FirstArraySlice} + requestedCount;
                if (slices > shadowDesc.DepthOrArraySize && slices <= 2048ull) {
                    shadowDesc.DepthOrArraySize = static_cast<UINT16>(slices);
                }
            }
        }

        const D3D12_HEAP_PROPERTIES defaultHeap{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0u, 0u};
        ComPtr<ID3D12Resource> shadowResource;
        const D3D12_RESOURCE_STATES shadowInitialState =
            (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                ? D3D12_RESOURCE_STATE_COMMON
                : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const HRESULT createHr = device_->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &shadowDesc, shadowInitialState,
            nullptr, IID_PPV_ARGS(shadowResource.GetAddressOf()));
        if (FAILED(createHr) || !shadowResource) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return DXGI_ERROR_UNSUPPORTED;
        }

        static_cast<void>(shadowResource->SetName(L"Scarlett UAV shadow"));
        D3D12_UNORDERED_ACCESS_VIEW_DESC shadowInputDesc{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowRawInput = rawDesc;
        if (hasRawSnapshot) {
            shadowInputDesc = rawSnapshot;
            shadowInputDesc.Format = MapShadowUavViewFormat(requestedViewFmt);
            shadowRawInput = &shadowInputDesc;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC shadowReconciled{};
        ScarlettViewReconcileResult shadowDiag{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc = ReconcileDesktopUavDesc(
            *device_.Get(), shadowResource.Get(), shadowRawInput, shadowReconciled, DXGI_FORMAT_UNKNOWN, &shadowDiag);
        if (shadowDiag.descReadFailed || shadowDiag.unsupportedOnDevice) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return DXGI_ERROR_UNSUPPORTED;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC clampedShadowDesc{};
        shadowUavDesc = ClampUavDescToResource(shadowResource->GetDesc(), shadowUavDesc, clampedShadowDesc);

        ID3D12Resource* effectiveCounter = counter;
        if (effectiveCounter &&
            (shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
             !shadowUavDesc || shadowUavDesc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER ||
             shadowUavDesc->Buffer.StructureByteStride == 0u ||
             !(effectiveCounter->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
            effectiveCounter = nullptr;
        }
        const UINT shadowEncodedStride = ViewStride(shadowUavDesc);
        if (effectiveCounter == nullptr && shadowUavDesc != nullptr) {
            if (shadowUavDesc != &clampedShadowDesc) {
                clampedShadowDesc = *shadowUavDesc;
            }
            if (TryConvertStructuredBufferUavToRaw(clampedShadowDesc)) {
                shadowUavDesc = &clampedShadowDesc;
            }
        }
        UavShadowEntry shadowEntry = BuildUavShadowEntry(
            std::move(shadowResource), resource, resDesc,
            hasRawSnapshot ? &rawSnapshot : desc, shadowUavDesc);
        return WriteUavWithShadow(dest, std::move(shadowEntry), effectiveCounter, shadowUavDesc, outNativeCpu, shadowEncodedStride);
    }

    HRESULT RecordLazyShaderResourceView(ScarlettResource* sr,
                                         const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                         D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                         D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu = nullptr,
                                         void* outDescBytes = nullptr,
                                         UINT outDescMaxBytes = 0u,
                                         UINT* outDescBytesLen = nullptr,
                                         bool* outMirrored = nullptr)
    {
        if (outNativeCpu) {
            *outNativeCpu = {};
        }
        if (outDescBytesLen) {
            *outDescBytesLen = 0u;
        }
        if (outMirrored) {
            *outMirrored = false;
        }
        if (!sr) {
            return E_INVALIDARG;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC rawCopy{};
        const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
        if (desc && !hasRawDesc) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return E_INVALIDARG;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
        ScarlettViewReconcileResult srvDiag{};
        const D3D12_SHADER_RESOURCE_VIEW_DESC* effDesc = ReconcileDesktopSrvDesc(
            *device_.Get(), sr, hasRawDesc ? &rawCopy : nullptr, reconciled, DXGI_FORMAT_UNKNOWN, &srvDiag);
        if (srvDiag.descReadFailed) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return E_INVALIDARG;
        }
        if (srvDiag.unsupportedOnDevice) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return DXGI_ERROR_UNSUPPORTED;
        }

        LazySrvSlot lazySlot{};
        lazySlot.resourceHandle = sr->GetLazyHandle();
        if (!lazySlot.resourceHandle) {
            return E_OUTOFMEMORY;
        }
        lazySlot.hasRawDesc = hasRawDesc;
        if (hasRawDesc) {
            lazySlot.rawDesc = rawCopy;
        }
        lazySlot.materialized = false;

        const D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = MakeNullSrvDesc(sr->PlannedNativeDesc(), effDesc);
        BridgeSharedLockGuard lock(*this);
        const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        if (!span.heap) {
            return E_INVALIDARG;
        }
        if (!CanMirror(span)) {
            return E_ACCESSDENIED;
        }
        ClearPendingRawSlot(*span.heap, span.index);
        const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
        std::lock_guard viewLock(span.heap->ViewStripe(span.index).mutex);
        (void)ResetNativeViewLocked(*span.heap, span.index);
        span.heap->SetEncodedStride(span.index, ViewStride(effDesc));
        device_->CreateShaderResourceView(nullptr, &nullSrv, nativeSlot);
        if (span.heap->HasRawTwinStaging()) {
            CopyNullRawTwinToHandle(*span.heap, span.heap->RawTwinStagingCpuAt(span.index));
        }
        if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && span.heap->mirrorXboxCpu_) {
            CpuMirrorToken mirrorTok{};
            const bool hasTok = InternLazySrvMirrorToken(
                lazySlot.resourceHandle, hasRawDesc ? &rawCopy : nullptr, ViewStride(effDesc), mirrorTok);
            if (!Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored,
                         hasTok ? &mirrorTok : nullptr, !hasTok)) {
                return E_ACCESSDENIED;
            }
        } else {
            if (!Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored)) {
                return E_ACCESSDENIED;
            }
        }
        {
            std::unique_lock heapLock(span.heap->heapMutex_);
            if (!span.heap->uavShadowSlots_.empty()) {
                if (span.heap->EraseUavShadowLocked(span.index)) {
                    span.heap->uavShadowCount_.store(
                        static_cast<uint32_t>(span.heap->uavShadowSlots_.size()), std::memory_order_release);
                }
            }
            if (!span.heap->lazyUavSlots_.empty()) {
                if (span.heap->lazyUavSlots_.erase(span.index) != 0u) {
                    span.heap->lazyUavCount_.store(
                        static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
                }
            }
            span.heap->lazySrvSlots_[span.index] = std::move(lazySlot);
            span.heap->lazySrvCount_.store(
                static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
            span.heap->SetMetaBit(span.index);
        }
        if (outNativeCpu) {
            *outNativeCpu = nativeSlot;
        }
        return S_OK;
    }

    HRESULT RecordDeferredUmaTextureSrv(
        const DeferredUmaTexMirrorDesc& deferredDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE dest,
        D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu = nullptr,
        uint8_t* outDescBytes = nullptr,
        UINT outDescMaxBytes = 0u,
        UINT* outDescBytesLen = nullptr,
        bool* outMirrored = nullptr) noexcept
    {
        if (outNativeCpu) {
            *outNativeCpu = {};
        }
        if (outDescBytesLen) {
            *outDescBytesLen = 0u;
        }
        if (outMirrored) {
            *outMirrored = false;
        }
        if (!device_ || deferredDesc.titleAddr == 0ull || deferredDesc.backingBytes == 0ull) {
            return E_INVALIDARG;
        }
        const D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = MakeNullDeferredTexSrvDesc(deferredDesc);
        std::shared_ptr<const NativeView> displacedView;
        D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot{};
        uint64_t trackedHeapId = 0ull;
        UINT trackedSlot = 0u;
        HRESULT hr = S_OK;
        {
            BridgeSharedLockGuard lock(*this);
            const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            if (!span.heap) {
                return E_INVALIDARG;
            }
            if (!CanMirror(span)) {
                return E_ACCESSDENIED;
            }
            ClearPendingRawSlot(*span.heap, span.index);
            const bool canMirrorToken =
                cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
                span.heap->mirrorXboxCpu_ &&
                span.heap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken);
            if (!canMirrorToken) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            CpuMirrorToken mirrorTok{};
            if (!InternDeferredUmaTexMirrorToken(deferredDesc, mirrorTok)) {
                return E_OUTOFMEMORY;
            }
            if (span.heap->HasMetaBit(span.index)) {
                span.heap->InvalidateWriteMemo(span.index);
                std::unique_lock heapLock(span.heap->heapMutex_);
                if (!span.heap->uavShadowSlots_.empty() &&
                    span.heap->EraseUavShadowLocked(span.index)) {
                    span.heap->uavShadowCount_.store(
                        static_cast<uint32_t>(span.heap->uavShadowSlots_.size()), std::memory_order_release);
                }
                if (!span.heap->lazyUavSlots_.empty() &&
                    span.heap->lazyUavSlots_.erase(span.index) != 0u) {
                    span.heap->lazyUavCount_.store(
                        static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
                }
                if (!span.heap->lazySrvSlots_.empty() &&
                    span.heap->lazySrvSlots_.erase(span.index) != 0u) {
                    span.heap->lazySrvCount_.store(
                        static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
                }
                span.heap->ClearMetaBit(span.index);
            }
            nativeSlot = span.heap->CpuAt(span.index);
            std::unique_lock<std::recursive_mutex> viewLock;
            if (span.heap->viewStripes_) {
                viewLock = std::unique_lock(span.heap->ViewStripe(span.index).mutex);
                displacedView = ResetNativeViewLocked(*span.heap, span.index);
                span.heap->SetEncodedStride(span.index, 0u);
            }
            device_->CreateShaderResourceView(nullptr, &nullSrv, nativeSlot);
            if (span.heap->HasRawTwinStaging()) {
                CopyNullRawTwinToHandle(*span.heap, span.heap->RawTwinStagingCpuAt(span.index));
            }
            if (!Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored,
                         &mirrorTok, false)) {
                hr = E_ACCESSDENIED;
            } else {
                trackedHeapId = span.heap->heapId_;
                trackedSlot = span.index;
            }
        }
        displacedView.reset();
        if (FAILED(hr)) {
            return hr;
        }
        if (trackedHeapId != 0ull) {
            TrackDeferredVaSlot(deferredDesc.titleAddr, trackedHeapId, trackedSlot, 0ull);
        }
        if (outNativeCpu) {
            *outNativeCpu = nativeSlot;
        }
        return S_OK;
    }

    HRESULT RecordLazyUnorderedAccessView(ScarlettResource* sr, ID3D12Resource* counter,
                                          const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                          D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                          D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu = nullptr)
    {
        if (outNativeCpu) {
            *outNativeCpu = {};
        }
        if (!sr) {
            return E_INVALIDARG;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC rawCopy{};
        const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
        if (desc && !hasRawDesc) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return E_INVALIDARG;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
        ScarlettViewReconcileResult uavDiag{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* effDesc = ReconcileDesktopUavDesc(
            *device_.Get(), sr, hasRawDesc ? &rawCopy : nullptr, reconciled, DXGI_FORMAT_UNKNOWN, &uavDiag);
        if (uavDiag.descReadFailed) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return E_INVALIDARG;
        }

        LazyUavSlot lazySlot{};
        lazySlot.resourceHandle = sr->GetLazyHandle();
        if (!lazySlot.resourceHandle) {
            return E_OUTOFMEMORY;
        }
        if (counter) {
            if (auto* csr = ScarlettResource::TryFromResource(counter); csr && !csr->IsMaterialized()) {
                lazySlot.counterHandle = csr->GetLazyHandle();
                if (!lazySlot.counterHandle) {
                    return E_OUTOFMEMORY;
                }
            } else {
                lazySlot.eagerCounter = counter;
            }
        }
        lazySlot.hasRawDesc = hasRawDesc;
        if (hasRawDesc) {
            lazySlot.rawDesc = rawCopy;
        }

        const D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav = MakeNullUavDesc(sr->PlannedNativeDesc(), effDesc);
        UINT64 maxTagSlots = 0ull;
        ID3D12Resource* const lazyTagBuf = GetOrCreateLazyUavTagBuffer(maxTagSlots);
        BridgeSharedLockGuard lock(*this);
        const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        if (!span.heap) {
            return E_INVALIDARG;
        }
        if (!CanMirror(span)) {
            return E_ACCESSDENIED;
        }
        ClearPendingRawSlot(*span.heap, span.index);
        const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
        std::lock_guard viewLock(span.heap->ViewStripe(span.index).mutex);
        (void)ResetNativeViewLocked(*span.heap, span.index);
        span.heap->SetEncodedStride(span.index, ViewStride(effDesc));
        if (lazyTagBuf && maxTagSlots > 1ull) {
            uint64_t rawId = nextLazyUavTagSlot_.fetch_add(1ull, std::memory_order_relaxed);
            if (rawId == 0ull) {
                rawId = nextLazyUavTagSlot_.fetch_add(1ull, std::memory_order_relaxed);
            }
            const UINT64 slotId = (rawId < maxTagSlots)
                ? static_cast<UINT64>(rawId)
                : (1ull + ((rawId - 1ull) % (maxTagSlots - 1ull)));
            D3D12_UNORDERED_ACCESS_VIEW_DESC tagUav{};
            tagUav.Format = DXGI_FORMAT_R32_UINT;
            tagUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            tagUav.Buffer.FirstElement = slotId;
            tagUav.Buffer.NumElements = 1u;
            tagUav.Buffer.StructureByteStride = 0u;
            tagUav.Buffer.CounterOffsetInBytes = 0ull;
            tagUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
            device_->CreateUnorderedAccessView(lazyTagBuf, nullptr, &tagUav, nativeSlot);
        } else {
            device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, nativeSlot);
        }
        if (span.heap->HasRawTwinStaging()) {
            CopyNullRawTwinToHandle(*span.heap, span.heap->RawTwinStagingCpuAt(span.index));
        }
        if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && span.heap->mirrorXboxCpu_) {
            CpuMirrorToken mirrorTok{};
            const bool hasTok = InternLazyUavMirrorToken(
                lazySlot.resourceHandle, lazySlot.counterHandle, lazySlot.eagerCounter.Get(),
                hasRawDesc ? &rawCopy : nullptr, ViewStride(effDesc), mirrorTok);
            if (!Publish(span, nullptr, 0u, nullptr, nullptr, hasTok ? &mirrorTok : nullptr, !hasTok)) {
                return E_ACCESSDENIED;
            }
        } else {
            if (!Publish(span)) {
                return E_ACCESSDENIED;
            }
        }
        {
            std::unique_lock heapLock(span.heap->heapMutex_);
            if (!span.heap->uavShadowSlots_.empty()) {
                if (span.heap->EraseUavShadowLocked(span.index)) {
                    span.heap->uavShadowCount_.store(
                        static_cast<uint32_t>(span.heap->uavShadowSlots_.size()), std::memory_order_release);
                }
            }
            if (!span.heap->lazySrvSlots_.empty()) {
                if (span.heap->lazySrvSlots_.erase(span.index) != 0u) {
                    span.heap->lazySrvCount_.store(
                        static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
                }
            }
            span.heap->lazyUavSlots_[span.index] = std::move(lazySlot);
            span.heap->lazyUavCount_.store(
                static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
            span.heap->SetMetaBit(span.index);
        }
        if (outNativeCpu) {
            *outNativeCpu = nativeSlot;
        }
        return S_OK;
    }

    HRESULT RecordLazyRenderTargetView(ScarlettResource* sr, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                       D3D12_CPU_DESCRIPTOR_HANDLE dest)
    {
        if (!sr) {
            return E_INVALIDARG;
        }
        const D3D12_RESOURCE_DESC& plannedDesc = sr->PlannedNativeDesc();
        if (!(plannedDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest.ptr, 1);
            return DXGI_ERROR_UNSUPPORTED;
        }
        D3D12_RENDER_TARGET_VIEW_DESC rawCopy{};
        const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
        if (desc && !hasRawDesc) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest.ptr, 1);
            return E_INVALIDARG;
        }
        D3D12_RENDER_TARGET_VIEW_DESC reconciled{};
        const D3D12_RENDER_TARGET_VIEW_DESC* effDesc = ReconcileDesktopRtvDesc(
            *device_.Get(), sr, hasRawDesc ? &rawCopy : nullptr, reconciled);

        ClearMetadata metadata{};
        metadata.lazyHandle = sr->GetLazyHandle();
        if (!metadata.lazyHandle) {
            return E_OUTOFMEMORY;
        }
        metadata.hasLazyDesc = hasRawDesc;
        if (hasRawDesc) {
            metadata.lazyRtvDesc = rawCopy;
        }
        metadata.lazyMaterialized = false;
        metadata.format = (effDesc && effDesc->Format != DXGI_FORMAT_UNKNOWN) ? effDesc->Format : plannedDesc.Format;
        if (effDesc) {
            PopulateRtvClearSlice(metadata, *effDesc);
        }

        const D3D12_RENDER_TARGET_VIEW_DESC nullRtv = MakeNullRtvDesc(effDesc);
        return WriteClearView<&ID3D12Device::CreateRenderTargetView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest, std::move(metadata), nullptr, &nullRtv);
    }

    HRESULT RecordLazyDepthStencilView(ScarlettResource* sr, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                       D3D12_CPU_DESCRIPTOR_HANDLE dest)
    {
        if (!sr) {
            return E_INVALIDARG;
        }
        const D3D12_RESOURCE_DESC& plannedDesc = sr->PlannedNativeDesc();
        if (!(plannedDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest.ptr, 1);
            return DXGI_ERROR_UNSUPPORTED;
        }
        D3D12_DEPTH_STENCIL_VIEW_DESC rawCopy{};
        const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
        if (desc && !hasRawDesc) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest.ptr, 1);
            return E_INVALIDARG;
        }
        D3D12_DEPTH_STENCIL_VIEW_DESC reconciled{};
        const D3D12_DEPTH_STENCIL_VIEW_DESC* effDesc = ReconcileDesktopDsvDesc(
            *device_.Get(), sr, hasRawDesc ? &rawCopy : nullptr, reconciled);

        ClearMetadata metadata{};
        metadata.lazyHandle = sr->GetLazyHandle();
        if (!metadata.lazyHandle) {
            return E_OUTOFMEMORY;
        }
        metadata.hasLazyDesc = hasRawDesc;
        if (hasRawDesc) {
            metadata.lazyDsvDesc = rawCopy;
        }
        metadata.lazyMaterialized = false;
        metadata.format = (effDesc && effDesc->Format != DXGI_FORMAT_UNKNOWN) ? effDesc->Format : plannedDesc.Format;
        if (effDesc) {
            PopulateDsvClearSlice(metadata, *effDesc);
        }

        const D3D12_DEPTH_STENCIL_VIEW_DESC nullDsv = MakeNullDsvDesc(effDesc);
        return WriteClearView<&ID3D12Device::CreateDepthStencilView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest, std::move(metadata), nullptr, &nullDsv);
    }

    HRESULT CreateRenderTargetView(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                   D3D12_CPU_DESCRIPTOR_HANDLE dest)
    {
        if (auto* sr = ScarlettResource::TryFromResource(resource); sr && !sr->IsMaterialized()) {
            return RecordLazyRenderTargetView(sr, desc, dest);
        }
        auto* original = resource;
        resource = ScarlettResource::Unwrap(resource);
        if (!resource && !desc) {
            return E_INVALIDARG;
        }
        if (resource && !(resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest.ptr, 1);
            return DXGI_ERROR_UNSUPPORTED;
        }
        D3D12_RENDER_TARGET_VIEW_DESC reconciled{};
        desc = ReconcileDesktopRtvDesc(*device_.Get(), original, desc, reconciled);
        if (!resource && !desc) {
            return E_INVALIDARG;
        }
        ClearMetadata metadata = BuildRtvClearMetadata(resource, desc);
        return WriteClearView<&ID3D12Device::CreateRenderTargetView>(D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
            dest, std::move(metadata), resource, desc);
    }

    HRESULT CreateDepthStencilView(ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                   D3D12_CPU_DESCRIPTOR_HANDLE dest)
    {
        if (auto* sr = ScarlettResource::TryFromResource(resource); sr && !sr->IsMaterialized()) {
            return RecordLazyDepthStencilView(sr, desc, dest);
        }
        auto* original = resource;
        resource = ScarlettResource::Unwrap(resource);
        if (!resource && !desc) {
            return E_INVALIDARG;
        }
        if (resource && !(resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest.ptr, 1);
            return DXGI_ERROR_UNSUPPORTED;
        }
        D3D12_DEPTH_STENCIL_VIEW_DESC reconciled{};
        desc = ReconcileDesktopDsvDesc(*device_.Get(), original, desc, reconciled);
        if (!resource && !desc) {
            return E_INVALIDARG;
        }
        ClearMetadata metadata = BuildDsvClearMetadata(resource, desc);
        return WriteClearView<&ID3D12Device::CreateDepthStencilView>(D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
            dest, std::move(metadata), resource, desc);
    }

    // Ensures a lazy RTV/DSV/UAV descriptor slot has materialized its underlying
    // ScarlettResource and written the real Desktop view into the staging/mirror slot.
    HRESULT MaterializeHandle(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T scarlettHandle,
                              D3D12_CPU_DESCRIPTOR_HANDLE* outNativeHandle = nullptr)
    {
        if (outNativeHandle) {
            *outNativeHandle = {};
        }
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
            ScarlettClearView view{};
            const HRESULT hr = EnsureClearViewMaterialized(type, scarlettHandle, view, nullptr);
            if (SUCCEEDED(hr) && outNativeHandle) {
                *outNativeHandle = view.handle;
            }
            return hr;
        }
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            LazyUavSlot lazyUavSlot{};
            LazySrvSlot lazySrvSlot{};
            bool hasLazyUav = false;
            bool hasLazySrv = false;
            D3D12_CPU_DESCRIPTOR_HANDLE nativeHandle{};
            {
                std::shared_lock lock(mutex_);
                const Span slot = FindCpu(type, scarlettHandle, 1);
                if (!slot.heap) {
                    return E_INVALIDARG;
                }
                if (!Initialized(*slot.heap, slot.index, 1)) {
                    return E_INVALIDARG;
                }
                MaterializeRange(*slot.heap, slot.index, 1u);
                nativeHandle = slot.heap->CpuAt(slot.index);
                if (slot.heap->HasMetaBit(slot.index)) {
                    const bool checkUav = slot.heap->lazyUavCount_.load(std::memory_order_acquire) != 0u;
                    const bool checkSrv = slot.heap->lazySrvCount_.load(std::memory_order_acquire) != 0u;
                    if (checkUav || checkSrv) {
                        std::shared_lock heapLock(slot.heap->heapMutex_);
                        if (checkUav) {
                            const auto it = slot.heap->lazyUavSlots_.find(slot.index);
                            if (it != slot.heap->lazyUavSlots_.end()) {
                                lazyUavSlot = it->second;
                                hasLazyUav = true;
                            }
                        }
                        if (!hasLazyUav && checkSrv) {
                            const auto it = slot.heap->lazySrvSlots_.find(slot.index);
                            if (it != slot.heap->lazySrvSlots_.end()) {
                                lazySrvSlot = it->second;
                                hasLazySrv = true;
                            }
                        }
                    }
                }
            }
            if (!hasLazyUav && !hasLazySrv) {
                if (outNativeHandle) {
                    *outNativeHandle = nativeHandle;
                }
                return S_OK;
            }
            if (hasLazySrv) {
                if (!lazySrvSlot.resourceHandle) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
                ComPtr<ScarlettResource> sr = lazySrvSlot.resourceHandle->AcquireStrong();
                if (!sr) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
                if (!sr->EnsureNative()) {
                    return E_OUTOFMEMORY;
                }
                const HRESULT hr = CreateShaderResourceView(
                    sr.Get(), lazySrvSlot.hasRawDesc ? &lazySrvSlot.rawDesc : nullptr, {scarlettHandle});
                if (SUCCEEDED(hr) && outNativeHandle) {
                    *outNativeHandle = nativeHandle;
                }
                return hr;
            }
            if (!lazyUavSlot.resourceHandle) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            ComPtr<ScarlettResource> sr = lazyUavSlot.resourceHandle->AcquireStrong();
            if (!sr) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (!sr->EnsureNative()) {
                return E_OUTOFMEMORY;
            }
            ComPtr<ScarlettResource> counterSr;
            ID3D12Resource* counterRes = lazyUavSlot.eagerCounter.Get();
            if (lazyUavSlot.counterHandle) {
                counterSr = lazyUavSlot.counterHandle->AcquireStrong();
                if (!counterSr) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
                if (!counterSr->EnsureNative()) {
                    return E_OUTOFMEMORY;
                }
                counterRes = counterSr.Get();
            }
            const HRESULT hr = CreateUnorderedAccessView(
                sr.Get(), counterRes, lazyUavSlot.hasRawDesc ? &lazyUavSlot.rawDesc : nullptr, {scarlettHandle});
            if (SUCCEEDED(hr) && outNativeHandle) {
                *outNativeHandle = nativeHandle;
            }
            return hr;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE resolved{};
        const HRESULT hr = ResolveCpu(type, scarlettHandle, 1, resolved, true);
        if (SUCCEEDED(hr) && outNativeHandle) {
            *outNativeHandle = resolved;
        }
        return hr;
    }

    HRESULT MaterializeHandle(D3D12_CPU_DESCRIPTOR_HANDLE scarlettHandle,
                              D3D12_CPU_DESCRIPTOR_HANDLE* outNativeHandle = nullptr)
    {
        constexpr D3D12_DESCRIPTOR_HEAP_TYPE kTypes[] = {
            D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
            D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        };
        for (const auto type : kTypes) {
            {
                std::shared_lock lock(mutex_);
                if (!FindCpu(type, scarlettHandle.ptr, 1).heap) {
                    continue;
                }
            }
            return MaterializeHandle(type, scarlettHandle.ptr, outNativeHandle);
        }
        if (outNativeHandle) {
            *outNativeHandle = {};
        }
        return E_INVALIDARG;
    }

    template<class Record>
    HRESULT WithClearView(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T destination, Record&& record,
                          const char** stage = nullptr)
    {
        ScarlettClearView view{};
        const HRESULT hr = EnsureClearViewMaterialized(type, destination, view, stage, false);
        if (FAILED(hr)) {
            return hr;
        }
        return record(view);
    }

    // Fast clear path used by RecordStartupClear: checks the slot's cached
    // kScarlettClearRestoreCommonGuid state before constructing ScarlettClearView,
    // eliminating per-clear COM GetPrivateData() calls and avoiding ComPtr copies on rejection.
    template<class Record>
    HRESULT WithClearViewRestoreCommon(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T destination, Record&& record,
                                       const char** stage = nullptr)
    {
        ScarlettClearView view{};
        const HRESULT hr = EnsureClearViewMaterialized(type, destination, view, stage, true);
        if (FAILED(hr)) {
            return hr;
        }
        return record(view);
    }

    // Non-owning snapshot of cached RTV/DSV clear metadata (zero ComPtr copies,
    // zero AddRef/Release, zero GetPrivateData() calls).
    struct CachedClearMetadata {
        ID3D12Resource* resource = nullptr;
        ID3D12DescriptorHeap* stagingHeap = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE nativeHandle{};
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT mipSlice = 0u;
        UINT planeSlice = 0u;
        D3D12_DSV_FLAGS dsvFlags = D3D12_DSV_FLAG_NONE;
        bool clearRestoreCommon = false;
        bool lazyMaterialized = false;
    };

    bool TryGetCachedClearMetadata(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T destination,
                                   CachedClearMetadata& out) const noexcept
    {
        out = {};
        std::shared_lock lock(mutex_);
        const Span slot = FindCpu(type, destination, 1);
        if (!slot.heap || slot.heap->clearViews_.empty() || !Initialized(*slot.heap, slot.index, 1)) {
            return false;
        }
        std::shared_lock heapLock(slot.heap->heapMutex_);
        const auto& entry = slot.heap->clearViews_[slot.index];
        out.resource = entry.resource.Get();
        out.stagingHeap = slot.heap->staging_.Get();
        out.nativeHandle = slot.heap->CpuAt(slot.index);
        out.format = entry.format;
        out.mipSlice = entry.mip;
        out.planeSlice = entry.plane;
        out.dsvFlags = entry.depthFlags;
        out.clearRestoreCommon = (entry.clearRestoreCommon == ClearMetadata::kClearRestoreTrue);
        out.lazyMaterialized = entry.lazyMaterialized;
        return true;
    }

    // Releases any strong ClearMetadata::resource references pointing to nativeResource
    // across all RTV/DSV heaps so destroyed render targets and depth buffers are not pinned in VRAM.
    size_t PurgeClearViewResource(ID3D12Resource* nativeResource) noexcept
    {
        if (!nativeResource) {
            return 0u;
        }
        std::vector<ComPtr<ID3D12Resource>> toRelease;
        size_t purged = 0u;
        {
            std::unique_lock lock(mutex_);
            for (Heap* heap : heaps_) {
                if (heap->clearViews_.empty()) {
                    continue;
                }
                std::unique_lock heapLock(heap->heapMutex_);
                for (auto& entry : heap->clearViews_) {
                    if (entry.resource.Get() == nativeResource) {
                        try {
                            toRelease.push_back(std::move(entry.resource));
                        } catch (...) {
                            entry.resource.Reset();
                        }
                        entry = ClearMetadata{};
                        ++purged;
                    }
                }
            }
        }
        return purged;
    }

    HRESULT CreateSampler(const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
    {
        if (!desc) {
            return E_INVALIDARG;
        }
        return Write<&ID3D12Device::CreateSampler>(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, dest, desc);
    }

    // Scarlett device slot 0x230. The arguments may be title data rather than COM
    // pointers. Only a verified decoder may supply the native resource and view.
    HRESULT WriteShaderResourceViewX(const void* resourceInfo, const void* viewInfo, SIZE_T dest,
                                     DecodeSrv decode = nullptr, void* context = nullptr)
    {
        NativeSrv view;
        HRESULT hr = decode ? decode(context, resourceInfo, viewInfo, view) : E_NOTIMPL;
        if (hr == S_OK) {
            hr = CreateShaderResourceView(view.resource.Get(), view.useDefaultDesc ? nullptr : &view.desc, {dest});
        }
        if (hr != S_OK) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, 1);
        }
        return hr;
    }

    // Scarlett device slot 0x1E8. The title's extended sampler layout requires
    // an explicit decoder. Native samplers use CreateSampler directly.
    HRESULT WriteSamplerX(const void* samplerInfo, SIZE_T dest, DecodeSampler decode = nullptr,
                          void* context = nullptr)
    {
        D3D12_SAMPLER_DESC desc{};
        HRESULT hr = decode ? decode(context, samplerInfo, desc) : E_NOTIMPL;
        if (hr == S_OK) {
            hr = CreateSampler(&desc, {dest});
        }
        if (hr != S_OK) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, dest, 1);
        }
        return hr;
    }

    // Scarlett device slot 0xC0 uses the same register/stack shape as the
    // desktop simple copy. The optional fallback copies readable Xbox bytes or
    // publishes an empty descriptor for a slot without a usable source.
    HRESULT CopyDescriptorsX(UINT count, SIZE_T dest, UINT64 source, UINT type, bool allowRawMirrorCopy = false)
    {
        if (type >= D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES ||
            source > (std::numeric_limits<SIZE_T>::max)()) {
            return E_INVALIDARG;
        }
        const auto heapType = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(type);
        return CopySimple(count, dest, static_cast<SIZE_T>(source), heapType, true, allowRawMirrorCopy);
    }

    HRESULT CopyDescriptorsSimple(UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                   D3D12_CPU_DESCRIPTOR_HANDLE source, D3D12_DESCRIPTOR_HEAP_TYPE type)
    {
        return CopySimple(count, dest.ptr, source.ptr, type, false, false);
    }

    HRESULT CopyDescriptorsSimpleWithRawFallback(UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE source,
                                                  D3D12_DESCRIPTOR_HEAP_TYPE type, bool allowRawMirrorCopy)
    {
        return CopySimple(count, dest.ptr, source.ptr, type, false, allowRawMirrorCopy);
    }

    HRESULT CopyFromExternalRaw(UINT count, SIZE_T dest, UINT64 source, D3D12_DESCRIPTOR_HEAP_TYPE type)
    {
        if (!ValidType(type) || source > (std::numeric_limits<SIZE_T>::max)()) {
            return E_INVALIDARG;
        }
        if (!count) {
            return S_OK;
        }
        if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            return E_NOTIMPL;
        }
        std::shared_lock lock(mutex_);
        const Span to = FindCpu(type, dest, count);
        if (!to.heap) {
            return E_INVALIDARG;
        }
        const UINT stride = to.heap->mirrorXboxCpu_
            ? to.heap->cpuRanges_[0].increment
            : to.heap->cpuRanges_[1].increment;
        const UINT64 bytes64 = UINT64{stride} * count;
        if (bytes64 > (std::numeric_limits<SIZE_T>::max)()) {
            return E_ACCESSDENIED;
        }
        const SIZE_T bytes = static_cast<SIZE_T>(bytes64);
        if (!descriptor_bridge_detail::SehProbeReadable(source, bytes) || !CanMirror(to, count > 1u)) {
            return E_ACCESSDENIED;
        }
        for (UINT i = 0; i < count; ++i) {
            if (!WriteFallbackSlot(*to.heap, to.index + i, source + UINT64{i} * stride, stride)) {
                return E_ACCESSDENIED;
            }
        }
        return S_OK;
    }

    HRESULT CopyDescriptors(UINT destCount, const D3D12_CPU_DESCRIPTOR_HANDLE* destStarts, const UINT* destSizes,
                             UINT sourceCount, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts,
                             const UINT* sourceSizes, D3D12_DESCRIPTOR_HEAP_TYPE type)
    {
        if (!ValidType(type) || (destCount && !destStarts) || (sourceCount && !sourceStarts)) {
            return E_INVALIDARG;
        }
        try {
            std::vector<Span> dest;
            std::vector<Span> source;
            UINT64 destTotal = 0;
            UINT64 sourceTotal = 0;
            BridgeSharedLockGuard lock(*this);
            if (!FindRanges(type, destCount, destStarts, destSizes, dest, destTotal) ||
                !FindRanges(type, sourceCount, sourceStarts, sourceSizes, source, sourceTotal) ||
                destTotal != sourceTotal) {
                return E_INVALIDARG;
            }
            for (size_t i = 0; i < dest.size(); ++i) {
                for (size_t j = 0; j < i; ++j) {
                    if (Overlaps(dest[i], dest[j])) {
                        return E_INVALIDARG;
                    }
                }
                for (const Span& from : source) {
                    if (Overlaps(dest[i], from)) {
                        return E_INVALIDARG;
                    }
                }
            }
            for (const Span& from : source) {
                if (!Initialized(*from.heap, from.index, from.count)) {
                    return E_NOTIMPL;
                }
            }
            // Validate every pair before mutating any destination.
            auto walk = [&](auto visit) {
                size_t from = 0;
                UINT consumed = 0;
                for (Span to : dest) {
                    while (to.count) {
                        const Span& current = source[from];
                        const UINT count = (std::min)(to.count, current.count - consumed);
                        if (!visit(Span{to.heap, to.index, count},
                                   Span{current.heap, current.index + consumed, count})) {
                            return false;
                        }
                        to.index += count;
                        to.count -= count;
                        consumed += count;
                        if (consumed == current.count) {
                            ++from;
                            consumed = 0;
                        }
                    }
                }
                return true;
            };
            if (!walk([](const Span& to, const Span& from) { return to.heap->nodeMask_ == from.heap->nodeMask_; })) {
                return E_INVALIDARG;
            }
            const bool requireBatchPreProbe = (dest.size() > 1u);
            for (const Span& to : dest) {
                if (!CanMirror(to, requireBatchPreProbe)) {
                    return E_ACCESSDENIED;
                }
            }
            if (!walk([&](const Span& to, const Span& from) { return Copy(to, from); })) {
                return E_ACCESSDENIED;
            }
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }

    void Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T start, UINT count)
    {
        BridgeSharedLockGuard lock(*this);
        ClearInitialized(FindCpu(type, start, count));
    }

private:
    HRESULT InitializeViewHeaps(Heap& heap, UINT increment)
    {
        if (heap.type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            heap.type_ != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            return S_OK;
        }
        constexpr UINT kNullSrvBlockCount = 256u;
        const UINT seedCount =
            (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) ? kNullSrvBlockCount : 1u;
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = heap.type_;
        desc.NumDescriptors = seedCount;
        desc.NodeMask = heap.nodeMask_;
        {
            std::lock_guard lock(nullHeapMutex_);
            auto& seed = nullHeaps_[heap.nodeMask_][static_cast<size_t>(heap.type_)];
            if (!seed) {
                const HRESULT hr = device_->CreateDescriptorHeap(&desc, IID_PPV_ARGS(seed.GetAddressOf()));
                if (FAILED(hr)) {
                    return hr;
                }
                const auto cpu = seed->GetCPUDescriptorHandleForHeapStart();
                if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                    const auto sampler = DefaultSampler();
                    device_->CreateSampler(&sampler, cpu);
                } else {
                    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    srv.Texture2D.MipLevels = 1u;
                    device_->CreateShaderResourceView(nullptr, &srv, cpu);
                    for (UINT filled = 1u; filled < seedCount;) {
                        const UINT copyCount = (std::min)(filled, seedCount - filled);
                        device_->CopyDescriptorsSimple(
                            copyCount, {cpu.ptr + SIZE_T{filled} * increment}, cpu, heap.type_);
                        filled += copyCount;
                    }
                }
            }
            heap.nullHeap_ = seed;
            heap.nullHeapCount_ = seedCount;
            heap.nullDescriptor_ = seed->GetCPUDescriptorHandleForHeapStart();
        }
        const UINT maxCount = (std::max)(heap.LogicalCount(), heap.VisibleCount());
        D3D12_CPU_DESCRIPTOR_HANDLE sourceStart = heap.nullDescriptor_;
        UINT sourceSpan = seedCount;
        ComPtr<ID3D12DescriptorHeap> block;
        if (maxCount > seedCount) {
            const UINT blockCap =
                (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) ? 2048u : 65536u;
            desc.NumDescriptors = (std::min)(blockCap, maxCount);
            const HRESULT hr = device_->CreateDescriptorHeap(&desc, IID_PPV_ARGS(block.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            const auto blockStart = block->GetCPUDescriptorHandleForHeapStart();
            const UINT initialCopy = (std::min)(seedCount, desc.NumDescriptors);
            device_->CopyDescriptorsSimple(initialCopy, blockStart, heap.nullDescriptor_, heap.type_);
            for (UINT initialized = initialCopy; initialized < desc.NumDescriptors;) {
                const UINT count = (std::min)(initialized, desc.NumDescriptors - initialized);
                device_->CopyDescriptorsSimple(
                    count, {blockStart.ptr + SIZE_T{initialized} * increment}, blockStart, heap.type_);
                initialized += count;
            }
            sourceStart = blockStart;
            sourceSpan = desc.NumDescriptors;
        }
        const auto fill = [&](ID3D12DescriptorHeap* target, UINT size) {
            if (!target) {
                return;
            }
            const auto start = target->GetCPUDescriptorHandleForHeapStart();
            for (UINT index = 0; index < size;) {
                const UINT count = (std::min)(sourceSpan, size - index);
                device_->CopyDescriptorsSimple(count, {start.ptr + SIZE_T{index} * increment}, sourceStart, heap.type_);
                index += count;
            }
        };
        fill(heap.staging_.Get(), heap.LogicalCount());
        const bool needRawTwins =
            (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) &&
            (heap.rawTwinStaging_ != nullptr || heap.rawViewsBase_ != 0u);
        if (!needRawTwins) {
            fill(heap.visible_.Get(), heap.VisibleCount());
            return S_OK;
        }
        {
            std::lock_guard lock(nullHeapMutex_);
            auto& rawSeed = nullRawHeaps_[heap.nodeMask_];
            if (!rawSeed) {
                D3D12_DESCRIPTOR_HEAP_DESC rawSeedDesc{};
                rawSeedDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                rawSeedDesc.NumDescriptors = kNullSrvBlockCount;
                rawSeedDesc.NodeMask = heap.nodeMask_;
                const HRESULT hr = device_->CreateDescriptorHeap(&rawSeedDesc, IID_PPV_ARGS(rawSeed.GetAddressOf()));
                if (FAILED(hr)) {
                    return hr;
                }
                const auto cpu = rawSeed->GetCPUDescriptorHandleForHeapStart();
                const D3D12_SHADER_RESOURCE_VIEW_DESC nullRawSrv = MakeNullRawBufferSrvDesc();
                device_->CreateShaderResourceView(nullptr, &nullRawSrv, cpu);
                for (UINT filled = 1u; filled < kNullSrvBlockCount;) {
                    const UINT copyCount = (std::min)(filled, kNullSrvBlockCount - filled);
                    device_->CopyDescriptorsSimple(
                        copyCount, {cpu.ptr + SIZE_T{filled} * increment}, cpu,
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    filled += copyCount;
                }
            }
            heap.nullRawHeap_ = rawSeed;
            heap.nullRawHeapCount_ = kNullSrvBlockCount;
            heap.nullRawDescriptor_ = rawSeed->GetCPUDescriptorHandleForHeapStart();
        }
        D3D12_CPU_DESCRIPTOR_HANDLE rawSourceStart = heap.nullRawDescriptor_;
        UINT rawSourceSpan = kNullSrvBlockCount;
        ComPtr<ID3D12DescriptorHeap> rawBlock;
        const UINT rawMaxCount = (std::max)(
            heap.rawTwinStaging_ ? heap.LogicalCount() : 0u,
            (heap.rawViewsBase_ != 0u && heap.VisibleCount() > heap.rawViewsBase_)
                ? (heap.VisibleCount() - heap.rawViewsBase_)
                : 0u);
        if (rawMaxCount > kNullSrvBlockCount) {
            D3D12_DESCRIPTOR_HEAP_DESC rawBlockDesc{};
            rawBlockDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            rawBlockDesc.NumDescriptors = (std::min)(65536u, rawMaxCount);
            rawBlockDesc.NodeMask = heap.nodeMask_;
            const HRESULT hr = device_->CreateDescriptorHeap(&rawBlockDesc, IID_PPV_ARGS(rawBlock.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            const auto blockStart = rawBlock->GetCPUDescriptorHandleForHeapStart();
            const UINT initialCopy = (std::min)(kNullSrvBlockCount, rawBlockDesc.NumDescriptors);
            device_->CopyDescriptorsSimple(
                initialCopy, blockStart, heap.nullRawDescriptor_, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (UINT initialized = initialCopy; initialized < rawBlockDesc.NumDescriptors;) {
                const UINT count = (std::min)(initialized, rawBlockDesc.NumDescriptors - initialized);
                device_->CopyDescriptorsSimple(
                    count, {blockStart.ptr + SIZE_T{initialized} * increment}, blockStart,
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                initialized += count;
            }
            rawSourceStart = blockStart;
            rawSourceSpan = rawBlockDesc.NumDescriptors;
        }
        const auto fillRange = [&](ID3D12DescriptorHeap* target, UINT startIdx, UINT size,
                                   D3D12_CPU_DESCRIPTOR_HANDLE src, UINT srcSpan) {
            if (!target || size == 0u) {
                return;
            }
            const auto start = target->GetCPUDescriptorHandleForHeapStart();
            for (UINT offset = 0u; offset < size;) {
                const UINT count = (std::min)(srcSpan, size - offset);
                device_->CopyDescriptorsSimple(
                    count, {start.ptr + SIZE_T{startIdx + offset} * increment}, src, heap.type_);
                offset += count;
            }
        };
        if (heap.rawTwinStaging_) {
            fillRange(heap.rawTwinStaging_.Get(), 0u, heap.LogicalCount(), rawSourceStart, rawSourceSpan);
        }
        if (heap.visible_) {
            if (heap.rawViewsBase_ != 0u && heap.rawViewsBase_ < heap.VisibleCount()) {
                fillRange(heap.visible_.Get(), 0u, heap.rawViewsBase_, sourceStart, sourceSpan);
                fillRange(heap.visible_.Get(), heap.rawViewsBase_,
                          heap.VisibleCount() - heap.rawViewsBase_, rawSourceStart, rawSourceSpan);
            } else {
                fill(heap.visible_.Get(), heap.VisibleCount());
            }
        }
        return S_OK;
    }

    void CopyNullRawTwinToHandle(const Heap& heap, D3D12_CPU_DESCRIPTOR_HANDLE dst) const noexcept
    {
        if (dst.ptr != 0u && heap.nullRawDescriptor_.ptr != 0u) {
            device_->CopyDescriptorsSimple(
                1u, dst, heap.nullRawDescriptor_, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    }

    void CopyNullRawTwinRange(const Heap& heap, D3D12_CPU_DESCRIPTOR_HANDLE dstStart, UINT count) const noexcept
    {
        if (dstStart.ptr == 0u || count == 0u || heap.nullRawDescriptor_.ptr == 0u ||
            heap.nullRawHeapCount_ == 0u) {
            return;
        }
        const UINT inc = heap.cpuRanges_[1].increment;
        UINT offset = 0u;
        UINT remaining = count;
        while (remaining > 0u) {
            const UINT chunk = (std::min)(remaining, heap.nullRawHeapCount_);
            const D3D12_CPU_DESCRIPTOR_HANDLE dst{dstStart.ptr + SIZE_T{offset} * inc};
            device_->CopyDescriptorsSimple(
                chunk, dst, heap.nullRawDescriptor_, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            offset += chunk;
            remaining -= chunk;
        }
    }

    void WriteRawTwinCbvToHandles(const Heap& heap,
                                  const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis) const noexcept
    {
        if (dstRawStaging.ptr == 0u && dstRawVis.ptr == 0u) {
            return;
        }
        if (desc != nullptr && desc->BufferLocation != 0ull) {
            if (dstRawStaging.ptr != 0u) {
                device_->CreateConstantBufferView(desc, dstRawStaging);
                if (dstRawVis.ptr != 0u) {
                    device_->CopyDescriptorsSimple(
                        1u, dstRawVis, dstRawStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                }
            } else {
                device_->CreateConstantBufferView(desc, dstRawVis);
            }
        } else {
            CopyNullRawTwinToHandle(heap, dstRawStaging);
            CopyNullRawTwinToHandle(heap, dstRawVis);
        }
    }

    void WriteRawTwinSrvToHandles(const Heap& heap,
                                  ID3D12Resource* resource,
                                  const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis,
                                  ComPtr<ID3D12Resource>* outShadowRes = nullptr,
                                  UavShadowEntry* outShadowEntry = nullptr) const noexcept
    {
        if (dstRawStaging.ptr == 0u && dstRawVis.ptr == 0u) {
            return;
        }
        if (!resource || !desc || desc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
            CopyNullRawTwinToHandle(heap, dstRawStaging);
            CopyNullRawTwinToHandle(heap, dstRawVis);
            return;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{};
        UINT64 startBytes = 0ull;
        UINT64 spanBytes = 0ull;
        bool needsShadow = false;
        if (!TryBuildRawTwinBufferSrvDesc(*desc, rawDesc, startBytes, spanBytes, needsShadow)) {
            CopyNullRawTwinToHandle(heap, dstRawStaging);
            CopyNullRawTwinToHandle(heap, dstRawVis);
            return;
        }
        ID3D12Resource* targetRes = resource;
        ComPtr<ID3D12Resource> shadowRes;
        if (needsShadow) {
            if (!GetOrCreateUnalignedRawBufferShadow(resource, startBytes, spanBytes, false, shadowRes) ||
                !shadowRes) {
                CopyNullRawTwinToHandle(heap, dstRawStaging);
                CopyNullRawTwinToHandle(heap, dstRawVis);
                return;
            }
            targetRes = shadowRes.Get();
            if (outShadowEntry && !outShadowEntry->shadowResource) {
                *outShadowEntry = BuildBufferRangeShadowEntry(shadowRes, resource, startBytes, spanBytes, true);
            }
            if (outShadowRes) {
                *outShadowRes = std::move(shadowRes);
            }
        }
        if (dstRawStaging.ptr != 0u) {
            device_->CreateShaderResourceView(targetRes, &rawDesc, dstRawStaging);
            if (dstRawVis.ptr != 0u) {
                device_->CopyDescriptorsSimple(
                    1u, dstRawVis, dstRawStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
        } else {
            device_->CreateShaderResourceView(targetRes, &rawDesc, dstRawVis);
        }
    }

    void WriteRawTwinUavToHandles(const Heap& heap,
                                  ID3D12Resource* resource,
                                  const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis,
                                  ComPtr<ID3D12Resource>* outShadowRes = nullptr,
                                  UavShadowEntry* outShadowEntry = nullptr) const noexcept
    {
        if (dstRawStaging.ptr == 0u && dstRawVis.ptr == 0u) {
            return;
        }
        if (!resource || !desc || desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
            CopyNullRawTwinToHandle(heap, dstRawStaging);
            CopyNullRawTwinToHandle(heap, dstRawVis);
            return;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC rawDesc{};
        UINT64 startBytes = 0ull;
        UINT64 spanBytes = 0ull;
        bool needsShadow = false;
        if (!TryBuildRawTwinBufferUavDesc(*desc, rawDesc, startBytes, spanBytes, needsShadow)) {
            CopyNullRawTwinToHandle(heap, dstRawStaging);
            CopyNullRawTwinToHandle(heap, dstRawVis);
            return;
        }
        ID3D12Resource* targetRes = resource;
        ComPtr<ID3D12Resource> shadowRes;
        if (needsShadow) {
            if (!GetOrCreateUnalignedRawBufferShadow(resource, startBytes, spanBytes, true, shadowRes) ||
                !shadowRes) {
                CopyNullRawTwinToHandle(heap, dstRawStaging);
                CopyNullRawTwinToHandle(heap, dstRawVis);
                return;
            }
            targetRes = shadowRes.Get();
            if (outShadowEntry && !outShadowEntry->shadowResource) {
                *outShadowEntry = BuildBufferRangeShadowEntry(shadowRes, resource, startBytes, spanBytes, false);
            }
            if (outShadowRes) {
                *outShadowRes = std::move(shadowRes);
            }
        }
        if (dstRawStaging.ptr != 0u) {
            device_->CreateUnorderedAccessView(targetRes, nullptr, &rawDesc, dstRawStaging);
            if (dstRawVis.ptr != 0u) {
                device_->CopyDescriptorsSimple(
                    1u, dstRawVis, dstRawStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
        } else {
            device_->CreateUnorderedAccessView(targetRes, nullptr, &rawDesc, dstRawVis);
        }
    }

    struct Span {
        Heap* heap = nullptr;
        UINT index = 0;
        UINT count = 0;
    };

    static D3D12_SAMPLER_DESC DefaultSampler() noexcept
    {
        D3D12_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1u;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        return sampler;
    }

    static bool GpuInitialized(const Heap& heap, UINT index, UINT count)
    {
        const UINT logical = heap.LogicalCount();
        if (index >= logical) {
            return heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        }
        return Initialized(heap, index, (std::min)(count, logical - index));
    }

    static UINT ViewStride(const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) noexcept
    {
        return desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER
            ? EncodeBufferStride(desc->Format, desc->Buffer.StructureByteStride,
                                 (desc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u) : 0u;
    }

    static UINT ViewStride(const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc) noexcept
    {
        return desc && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER
            ? EncodeBufferStride(desc->Format, desc->Buffer.StructureByteStride,
                                 (desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u) : 0u;
    }

    void CopyViewMetadata(const Span& dest, const Span& source) const
    {
        if (!dest.heap->viewStripes_) {
            return;
        }
        for (UINT i = 0; i < dest.count; ++i) {
            const UINT from = source.index + i;
            const UINT to = dest.index + i;
            const UINT64 sourceKey = source.heap->slotQuickKeys_[from].load(std::memory_order_acquire);
            if (sourceKey || dest.heap->slotQuickKeys_[to].load(std::memory_order_acquire)) {
                std::shared_ptr<const NativeView> view;
                if (sourceKey) {
                    auto& stripe = source.heap->ViewStripe(from);
                    std::lock_guard lock(stripe.mutex);
                    const auto found = stripe.views.find(from);
                    if (found != stripe.views.end()) {
                        view = found->second;
                    }
                }
                std::shared_ptr<const NativeView> displaced;
                {
                    auto& stripe = dest.heap->ViewStripe(to);
                    std::lock_guard lock(stripe.mutex);
                    if (view) {
                        try {
                            displaced = StoreNativeViewLocked(*dest.heap, to, view);
                            dest.heap->slotQuickKeys_[to].store(
                                view->key ? view->key : 1u, std::memory_order_release);
                        } catch (const std::bad_alloc&) {
                            displaced = ForceEraseNativeViewLocked(*dest.heap, to);
                        }
                    } else {
                        displaced = ResetNativeViewLocked(*dest.heap, to);
                    }
                }
                displaced.reset();
            }
            dest.heap->SetEncodedStride(to, source.heap->GetSlotEncodedStride(from));
        }
    }

    template<class Desc>
    HRESULT WriteTrackedView(const Span& span,
                             D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
                             void* outBytes, UINT outCapacity, UINT* outLength, bool* outMirrored,
                             ID3D12Resource* resource, ID3D12Resource* counter, const Desc* desc)
    {
        constexpr bool unordered = std::is_same_v<Desc, D3D12_UNORDERED_ACCESS_VIEW_DESC>;
        const UINT encodedStride = ViewStride(desc);
        Desc rawConvertedDesc{};
        ComPtr<ID3D12Resource> unalignedShadowRes;
        UavShadowEntry unalignedShadowEntry{};
        if (resource != nullptr && desc != nullptr) {
            if constexpr (unordered) {
                if (counter == nullptr) {
                    rawConvertedDesc = *desc;
                    if (TryConvertStructuredBufferUavToRaw(rawConvertedDesc)) {
                        desc = &rawConvertedDesc;
                    } else {
                        UINT64 startBytes = 0ull;
                        UINT64 spanBytes = 0ull;
                        bool needsShadow = false;
                        if (TryComputeRawBufferUavRange(*desc, startBytes, spanBytes, needsShadow) &&
                            needsShadow &&
                            GetOrCreateUnalignedRawBufferShadow(
                                resource, startBytes, spanBytes, true, unalignedShadowRes)) {
                            unalignedShadowEntry = BuildBufferRangeShadowEntry(
                                unalignedShadowRes, resource, startBytes, spanBytes, false);
                            rawConvertedDesc = MakeOffsetZeroRawUavDesc(spanBytes);
                            resource = unalignedShadowRes.Get();
                            desc = &rawConvertedDesc;
                        }
                    }
                }
            } else {
                rawConvertedDesc = *desc;
                if (TryConvertStructuredBufferSrvToRaw(rawConvertedDesc)) {
                    desc = &rawConvertedDesc;
                } else {
                    UINT64 startBytes = 0ull;
                    UINT64 spanBytes = 0ull;
                    bool needsShadow = false;
                    if (TryComputeRawBufferSrvRange(*desc, startBytes, spanBytes, needsShadow) &&
                        needsShadow &&
                        GetOrCreateUnalignedRawBufferShadow(
                            resource, startBytes, spanBytes, false, unalignedShadowRes)) {
                        unalignedShadowEntry = BuildBufferRangeShadowEntry(
                            unalignedShadowRes, resource, startBytes, spanBytes, true);
                        rawConvertedDesc = MakeOffsetZeroRawSrvDesc(spanBytes, desc->Shader4ComponentMapping);
                        resource = unalignedShadowRes.Get();
                        desc = &rawConvertedDesc;
                    }
                }
            }
        }
        thread_local std::weak_ptr<const NativeView> recent;
        auto& heap = *span.heap;
        const UINT index = span.index;
        const UINT byteCount = heap.cpuRanges_[1].increment;
        ClearPendingRawSlot(heap, index);
        const auto native = heap.CpuAt(index);
        auto& stripe = heap.ViewStripe(index);
        const bool useCpuMirror =
            cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
            heap.mirrorXboxCpu_ &&
            heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        CpuMirrorToken mirrorToken{};
        bool hasMirrorToken = false;
        bool zeroMirrorAlias = false;
        auto ensureMirrorToken = [&]() {
            if (!useCpuMirror || hasMirrorToken || zeroMirrorAlias) {
                return;
            }
            if (!resource && !desc) {
                zeroMirrorAlias = true;
                return;
            }
            if constexpr (unordered) {
                hasMirrorToken = InternUavMirrorToken(
                    resource, counter, desc, encodedStride, mirrorToken,
                    unalignedShadowEntry.shadowResource ? &unalignedShadowEntry : nullptr);
            } else {
                hasMirrorToken = InternSrvMirrorToken(
                    resource, desc, encodedStride, mirrorToken,
                    unalignedShadowEntry.shadowResource ? &unalignedShadowEntry : nullptr);
            }
            if (!hasMirrorToken) {
                zeroMirrorAlias = true;
            }
        };
        auto matches = [&](const NativeView& view) {
            if (view.resource.Get() != resource || view.counter.Get() != counter ||
                view.unordered != unordered || !desc) {
                return false;
            }
            if constexpr (unordered) {
                return std::memcmp(&view.uav, desc, sizeof(*desc)) == 0;
            } else {
                return std::memcmp(&view.srv, desc, sizeof(*desc)) == 0;
            }
        };
        auto publishBytes = [&](const NativeView& view) {
            if (heap.mirrorXboxCpu_) {
                auto* mirror = reinterpret_cast<void*>(static_cast<SIZE_T>(heap.cpuRanges_[0].At(index)));
                if (useCpuMirror) {
                    ensureMirrorToken();
                    const UINT aliasInc = heap.cpuRanges_[0].increment;
                    if (hasMirrorToken && aliasInc >= sizeof(CpuMirrorToken)) {
                        const bool pageSafe = heap.mirrorRangeValidated_ &&
                            ((static_cast<UINT64>(reinterpret_cast<uintptr_t>(mirror)) & 4095ull) +
                             aliasInc <= 4096ull);
                        if (pageSafe) {
                            if (std::memcmp(mirror, &mirrorToken, sizeof(CpuMirrorToken)) != 0) {
                                std::memcpy(mirror, &mirrorToken, sizeof(CpuMirrorToken));
                                if (aliasInc > sizeof(CpuMirrorToken)) {
                                    std::memset(static_cast<uint8_t*>(mirror) + sizeof(CpuMirrorToken), 0,
                                                aliasInc - sizeof(CpuMirrorToken));
                                }
                            }
                        } else {
                            if (!descriptor_bridge_detail::SehCopyMemory(mirror, &mirrorToken, sizeof(CpuMirrorToken))) {
                                return false;
                            }
                            if (aliasInc > sizeof(CpuMirrorToken) &&
                                !descriptor_bridge_detail::SehZeroMemory(
                                    static_cast<uint8_t*>(mirror) + sizeof(CpuMirrorToken),
                                    aliasInc - sizeof(CpuMirrorToken))) {
                                return false;
                            }
                        }
                    } else if (zeroMirrorAlias) {
                        if (!descriptor_bridge_detail::SehZeroMemory(mirror, aliasInc)) {
                            return false;
                        }
                    } else if (!descriptor_bridge_detail::SehCopyMemory(mirror, view.bytes.data(), byteCount)) {
                        return false;
                    }
                    if (index < heap.lastSyncedTokenSigCount_) {
                        heap.StoreLastSyncedTokenSig(
                            index, hasMirrorToken ? ComputeCpuMirrorTokenSig(mirrorToken) : 0ull);
                    }
                    heap.ClearDeferredTexPending(index);
                } else {
                    if (!descriptor_bridge_detail::SehCopyMemory(mirror, view.bytes.data(), byteCount)) {
                        return false;
                    }
                }
                if (outMirrored) {
                    *outMirrored = true;
                }
            }
            if (outBytes && outCapacity) {
                const UINT length = (std::min)(outCapacity, byteCount);
                std::memcpy(outBytes, view.bytes.data(), length);
                if (outLength) {
                    *outLength = length;
                }
            }
            if (outNativeCpu) {
                *outNativeCpu = native;
            }
            return true;
        };
        const bool lazy = LazySrvEnabled() && desc && byteCount <= 64u;
        auto cached = lazy ? recent.lock() : nullptr;
        if (cached && !heap.mirrorXboxCpu_ &&
            heap.slotQuickKeys_[index].load(std::memory_order_acquire) == cached->key &&
            !heap.IsDirty(index) && matches(*cached)) {
            if (!publishBytes(*cached)) {
                return E_ACCESSDENIED;
            }
            descriptor_bridge_detail::CountBridgeSrvWriteDedupHit();
            return S_OK;
        }
        std::shared_ptr<const NativeView> displacedView;
        HRESULT writeHr = S_OK;
        {
            std::lock_guard lock(stripe.mutex);
            const auto old = stripe.views.find(index);
            if (lazy && old != stripe.views.end() && old->second->key && !heap.IsDirty(index) &&
                heap.initialized_[index].load(std::memory_order_acquire) == Heap::kSlotStateNative &&
                matches(*old->second)) {
                if (!publishBytes(*old->second)) {
                    return E_ACCESSDENIED;
                }
                recent = old->second;
                descriptor_bridge_detail::CountBridgeSrvWriteDedupHit();
                return S_OK;
            }
            const bool retain = lazy || ((index < heap.DirectVisibleCount() || heap.dynamicPool_) &&
                                         (resource || counter));
            std::shared_ptr<NativeView> view;
            if (retain) {
                try {
                    view = std::make_shared<NativeView>();
                    view->resource = resource;
                    view->counter = counter;
                    view->unordered = unordered;
                } catch (const std::bad_alloc&) {
                    return E_OUTOFMEMORY;
                }
                heap.slotQuickKeys_[index].store(0u, std::memory_order_release);
                heap.SetDirty(index, false);
            } else {
                displacedView = ResetNativeViewLocked(heap, index);
            }
            if constexpr (unordered) {
                device_->CreateUnorderedAccessView(resource, counter, desc, native);
                if (heap.HasRawTwinStaging()) {
                    WriteRawTwinUavToHandles(
                        heap, resource, desc, heap.RawTwinStagingCpuAt(index), {},
                        nullptr, &unalignedShadowEntry);
                }
            } else {
                device_->CreateShaderResourceView(resource, desc, native);
                if (heap.HasRawTwinStaging()) {
                    WriteRawTwinSrvToHandles(
                        heap, resource, desc, heap.RawTwinStagingCpuAt(index), {},
                        nullptr, &unalignedShadowEntry);
                }
            }
            ensureMirrorToken();
            const bool published = Publish(
                span, outBytes, outCapacity, outLength, outMirrored,
                (useCpuMirror && hasMirrorToken) ? &mirrorToken : nullptr,
                useCpuMirror && zeroMirrorAlias);
            heap.SetEncodedStride(index, published ? encodedStride : 0u);
            if (published && unalignedShadowEntry.shadowResource) {
                std::unique_lock heapLock(heap.heapMutex_);
                try {
                    heap.SetUavShadowLocked(index, std::move(unalignedShadowEntry));
                    heap.SetMetaBit(index);
                } catch (const std::bad_alloc&) {
                }
            } else if (published && heap.HasMetaBit(index) &&
                       heap.uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                std::unique_lock heapLock(heap.heapMutex_);
                if (!heap.uavShadowSlots_.empty() && heap.EraseUavShadowLocked(index)) {
                    heap.uavShadowCount_.store(
                        static_cast<uint32_t>(heap.uavShadowSlots_.size()), std::memory_order_release);
                }
            }
            if (view) {
                if (!published) {
                    displacedView = ForceEraseNativeViewLocked(heap, index);
                    heap.initialized_[index].store(Heap::kSlotStateUninitialized, std::memory_order_release);
                    writeHr = E_ACCESSDENIED;
                } else {
                    if constexpr (unordered) {
                        if (desc) {
                            std::memcpy(&view->uav, desc, sizeof(*desc));
                        }
                    } else if (desc) {
                        std::memcpy(&view->srv, desc, sizeof(*desc));
                    }
                    if (lazy && descriptor_bridge_detail::SehCopyMemory(
                            view->bytes.data(), reinterpret_cast<const void*>(native.ptr), byteCount)) {
                        view->key = nextNativeViewKey_.fetch_add(1u, std::memory_order_relaxed);
                        recent = view;
                    }
                    const uint64_t quickKey = view->key ? view->key : 1u;
                    try {
                        displacedView = StoreNativeViewLocked(heap, index, std::move(view));
                        heap.slotQuickKeys_[index].store(quickKey, std::memory_order_release);
                    } catch (const std::bad_alloc&) {
                        displacedView = ForceEraseNativeViewLocked(heap, index);
                        writeHr = E_OUTOFMEMORY;
                    }
                }
            } else if (!published) {
                heap.initialized_[index].store(Heap::kSlotStateUninitialized, std::memory_order_release);
                writeHr = E_ACCESSDENIED;
            }
        }
        displacedView.reset();
        if (FAILED(writeHr)) {
            return writeHr;
        }
        if (outNativeCpu) {
            *outNativeCpu = native;
        }
        return S_OK;
    }

    void MaterializeRange(Heap& heap, UINT index, UINT count) const
    {
        if (count == 0u || index >= heap.LogicalCount()) {
            return;
        }
        const UINT clampedCount = (std::min)(count, heap.LogicalCount() - index);
        if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            heap.pendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
            (void)MaterializePendingRawRangeLocked(heap, index, clampedCount);
        }
        const UINT last = index + clampedCount - 1u;
        if (!heap.dirtySlots_.empty()) {
            for (UINT word = index >> 6u; word <= (last >> 6u); ++word) {
                uint64_t dirty = heap.dirtySlots_[word].load(std::memory_order_acquire);
                while (dirty) {
                    const UINT slot = (word << 6u) + static_cast<UINT>(std::countr_zero(dirty));
                    dirty &= dirty - 1u;
                    if (slot < index || slot > last) {
                        continue;
                    }
                    auto& stripe = heap.ViewStripe(slot);
                    std::lock_guard lock(stripe.mutex);
                    if (!heap.IsDirty(slot)) {
                        continue;
                    }
                    const auto found = stripe.views.find(slot);
                    if (found == stripe.views.end() || !found->second) {
                        heap.SetDirty(slot, false);
                        continue;
                    }
                    const auto& view = *found->second;
                    if (view.unordered) {
                        device_->CreateUnorderedAccessView(view.resource.Get(), view.counter.Get(),
                                                           &view.uav, heap.CpuAt(slot));
                    } else {
                        device_->CreateShaderResourceView(view.resource.Get(), &view.srv, heap.CpuAt(slot));
                    }
                    if (slot < heap.DirectVisibleCount()) {
                        device_->CopyDescriptorsSimple(
                            1u, {static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))},
                            heap.CpuAt(slot), heap.type_);
                    }
                    if (heap.HasRawTwinStaging() || (slot < heap.DirectVisibleCount() && heap.HasRawTwinSlot(slot))) {
                        const D3D12_CPU_DESCRIPTOR_HANDLE rawStg = heap.RawTwinStagingCpuAt(slot);
                        const D3D12_CPU_DESCRIPTOR_HANDLE rawVis =
                            (slot < heap.DirectVisibleCount()) ? heap.RawTwinVisibleCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
                        if (view.unordered) {
                            WriteRawTwinUavToHandles(heap, view.resource.Get(), &view.uav, rawStg, rawVis);
                        } else {
                            WriteRawTwinSrvToHandles(heap, view.resource.Get(), &view.srv, rawStg, rawVis);
                        }
                    }
                    heap.SetDirty(slot, false);
                }
            }
        }
        if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            (heap.lazySrvCount_.load(std::memory_order_acquire) != 0u ||
             heap.lazyUavCount_.load(std::memory_order_acquire) != 0u) &&
            heap.HasAnyMetaBitInRange(index, clampedCount)) {
            UpgradeMaterializedLazySlotsInRange(heap, index, clampedCount);
        }
    }

    // Upgrades any lazy SRV/UAV slots in [index, index + count) whose underlying
    // ScarlettResource has already materialized (e.g. RT/DS/UAV rendered earlier).
    // Caller holds shared_lock(mutex_). Never forces VRAM allocation for unmaterialized
    // resources and never erases expired entries (preserving MaterializeHandle semantics).
    void UpgradeMaterializedLazySlotsInRange(Heap& heap, UINT index, UINT count) const noexcept
    {
        if (!heap.metaBits_ || count == 0u || index >= heap.LogicalCount()) {
            return;
        }
        const UINT clampedCount = (std::min)(count, heap.LogicalCount() - index);
        const UINT last = index + clampedCount - 1u;
        const UINT firstWord = index >> 6u;
        const UINT lastWord = last >> 6u;
        if (lastWord >= heap.metaWordCount_) {
            return;
        }
        struct PendingLazySlot {
            UINT slot = 0u;
            bool isUav = false;
            LazySrvSlot srv{};
            LazyUavSlot uav{};
        };
        std::vector<PendingLazySlot> pending;
        try {
            std::shared_lock heapLock(heap.heapMutex_);
            const bool checkSrv = !heap.lazySrvSlots_.empty();
            const bool checkUav = !heap.lazyUavSlots_.empty();
            if (!checkSrv && !checkUav) {
                return;
            }
            for (UINT word = firstWord; word <= lastWord; ++word) {
                uint64_t bits = heap.metaBits_[word].load(std::memory_order_acquire);
                while (bits) {
                    const UINT slot = (word << 6u) + static_cast<UINT>(std::countr_zero(bits));
                    bits &= bits - 1u;
                    if (slot < index || slot > last) {
                        continue;
                    }
                    if (checkSrv) {
                        const auto it = heap.lazySrvSlots_.find(slot);
                        if (it != heap.lazySrvSlots_.end()) {
                            PendingLazySlot entry{};
                            entry.slot = slot;
                            entry.isUav = false;
                            entry.srv = it->second;
                            pending.push_back(std::move(entry));
                            continue;
                        }
                    }
                    if (checkUav) {
                        const auto it = heap.lazyUavSlots_.find(slot);
                        if (it != heap.lazyUavSlots_.end()) {
                            PendingLazySlot entry{};
                            entry.slot = slot;
                            entry.isUav = true;
                            entry.uav = it->second;
                            pending.push_back(std::move(entry));
                        }
                    }
                }
            }
        } catch (const std::bad_alloc&) {
            return;
        }
        for (const auto& cand : pending) {
            const Span span{&heap, cand.slot, 1u};
            if (!CanMirror(span)) {
                continue;
            }
            if (!cand.isUav) {
                if (!cand.srv.resourceHandle) {
                    continue;
                }
                ComPtr<ScarlettResource> sr = cand.srv.resourceHandle->AcquireStrong();
                if (!sr || !sr->IsMaterialized()) {
                    continue;
                }
                ID3D12Resource* const nativeRes = ScarlettResource::UnwrapIfMaterialized(sr.Get());
                if (!nativeRes) {
                    continue;
                }
                const D3D12_SHADER_RESOURCE_VIEW_DESC* rawDesc =
                    cand.srv.hasRawDesc ? &cand.srv.rawDesc : nullptr;
                D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
                ScarlettViewReconcileResult srvDiag{};
                const D3D12_SHADER_RESOURCE_VIEW_DESC* effDesc = ReconcileDesktopSrvDesc(
                    *device_.Get(), sr.Get(), rawDesc, reconciled, DXGI_FORMAT_UNKNOWN, &srvDiag);
                if (srvDiag.descReadFailed || srvDiag.unsupportedOnDevice) {
                    continue;
                }
                const UINT encodedStride = ViewStride(effDesc);
                ID3D12Resource* boundRes = nativeRes;
                ComPtr<ID3D12Resource> unalignedShadowRes;
                UavShadowEntry unalignedShadowEntry{};
                if (effDesc != nullptr) {
                    if (effDesc != &reconciled) {
                        reconciled = *effDesc;
                    }
                    if (TryConvertStructuredBufferSrvToRaw(reconciled)) {
                        effDesc = &reconciled;
                    } else {
                        UINT64 startBytes = 0ull;
                        UINT64 spanBytes = 0ull;
                        bool needsUnalignedShadow = false;
                        if (TryComputeRawBufferSrvRange(reconciled, startBytes, spanBytes, needsUnalignedShadow) &&
                            needsUnalignedShadow &&
                            GetOrCreateUnalignedRawBufferShadow(
                                nativeRes, startBytes, spanBytes, false, unalignedShadowRes)) {
                            unalignedShadowEntry = BuildBufferRangeShadowEntry(
                                unalignedShadowRes, nativeRes, startBytes, spanBytes, true);
                            reconciled = MakeOffsetZeroRawSrvDesc(spanBytes, reconciled.Shader4ComponentMapping);
                            boundRes = unalignedShadowRes.Get();
                            effDesc = &reconciled;
                        }
                    }
                }
                std::lock_guard viewLock(heap.ViewStripe(cand.slot).mutex);
                std::unique_lock heapLock(heap.heapMutex_);
                const auto it = heap.lazySrvSlots_.find(cand.slot);
                if (it == heap.lazySrvSlots_.end() || it->second.resourceHandle != cand.srv.resourceHandle) {
                    continue;
                }
                const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = heap.CpuAt(cand.slot);
                device_->CreateShaderResourceView(boundRes, effDesc, nativeSlot);
                if (heap.HasRawTwinStaging()) {
                    WriteRawTwinSrvToHandles(
                        heap, boundRes, effDesc, heap.RawTwinStagingCpuAt(cand.slot), {},
                        nullptr, &unalignedShadowEntry);
                }
                if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && heap.mirrorXboxCpu_) {
                    CpuMirrorToken mirrorTok{};
                    const bool hasTok = InternSrvMirrorToken(boundRes, effDesc, encodedStride, mirrorTok);
                    if (!Publish(span, nullptr, 0u, nullptr, nullptr, hasTok ? &mirrorTok : nullptr, !hasTok)) {
                        continue;
                    }
                } else {
                    if (!Publish(span)) {
                        continue;
                    }
                }
                heap.SetEncodedStride(cand.slot, encodedStride);
                if (unalignedShadowEntry.shadowResource) {
                    try {
                        heap.SetUavShadowLocked(cand.slot, std::move(unalignedShadowEntry));
                        heap.SetMetaBit(cand.slot);
                    } catch (const std::bad_alloc&) {
                    }
                }
                const bool retain = LazySrvEnabled() ||
                    cand.slot < heap.DirectVisibleCount() || heap.dynamicPool_ != nullptr;
                if (retain) {
                    try {
                        auto view = std::make_shared<NativeView>();
                        view->resource = boundRes;
                        view->unordered = false;
                        if (effDesc) {
                            std::memcpy(&view->srv, effDesc, sizeof(*effDesc));
                        }
                        const UINT byteCount = heap.cpuRanges_[1].increment;
                        if (LazySrvEnabled() && effDesc && byteCount <= 64u &&
                            descriptor_bridge_detail::SehCopyMemory(
                                view->bytes.data(), reinterpret_cast<const void*>(nativeSlot.ptr), byteCount)) {
                            view->key = nextNativeViewKey_.fetch_add(1u, std::memory_order_relaxed);
                        }
                        const uint64_t quickKey = view->key ? view->key : 1u;
                        (void)StoreNativeViewLocked(heap, cand.slot, std::move(view));
                        heap.SetDirty(cand.slot, false);
                        heap.slotQuickKeys_[cand.slot].store(quickKey, std::memory_order_release);
                    } catch (const std::bad_alloc&) {
                        (void)ForceEraseNativeViewLocked(heap, cand.slot);
                    }
                } else {
                    (void)ResetNativeViewLocked(heap, cand.slot);
                }
                heap.lazySrvSlots_.erase(it);
                heap.lazySrvCount_.store(
                    static_cast<uint32_t>(heap.lazySrvSlots_.size()), std::memory_order_release);
                const bool stillHasMeta =
                    (!heap.uavShadowSlots_.empty() &&
                     heap.uavShadowSlots_.find(cand.slot) != heap.uavShadowSlots_.end()) ||
                    (!heap.lazyUavSlots_.empty() &&
                     heap.lazyUavSlots_.find(cand.slot) != heap.lazyUavSlots_.end());
                if (!stillHasMeta) {
                    heap.ClearMetaBit(cand.slot);
                }
                heap.InvalidateWriteMemo(cand.slot);
                continue;
            }

            if (!cand.uav.resourceHandle) {
                continue;
            }
            ComPtr<ScarlettResource> sr = cand.uav.resourceHandle->AcquireStrong();
            if (!sr || !sr->IsMaterialized()) {
                continue;
            }
            ID3D12Resource* const nativeRes = ScarlettResource::UnwrapIfMaterialized(sr.Get());
            if (!nativeRes) {
                continue;
            }
            ComPtr<ScarlettResource> counterSr;
            ID3D12Resource* counterNative = cand.uav.eagerCounter.Get();
            if (cand.uav.counterHandle) {
                counterSr = cand.uav.counterHandle->AcquireStrong();
                if (!counterSr || !counterSr->IsMaterialized()) {
                    continue;
                }
                counterNative = ScarlettResource::UnwrapIfMaterialized(counterSr.Get());
                if (!counterNative) {
                    continue;
                }
            } else if (counterNative) {
                if (auto* csr = ScarlettResource::TryFromResource(counterNative); csr && !csr->IsMaterialized()) {
                    continue;
                }
                counterNative = ScarlettResource::UnwrapIfMaterialized(counterNative);
            }
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc =
                cand.uav.hasRawDesc ? &cand.uav.rawDesc : nullptr;
            D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
            ScarlettViewReconcileResult uavDiag{};
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* effDesc = ReconcileDesktopUavDesc(
                *device_.Get(), sr.Get(), rawDesc, reconciled, DXGI_FORMAT_UNKNOWN, &uavDiag);
            if (uavDiag.descReadFailed) {
                continue;
            }
            const D3D12_RESOURCE_DESC resDesc = nativeRes->GetDesc();
            const bool needsShadow =
                !(resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
                uavDiag.requiresTypelessResource ||
                uavDiag.unsupportedOnDevice ||
                resDesc.SampleDesc.Count > 1u ||
                (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                 effDesc && effDesc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
                 effDesc->Texture2DArray.ArraySize != UINT_MAX &&
                 (UINT64{effDesc->Texture2DArray.FirstArraySlice} + UINT64{effDesc->Texture2DArray.ArraySize}) >
                     resDesc.DepthOrArraySize);
            if (!needsShadow) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC clampedDesc{};
                const D3D12_UNORDERED_ACCESS_VIEW_DESC* finalDesc =
                    ClampUavDescToResource(resDesc, effDesc, clampedDesc);
                const UINT encodedStride = ViewStride(finalDesc);
                ID3D12Resource* boundRes = nativeRes;
                ComPtr<ID3D12Resource> unalignedShadowRes;
                UavShadowEntry unalignedShadowEntry{};
                if (counterNative == nullptr && finalDesc != nullptr) {
                    if (finalDesc != &clampedDesc) {
                        clampedDesc = *finalDesc;
                    }
                    if (TryConvertStructuredBufferUavToRaw(clampedDesc)) {
                        finalDesc = &clampedDesc;
                    } else {
                        UINT64 startBytes = 0ull;
                        UINT64 spanBytes = 0ull;
                        bool needsUnalignedShadow = false;
                        if (TryComputeRawBufferUavRange(clampedDesc, startBytes, spanBytes, needsUnalignedShadow) &&
                            needsUnalignedShadow &&
                            GetOrCreateUnalignedRawBufferShadow(
                                nativeRes, startBytes, spanBytes, true, unalignedShadowRes)) {
                            unalignedShadowEntry = BuildBufferRangeShadowEntry(
                                unalignedShadowRes, nativeRes, startBytes, spanBytes, false);
                            clampedDesc = MakeOffsetZeroRawUavDesc(spanBytes);
                            boundRes = unalignedShadowRes.Get();
                            finalDesc = &clampedDesc;
                        }
                    }
                }
                std::lock_guard viewLock(heap.ViewStripe(cand.slot).mutex);
                std::unique_lock heapLock(heap.heapMutex_);
                const auto it = heap.lazyUavSlots_.find(cand.slot);
                if (it == heap.lazyUavSlots_.end() || it->second.resourceHandle != cand.uav.resourceHandle) {
                    continue;
                }
                const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = heap.CpuAt(cand.slot);
                device_->CreateUnorderedAccessView(boundRes, counterNative, finalDesc, nativeSlot);
                if (heap.HasRawTwinStaging()) {
                    WriteRawTwinUavToHandles(
                        heap, boundRes, finalDesc, heap.RawTwinStagingCpuAt(cand.slot), {},
                        nullptr, &unalignedShadowEntry);
                }
                if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && heap.mirrorXboxCpu_) {
                    CpuMirrorToken mirrorTok{};
                    const bool hasTok = InternUavMirrorToken(
                        boundRes, counterNative, finalDesc, encodedStride, mirrorTok);
                    if (!Publish(span, nullptr, 0u, nullptr, nullptr, hasTok ? &mirrorTok : nullptr, !hasTok)) {
                        continue;
                    }
                } else {
                    if (!Publish(span)) {
                        continue;
                    }
                }
                heap.SetEncodedStride(cand.slot, encodedStride);
                if (unalignedShadowEntry.shadowResource) {
                    try {
                        heap.SetUavShadowLocked(cand.slot, std::move(unalignedShadowEntry));
                        heap.SetMetaBit(cand.slot);
                    } catch (const std::bad_alloc&) {
                    }
                }
                const bool retain = LazySrvEnabled() ||
                    cand.slot < heap.DirectVisibleCount() || heap.dynamicPool_ != nullptr;
                if (retain) {
                    try {
                        auto view = std::make_shared<NativeView>();
                        view->resource = boundRes;
                        view->counter = counterNative;
                        view->unordered = true;
                        if (finalDesc) {
                            std::memcpy(&view->uav, finalDesc, sizeof(*finalDesc));
                        }
                        const UINT byteCount = heap.cpuRanges_[1].increment;
                        if (LazySrvEnabled() && finalDesc && byteCount <= 64u &&
                            descriptor_bridge_detail::SehCopyMemory(
                                view->bytes.data(), reinterpret_cast<const void*>(nativeSlot.ptr), byteCount)) {
                            view->key = nextNativeViewKey_.fetch_add(1u, std::memory_order_relaxed);
                        }
                        const uint64_t quickKey = view->key ? view->key : 1u;
                        (void)StoreNativeViewLocked(heap, cand.slot, std::move(view));
                        heap.SetDirty(cand.slot, false);
                        heap.slotQuickKeys_[cand.slot].store(quickKey, std::memory_order_release);
                    } catch (const std::bad_alloc&) {
                        (void)ForceEraseNativeViewLocked(heap, cand.slot);
                    }
                } else {
                    (void)ResetNativeViewLocked(heap, cand.slot);
                }
                heap.lazyUavSlots_.erase(it);
                heap.lazyUavCount_.store(
                    static_cast<uint32_t>(heap.lazyUavSlots_.size()), std::memory_order_release);
                const bool stillHasMeta =
                    (!heap.uavShadowSlots_.empty() &&
                     heap.uavShadowSlots_.find(cand.slot) != heap.uavShadowSlots_.end()) ||
                    (!heap.lazySrvSlots_.empty() &&
                     heap.lazySrvSlots_.find(cand.slot) != heap.lazySrvSlots_.end());
                if (!stillHasMeta) {
                    heap.ClearMetaBit(cand.slot);
                }
                heap.InvalidateWriteMemo(cand.slot);
                continue;
            }

            const DXGI_FORMAT requestedViewFmt = cand.uav.hasRawDesc
                ? TranslateScarlettFormatToDesktop(cand.uav.rawDesc.Format, ScarlettFormatUse::UnorderedAccess)
                : DXGI_FORMAT_UNKNOWN;
            D3D12_RESOURCE_DESC shadowDesc = resDesc;
            shadowDesc.Alignment = 0;
            shadowDesc.SampleDesc = {1u, 0u};
            shadowDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                shadowDesc.Format = DXGI_FORMAT_UNKNOWN;
                shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            } else {
                shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                shadowDesc.Format = MapShadowUavResourceFormat(shadowDesc.Format, requestedViewFmt);
                if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                    effDesc && effDesc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
                    const UINT64 requestedCount = effDesc->Texture2DArray.ArraySize == UINT_MAX
                        ? 1ull
                        : (std::max)(UINT64{1u}, UINT64{effDesc->Texture2DArray.ArraySize});
                    const UINT64 slices = UINT64{effDesc->Texture2DArray.FirstArraySlice} + requestedCount;
                    if (slices > shadowDesc.DepthOrArraySize && slices <= 2048ull) {
                        shadowDesc.DepthOrArraySize = static_cast<UINT16>(slices);
                    }
                }
            }
            const D3D12_HEAP_PROPERTIES defaultHeap{
                D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0u, 0u};
            ComPtr<ID3D12Resource> shadowResource;
            const D3D12_RESOURCE_STATES shadowInitialState =
                (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                    ? D3D12_RESOURCE_STATE_COMMON
                    : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (FAILED(device_->CreateCommittedResource(
                    &defaultHeap, D3D12_HEAP_FLAG_NONE, &shadowDesc, shadowInitialState,
                    nullptr, IID_PPV_ARGS(shadowResource.GetAddressOf()))) || !shadowResource) {
                continue;
            }
            static_cast<void>(shadowResource->SetName(L"Scarlett UAV shadow"));
            D3D12_UNORDERED_ACCESS_VIEW_DESC shadowInputDesc{};
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowRawInput = rawDesc;
            if (cand.uav.hasRawDesc) {
                shadowInputDesc = cand.uav.rawDesc;
                shadowInputDesc.Format = MapShadowUavViewFormat(requestedViewFmt);
                shadowRawInput = &shadowInputDesc;
            }
            D3D12_UNORDERED_ACCESS_VIEW_DESC shadowReconciled{};
            ScarlettViewReconcileResult shadowDiag{};
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc = ReconcileDesktopUavDesc(
                *device_.Get(), shadowResource.Get(), shadowRawInput, shadowReconciled, DXGI_FORMAT_UNKNOWN, &shadowDiag);
            if (shadowDiag.descReadFailed || shadowDiag.unsupportedOnDevice) {
                continue;
            }
            D3D12_UNORDERED_ACCESS_VIEW_DESC clampedShadowDesc{};
            shadowUavDesc = ClampUavDescToResource(shadowResource->GetDesc(), shadowUavDesc, clampedShadowDesc);
            ID3D12Resource* effectiveCounter = counterNative;
            if (effectiveCounter &&
                (shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                 !shadowUavDesc || shadowUavDesc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER ||
                 shadowUavDesc->Buffer.StructureByteStride == 0u ||
                 !(effectiveCounter->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
                effectiveCounter = nullptr;
            }
            const UINT encodedStride = ViewStride(shadowUavDesc);
            if (effectiveCounter == nullptr && shadowUavDesc != nullptr) {
                if (shadowUavDesc != &clampedShadowDesc) {
                    clampedShadowDesc = *shadowUavDesc;
                }
                if (TryConvertStructuredBufferUavToRaw(clampedShadowDesc)) {
                    shadowUavDesc = &clampedShadowDesc;
                }
            }
            std::lock_guard viewLock(heap.ViewStripe(cand.slot).mutex);
            std::unique_lock heapLock(heap.heapMutex_);
            const auto it = heap.lazyUavSlots_.find(cand.slot);
            if (it == heap.lazyUavSlots_.end() || it->second.resourceHandle != cand.uav.resourceHandle) {
                continue;
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = heap.CpuAt(cand.slot);
            (void)ResetNativeViewLocked(heap, cand.slot);
            device_->CreateUnorderedAccessView(shadowResource.Get(), effectiveCounter, shadowUavDesc, nativeSlot);
            if (heap.HasRawTwinStaging()) {
                WriteRawTwinUavToHandles(
                    heap, shadowResource.Get(), shadowUavDesc, heap.RawTwinStagingCpuAt(cand.slot), {});
            }
            UavShadowEntry shadowEntry = BuildUavShadowEntry(
                std::move(shadowResource), nativeRes, resDesc,
                cand.uav.hasRawDesc ? &cand.uav.rawDesc : effDesc, shadowUavDesc);
            if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && heap.mirrorXboxCpu_) {
                CpuMirrorToken mirrorTok{};
                const bool hasTok = InternUavMirrorToken(
                    shadowEntry.shadowResource.Get(), effectiveCounter, shadowUavDesc, encodedStride, mirrorTok, &shadowEntry);
                if (!Publish(span, nullptr, 0u, nullptr, nullptr, hasTok ? &mirrorTok : nullptr, !hasTok)) {
                    continue;
                }
            } else {
                if (!Publish(span)) {
                    continue;
                }
            }
            heap.SetEncodedStride(cand.slot, encodedStride);
            try {
                heap.SetUavShadowLocked(cand.slot, std::move(shadowEntry));
            } catch (const std::bad_alloc&) {
            }
            heap.lazyUavSlots_.erase(it);
            heap.lazyUavCount_.store(
                static_cast<uint32_t>(heap.lazyUavSlots_.size()), std::memory_order_release);
            heap.SetMetaBit(cand.slot);
            heap.InvalidateWriteMemo(cand.slot);
        }
    }

    static bool ValidType(D3D12_DESCRIPTOR_HEAP_TYPE type)
    {
        return static_cast<UINT>(type) < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES;
    }

    static bool HasAlias(const Alias& alias) { return alias.base || alias.increment; }

    ComPtr<DynamicTableLease> LeaseDynamicViews(const Heap& heap, UINT count) const noexcept
    {
        ComPtr<DynamicTableLease> lease;
        if (!heap.dynamicPool_) {
            return lease;
        }
        lease.Attach(new (std::nothrow) DynamicTableLease());
        UINT base = 0u;
        if (!lease || !heap.dynamicPool_->AllocateDynamicSlice(count, base)) {
            return {};
        }
        lease->heapId_ = heap.heapId_;
        lease->pool_ = heap.dynamicPool_;
        lease->device_ = device_;
        lease->visible_ = heap.visible_;
        lease->nullHeap_ = heap.nullHeap_;
        lease->nullHeapCount_ = heap.nullHeapCount_;
        lease->nullRawHeap_ = heap.nullRawHeap_;
        lease->nullRawHeapCount_ = heap.nullRawHeapCount_;
        lease->rawViewsBase_ = heap.rawViewsBase_;
        lease->visibleCount_ = heap.VisibleCount();
        lease->descriptorIncrement_ = heap.cpuRanges_[2].increment;
        lease->base_ = base;
        lease->count_ = count;
        return lease;
    }

    HRESULT CreateVisibleHeap(const D3D12_DESCRIPTOR_HEAP_DESC& desc, const HeapOptions& options, Heap& heap)
    {
        UINT guaranteedLimit = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
        if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            guaranteedLimit = D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS19 limits{};
        const bool reported = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19,
                                                                      &limits, sizeof(limits)));
        const UINT limit = !reported ? 0u : desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
            ? limits.MaxSamplerDescriptorHeapSize : limits.MaxViewDescriptorHeapSize;
        auto nativeDesc = desc;
        UINT requestedRawBase = 0u;
        UINT requestedRawLimit = 0u;
        UINT requiredRawVisible = 0u;
        if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            nativeDesc.NumDescriptors = guaranteedLimit;
        } else if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            const UINT rawBase = translatedRawViewsBase_.load(std::memory_order_acquire);
            if (rawBase != 0u) {
                const UINT cfgLimit = translatedViewHeapLimit_.load(std::memory_order_acquire);
                const UINT effLimit = (cfgLimit != 0u && cfgLimit < rawBase) ? cfgLimit : (rawBase - 1u);
                const UINT64 req64 = UINT64{rawBase} + UINT64{effLimit} + 1ull;
                if (req64 <= UINT64{UINT_MAX}) {
                    requestedRawBase = rawBase;
                    requestedRawLimit = effLimit;
                    requiredRawVisible = static_cast<UINT>(req64);
                    if (nativeDesc.NumDescriptors < requiredRawVisible) {
                        nativeDesc.NumDescriptors = requiredRawVisible;
                    }
                }
            }
        }
        const auto applyRawTwinLayoutIfFit = [&]() noexcept {
            if (requestedRawBase != 0u && heap.visible_ &&
                heap.visible_->GetDesc().NumDescriptors >= requiredRawVisible) {
                heap.rawViewsBase_ = requestedRawBase;
                heap.translatedViewHeapLimit_ = requestedRawLimit;
            }
        };
        HRESULT hr = limit && (nativeDesc.NumDescriptors > limit)
            ? E_INVALIDARG : device_->CreateDescriptorHeap(&nativeDesc, IID_PPV_ARGS(heap.visible_.GetAddressOf()));
        heap.fullVisibilityResult_ = SUCCEEDED(hr) && desc.NumDescriptors > nativeDesc.NumDescriptors
            ? E_INVALIDARG : hr;
        if (SUCCEEDED(hr)) {
            applyRawTwinLayoutIfFit();
            return hr;
        }
        if ((desc.NumDescriptors <= guaranteedLimit && nativeDesc.NumDescriptors <= guaranteedLimit) ||
            (hr != E_INVALIDARG && hr != DXGI_ERROR_UNSUPPORTED && hr != E_OUTOFMEMORY)) {
            return hr;
        }
        const UINT maxFallbackCap = limit
            ? ((requiredRawVisible != 0u && requiredRawVisible <= limit)
                   ? limit
                   : (std::min)(guaranteedLimit, limit))
            : guaranteedLimit;
        const UINT desiredPrefix = (std::max)(options.visiblePrefixOnFailure, requiredRawVisible);
        const UINT prefix = (std::min)(desiredPrefix, maxFallbackCap);
        if (prefix) {
            auto prefixDesc = desc;
            prefixDesc.NumDescriptors = prefix;
            heap.visible_.Reset();
            hr = device_->CreateDescriptorHeap(&prefixDesc, IID_PPV_ARGS(heap.visible_.GetAddressOf()));
            if (SUCCEEDED(hr)) {
                applyRawTwinLayoutIfFit();
                return hr;
            }
            if (hr != E_INVALIDARG && hr != DXGI_ERROR_UNSUPPORTED && hr != E_OUTOFMEMORY) {
                return hr;
            }
        }
        heap.visible_.Reset();
        return options.allowCpuOnlyFallback ? S_FALSE : hr;
    }

    void Unregister(Heap* heap)
    {
        std::unique_lock lock(mutex_);
        if (heap && heap->shaderVisibleDirtyCounter_ != nullptr) {
            const uint64_t remaining =
                heap->directVisiblePendingRawDirtyCount_.exchange(0ull, std::memory_order_acq_rel);
            if (remaining != 0ull) {
                heap->shaderVisibleDirtyCounter_->fetch_sub(remaining, std::memory_order_release);
            }
            heap->shaderVisibleDirtyCounter_ = nullptr;
            heap->shaderVisibleDirtyEpoch_ = nullptr;
            shaderVisiblePendingRawEpoch_.fetch_add(1ull, std::memory_order_release);
        }
        if (heap && heap->shaderVisibleDeferredTexCounter_ != nullptr) {
            const uint64_t remainingDef =
                heap->deferredTexPendingCount_.exchange(0ull, std::memory_order_acq_rel);
            if (remainingDef != 0ull) {
                heap->shaderVisibleDeferredTexCounter_->fetch_sub(remainingDef, std::memory_order_release);
            }
            heap->shaderVisibleDeferredTexCounter_ = nullptr;
        }
        if (heap && heap->viewStripes_) {
            for (UINT s = 0u; s < kNativeViewStripeCount; ++s) {
                auto& stripe = heap->viewStripes_[s];
                std::lock_guard viewLock(stripe.mutex);
                for (const auto& kv : stripe.views) {
                    if (kv.second) {
                        UnindexNativeViewLocked(heap, kv.first, *kv.second);
                    }
                }
            }
        }
        std::erase(heaps_, heap);
        if (heap && ValidType(heap->type_)) {
            std::erase(heapsByType_[static_cast<size_t>(heap->type_)], heap);
        }
        descriptor_bridge_detail::g_bridgeHeapGeneration.fetch_add(1ull, std::memory_order_release);
    }

    Span FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T handle, UINT count) const
    {
        if (!ValidType(type)) {
            return {};
        }
        struct TlCpuHeapCacheEntry {
            const ScarlettDescriptorBridge* owner = nullptr;
            uint64_t generation = 0ull;
            D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            Heap* heap = nullptr;
        };
        static constexpr size_t kTlCpuHeapCacheSize = 4u;
        static thread_local std::array<TlCpuHeapCacheEntry, kTlCpuHeapCacheSize> tlCache{};
        const uint64_t gen = descriptor_bridge_detail::g_bridgeHeapGeneration.load(std::memory_order_acquire);
        for (size_t i = 0u; i < kTlCpuHeapCacheSize; ++i) {
            const auto& entry = tlCache[i];
            if (entry.generation == gen && entry.owner == this && entry.type == type && entry.heap != nullptr) {
                for (const auto& range : entry.heap->cpuRanges_) {
                    UINT index = 0;
                    if (range.Index(handle, count, index)) {
                        Heap* hitHeap = entry.heap;
                        if (i > 0u) {
                            const TlCpuHeapCacheEntry promoted = entry;
                            for (size_t j = i; j > 0u; --j) {
                                tlCache[j] = tlCache[j - 1u];
                            }
                            tlCache[0] = promoted;
                        }
                        return {hitHeap, index, count};
                    }
                }
            }
        }
        for (Heap* heap : heapsByType_[static_cast<size_t>(type)]) {
            for (const auto& range : heap->cpuRanges_) {
                UINT index = 0;
                if (range.Index(handle, count, index)) {
                    for (size_t j = kTlCpuHeapCacheSize - 1u; j > 0u; --j) {
                        tlCache[j] = tlCache[j - 1u];
                    }
                    tlCache[0] = TlCpuHeapCacheEntry{this, gen, type, heap};
                    return {heap, index, count};
                }
            }
        }
        return {};
    }

    bool FindRanges(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* starts,
                    const UINT* sizes, std::vector<Span>& spans, UINT64& total) const
    {
        for (UINT i = 0; i < count; ++i) {
            const UINT size = sizes ? sizes[i] : 1;
            if (size) {
                const Span span = FindCpu(type, starts[i].ptr, size);
                if (!span.heap) {
                    return false;
                }
                spans.push_back(span);
                total += size;
            }
        }
        return true;
    }

    static bool Overlaps(const Span& a, const Span& b)
    {
        return a.heap == b.heap && a.index < b.index + b.count && b.index < a.index + a.count;
    }

    static bool Initialized(const Heap& heap, UINT index, UINT count) noexcept
    {
        if (!heap.initialized_ || index > heap.initializedCount_ || count > heap.initializedCount_ - index) {
            return false;
        }
        for (UINT i = 0; i < count; ++i) {
            if (heap.initialized_[index + i].load(std::memory_order_acquire) == Heap::kSlotStateUninitialized) {
                return false;
            }
        }
        return true;
    }

    static bool AllNativeInitialized(const Heap& heap, UINT index, UINT count) noexcept
    {
        if (!heap.initialized_ || index > heap.initializedCount_ || count > heap.initializedCount_ - index) {
            return false;
        }
        for (UINT i = 0; i < count; ++i) {
            if (heap.initialized_[index + i].load(std::memory_order_acquire) != Heap::kSlotStateNative) {
                return false;
            }
        }
        return true;
    }

    static bool Accessible(UINT64 address, UINT64 bytes, bool writable)
    {
        while (bytes) {
            MEMORY_BASIC_INFORMATION region{};
            if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<SIZE_T>(address)), &region, sizeof(region)) ||
                region.State != MEM_COMMIT || (region.Protect & PAGE_GUARD)) {
                return false;
            }
            const DWORD protection = region.Protect & 0xff;
            const bool canWrite = protection == PAGE_READWRITE || protection == PAGE_WRITECOPY ||
                                  protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
            if (!canWrite && (writable || (protection != PAGE_READONLY && protection != PAGE_EXECUTE_READ))) {
                return false;
            }
            const UINT64 available = region.RegionSize - (address - reinterpret_cast<SIZE_T>(region.BaseAddress));
            if (available >= bytes) {
                return true;
            }
            bytes -= available;
            address += available;
        }
        return true;
    }

    static bool CanMirror(const Span& span, bool requirePreProbe = false) noexcept
    {
        const Heap& heap = *span.heap;
        if (!heap.mirrorXboxCpu_) {
            return true;
        }
        const UINT64 bytes64 = UINT64{heap.cpuRanges_[0].increment} * span.count;
        if (bytes64 > (std::numeric_limits<SIZE_T>::max)()) {
            return false;
        }
        const SIZE_T bytes = static_cast<SIZE_T>(bytes64);
        const UINT64 destAddr = heap.cpuRanges_[0].At(span.index);
        // Skip redundant volatile read-modify-write SehProbeWritable on single-slot writes
        // when CreateHeap already validated the heap's mirror range and the slot does not
        // straddle a 4 KiB page boundary; Publish()'s SehCopyMemory catches revoked page rights.
        if (!requirePreProbe && heap.mirrorRangeValidated_ && span.count == 1u &&
            ((destAddr & 4095ull) + bytes <= 4096ull)) {
            return true;
        }
        if (!descriptor_bridge_detail::SehProbeWritable(destAddr, bytes)) {
            return false;
        }
        if (!heap.mirrorRangeValidated_ &&
            !descriptor_bridge_detail::SehProbeReadable(heap.CpuAt(span.index).ptr, bytes)) {
            return false;
        }
        return true;
    }

    void ClearNativeViewSlot(Heap& heap, UINT index) const
    {
        if (!heap.nullDescriptor_.ptr ||
            heap.initialized_[index].load(std::memory_order_acquire) != Heap::kSlotStateNative) {
            return;
        }
        if (index < heap.DirectVisibleCount()) {
            device_->CopyDescriptorsSimple(1u, {static_cast<SIZE_T>(heap.cpuRanges_[2].At(index))},
                                           heap.nullDescriptor_, heap.type_);
            if (heap.HasRawTwinSlot(index)) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(index));
            }
        }
        device_->CopyDescriptorsSimple(1u, heap.CpuAt(index), heap.nullDescriptor_, heap.type_);
        if (heap.HasRawTwinStaging()) {
            CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(index));
        }
    }

    void ClearInitialized(const Span& span) const
    {
        if (span.heap) {
            ClearPendingRawRange(*span.heap, span.index, span.count);
            const bool zeroMirror =
                cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
                span.heap->mirrorXboxCpu_ &&
                span.heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                span.heap->cpuRanges_[0].increment > 0u;
            if (zeroMirror) {
                const UINT64 bytes64 = UINT64{span.heap->cpuRanges_[0].increment} * span.count;
                if (bytes64 <= (std::numeric_limits<SIZE_T>::max)()) {
                    void* aliasDst = reinterpret_cast<void*>(
                        static_cast<SIZE_T>(span.heap->cpuRanges_[0].At(span.index)));
                    (void)descriptor_bridge_detail::SehZeroMemory(aliasDst, static_cast<SIZE_T>(bytes64));
                }
            }
            auto* sigs = span.heap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
            for (UINT i = 0; i < span.count; ++i) {
                const UINT index = span.index + i;
                if (span.heap->viewStripes_) {
                    std::shared_ptr<const NativeView> removedView;
                    {
                        std::lock_guard viewLock(span.heap->ViewStripe(index).mutex);
                        ClearNativeViewSlot(*span.heap, index);
                        removedView = ResetNativeViewLocked(*span.heap, index);
                        span.heap->SetEncodedStride(index, 0u);
                    }
                    removedView.reset();
                } else {
                    ClearNativeViewSlot(*span.heap, index);
                }
                if (sigs && index < span.heap->lastSyncedTokenSigCount_) {
                    sigs[index].store(0ull, std::memory_order_release);
                }
                span.heap->ClearDirectCbvSlotBound(index);
                span.heap->ClearDeferredTexPending(index);
                span.heap->initialized_[index].store(0u, std::memory_order_release);
                span.heap->InvalidateWriteMemo(index);
            }
            const bool hasClear = !span.heap->clearViews_.empty();
            const bool hasMeta = span.heap->HasAnyMetaBitInRange(span.index, span.count);
            if (hasClear || hasMeta) {
                std::unique_lock heapLock(span.heap->heapMutex_);
                if (hasClear) {
                    std::fill_n(span.heap->clearViews_.begin() + span.index, span.count, ClearMetadata{});
                }
                if (hasMeta) {
                    bool erasedShadow = false;
                    bool erasedLazyUav = false;
                    bool erasedLazySrv = false;
                    for (UINT i = 0; i < span.count; ++i) {
                        const UINT slotIdx = span.index + i;
                        if (!span.heap->HasMetaBit(slotIdx)) {
                            continue;
                        }
                        if (!span.heap->uavShadowSlots_.empty() &&
                            span.heap->EraseUavShadowLocked(slotIdx)) {
                            erasedShadow = true;
                        }
                        if (!span.heap->lazyUavSlots_.empty() &&
                            span.heap->lazyUavSlots_.erase(slotIdx) != 0u) {
                            erasedLazyUav = true;
                        }
                        if (!span.heap->lazySrvSlots_.empty() &&
                            span.heap->lazySrvSlots_.erase(slotIdx) != 0u) {
                            erasedLazySrv = true;
                        }
                        span.heap->ClearMetaBit(slotIdx);
                    }
                    if (erasedShadow) {
                        span.heap->uavShadowCount_.store(
                            static_cast<uint32_t>(span.heap->uavShadowSlots_.size()), std::memory_order_release);
                    }
                    if (erasedLazyUav) {
                        span.heap->lazyUavCount_.store(
                            static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
                    }
                    if (erasedLazySrv) {
                        span.heap->lazySrvCount_.store(
                            static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
                    }
                }
            }
        }
    }

    static void PopulateRtvClearSlice(ClearMetadata& metadata, const D3D12_RENDER_TARGET_VIEW_DESC& desc) noexcept
    {
        switch (desc.ViewDimension) {
        case D3D12_RTV_DIMENSION_TEXTURE1D:
            metadata.mip = desc.Texture1D.MipSlice;
            break;
        case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
            metadata.mip = desc.Texture1DArray.MipSlice;
            break;
        case D3D12_RTV_DIMENSION_TEXTURE2D:
            metadata.mip = desc.Texture2D.MipSlice;
            metadata.plane = desc.Texture2D.PlaneSlice;
            break;
        case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
            metadata.mip = desc.Texture2DArray.MipSlice;
            metadata.plane = desc.Texture2DArray.PlaneSlice;
            break;
        case D3D12_RTV_DIMENSION_TEXTURE3D:
            metadata.mip = desc.Texture3D.MipSlice;
            break;
        default:
            break;
        }
    }

    static void PopulateDsvClearSlice(ClearMetadata& metadata, const D3D12_DEPTH_STENCIL_VIEW_DESC& desc) noexcept
    {
        switch (desc.ViewDimension) {
        case D3D12_DSV_DIMENSION_TEXTURE1D:
            metadata.mip = desc.Texture1D.MipSlice;
            break;
        case D3D12_DSV_DIMENSION_TEXTURE1DARRAY:
            metadata.mip = desc.Texture1DArray.MipSlice;
            break;
        case D3D12_DSV_DIMENSION_TEXTURE2D:
            metadata.mip = desc.Texture2D.MipSlice;
            break;
        case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
            metadata.mip = desc.Texture2DArray.MipSlice;
            break;
        default:
            break;
        }
        metadata.depthFlags = desc.Flags;
    }

    static uint8_t ProbeClearRestoreCommon(ID3D12Resource* resource) noexcept
    {
        if (!resource) {
            return ClearMetadata::kClearRestoreFalse;
        }
        UINT tag = 0u;
        UINT bytes = sizeof(tag);
        if (SUCCEEDED(resource->GetPrivateData(kScarlettClearRestoreCommonGuid, &bytes, &tag)) &&
            bytes == sizeof(tag) && tag == 1u) {
            return ClearMetadata::kClearRestoreTrue;
        }
        return ClearMetadata::kClearRestoreFalse;
    }

    static ClearMetadata BuildRtvClearMetadata(ID3D12Resource* resource,
                                               const D3D12_RENDER_TARGET_VIEW_DESC* desc) noexcept
    {
        ClearMetadata metadata{};
        if (resource && (!desc ||
                         desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1D ||
                         desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1DARRAY ||
                         desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D ||
                         desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY ||
                         desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMS ||
                         desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY ||
                         desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE3D)) {
            metadata.resource = resource;
            metadata.format = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : resource->GetDesc().Format;
            if (desc) {
                PopulateRtvClearSlice(metadata, *desc);
            }
            metadata.clearRestoreCommon = ProbeClearRestoreCommon(resource);
        }
        return metadata;
    }

    static ClearMetadata BuildDsvClearMetadata(ID3D12Resource* resource,
                                               const D3D12_DEPTH_STENCIL_VIEW_DESC* desc) noexcept
    {
        ClearMetadata metadata{};
        if (resource && (!desc ||
                         desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE1D ||
                         desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE1DARRAY ||
                         desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D ||
                         desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY ||
                         desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMS ||
                         desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY)) {
            metadata.resource = resource;
            metadata.format = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : resource->GetDesc().Format;
            if (desc) {
                PopulateDsvClearSlice(metadata, *desc);
            }
            metadata.clearRestoreCommon = ProbeClearRestoreCommon(resource);
        }
        return metadata;
    }

    D3D12_RENDER_TARGET_VIEW_DESC MakeNullRtvDesc(const D3D12_RENDER_TARGET_VIEW_DESC* reconciled) const noexcept
    {
        D3D12_RENDER_TARGET_VIEW_DESC nullDesc{};
        nullDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
            ? reconciled->Format : DXGI_FORMAT_R8G8B8A8_UNORM;
        if (IsTypelessDxgiFormat(fmt) ||
            IsDepthStencilDxgiFormat(fmt) ||
            !view_reconcile_detail::SupportsRenderTarget(*device_.Get(), fmt)) {
            fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        }
        nullDesc.Format = fmt;
        nullDesc.Texture2D = {0u, 0u};
        return nullDesc;
    }

    D3D12_DEPTH_STENCIL_VIEW_DESC MakeNullDsvDesc(const D3D12_DEPTH_STENCIL_VIEW_DESC* reconciled) const noexcept
    {
        D3D12_DEPTH_STENCIL_VIEW_DESC nullDesc{};
        nullDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
            ? reconciled->Format : DXGI_FORMAT_D32_FLOAT;
        if (IsTypelessDxgiFormat(fmt) ||
            !view_reconcile_detail::SupportsDepthStencil(*device_.Get(), fmt)) {
            fmt = DXGI_FORMAT_D32_FLOAT;
        }
        nullDesc.Format = fmt;
        nullDesc.Flags = D3D12_DSV_FLAG_NONE;
        nullDesc.Texture2D = {0u};
        return nullDesc;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC MakeNullUavDesc(
        const D3D12_RESOURCE_DESC& plannedDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* reconciled) const noexcept
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC nullDesc{};
        if (plannedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
            (reconciled && reconciled->ViewDimension == D3D12_UAV_DIMENSION_BUFFER)) {
            nullDesc.Format = DXGI_FORMAT_R32_UINT;
            nullDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            nullDesc.Buffer = {0ull, 1u, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
            return nullDesc;
        }
        DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
            ? reconciled->Format : DXGI_FORMAT_R8G8B8A8_UNORM;
        if (IsTypelessDxgiFormat(fmt) ||
            view_reconcile_detail::IsSrgbDxgiFormat(fmt) ||
            IsDepthStencilDxgiFormat(fmt) ||
            !view_reconcile_detail::SupportsTypedUavStore(*device_.Get(), fmt)) {
            fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        }
        nullDesc.Format = fmt;
        nullDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        nullDesc.Texture2D = {0u, 0u};
        return nullDesc;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC MakeNullSrvDesc(
        const D3D12_RESOURCE_DESC& plannedDesc,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* reconciled) const noexcept
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC nullDesc{};
        nullDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (plannedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
            (reconciled && reconciled->ViewDimension == D3D12_SRV_DIMENSION_BUFFER)) {
            nullDesc.Format = DXGI_FORMAT_R32_UINT;
            nullDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            nullDesc.Buffer = {0ull, 1u, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
            return nullDesc;
        }
        DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
            ? reconciled->Format : plannedDesc.Format;
        if (fmt == DXGI_FORMAT_UNKNOWN ||
            IsTypelessDxgiFormat(fmt) ||
            IsDepthStencilDxgiFormat(fmt) ||
            !view_reconcile_detail::SupportsShaderResource(*device_.Get(), fmt)) {
            fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        }
        nullDesc.Format = fmt;
        nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        nullDesc.Texture2D = {0u, 1u, 0u, 0.0f};
        return nullDesc;
    }

    static D3D12_SHADER_RESOURCE_VIEW_DESC MakeNullDeferredTexSrvDesc(
        const DeferredUmaTexMirrorDesc& d) noexcept
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC nullDesc{};
        nullDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nullDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        D3D12_SRV_DIMENSION dim = d.viewDim;
        if (dim == D3D12_SRV_DIMENSION_UNKNOWN) {
            switch (d.expectedDim) {
                case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
                    dim = (d.depthOrArray > 1u)
                        ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY
                        : D3D12_SRV_DIMENSION_TEXTURE1D;
                    break;
                case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
                    dim = D3D12_SRV_DIMENSION_TEXTURE3D;
                    break;
                default:
                    dim = (d.depthOrArray > 1u)
                        ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY
                        : D3D12_SRV_DIMENSION_TEXTURE2D;
                    break;
            }
        }
        switch (dim) {
            case D3D12_SRV_DIMENSION_TEXTURE1D:
                nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
                nullDesc.Texture1D = {0u, 1u, 0.0f};
                break;
            case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
                nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
                nullDesc.Texture1DArray = {0u, 1u, 0u, 1u, 0.0f};
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                nullDesc.Texture2DArray = {0u, 1u, 0u, 1u, 0u, 0.0f};
                break;
            case D3D12_SRV_DIMENSION_TEXTURE3D:
                nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                nullDesc.Texture3D = {0u, 1u, 0.0f};
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBE:
                nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                nullDesc.TextureCube = {0u, 1u, 0.0f};
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
                nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
                nullDesc.TextureCubeArray = {0u, 1u, 0u, 1u, 0.0f};
                break;
            default:
                nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                nullDesc.Texture2D = {0u, 1u, 0u, 0.0f};
                break;
        }
        return nullDesc;
    }

    HRESULT EnsureClearViewMaterialized(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T destination,
                                        ScarlettClearView& outView, const char** stage,
                                        bool requireRestoreCommon = false)
    {
        outView = {};
        std::shared_ptr<ScarlettResourceLazyHandle> lazyHandle;
        D3D12_RENDER_TARGET_VIEW_DESC lazyRtvDesc{};
        D3D12_DEPTH_STENCIL_VIEW_DESC lazyDsvDesc{};
        bool hasLazyDesc = false;

        {
            std::shared_lock lock(mutex_);
            const Span slot = FindCpu(type, destination, 1);
            if (!slot.heap) {
                if (stage) *stage = "handle-outside-heap";
                return E_INVALIDARG;
            }
            if (slot.heap->clearViews_.empty() || !Initialized(*slot.heap, slot.index, 1)) {
                if (stage) *stage = "descriptor-uninitialized";
                return E_INVALIDARG;
            }
            std::shared_lock heapLock(slot.heap->heapMutex_);
            const auto& entry = slot.heap->clearViews_[slot.index];
            if (entry.lazyMaterialized) {
                if (!entry.resource) {
                    if (stage) *stage = "resource-metadata-missing";
                    return DXGI_ERROR_UNSUPPORTED;
                }
                if (requireRestoreCommon) {
                    uint8_t state = entry.clearRestoreCommon;
                    if (state == ClearMetadata::kClearRestoreUnknown) {
                        state = ProbeClearRestoreCommon(entry.resource.Get());
                    }
                    if (state != ClearMetadata::kClearRestoreTrue) {
                        if (stage) *stage = "clear-restore-common-unset";
                        return DXGI_ERROR_UNSUPPORTED;
                    }
                }
                outView.resource = entry.resource;
                outView.heap = slot.heap->staging_;
                outView.handle = slot.heap->CpuAt(slot.index);
                outView.format = entry.format;
                outView.mipSlice = entry.mip;
                outView.planeSlice = entry.plane;
                outView.dsvFlags = entry.depthFlags;
                return S_OK;
            }
            lazyHandle = entry.lazyHandle;
            lazyRtvDesc = entry.lazyRtvDesc;
            lazyDsvDesc = entry.lazyDsvDesc;
            hasLazyDesc = entry.hasLazyDesc;
        }

        if (!lazyHandle) {
            if (stage) *stage = "resource-metadata-missing";
            return DXGI_ERROR_UNSUPPORTED;
        }
        ComPtr<ScarlettResource> sr = lazyHandle->AcquireStrong();
        if (!sr) {
            if (stage) *stage = "lazy-resource-expired";
            return DXGI_ERROR_UNSUPPORTED;
        }
        ID3D12Resource* native = sr->EnsureNative();
        if (!native) {
            if (stage) *stage = "lazy-materialize-failed";
            return E_OUTOFMEMORY;
        }

        const D3D12_RESOURCE_DESC nativeDesc = native->GetDesc();
        const bool isRtv = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        const D3D12_RESOURCE_FLAGS requiredFlag =
            isRtv ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if (!(nativeDesc.Flags & requiredFlag)) {
            if (stage) *stage = "lazy-resource-incompatible";
            return DXGI_ERROR_UNSUPPORTED;
        }

        D3D12_RENDER_TARGET_VIEW_DESC reconciledRtv{};
        const D3D12_RENDER_TARGET_VIEW_DESC* effRtvDesc = nullptr;
        D3D12_DEPTH_STENCIL_VIEW_DESC reconciledDsv{};
        const D3D12_DEPTH_STENCIL_VIEW_DESC* effDsvDesc = nullptr;
        ClearMetadata materializedMeta{};
        if (isRtv) {
            effRtvDesc = ReconcileDesktopRtvDesc(
                *device_.Get(), sr.Get(), hasLazyDesc ? &lazyRtvDesc : nullptr, reconciledRtv);
            materializedMeta = BuildRtvClearMetadata(native, effRtvDesc);
        } else {
            effDsvDesc = ReconcileDesktopDsvDesc(
                *device_.Get(), sr.Get(), hasLazyDesc ? &lazyDsvDesc : nullptr, reconciledDsv);
            materializedMeta = BuildDsvClearMetadata(native, effDsvDesc);
        }

        std::shared_lock lock(mutex_);
        const Span slot = FindCpu(type, destination, 1);
        if (!slot.heap) {
            if (stage) *stage = "handle-outside-heap";
            return E_INVALIDARG;
        }
        if (slot.heap->clearViews_.empty() || !Initialized(*slot.heap, slot.index, 1)) {
            if (stage) *stage = "descriptor-uninitialized";
            return E_INVALIDARG;
        }
        if (!CanMirror(slot)) {
            if (stage) *stage = "mirror-access-denied";
            return E_ACCESSDENIED;
        }
        std::unique_lock heapLock(slot.heap->heapMutex_);
        auto& entry = slot.heap->clearViews_[slot.index];
        if (!entry.lazyMaterialized && entry.lazyHandle == lazyHandle) {
            if (isRtv) {
                device_->CreateRenderTargetView(native, effRtvDesc, slot.heap->CpuAt(slot.index));
            } else {
                device_->CreateDepthStencilView(native, effDsvDesc, slot.heap->CpuAt(slot.index));
            }
            entry = std::move(materializedMeta);
            if (!Publish(slot)) {
                if (stage) *stage = "mirror-publish-failed";
                return E_ACCESSDENIED;
            }
        }
        if (!entry.resource) {
            if (stage) *stage = "resource-metadata-missing";
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (requireRestoreCommon) {
            uint8_t state = entry.clearRestoreCommon;
            if (state == ClearMetadata::kClearRestoreUnknown) {
                state = ProbeClearRestoreCommon(entry.resource.Get());
                entry.clearRestoreCommon = state;
            }
            if (state != ClearMetadata::kClearRestoreTrue) {
                if (stage) *stage = "clear-restore-common-unset";
                return DXGI_ERROR_UNSUPPORTED;
            }
        }
        outView.resource = entry.resource;
        outView.heap = slot.heap->staging_;
        outView.handle = slot.heap->CpuAt(slot.index);
        outView.format = entry.format;
        outView.mipSlice = entry.mip;
        outView.planeSlice = entry.plane;
        outView.dsvFlags = entry.depthFlags;
        return S_OK;
    }

    static bool Is16BitUavFormat(DXGI_FORMAT format) noexcept
    {
        switch (format) {
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
            return true;
        default:
            return false;
        }
    }

    static bool Is8BitStencilOrUavFormat(DXGI_FORMAT format) noexcept
    {
        switch (format) {
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SINT:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
            return true;
        default:
            return false;
        }
    }

    static bool IsExplicitDepthStencilFormat(DXGI_FORMAT format) noexcept
    {
        switch (format) {
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        case DXGI_FORMAT_D16_UNORM:
            return true;
        default:
            return false;
        }
    }

    static bool HasStencilPlaneFormat(DXGI_FORMAT format) noexcept
    {
        return format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
            format == DXGI_FORMAT_R32G8X24_TYPELESS ||
            format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
            format == DXGI_FORMAT_R24G8_TYPELESS;
    }

    static bool AreCopyCompatibleTextureFormats(DXGI_FORMAT a, DXGI_FORMAT b) noexcept
    {
        if (a == b && a != DXGI_FORMAT_UNKNOWN) {
            return true;
        }
        const DXGI_FORMAT fa = view_reconcile_detail::GetTypelessFamily(a);
        const DXGI_FORMAT fb = view_reconcile_detail::GetTypelessFamily(b);
        return fa != DXGI_FORMAT_UNKNOWN && fa == fb;
    }

    static UavShadowEntry BuildUavShadowEntry(
        ComPtr<ID3D12Resource> shadowResource,
        ID3D12Resource* sourceNativeResource,
        const D3D12_RESOURCE_DESC& srcDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* origUavDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc) noexcept
    {
        UavShadowEntry entry{};
        entry.shadowResource = std::move(shadowResource);
        entry.sourceNativeResource = sourceNativeResource;
        entry.sourceFormat = srcDesc.Format;
        const D3D12_RESOURCE_DESC shDesc =
            entry.shadowResource ? entry.shadowResource->GetDesc() : D3D12_RESOURCE_DESC{};
        entry.shadowFormat = shDesc.Format;
        const bool hasStencilPlane = HasStencilPlaneFormat(srcDesc.Format);
        entry.isDepthStencil =
            ((srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) ||
            IsExplicitDepthStencilFormat(srcDesc.Format);
        if (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            return entry;
        }
        UINT mipSlice = 0u;
        UINT arraySlice = 0u;
        UINT plane = 0u;
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* dimDesc = origUavDesc ? origUavDesc : shadowUavDesc;
        if (dimDesc) {
            switch (dimDesc->ViewDimension) {
            case D3D12_UAV_DIMENSION_TEXTURE1D:
                mipSlice = dimDesc->Texture1D.MipSlice;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
                mipSlice = dimDesc->Texture1DArray.MipSlice;
                arraySlice = dimDesc->Texture1DArray.FirstArraySlice;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2D:
                mipSlice = dimDesc->Texture2D.MipSlice;
                plane = dimDesc->Texture2D.PlaneSlice;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                mipSlice = dimDesc->Texture2DArray.MipSlice;
                arraySlice = dimDesc->Texture2DArray.FirstArraySlice;
                plane = dimDesc->Texture2DArray.PlaneSlice;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE3D:
                mipSlice = dimDesc->Texture3D.MipSlice;
                break;
            default:
                break;
            }
        }
        if (hasStencilPlane && plane == 0u && origUavDesc && Is8BitStencilOrUavFormat(origUavDesc->Format)) {
            plane = 1u;
        }
        if (!hasStencilPlane) {
            plane = 0u;
        }
        const UINT srcMips = srcDesc.MipLevels ? static_cast<UINT>(srcDesc.MipLevels) : 1u;
        const UINT srcArray = (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? 1u
            : (srcDesc.DepthOrArraySize ? static_cast<UINT>(srcDesc.DepthOrArraySize) : 1u);
        if (mipSlice >= srcMips) {
            mipSlice = srcMips - 1u;
        }
        if (arraySlice >= srcArray) {
            arraySlice = srcArray - 1u;
        }
        entry.plane = plane;
        entry.subresource = mipSlice + arraySlice * srcMips + plane * srcMips * srcArray;
        if (entry.shadowResource) {
            const UINT shMips = shDesc.MipLevels ? static_cast<UINT>(shDesc.MipLevels) : 1u;
            const UINT shArray = (shDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                ? 1u
                : (shDesc.DepthOrArraySize ? static_cast<UINT>(shDesc.DepthOrArraySize) : 1u);
            const UINT shMip = (std::min)(mipSlice, shMips - 1u);
            const UINT shSlice = (std::min)(arraySlice, shArray - 1u);
            entry.shadowSubresource = shMip + shSlice * shMips;
        }
        return entry;
    }

    ComPtr<ID3D12Resource> CreateStencilCopyStagingBuffer(UINT64 minBytes) const noexcept
    {
        if (!device_ || minBytes == 0ull || minBytes > (std::numeric_limits<UINT64>::max)() - 65535ull) {
            return {};
        }
        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = (minBytes + 65535ull) & ~65535ull;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> buffer;
        if (FAILED(device_->CreateCommittedResource(
                &heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(buffer.GetAddressOf())))) {
            return {};
        }
        return buffer;
    }

    bool RecordUavShadowSyncImpl(
        ID3D12GraphicsCommandList* list,
        const UavShadowEntry& entry,
        bool isPreSync,
        D3D12_RESOURCE_STATES sourceCurrentState,
        D3D12_RESOURCE_STATES shadowCurrentState,
        std::vector<ComPtr<ID3D12Resource>>* outKeepAlive,
        bool* outClobberedGraphicsAndHeaps = nullptr) const noexcept
    {
        if (!list || !device_ || !entry.shadowResource || !entry.sourceNativeResource) {
            return false;
        }
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        if (srcRes == shadowRes) {
            return false;
        }
        auto emitTransition = [list](ID3D12Resource* res, UINT subres,
                                     D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
            if (before == after) {
                return;
            }
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = res;
            b.Transition.Subresource = subres;
            b.Transition.StateBefore = before;
            b.Transition.StateAfter = after;
            list->ResourceBarrier(1u, &b);
        };
        auto retainBoth = [&](ID3D12Resource* extra = nullptr) noexcept {
            if (!outKeepAlive) {
                return;
            }
            try {
                outKeepAlive->push_back(entry.shadowResource);
                outKeepAlive->push_back(entry.sourceNativeResource);
                if (extra) {
                    outKeepAlive->emplace_back(extra);
                }
            } catch (const std::bad_alloc&) {
            }
        };

        const D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
        const D3D12_RESOURCE_DESC shadowDesc = shadowRes->GetDesc();
        D3D12_HEAP_PROPERTIES srcHeapProps{};
        const bool gotSrcHeap = SUCCEEDED(srcRes->GetHeapProperties(&srcHeapProps, nullptr));
        const bool srcIsUploadHeap = gotSrcHeap &&
            (srcHeapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
             srcHeapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
        const bool srcIsReadbackHeap = gotSrcHeap && srcHeapProps.Type == D3D12_HEAP_TYPE_READBACK;
        // Upload buffers are fixed in GENERIC_READ, which already permits COPY_SOURCE.
        // A writable shadow cannot copy its results back into a fixed-state upload heap.
        if (srcIsReadbackHeap ||
            (srcIsUploadHeap && (!isPreSync || !entry.readOnly ||
                                 srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER))) {
            return false;
        }
        if (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (!isPreSync && entry.readOnly) {
                return false;
            }
            const UINT64 srcOff = entry.srcByteOffset;
            if (srcOff >= srcDesc.Width) {
                return false;
            }
            const UINT64 maxCopy = (std::min)(srcDesc.Width - srcOff, shadowDesc.Width);
            const UINT64 copyBytes = (entry.copyByteSize != 0ull)
                ? (std::min)(entry.copyByteSize, maxCopy)
                : maxCopy;
            if (copyBytes == 0ull) {
                return false;
            }
            if (isPreSync) {
                if (!srcIsUploadHeap) {
                    emitTransition(srcRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   sourceCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                }
                emitTransition(shadowRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               shadowCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
                list->CopyBufferRegion(shadowRes, 0ull, srcRes, srcOff, copyBytes);
                if (!srcIsUploadHeap) {
                    emitTransition(srcRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   D3D12_RESOURCE_STATE_COPY_SOURCE, sourceCurrentState);
                }
                emitTransition(shadowRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_DEST, shadowCurrentState);
            } else {
                emitTransition(shadowRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               shadowCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                emitTransition(srcRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               sourceCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
                list->CopyBufferRegion(srcRes, srcOff, shadowRes, 0ull, copyBytes);
                emitTransition(shadowRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_SOURCE, shadowCurrentState);
                emitTransition(srcRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_DEST, sourceCurrentState);
            }
            retainBoth();
            return true;
        }
        if (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
            shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
            srcDesc.Dimension != shadowDesc.Dimension ||
            srcDesc.SampleDesc.Count > 1u || shadowDesc.SampleDesc.Count > 1u) {
            return false;
        }
        const UINT srcMips = srcDesc.MipLevels ? static_cast<UINT>(srcDesc.MipLevels) : 1u;
        const UINT srcArray = (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? 1u
            : (srcDesc.DepthOrArraySize ? static_cast<UINT>(srcDesc.DepthOrArraySize) : 1u);
        const UINT srcPlanes = HasStencilPlaneFormat(srcDesc.Format) ? 2u : 1u;
        const UINT srcTotalSubres = srcMips * srcArray * srcPlanes;
        const UINT shMips = shadowDesc.MipLevels ? static_cast<UINT>(shadowDesc.MipLevels) : 1u;
        const UINT shArray = (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? 1u
            : (shadowDesc.DepthOrArraySize ? static_cast<UINT>(shadowDesc.DepthOrArraySize) : 1u);
        const UINT shTotalSubres = shMips * shArray;
        if (entry.subresource >= srcTotalSubres || entry.shadowSubresource >= shTotalSubres) {
            return false;
        }

        if (entry.isDepthStencil) {
            if (!HasStencilPlaneFormat(srcDesc.Format)) {
                // Single-plane depth textures (D32_FLOAT/R32_TYPELESS, D16_UNORM/R16_TYPELESS)
                // are copy-compatible with their typeless colour twin via CopyTextureRegion below.
            } else if (entry.plane == 0u) {
                if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                    list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
                    return false;
                }
                if (isPreSync) {
                    // Tiled lighting writes plane 0 material classes from scratch via compute UAV
                    // and subsequent draws only depth-test against it; register for post-sync blit.
                    retainBoth();
                    return true;
                }
                if (!outClobberedGraphicsAndHeaps) {
                    return false;
                }
                auto blitPass = ScarlettDepthPlaneBlitPass::AcquireForDevice(device_.Get());
                if (!blitPass || !blitPass->RecordBlit(
                        list, srcRes, shadowRes, entry.subresource, entry.shadowSubresource,
                        sourceCurrentState, shadowCurrentState, outKeepAlive)) {
                    return false;
                }
                *outClobberedGraphicsAndHeaps = true;
                return true;
            } else if (entry.plane != 1u || srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
                return false;
            } else {
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT srcFootprint{};
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT shFootprint{};
                UINT64 srcTotalBytes = 0ull;
                UINT64 srcRowBytes = 0ull;
                UINT64 shRowBytes = 0ull;
                device_->GetCopyableFootprints(
                    &srcDesc, entry.subresource, 1u, 0ull, &srcFootprint, nullptr, &srcRowBytes, &srcTotalBytes);
                device_->GetCopyableFootprints(
                    &shadowDesc, entry.shadowSubresource, 1u, 0ull, &shFootprint, nullptr, &shRowBytes, nullptr);
                if (srcTotalBytes == 0ull || srcTotalBytes == UINT64_MAX ||
                    srcRowBytes == 0ull || srcRowBytes != shRowBytes ||
                    srcFootprint.Footprint.Format != shFootprint.Footprint.Format ||
                    srcFootprint.Footprint.Width != shFootprint.Footprint.Width ||
                    srcFootprint.Footprint.Height != shFootprint.Footprint.Height ||
                    srcFootprint.Footprint.Depth != shFootprint.Footprint.Depth ||
                    srcFootprint.Footprint.RowPitch < shFootprint.Footprint.RowPitch) {
                    return false;
                }
                // One R8 staging layout for both copies. Depth-stencil planes
                // can require stricter row alignment than the color twin.
                // Parallel command lists can record in a different order from submission.
                // The submission retains this allocation through both copies.
                ComPtr<ID3D12Resource> stagingBuf = CreateStencilCopyStagingBuffer(srcTotalBytes);
                if (!stagingBuf) {
                    return false;
                }
                D3D12_TEXTURE_COPY_LOCATION srcTexLoc{};
                srcTexLoc.pResource = srcRes;
                srcTexLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                srcTexLoc.SubresourceIndex = entry.subresource;
                D3D12_TEXTURE_COPY_LOCATION shTexLoc{};
                shTexLoc.pResource = shadowRes;
                shTexLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                shTexLoc.SubresourceIndex = entry.shadowSubresource;
                D3D12_TEXTURE_COPY_LOCATION srcBufLoc{};
                srcBufLoc.pResource = stagingBuf.Get();
                srcBufLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                srcBufLoc.PlacedFootprint = srcFootprint;
                if (isPreSync) {
                    emitTransition(srcRes, entry.subresource, sourceCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    list->CopyTextureRegion(&srcBufLoc, 0u, 0u, 0u, &srcTexLoc, nullptr);
                    emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    emitTransition(shadowRes, entry.shadowSubresource, shadowCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
                    list->CopyTextureRegion(&shTexLoc, 0u, 0u, 0u, &srcBufLoc, nullptr);
                    emitTransition(srcRes, entry.subresource, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceCurrentState);
                    emitTransition(shadowRes, entry.shadowSubresource, D3D12_RESOURCE_STATE_COPY_DEST, shadowCurrentState);
                    emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                } else {
                    emitTransition(shadowRes, entry.shadowSubresource,
                                   shadowCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    list->CopyTextureRegion(&srcBufLoc, 0u, 0u, 0u, &shTexLoc, nullptr);
                    emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    emitTransition(srcRes, entry.subresource, sourceCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
                    list->CopyTextureRegion(&srcTexLoc, 0u, 0u, 0u, &srcBufLoc, nullptr);
                    emitTransition(shadowRes, entry.shadowSubresource,
                                   D3D12_RESOURCE_STATE_COPY_SOURCE, shadowCurrentState);
                    emitTransition(srcRes, entry.subresource, D3D12_RESOURCE_STATE_COPY_DEST, sourceCurrentState);
                    emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                    ScarlettDepthPlaneBlitPass::RecordStencilCopyTelemetry();
                }
                retainBoth(stagingBuf.Get());
                return true;
            }
        }

        if (!AreCopyCompatibleTextureFormats(srcDesc.Format, shadowDesc.Format)) {
            return false;
        }
        const UINT srcMip = entry.subresource % srcMips;
        const UINT shMip = entry.shadowSubresource % shMips;
        if (srcMip >= 32u || shMip >= 32u) {
            return false;
        }
        const UINT64 srcW = (std::max)(UINT64{1u}, srcDesc.Width >> srcMip);
        const UINT64 shW = (std::max)(UINT64{1u}, shadowDesc.Width >> shMip);
        const UINT srcH = (std::max)(UINT{1u}, srcDesc.Height >> srcMip);
        const UINT shH = (std::max)(UINT{1u}, shadowDesc.Height >> shMip);
        const UINT srcD = (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? (std::max)(UINT{1u}, static_cast<UINT>(srcDesc.DepthOrArraySize) >> srcMip)
            : 1u;
        const UINT shD = (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? (std::max)(UINT{1u}, static_cast<UINT>(shadowDesc.DepthOrArraySize) >> shMip)
            : 1u;
        if (srcW != shW || srcH != shH || srcD != shD) {
            return false;
        }
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = srcRes;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = entry.subresource;
        D3D12_TEXTURE_COPY_LOCATION shLoc{};
        shLoc.pResource = shadowRes;
        shLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        shLoc.SubresourceIndex = entry.shadowSubresource;
        if (isPreSync) {
            emitTransition(srcRes, entry.subresource, sourceCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            emitTransition(shadowRes, entry.shadowSubresource, shadowCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyTextureRegion(&shLoc, 0u, 0u, 0u, &srcLoc, nullptr);
            emitTransition(srcRes, entry.subresource, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceCurrentState);
            emitTransition(shadowRes, entry.shadowSubresource, D3D12_RESOURCE_STATE_COPY_DEST, shadowCurrentState);
        } else {
            emitTransition(shadowRes, entry.shadowSubresource, shadowCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            emitTransition(srcRes, entry.subresource, sourceCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyTextureRegion(&srcLoc, 0u, 0u, 0u, &shLoc, nullptr);
            emitTransition(shadowRes, entry.shadowSubresource, D3D12_RESOURCE_STATE_COPY_SOURCE, shadowCurrentState);
            emitTransition(srcRes, entry.subresource, D3D12_RESOURCE_STATE_COPY_DEST, sourceCurrentState);
            if (entry.isDepthStencil) {
                ScarlettDepthPlaneBlitPass::RecordSinglePlaneCopyTelemetry();
            }
        }
        retainBoth();
        return true;
    }

    void TrackDeferredVaSlot(UINT64 titleVa, uint64_t heapId, UINT slot, uint64_t pendingSeq) const noexcept
    {
        if (titleVa == 0ull || (heapId == 0ull && pendingSeq == 0ull)) {
            return;
        }
        try {
            std::unique_lock lock(deferredVaIndexMutex_);
            auto& vec = deferredVaSlotIndex_[titleVa];
            for (const DeferredVaSlotRef& existing : vec) {
                if (existing.heapId == heapId && existing.slot == slot && existing.pendingSeq == pendingSeq) {
                    return;
                }
            }
            constexpr size_t kMaxRefsPerTitleVa = 256u;
            if (vec.size() < kMaxRefsPerTitleVa) {
                vec.push_back(DeferredVaSlotRef{heapId, slot, pendingSeq});
            }
            deferredVaSlotCount_.store(
                static_cast<uint64_t>(deferredVaSlotIndex_.size()), std::memory_order_release);
        } catch (const std::bad_alloc&) {
        }
    }

    static DXGI_FORMAT MapShadowUavViewFormat(DXGI_FORMAT viewFormat) noexcept
    {
        switch (viewFormat) {
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
            return DXGI_FORMAT_R8_UINT;
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_D32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_D16_UNORM:
            return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_B5G5R5A1_UNORM:
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B4G4R4A4_UNORM:
        case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        default:
            return viewFormat;
        }
    }

    DXGI_FORMAT MapShadowUavResourceFormat(DXGI_FORMAT format,
                                           DXGI_FORMAT requestedViewFormat = DXGI_FORMAT_UNKNOWN) const noexcept
    {
        switch (format) {
        case DXGI_FORMAT_D16_UNORM:
            return DXGI_FORMAT_R16_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            if (Is8BitStencilOrUavFormat(requestedViewFormat)) {
                return DXGI_FORMAT_R8_TYPELESS;
            }
            return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
            if (Is8BitStencilOrUavFormat(requestedViewFormat)) {
                return DXGI_FORMAT_R8_TYPELESS;
            }
            return Is16BitUavFormat(requestedViewFormat)
                ? DXGI_FORMAT_R16_TYPELESS
                : DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_B5G5R5A1_UNORM:
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B4G4R4A4_UNORM:
        case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        default:
            break;
        }
        if (view_reconcile_detail::IsTypelessResourceFormat(format)) {
            if (view_reconcile_detail::FallbackUavFormatInFamily(*device_.Get(), format, DXGI_FORMAT_UNKNOWN) !=
                DXGI_FORMAT_UNKNOWN) {
                return format;
            }
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        }
        if (view_reconcile_detail::IsSrgbDxgiFormat(format) ||
            !view_reconcile_detail::SupportsTypedUavStore(*device_.Get(), format)) {
            const DXGI_FORMAT family = view_reconcile_detail::GetTypelessFamily(format);
            if (family != DXGI_FORMAT_UNKNOWN &&
                view_reconcile_detail::FallbackUavFormatInFamily(*device_.Get(), family, DXGI_FORMAT_UNKNOWN) !=
                    DXGI_FORMAT_UNKNOWN) {
                return family;
            }
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        }
        return format;
    }

    static const D3D12_UNORDERED_ACCESS_VIEW_DESC* ClampUavDescToResource(
        const D3D12_RESOURCE_DESC& resDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* inDesc,
        D3D12_UNORDERED_ACCESS_VIEW_DESC& outDesc) noexcept
    {
        if (!inDesc) {
            return nullptr;
        }
        outDesc = *inDesc;
        if (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            return &outDesc;
        }
        if (outDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            view_reconcile_detail::SynthesizeUavDesc(resDesc, outDesc.Format, outDesc);
            return &outDesc;
        }
        const UINT mips = resDesc.MipLevels ? static_cast<UINT>(resDesc.MipLevels) : 1u;
        const UINT arraySize = resDesc.DepthOrArraySize ? static_cast<UINT>(resDesc.DepthOrArraySize) : 1u;
        const bool singlePlane = resDesc.Format != DXGI_FORMAT_R24G8_TYPELESS &&
                                 resDesc.Format != DXGI_FORMAT_R32G8X24_TYPELESS &&
                                 resDesc.Format != DXGI_FORMAT_NV12;
        switch (outDesc.ViewDimension) {
        case D3D12_UAV_DIMENSION_TEXTURE1D:
            if (outDesc.Texture1D.MipSlice >= mips) {
                outDesc.Texture1D.MipSlice = mips - 1u;
            }
            break;
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            if (outDesc.Texture1DArray.MipSlice >= mips) {
                outDesc.Texture1DArray.MipSlice = mips - 1u;
            }
            if (outDesc.Texture1DArray.FirstArraySlice >= arraySize) {
                outDesc.Texture1DArray.FirstArraySlice = arraySize - 1u;
            }
            if (outDesc.Texture1DArray.ArraySize == 0u) {
                outDesc.Texture1DArray.ArraySize = 1u;
            }
            if (outDesc.Texture1DArray.ArraySize != UINT_MAX &&
                UINT64{outDesc.Texture1DArray.FirstArraySlice} + UINT64{outDesc.Texture1DArray.ArraySize} > arraySize) {
                outDesc.Texture1DArray.ArraySize = arraySize - outDesc.Texture1DArray.FirstArraySlice;
            }
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2D:
            if (outDesc.Texture2D.MipSlice >= mips) {
                outDesc.Texture2D.MipSlice = mips - 1u;
            }
            if (singlePlane) {
                outDesc.Texture2D.PlaneSlice = 0u;
            }
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            if (outDesc.Texture2DArray.MipSlice >= mips) {
                outDesc.Texture2DArray.MipSlice = mips - 1u;
            }
            if (outDesc.Texture2DArray.FirstArraySlice >= arraySize) {
                outDesc.Texture2DArray.FirstArraySlice = arraySize - 1u;
            }
            if (outDesc.Texture2DArray.ArraySize == 0u) {
                outDesc.Texture2DArray.ArraySize = 1u;
            }
            if (outDesc.Texture2DArray.ArraySize != UINT_MAX &&
                UINT64{outDesc.Texture2DArray.FirstArraySlice} + UINT64{outDesc.Texture2DArray.ArraySize} > arraySize) {
                outDesc.Texture2DArray.ArraySize = arraySize - outDesc.Texture2DArray.FirstArraySlice;
            }
            if (singlePlane) {
                outDesc.Texture2DArray.PlaneSlice = 0u;
            }
            break;
        case D3D12_UAV_DIMENSION_TEXTURE3D: {
            if (outDesc.Texture3D.MipSlice >= mips) {
                outDesc.Texture3D.MipSlice = mips - 1u;
            }
            const UINT mipDepth = (std::max)(1u, arraySize >> outDesc.Texture3D.MipSlice);
            if (outDesc.Texture3D.FirstWSlice >= mipDepth) {
                outDesc.Texture3D.FirstWSlice = mipDepth - 1u;
            }
            if (outDesc.Texture3D.WSize == 0u) {
                outDesc.Texture3D.WSize = 1u;
            }
            if (outDesc.Texture3D.WSize != UINT_MAX &&
                UINT64{outDesc.Texture3D.FirstWSlice} + UINT64{outDesc.Texture3D.WSize} > mipDepth) {
                outDesc.Texture3D.WSize = mipDepth - outDesc.Texture3D.FirstWSlice;
            }
            break;
        }
        default:
            break;
        }
        return &outDesc;
    }

    void InitializeEmptyDesktopSlot(Heap& heap, UINT index) const
    {
        const D3D12_CPU_DESCRIPTOR_HANDLE stagingSlot = heap.CpuAt(index);
        if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            device_->CreateConstantBufferView(nullptr, stagingSlot);
        } else if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            const auto defaultSampler = DefaultSampler();
            device_->CreateSampler(&defaultSampler, stagingSlot);
        }
        if (index < heap.DirectVisibleCount()) {
            const auto visibleSlot = static_cast<SIZE_T>(heap.cpuRanges_[2].At(index));
            device_->CopyDescriptorsSimple(1u, {visibleSlot}, stagingSlot, heap.type_);
            if (heap.HasRawTwinSlot(index)) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(index));
            }
        }
        if (heap.HasRawTwinStaging()) {
            CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(index));
        }
    }

    void InitializeSyntheticNullDesktopSlot(Heap& heap, UINT index,
                                            const void* tokenBytes, UINT tokenBytesLen) const
    {
        if (heap.type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            InitializeEmptyDesktopSlot(heap, index);
            return;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE stagingSlot = heap.CpuAt(index);
        const uint8_t kind = synthetic_descriptor::GetSyntheticKind(tokenBytes, tokenBytesLen);
        D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
        nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (kind == synthetic_descriptor::kKindDeferredTexSrv) {
            nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            nullSrv.Texture2D.MostDetailedMip = 0u;
            nullSrv.Texture2D.MipLevels = 1u;
            nullSrv.Texture2D.PlaneSlice = 0u;
            nullSrv.Texture2D.ResourceMinLODClamp = 0.0f;
        } else {
            nullSrv.Format = DXGI_FORMAT_R32_UINT;
            nullSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            nullSrv.Buffer.FirstElement = 0ull;
            nullSrv.Buffer.NumElements = 1u;
            nullSrv.Buffer.StructureByteStride = 0u;
            nullSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        }
        device_->CreateShaderResourceView(nullptr, &nullSrv, stagingSlot);
        if (index < heap.DirectVisibleCount()) {
            const auto visibleSlot = static_cast<SIZE_T>(heap.cpuRanges_[2].At(index));
            device_->CopyDescriptorsSimple(1u, {visibleSlot}, stagingSlot, heap.type_);
            if (heap.HasRawTwinSlot(index)) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(index));
            }
        }
        if (heap.HasRawTwinStaging()) {
            CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(index));
        }
    }

    bool WriteFallbackSlot(Heap& destHeap, UINT destIndex, UINT64 rawSourceAddr, UINT rawStride) const
    {
        ClearInitialized({&destHeap, destIndex, 1u});
        InitializeEmptyDesktopSlot(destHeap, destIndex);
        uint8_t slotState = Heap::kSlotStateNative;
        if (destHeap.mirrorXboxCpu_) {
            const auto& alias = destHeap.cpuRanges_[0];
            auto* aliasSlot = reinterpret_cast<void*>(static_cast<SIZE_T>(alias.At(destIndex)));
            if (rawSourceAddr) {
                const UINT copyBytes = (std::min)(rawStride, alias.increment);
                if (!descriptor_bridge_detail::SehMoveMemory(
                        aliasSlot, reinterpret_cast<const void*>(static_cast<SIZE_T>(rawSourceAddr)), copyBytes)) {
                    return false;
                }
                if (synthetic_descriptor::IsSyntheticTokenBytes(aliasSlot, copyBytes)) {
                    slotState = Heap::kSlotStateSynthetic;
                }
            } else {
                if (!descriptor_bridge_detail::SehZeroMemory(aliasSlot, alias.increment)) {
                    return false;
                }
            }
        }
        destHeap.initialized_[destIndex].store(slotState, std::memory_order_release);
        return true;
    }

    HRESULT CopySimple(UINT count, SIZE_T dest, SIZE_T source, D3D12_DESCRIPTOR_HEAP_TYPE type,
                       bool privateCopy, bool allowRawMirrorCopy)
    {
        if (!ValidType(type)) {
            return E_INVALIDARG;
        }
        if (!count) {
            return S_OK;
        }
        BridgeSharedLockGuard lock(*this);
        const Span to = FindCpu(type, dest, count);
        const Span from = FindCpu(type, source, count);
        if (!to.heap || !from.heap || Overlaps(to, from) || to.heap->nodeMask_ != from.heap->nodeMask_) {
            return E_INVALIDARG;
        }
        const bool allInitialized = Initialized(*from.heap, from.index, from.count);
        if (!allInitialized) {
            const bool canFallback = allowRawMirrorCopy &&
                (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            if (!canFallback) {
                if (privateCopy) {
                    ClearInitialized(to);
                }
                return E_NOTIMPL;
            }
            if (!CanMirror(to)) {
                return E_ACCESSDENIED;
            }
            const auto& sourceAlias = from.heap->cpuRanges_[0];
            for (UINT i = 0; i < count; ++i) {
                const UINT sourceIndex = from.index + i;
                const UINT destIndex = to.index + i;
                if (from.heap->initialized_[sourceIndex].load(std::memory_order_acquire) != 0u) {
                    if (!Copy(Span{to.heap, destIndex, 1u}, Span{from.heap, sourceIndex, 1u})) {
                        return E_ACCESSDENIED;
                    }
                } else {
                    const UINT64 rawAddress = from.heap->mirrorXboxCpu_ ? sourceAlias.At(sourceIndex) : 0u;
                    const bool rawReadable = rawAddress &&
                        descriptor_bridge_detail::SehProbeReadable(rawAddress, sourceAlias.increment);
                    if (!WriteFallbackSlot(*to.heap, destIndex, rawReadable ? rawAddress : 0u, sourceAlias.increment)) {
                        return E_ACCESSDENIED;
                    }
                }
            }
            return S_OK;
        }
        if (!CanMirror(to)) {
            return E_ACCESSDENIED;
        }
        if (!Copy(to, from)) {
            return E_ACCESSDENIED;
        }
        return S_OK;
    }

    bool Publish(const Span& span,
                 void* outCopiedBytes = nullptr,
                 UINT outCopiedMaxBytes = 0u,
                 UINT* outCopiedBytesLen = nullptr,
                 bool* outMirrored = nullptr,
                 const CpuMirrorToken* mirrorTokenOverride = nullptr,
                 bool zeroMirrorAlias = false,
                 const void* rawMirrorSource = nullptr) const
    {
        if (outCopiedBytesLen) {
            *outCopiedBytesLen = 0u;
        }
        if (outMirrored) {
            *outMirrored = false;
        }
        Heap& heap = *span.heap;
        const bool wantSingleBytes =
            (outCopiedBytes != nullptr && outCopiedMaxBytes > 0u && span.count == 1u);
        if (heap.mirrorXboxCpu_) {
            const auto& alias = heap.cpuRanges_[0];
            const SIZE_T totalBytes = SIZE_T{alias.increment} * span.count;
            const void* nativeSrc = reinterpret_cast<const void*>(heap.CpuAt(span.index).ptr);
            void* aliasDst = reinterpret_cast<void*>(static_cast<SIZE_T>(alias.At(span.index)));
            const bool useTokenOverride =
                (mirrorTokenOverride != nullptr && span.count == 1u && alias.increment >= sizeof(CpuMirrorToken));
            if (useTokenOverride) {
                if (wantSingleBytes) {
                    const UINT copyOutLen = (std::min)(alias.increment, outCopiedMaxBytes);
                    if (heap.mirrorRangeValidated_) {
                        std::memcpy(outCopiedBytes, nativeSrc, copyOutLen);
                    } else if (!descriptor_bridge_detail::SehCopyMemory(outCopiedBytes, nativeSrc, copyOutLen)) {
                        return false;
                    }
                    if (outCopiedBytesLen) {
                        *outCopiedBytesLen = copyOutLen;
                    }
                }
                if (heap.mirrorRangeValidated_ &&
                    ((static_cast<UINT64>(reinterpret_cast<uintptr_t>(aliasDst)) & 4095ull) +
                     alias.increment <= 4096ull)) {
                    std::memcpy(aliasDst, mirrorTokenOverride, sizeof(CpuMirrorToken));
                    if (alias.increment > sizeof(CpuMirrorToken)) {
                        std::memset(static_cast<uint8_t*>(aliasDst) + sizeof(CpuMirrorToken), 0,
                                    alias.increment - sizeof(CpuMirrorToken));
                    }
                } else {
                    if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, mirrorTokenOverride, sizeof(CpuMirrorToken))) {
                        return false;
                    }
                    if (alias.increment > sizeof(CpuMirrorToken) &&
                        !descriptor_bridge_detail::SehZeroMemory(
                            static_cast<uint8_t*>(aliasDst) + sizeof(CpuMirrorToken),
                            alias.increment - sizeof(CpuMirrorToken))) {
                        return false;
                    }
                }
                if (outMirrored) {
                    *outMirrored = true;
                }
            } else if (zeroMirrorAlias) {
                if (wantSingleBytes) {
                    const UINT copyOutLen = (std::min)(alias.increment, outCopiedMaxBytes);
                    if (heap.mirrorRangeValidated_) {
                        std::memcpy(outCopiedBytes, nativeSrc, copyOutLen);
                    } else if (!descriptor_bridge_detail::SehCopyMemory(outCopiedBytes, nativeSrc, copyOutLen)) {
                        return false;
                    }
                    if (outCopiedBytesLen) {
                        *outCopiedBytesLen = copyOutLen;
                    }
                }
                if (!descriptor_bridge_detail::SehZeroMemory(aliasDst, totalBytes)) {
                    return false;
                }
                if (outMirrored) {
                    *outMirrored = true;
                }
            } else if (rawMirrorSource != nullptr) {
                if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, rawMirrorSource, totalBytes)) {
                    return false;
                }
                if (outMirrored) {
                    *outMirrored = true;
                }
            } else if (wantSingleBytes) {
                const UINT copyOutLen = (std::min)(alias.increment, outCopiedMaxBytes);
                if (alias.increment <= outCopiedMaxBytes) {
                    if (heap.mirrorRangeValidated_) {
                        std::memcpy(outCopiedBytes, nativeSrc, alias.increment);
                    } else if (!descriptor_bridge_detail::SehCopyMemory(
                                   outCopiedBytes, nativeSrc, alias.increment)) {
                        return false;
                    }
                    if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, outCopiedBytes, alias.increment)) {
                        return false;
                    }
                } else {
                    if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, nativeSrc, totalBytes)) {
                        return false;
                    }
                    if (heap.mirrorRangeValidated_) {
                        std::memcpy(outCopiedBytes, nativeSrc, copyOutLen);
                    } else if (!descriptor_bridge_detail::SehCopyMemory(outCopiedBytes, nativeSrc, copyOutLen)) {
                        return false;
                    }
                }
                if (outCopiedBytesLen) {
                    *outCopiedBytesLen = copyOutLen;
                }
                if (outMirrored) {
                    *outMirrored = true;
                }
            } else {
                if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, nativeSrc, totalBytes)) {
                    return false;
                }
                if (outMirrored) {
                    *outMirrored = true;
                }
            }
        } else if (wantSingleBytes) {
            const UINT descBytes = heap.cpuRanges_[1].increment;
            const UINT copyOutLen = (std::min)(descBytes, outCopiedMaxBytes);
            const void* nativeSrc = reinterpret_cast<const void*>(heap.CpuAt(span.index).ptr);
            if (descriptor_bridge_detail::SehCopyMemory(outCopiedBytes, nativeSrc, copyOutLen) &&
                outCopiedBytesLen) {
                *outCopiedBytesLen = copyOutLen;
            }
        }
        if (span.index < heap.DirectVisibleCount()) {
            const UINT count = (std::min)(span.count, heap.DirectVisibleCount() - span.index);
            const auto dest = static_cast<SIZE_T>(heap.cpuRanges_[2].At(span.index));
            device_->CopyDescriptorsSimple(count, {dest}, heap.CpuAt(span.index), heap.type_);
            if (heap.HasRawTwins() && heap.HasRawTwinStaging() &&
                heap.HasRawTwinSlot(span.index + count - 1u)) {
                device_->CopyDescriptorsSimple(
                    count, heap.RawTwinVisibleCpuAt(span.index),
                    heap.RawTwinStagingCpuAt(span.index), heap.type_);
            }
        }
        heap.ClearDirectCbvSlotBoundRange(span.index, span.count);
        if (auto* sigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire)) {
            const UINT sigSpanCount = (span.index < heap.lastSyncedTokenSigCount_)
                ? (std::min)(span.count, heap.lastSyncedTokenSigCount_ - span.index)
                : 0u;
            if (mirrorTokenOverride != nullptr && span.count == 1u) {
                if (sigSpanCount >= 1u) {
                    const uint64_t publishedSig =
                        (UnpackKind(mirrorTokenOverride->kindAndGen) == kCpuMirrorKindDeferredUmaTex)
                            ? 0ull
                            : ComputeCpuMirrorTokenSig(*mirrorTokenOverride);
                    heap.StoreLastSyncedTokenSig(span.index, publishedSig);
                }
            } else if (zeroMirrorAlias) {
                for (UINT i = 0u; i < sigSpanCount; ++i) {
                    sigs[span.index + i].store(0ull, std::memory_order_release);
                }
            } else if (rawMirrorSource != nullptr && heap.cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
                const UINT inc = heap.cpuRanges_[0].increment;
                const auto* srcBytes = static_cast<const uint8_t*>(rawMirrorSource);
                for (UINT i = 0u; i < sigSpanCount; ++i) {
                    const UINT slot = span.index + i;
                    CpuMirrorToken tok{};
                    if (descriptor_bridge_detail::SehCopyMemory(
                            &tok, srcBytes + SIZE_T{i} * inc, sizeof(CpuMirrorToken)) &&
                        tok.magic == kCpuMirrorTokenMagic &&
                        UnpackKind(tok.kindAndGen) != kCpuMirrorKindDeferredUmaTex) {
                        heap.StoreLastSyncedTokenSig(slot, ComputeCpuMirrorTokenSig(tok));
                    } else {
                        sigs[slot].store(0ull, std::memory_order_release);
                    }
                }
            }
        }
        for (UINT i = 0; i < span.count; ++i) {
            heap.ClearDeferredTexPending(span.index + i);
            heap.initialized_[span.index + i].store(1u, std::memory_order_release);
        }
        return true;
    }

    static void CopyHeapMetadata(const Span& dest, const Span& source)
    {
        const bool copyClear = !dest.heap->clearViews_.empty();
        const bool srcHasMeta = source.heap->HasAnyMetaBitInRange(source.index, source.count);
        const bool dstHasMeta = dest.heap->HasAnyMetaBitInRange(dest.index, dest.count);
        if (!copyClear && !srcHasMeta && !dstHasMeta) {
            return;
        }
        auto doCopy = [&]() {
            if (copyClear) {
                std::copy_n(source.heap->clearViews_.begin() + source.index, source.count,
                            dest.heap->clearViews_.begin() + dest.index);
            }
            if (srcHasMeta || dstHasMeta) {
                const bool checkUav =
                    !source.heap->uavShadowSlots_.empty() || !dest.heap->uavShadowSlots_.empty();
                const bool checkLazyUav =
                    !source.heap->lazyUavSlots_.empty() || !dest.heap->lazyUavSlots_.empty();
                const bool checkLazySrv =
                    !source.heap->lazySrvSlots_.empty() || !dest.heap->lazySrvSlots_.empty();
                bool uavModified = false;
                bool lazyUavModified = false;
                bool lazySrvModified = false;
                for (UINT i = 0; i < dest.count; ++i) {
                    const UINT srcIdx = source.index + i;
                    const UINT dstIdx = dest.index + i;
                    const bool sBit = source.heap->HasMetaBit(srcIdx);
                    const bool dBit = dest.heap->HasMetaBit(dstIdx);
                    if (!sBit && !dBit) {
                        continue;
                    }
                    bool dstNowHasMeta = false;
                    if (checkUav) {
                        const auto it = sBit ? source.heap->uavShadowSlots_.find(srcIdx)
                                             : source.heap->uavShadowSlots_.end();
                        if (it != source.heap->uavShadowSlots_.end()) {
                            auto value = it->second;
                            dest.heap->SetUavShadowLocked(dstIdx, std::move(value));
                            dstNowHasMeta = true;
                            uavModified = true;
                        } else if (dBit && !dest.heap->uavShadowSlots_.empty()) {
                            if (dest.heap->EraseUavShadowLocked(dstIdx)) {
                                uavModified = true;
                            }
                        }
                    }
                    if (checkLazyUav) {
                        const auto it = sBit ? source.heap->lazyUavSlots_.find(srcIdx)
                                             : source.heap->lazyUavSlots_.end();
                        if (it != source.heap->lazyUavSlots_.end()) {
                            auto value = it->second;
                            dest.heap->lazyUavSlots_[dstIdx] = std::move(value);
                            dstNowHasMeta = true;
                            lazyUavModified = true;
                        } else if (dBit && !dest.heap->lazyUavSlots_.empty()) {
                            if (dest.heap->lazyUavSlots_.erase(dstIdx) != 0u) {
                                lazyUavModified = true;
                            }
                        }
                    }
                    if (checkLazySrv) {
                        const auto it = sBit ? source.heap->lazySrvSlots_.find(srcIdx)
                                             : source.heap->lazySrvSlots_.end();
                        if (it != source.heap->lazySrvSlots_.end()) {
                            auto value = it->second;
                            dest.heap->lazySrvSlots_[dstIdx] = std::move(value);
                            dstNowHasMeta = true;
                            lazySrvModified = true;
                        } else if (dBit && !dest.heap->lazySrvSlots_.empty()) {
                            if (dest.heap->lazySrvSlots_.erase(dstIdx) != 0u) {
                                lazySrvModified = true;
                            }
                        }
                    }
                    if (dstNowHasMeta) {
                        dest.heap->SetMetaBit(dstIdx);
                    } else if (dBit) {
                        dest.heap->ClearMetaBit(dstIdx);
                    }
                }
                if (uavModified) {
                    dest.heap->uavShadowCount_.store(
                        static_cast<uint32_t>(dest.heap->uavShadowSlots_.size()), std::memory_order_release);
                }
                if (lazyUavModified) {
                    dest.heap->lazyUavCount_.store(
                        static_cast<uint32_t>(dest.heap->lazyUavSlots_.size()), std::memory_order_release);
                }
                if (lazySrvModified) {
                    dest.heap->lazySrvCount_.store(
                        static_cast<uint32_t>(dest.heap->lazySrvSlots_.size()), std::memory_order_release);
                }
            }
        };
        if (dest.heap == source.heap) {
            std::unique_lock lock(dest.heap->heapMutex_);
            doCopy();
        } else {
            Heap* first = (dest.heap < source.heap) ? dest.heap : source.heap;
            Heap* second = (dest.heap < source.heap) ? source.heap : dest.heap;
            std::unique_lock lockFirst(first->heapMutex_);
            std::unique_lock lockSecond(second->heapMutex_);
            doCopy();
        }
    }

    bool Copy(const Span& dest, const Span& source)
    {
        MaterializeRange(*source.heap, source.index, source.count);
        ClearPendingRawRange(*dest.heap, dest.index, dest.count);
        const bool preserveMirrorTokens =
            cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
            dest.heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            dest.heap->mirrorXboxCpu_ &&
            source.heap->mirrorXboxCpu_ &&
            dest.heap->cpuRanges_[0].increment == source.heap->cpuRanges_[0].increment;
        if (AllNativeInitialized(*source.heap, source.index, source.count)) {
            device_->CopyDescriptorsSimple(dest.count, dest.heap->CpuAt(dest.index),
                                           source.heap->CpuAt(source.index), dest.heap->type_);
            if (dest.heap->HasRawTwinStaging()) {
                if (source.heap->HasRawTwinStaging()) {
                    device_->CopyDescriptorsSimple(
                        dest.count, dest.heap->RawTwinStagingCpuAt(dest.index),
                        source.heap->RawTwinStagingCpuAt(source.index), dest.heap->type_);
                } else {
                    CopyNullRawTwinRange(*dest.heap, dest.heap->RawTwinStagingCpuAt(dest.index), dest.count);
                }
            }
            const void* rawSrc = preserveMirrorTokens
                ? reinterpret_cast<const void*>(static_cast<SIZE_T>(source.heap->cpuRanges_[0].At(source.index)))
                : nullptr;
            if (!Publish(dest, nullptr, 0u, nullptr, nullptr, nullptr, false, rawSrc)) {
                return false;
            }
            CopyHeapMetadata(dest, source);
            CopyViewMetadata(dest, source);
            return true;
        }
        UINT i = 0u;
        while (i < dest.count) {
            const uint8_t state = source.heap->initialized_[source.index + i].load(std::memory_order_acquire);
            if (state == Heap::kSlotStateNative) {
                UINT run = 1u;
                while (i + run < dest.count &&
                       source.heap->initialized_[source.index + i + run].load(std::memory_order_acquire) ==
                           Heap::kSlotStateNative) {
                    ++run;
                }
                const Span subDest{dest.heap, dest.index + i, run};
                const Span subSrc{source.heap, source.index + i, run};
                device_->CopyDescriptorsSimple(run, subDest.heap->CpuAt(subDest.index),
                                               subSrc.heap->CpuAt(subSrc.index), subDest.heap->type_);
                if (subDest.heap->HasRawTwinStaging()) {
                    if (subSrc.heap->HasRawTwinStaging()) {
                        device_->CopyDescriptorsSimple(
                            run, subDest.heap->RawTwinStagingCpuAt(subDest.index),
                            subSrc.heap->RawTwinStagingCpuAt(subSrc.index), subDest.heap->type_);
                    } else {
                        CopyNullRawTwinRange(*subDest.heap, subDest.heap->RawTwinStagingCpuAt(subDest.index), run);
                    }
                }
                const void* rawSrc = preserveMirrorTokens
                    ? reinterpret_cast<const void*>(static_cast<SIZE_T>(subSrc.heap->cpuRanges_[0].At(subSrc.index)))
                    : nullptr;
                if (!Publish(subDest, nullptr, 0u, nullptr, nullptr, nullptr, false, rawSrc)) {
                    return false;
                }
                CopyHeapMetadata(subDest, subSrc);
                CopyViewMetadata(subDest, subSrc);
                i += run;
            } else {
                if (!CopySyntheticSlot(*dest.heap, dest.index + i, *source.heap, source.index + i)) {
                    return false;
                }
                dest.heap->SetEncodedStride(dest.index + i, source.heap->GetSlotEncodedStride(source.index + i));
                ++i;
            }
        }
        return true;
    }

    bool CopySyntheticSlot(Heap& destHeap, UINT destIndex, const Heap& sourceHeap, UINT sourceIndex) const
    {
        ClearInitialized({&destHeap, destIndex, 1u});
        uint8_t tokenBytes[64]{};
        UINT tokenLen = 0u;
        if (sourceHeap.mirrorXboxCpu_) {
            const auto& srcAlias = sourceHeap.cpuRanges_[0];
            tokenLen = (std::min)(srcAlias.increment, static_cast<UINT>(sizeof(tokenBytes)));
            if (tokenLen == 0u ||
                !descriptor_bridge_detail::SehCopyMemory(
                    tokenBytes,
                    reinterpret_cast<const void*>(static_cast<SIZE_T>(srcAlias.At(sourceIndex))),
                    tokenLen)) {
                return false;
            }
        }
        if (destHeap.mirrorXboxCpu_ && tokenLen > 0u) {
            const auto& dstAlias = destHeap.cpuRanges_[0];
            void* dstMirror = reinterpret_cast<void*>(static_cast<SIZE_T>(dstAlias.At(destIndex)));
            const UINT copyBytes = (std::min)(tokenLen, dstAlias.increment);
            if (!descriptor_bridge_detail::SehCopyMemory(dstMirror, tokenBytes, copyBytes)) {
                return false;
            }
            if (copyBytes < dstAlias.increment) {
                if (!descriptor_bridge_detail::SehZeroMemory(
                        static_cast<uint8_t*>(dstMirror) + copyBytes, dstAlias.increment - copyBytes)) {
                    return false;
                }
            }
            if (destIndex < destHeap.DirectVisibleCount() || destHeap.dynamicPool_ != nullptr) {
                InitializeSyntheticNullDesktopSlot(destHeap, destIndex, tokenBytes, copyBytes);
            }
            destHeap.initialized_[destIndex].store(Heap::kSlotStateSynthetic, std::memory_order_release);
            return true;
        }
        InitializeSyntheticNullDesktopSlot(destHeap, destIndex, tokenBytes, tokenLen);
        destHeap.initialized_[destIndex].store(Heap::kSlotStateNative, std::memory_order_release);
        return true;
    }

    template<auto Method, class Desc>
    HRESULT WriteClearView(D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                           ClearMetadata metadata, ID3D12Resource* resource, const Desc* desc)
    {
        std::shared_lock lock(mutex_);
        const Span slot = FindCpu(type, dest.ptr, 1);
        if (!slot.heap) {
            return E_INVALIDARG;
        }
        if (!CanMirror(slot)) {
            return E_ACCESSDENIED;
        }
        std::unique_lock heapLock(slot.heap->heapMutex_);
        if (slot.heap->HasMetaBit(slot.index)) {
            if (slot.heap->EraseUavShadowLocked(slot.index)) {
                slot.heap->uavShadowCount_.store(
                    static_cast<uint32_t>(slot.heap->uavShadowSlots_.size()), std::memory_order_release);
            }
            slot.heap->ClearMetaBit(slot.index);
        }
        (device_.Get()->*Method)(resource, desc, slot.heap->CpuAt(slot.index));
        ClearMetadata previous = std::move(slot.heap->clearViews_[slot.index]);
        slot.heap->clearViews_[slot.index] = std::move(metadata);
        if (!Publish(slot)) {
            slot.heap->clearViews_[slot.index] = std::move(previous);
            return E_ACCESSDENIED;
        }
        return S_OK;
    }

    HRESULT WriteUavWithShadow(D3D12_CPU_DESCRIPTOR_HANDLE dest, ComPtr<ID3D12Resource> shadowResource,
                               ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu = nullptr)
    {
        UavShadowEntry entry{};
        entry.shadowResource = std::move(shadowResource);
        if (entry.shadowResource) {
            entry.shadowFormat = entry.shadowResource->GetDesc().Format;
        }
        return WriteUavWithShadow(dest, std::move(entry), counter, desc, outNativeCpu);
    }

    HRESULT WriteUavWithShadow(D3D12_CPU_DESCRIPTOR_HANDLE dest, UavShadowEntry shadowEntry,
                               ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu = nullptr,
                               UINT encodedStrideOverride = 0u)
    {
        if (outNativeCpu) {
            *outNativeCpu = {};
        }
        BridgeSharedLockGuard lock(*this);
        const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        if (!span.heap) {
            return E_INVALIDARG;
        }
        if (!CanMirror(span)) {
            return E_ACCESSDENIED;
        }
        ClearPendingRawSlot(*span.heap, span.index);
        const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
        std::lock_guard viewLock(span.heap->ViewStripe(span.index).mutex);
        (void)ResetNativeViewLocked(*span.heap, span.index);
        const UINT encodedStride = (encodedStrideOverride != 0u) ? encodedStrideOverride : ViewStride(desc);
        span.heap->SetEncodedStride(span.index, encodedStride);
        device_->CreateUnorderedAccessView(shadowEntry.shadowResource.Get(), counter, desc, nativeSlot);
        if (span.heap->HasRawTwinStaging()) {
            WriteRawTwinUavToHandles(
                *span.heap, shadowEntry.shadowResource.Get(), desc,
                span.heap->RawTwinStagingCpuAt(span.index), {});
        }
        if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && span.heap->mirrorXboxCpu_) {
            CpuMirrorToken mirrorTok{};
            const bool hasTok = InternUavMirrorToken(
                shadowEntry.shadowResource.Get(), counter, desc, encodedStride, mirrorTok, &shadowEntry);
            if (!Publish(span, nullptr, 0u, nullptr, nullptr, hasTok ? &mirrorTok : nullptr, !hasTok)) {
                return E_ACCESSDENIED;
            }
        } else {
            if (!Publish(span)) {
                return E_ACCESSDENIED;
            }
        }
        {
            std::unique_lock heapLock(span.heap->heapMutex_);
            span.heap->SetUavShadowLocked(span.index, std::move(shadowEntry));
            if (!span.heap->lazyUavSlots_.empty()) {
                if (span.heap->lazyUavSlots_.erase(span.index) != 0u) {
                    span.heap->lazyUavCount_.store(
                        static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
                }
            }
            if (!span.heap->lazySrvSlots_.empty()) {
                if (span.heap->lazySrvSlots_.erase(span.index) != 0u) {
                    span.heap->lazySrvCount_.store(
                        static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
                }
            }
            span.heap->SetMetaBit(span.index);
        }
        if (outNativeCpu) {
            *outNativeCpu = nativeSlot;
        }
        return S_OK;
    }

    template<auto Method, class... Args>
    HRESULT Write(D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE dest, Args... args)
    {
        return WriteWithNativeCpu<Method>(type, dest, nullptr, args...);
    }

    template<auto Method, class... Args>
    HRESULT WriteWithNativeCpu(D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                               D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu, Args... args)
    {
        return WriteWithNativeOutput<Method>(type, dest, outNativeCpu, nullptr, 0u, nullptr, nullptr, args...);
    }

    template<auto Method, class... Args>
    HRESULT WriteWithNativeOutput(D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                  D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
                                  void* outDescBytes,
                                  UINT outDescMaxBytes,
                                  UINT* outDescBytesLen,
                                  bool* outMirrored,
                                  Args... args)
    {
        if (outNativeCpu) {
            *outNativeCpu = {};
        }
        if (outDescBytesLen) {
            *outDescBytesLen = 0u;
        }
        if (outMirrored) {
            *outMirrored = false;
        }
        BridgeSharedLockGuard lock(*this);
        const Span span = FindCpu(type, dest.ptr, 1);
        if (!span.heap) {
            return E_INVALIDARG;
        }
        if (!CanMirror(span)) {
            return E_ACCESSDENIED;
        }
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            ClearPendingRawSlot(*span.heap, span.index);
        }
        if (span.heap->HasMetaBit(span.index)) {
            span.heap->InvalidateWriteMemo(span.index);
            std::unique_lock heapLock(span.heap->heapMutex_);
            if (!span.heap->uavShadowSlots_.empty() &&
                span.heap->EraseUavShadowLocked(span.index)) {
                span.heap->uavShadowCount_.store(
                    static_cast<uint32_t>(span.heap->uavShadowSlots_.size()), std::memory_order_release);
            }
            if (!span.heap->lazyUavSlots_.empty() &&
                span.heap->lazyUavSlots_.erase(span.index) != 0u) {
                span.heap->lazyUavCount_.store(
                    static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
            }
            if (!span.heap->lazySrvSlots_.empty() &&
                span.heap->lazySrvSlots_.erase(span.index) != 0u) {
                span.heap->lazySrvCount_.store(
                    static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
            }
            span.heap->ClearMetaBit(span.index);
        }
        if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateShaderResourceView)> &&
                      sizeof...(Args) == 2u) {
            auto writeSrv = [&](ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
                return WriteTrackedView(span, outNativeCpu, outDescBytes, outDescMaxBytes,
                                        outDescBytesLen, outMirrored, resource, nullptr, desc);
            };
            return writeSrv(args...);
        } else if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateUnorderedAccessView)> &&
                             sizeof...(Args) == 3u) {
            return WriteTrackedView(span, outNativeCpu, outDescBytes, outDescMaxBytes,
                                    outDescBytesLen, outMirrored, args...);
        }
        std::unique_lock<std::recursive_mutex> viewLock;
        if (span.heap->viewStripes_) {
            viewLock = std::unique_lock(span.heap->ViewStripe(span.index).mutex);
            (void)ResetNativeViewLocked(*span.heap, span.index);
            span.heap->SetEncodedStride(span.index, 0u);
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
        (device_.Get()->*Method)(args..., nativeSlot);
        if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateSampler)> &&
                      sizeof...(Args) == 1u) {
            if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
                span.heap->mirrorXboxCpu_ &&
                span.heap->cpuRanges_[0].increment >= sizeof(SamplerMirrorToken)) {
                auto getSamplerDesc = [](const D3D12_SAMPLER_DESC* s) noexcept { return s; };
                const D3D12_SAMPLER_DESC* samplerDesc = getSamplerDesc(args...);
                SamplerMirrorToken tok{};
                if (samplerDesc && samplerMirrorStore_.Intern(*samplerDesc, tok)) {
                    const auto& alias = span.heap->cpuRanges_[0];
                    void* aliasDst = reinterpret_cast<void*>(static_cast<SIZE_T>(alias.At(span.index)));
                    bool writeOk = descriptor_bridge_detail::SehCopyMemory(aliasDst, &tok, sizeof(tok));
                    if (writeOk && alias.increment > sizeof(tok)) {
                        writeOk = descriptor_bridge_detail::SehZeroMemory(
                            static_cast<uint8_t*>(aliasDst) + sizeof(tok),
                            alias.increment - sizeof(tok));
                    }
                    if (!writeOk) {
                        return E_ACCESSDENIED;
                    }
                    if (outMirrored) {
                        *outMirrored = true;
                    }
                    if (span.index < span.heap->DirectVisibleCount()) {
                        const auto destVis = static_cast<SIZE_T>(span.heap->cpuRanges_[2].At(span.index));
                        device_->CopyDescriptorsSimple(1u, {destVis}, nativeSlot, span.heap->type_);
                        span.heap->StoreLastSyncedTokenSig(span.index, ComputeSamplerMirrorTokenSig(tok));
                    }
                    span.heap->initialized_[span.index].store(1u, std::memory_order_release);
                    if (outNativeCpu) {
                        *outNativeCpu = nativeSlot;
                    }
                    return S_OK;
                }
            }
        }
        if (!Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored)) {
            return E_ACCESSDENIED;
        }
        if (outNativeCpu) {
            *outNativeCpu = nativeSlot;
        }
        return S_OK;
    }

    struct CpuMirrorStatCounters {
        std::atomic<UINT64> tableSyncs{0ull};
        std::atomic<UINT64> cbvMirrored{0ull};
        std::atomic<UINT64> srvMirrored{0ull};
        std::atomic<UINT64> uavMirrored{0ull};
        std::atomic<UINT64> lazyMirrored{0ull};
        std::atomic<UINT64> nullSlots{0ull};
        std::atomic<UINT64> bindlessPages{0ull};
        std::atomic<UINT64> bindlessSlots{0ull};
        std::atomic<UINT64> writeWatchActive{0ull};
        std::atomic<UINT64> resolveOom{0ull};
        std::atomic<UINT64> resolveInv{0ull};
        std::atomic<UINT64> resolveDirectInPlace{0ull};
        std::atomic<UINT64> resolveDynLease{0ull};
        std::atomic<UINT64> bindlessSweepOverflow{0ull};
        std::atomic<UINT64> bindlessSweepFrame{0ull};
        std::atomic<UINT64> bindlessSweepZero{0ull};
        std::atomic<UINT64> bindlessIncDrains{0ull};
    };

    struct MirrorViewRecord {
        ComPtr<ID3D12Resource> resource;
        ComPtr<ID3D12Resource> counter;
        std::shared_ptr<ScarlettResourceLazyHandle> lazyHandle;
        std::shared_ptr<ScarlettResourceLazyHandle> counterLazyHandle;
        std::shared_ptr<const DeferredUmaTexMirrorDesc> deferredUmaTex;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        UavShadowEntry uavShadow{};
        uint64_t contentHash = 0ull;
        uint32_t generation = 0u;
        uint32_t encodedStride = 0u;
        uint8_t kind = kCpuMirrorKindNone;
        bool useDefaultDesc = false;
        // Lock-free once-computed reconciliation cache for kCpuMirrorKindLazySrv.
        // Never stores a strong ComPtr so VRAM lifetime remains strictly governed by lazyHandle.
        mutable std::atomic<uint8_t> resolvedLazySrvState{0u};
        mutable ID3D12Resource* resolvedLazySrvExpectedNative = nullptr;
        mutable D3D12_SHADER_RESOURCE_VIEW_DESC resolvedLazySrvDesc{};
        mutable bool resolvedLazySrvUseDefault = false;
        mutable bool resolvedLazySrvNeedsUnalignedShadow = false;
        mutable uint32_t resolvedLazySrvEncodedStride = 0u;
    };

    struct DeferredUmaTexKeyPayload {
        uint64_t scarlettAlignment;
        uint64_t scarlettWidth;
        uint32_t createFmt;
        uint32_t viewFmt;
        uint32_t expectedDim;
        uint32_t viewDim;
        uint32_t width;
        uint32_t height;
        uint32_t mostDetailedMip;
        uint32_t srvMipLevels;
        uint32_t minResidentMip;
        uint32_t minLodClampBits;
        uint32_t shader4ComponentMapping;
        uint32_t scarlettDim;
        uint32_t scarlettHeight;
        uint32_t scarlettFormat;
        uint32_t scarlettSampleCount;
        uint32_t scarlettSampleQuality;
        uint32_t scarlettLayout;
        uint32_t scarlettFlags;
        uint16_t depthOrArray;
        uint16_t mipLevels;
        uint16_t scarlettDepthOrArray;
        uint16_t scarlettMipLevels;
    };
    static_assert(sizeof(DeferredUmaTexKeyPayload) == 96u);
    static_assert(std::is_trivially_copyable_v<DeferredUmaTexKeyPayload>);

    struct MirrorViewKey {
        uint8_t kind = kCpuMirrorKindNone;
        bool useDefaultDesc = false;
        uint64_t primaryPtr = 0ull;
        uint64_t counterPtr = 0ull;
        std::array<uint8_t, 96u> descBytes{};
        uint32_t descLen = 0u;

        bool operator==(const MirrorViewKey& other) const noexcept
        {
            return kind == other.kind &&
                   useDefaultDesc == other.useDefaultDesc &&
                   primaryPtr == other.primaryPtr &&
                   counterPtr == other.counterPtr &&
                   descLen == other.descLen &&
                   (descLen == 0u || std::memcmp(descBytes.data(), other.descBytes.data(), descLen) == 0);
        }
    };

    static uint64_t SplitMix64(uint64_t x) noexcept
    {
        x += 0x9E3779B97F4A7C15ull;
        x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
        return x ^ (x >> 31u);
    }

    static uint64_t HashMirrorViewKey(const MirrorViewKey& key) noexcept
    {
        uint64_t h = 0xCBF29CE484222325ull;
        auto mix = [&](uint64_t v) noexcept {
            h ^= v;
            h *= 0x100000001B3ull;
        };
        mix(static_cast<uint64_t>(key.kind) | (key.useDefaultDesc ? 0x100ull : 0ull) |
            (static_cast<uint64_t>(key.descLen) << 16u));
        mix(static_cast<uint64_t>(key.primaryPtr));
        mix(static_cast<uint64_t>(key.counterPtr));
        const uint32_t fullWords = key.descLen / 8u;
        for (uint32_t i = 0u; i < fullWords; ++i) {
            uint64_t w = 0ull;
            std::memcpy(&w, key.descBytes.data() + size_t{i} * 8u, sizeof(w));
            mix(w);
        }
        const uint32_t tailStart = fullWords * 8u;
        if (tailStart < key.descLen) {
            uint64_t tail = 0ull;
            std::memcpy(&tail, key.descBytes.data() + tailStart, key.descLen - tailStart);
            mix(tail);
        }
        return SplitMix64(h);
    }

    struct MirrorViewKeyHash {
        size_t operator()(const MirrorViewKey& key) const noexcept
        {
            return static_cast<size_t>(HashMirrorViewKey(key));
        }
    };

    static uint32_t PackKindAndGen(uint8_t kind, uint32_t gen) noexcept
    {
        return (static_cast<uint32_t>(kind) & 0xFu) | ((gen & 0x0FFFFFFFu) << 4u);
    }

    static uint8_t UnpackKind(uint32_t kindAndGen) noexcept
    {
        return static_cast<uint8_t>(kindAndGen & 0xFu);
    }

    static uint32_t UnpackGen(uint32_t kindAndGen) noexcept
    {
        return kindAndGen >> 4u;
    }

    static uint64_t ComputeCpuMirrorTokenSig(const CpuMirrorToken& tok) noexcept
    {
        uint64_t w[4]{};
        std::memcpy(w, &tok, sizeof(w));
        uint64_t h = SplitMix64(w[0]);
        h = SplitMix64(h ^ w[1]);
        h = SplitMix64(h ^ w[2]);
        h = SplitMix64(h ^ w[3]);
        return (h == 0ull) ? 1ull : h;
    }

    static uint64_t ComputeFailedTokenSig(uint64_t sig) noexcept
    {
        if (sig == 0ull) {
            return 0ull;
        }
        uint64_t f = sig ^ 0x9E3779B97F4A7C15ull;
        if (f == 0ull || f == sig) {
            f = (sig ^ 0x517CC1B727220A95ull) | 1ull;
        }
        return f;
    }

    static constexpr uint64_t kCbvBaseSigMask = (uint64_t{1} << 40u) - 1ull;

    static uint64_t ComputeCbvStateSig(const CpuMirrorToken& tok,
                                       const D3D12_CONSTANT_BUFFER_VIEW_DESC& cbvDesc) noexcept
    {
        const uint64_t baseSig = ComputeCpuMirrorTokenSig(tok);
        if (cbvDesc.BufferLocation == tok.cbv.gpuVa &&
            cbvDesc.SizeInBytes == tok.cbv.alignedSize) {
            return baseSig;
        }
        const uint64_t vaMix =
            SplitMix64(cbvDesc.BufferLocation ^ (uint64_t{cbvDesc.SizeInBytes} << 32u));
        uint64_t vaTag23 = (vaMix >> 41u) & ((uint64_t{1} << 23u) - 1ull);
        if (vaTag23 == 0ull) {
            vaTag23 = 1ull;
        }
        uint64_t stateSig = (baseSig & kCbvBaseSigMask) | (vaTag23 << 40u);
        if (stateSig == 0ull || stateSig == baseSig || stateSig == ComputeFailedTokenSig(baseSig)) {
            stateSig ^= (uint64_t{1} << 40u);
        }
        return stateSig;
    }

    static uint64_t ComputeSamplerMirrorTokenSig(const SamplerMirrorToken& tok) noexcept
    {
        uint64_t w[2]{};
        std::memcpy(w, &tok, sizeof(w));
        uint64_t h = SplitMix64(w[0] ^ 0x534D5054534D5054ull);
        h = SplitMix64(h ^ w[1]);
        return (h == 0ull) ? 1ull : h;
    }

    class SamplerMirrorStore final {
    public:
        bool Intern(const D3D12_SAMPLER_DESC& desc, SamplerMirrorToken& outTok) noexcept
        {
            outTok = {};
            Key key{};
            key.desc = desc;
            // Normalize -0.0f to +0.0f so identical samplers deduplicate reliably.
            if (key.desc.MipLODBias == 0.0f) {
                key.desc.MipLODBias = 0.0f;
            }
            if (key.desc.MinLOD == 0.0f) {
                key.desc.MinLOD = 0.0f;
            }
            if (key.desc.MaxLOD == 0.0f) {
                key.desc.MaxLOD = 0.0f;
            }
            for (float& c : key.desc.BorderColor) {
                if (c == 0.0f) {
                    c = 0.0f;
                }
            }
            const uint32_t h32 = HashKey32(key);
            std::unique_lock lock(lock_);
            const auto it = map_.find(key);
            if (it != map_.end()) {
                outTok.magic = kSamplerMirrorTokenMagic;
                outTok.generation = 1u;
                outTok.recordId = it->second;
                outTok.hash32 = h32;
                return true;
            }
            try {
                const uint32_t id = static_cast<uint32_t>(entries_.size()) + 1u;
                entries_.push_back(key.desc);
                map_.emplace(key, id);
                outTok.magic = kSamplerMirrorTokenMagic;
                outTok.generation = 1u;
                outTok.recordId = id;
                outTok.hash32 = h32;
                return true;
            } catch (const std::bad_alloc&) {
                return false;
            }
        }

        bool Lookup(const SamplerMirrorToken& tok, D3D12_SAMPLER_DESC& outDesc) const noexcept
        {
            if (tok.magic != kSamplerMirrorTokenMagic || tok.generation != 1u || tok.recordId == 0u) {
                return false;
            }
            std::shared_lock lock(lock_);
            const size_t idx = static_cast<size_t>(tok.recordId - 1u);
            if (idx >= entries_.size()) {
                return false;
            }
            outDesc = entries_[idx];
            return true;
        }

    private:
        struct Key {
            D3D12_SAMPLER_DESC desc{};
            bool operator==(const Key& other) const noexcept
            {
                return std::memcmp(&desc, &other.desc, sizeof(D3D12_SAMPLER_DESC)) == 0;
            }
        };

        static uint32_t HashKey32(const Key& key) noexcept
        {
            const auto* bytes = reinterpret_cast<const uint8_t*>(&key.desc);
            uint64_t h = 0x534D50549E3779B9ull;
            for (size_t i = 0u; i < sizeof(D3D12_SAMPLER_DESC); ++i) {
                h ^= bytes[i];
                h *= 0x100000001B3ull;
            }
            const uint32_t v = static_cast<uint32_t>(h ^ (h >> 32u));
            return v != 0u ? v : 1u;
        }

        struct KeyHash {
            size_t operator()(const Key& key) const noexcept { return static_cast<size_t>(HashKey32(key)); }
        };

        mutable descriptor_bridge_detail::SrwLock lock_{};
        std::vector<D3D12_SAMPLER_DESC> entries_;
        std::unordered_map<Key, uint32_t, KeyHash> map_;
    };

    UINT SyncDirectMirroredSamplerRange(Heap& heap, UINT startSlot, UINT count) const noexcept
    {
        if (count == 0u || heap.type_ != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ||
            !heap.visible_ || !heap.mirrorXboxCpu_) {
            return 0u;
        }
        const UINT directSlots = heap.DirectVisibleCount();
        const UINT slotStride = heap.cpuRanges_[0].increment;
        const UINT64 baseAddr = heap.cpuRanges_[0].base;
        if (startSlot >= directSlots || slotStride < sizeof(SamplerMirrorToken) || baseAddr == 0ull) {
            return 0u;
        }
        const UINT endSlot = (std::min)(directSlots, startSlot + count);
        std::atomic<uint64_t>* const sigs = heap.EnsureLastSyncedTokenSigs();
        const UINT sigCount = sigs ? heap.lastSyncedTokenSigCount_ : 0u;
        const uint8_t* const basePtr = reinterpret_cast<const uint8_t*>(static_cast<SIZE_T>(baseAddr));
        const bool validated = heap.mirrorRangeValidated_;
        UINT synced = 0u;
        for (UINT slot = startSlot; slot < endSlot; ++slot) {
            SamplerMirrorToken tok{};
            const uint8_t* const srcPtr = basePtr + SIZE_T{slot} * slotStride;
            if (validated) {
                std::memcpy(&tok, srcPtr, sizeof(tok));
            } else if (!descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(tok))) {
                break;
            }
            const uint64_t prevSig = (sigs && slot < sigCount)
                ? sigs[slot].load(std::memory_order_acquire)
                : 0ull;
            if (tok.magic != kSamplerMirrorTokenMagic) {
                if (prevSig != 0ull) {
                    std::lock_guard<std::mutex> syncLock(samplerSyncMutex_);
                    if (!sigs || slot >= sigCount || sigs[slot].load(std::memory_order_acquire) != 0ull) {
                        const D3D12_SAMPLER_DESC defSampler = DefaultSampler();
                        const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
                        const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))};
                        device_->CreateSampler(&defSampler, dstStaging);
                        device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                        heap.StoreLastSyncedTokenSig(slot, 0ull);
                        ++synced;
                    }
                }
                continue;
            }
            const uint64_t sig = ComputeSamplerMirrorTokenSig(tok);
            if (sig == prevSig) {
                continue;
            }
            D3D12_SAMPLER_DESC samplerDesc{};
            if (!samplerMirrorStore_.Lookup(tok, samplerDesc)) {
                continue;
            }
            std::lock_guard<std::mutex> syncLock(samplerSyncMutex_);
            if (sigs && slot < sigCount && sigs[slot].load(std::memory_order_acquire) == sig) {
                continue;
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))};
            device_->CreateSampler(&samplerDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
            heap.StoreLastSyncedTokenSig(slot, sig);
            ++synced;
        }
        return synced;
    }

    static D3D12_SHADER_RESOURCE_VIEW_DESC NormalizeSrvDesc(const D3D12_SHADER_RESOURCE_VIEW_DESC& src) noexcept
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC out{};
        out.Format = src.Format;
        out.ViewDimension = src.ViewDimension;
        out.Shader4ComponentMapping = src.Shader4ComponentMapping;
        switch (src.ViewDimension) {
            case D3D12_SRV_DIMENSION_BUFFER:
                out.Buffer = src.Buffer;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE1D:
                out.Texture1D = src.Texture1D;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
                out.Texture1DArray = src.Texture1DArray;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2D:
                out.Texture2D = src.Texture2D;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                out.Texture2DArray = src.Texture2DArray;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DMS:
                out.Texture2DMS = src.Texture2DMS;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
                out.Texture2DMSArray = src.Texture2DMSArray;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE3D:
                out.Texture3D = src.Texture3D;
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBE:
                out.TextureCube = src.TextureCube;
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
                out.TextureCubeArray = src.TextureCubeArray;
                break;
            case D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE:
                out.RaytracingAccelerationStructure = src.RaytracingAccelerationStructure;
                break;
            default:
                break;
        }
        return out;
    }

    static D3D12_UNORDERED_ACCESS_VIEW_DESC NormalizeUavDesc(const D3D12_UNORDERED_ACCESS_VIEW_DESC& src) noexcept
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC out{};
        out.Format = src.Format;
        out.ViewDimension = src.ViewDimension;
        switch (src.ViewDimension) {
            case D3D12_UAV_DIMENSION_BUFFER:
                out.Buffer = src.Buffer;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE1D:
                out.Texture1D = src.Texture1D;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
                out.Texture1DArray = src.Texture1DArray;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2D:
                out.Texture2D = src.Texture2D;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                out.Texture2DArray = src.Texture2DArray;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DMS:
                out.Texture2DMS = src.Texture2DMS;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DMSARRAY:
                out.Texture2DMSArray = src.Texture2DMSArray;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE3D:
                out.Texture3D = src.Texture3D;
                break;
            default:
                break;
        }
        return out;
    }

    class CpuMirrorRecordStore {
    public:
        static constexpr uint32_t kShardCount = 64u;
        static constexpr uint32_t kShardCapacity = 16384u; // 64 * 16384 = 1,048,576 records

        struct InternResult {
            uint32_t recordId = 0u;
            uint32_t generation = 0u;
            uint64_t contentHash = 0ull;
            bool ok = false;
        };

        InternResult Intern(const MirrorViewKey& key,
                            ID3D12Resource* resource,
                            ID3D12Resource* counter,
                            const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
                            const std::shared_ptr<ScarlettResourceLazyHandle>& counterLazyHandle,
                            const D3D12_SHADER_RESOURCE_VIEW_DESC* srvDesc,
                            const D3D12_UNORDERED_ACCESS_VIEW_DESC* uavDesc,
                            uint32_t encodedStride,
                            const DeferredUmaTexMirrorDesc* deferredUmaTex = nullptr,
                            const UavShadowEntry* uavShadow = nullptr) noexcept
        {
            InternResult out{};
            const uint64_t hash = HashMirrorViewKey(key);
            const uint32_t shardIdx = static_cast<uint32_t>(hash & (kShardCount - 1u));
            Shard& shard = shards_[shardIdx];
            std::shared_ptr<const MirrorViewRecord> evicted;
            {
                std::unique_lock lock(shard.lock);
                const auto it = shard.dedupMap.find(key);
                if (it != shard.dedupMap.end()) {
                    const uint32_t localSlot = it->second;
                    if (localSlot < shard.slots.size() && shard.slots[localSlot]) {
                        const auto& existing = shard.slots[localSlot];
                        out.recordId = EncodeRecordId(shardIdx, localSlot);
                        out.generation = existing->generation;
                        out.contentHash = existing->contentHash;
                        out.ok = true;
                        return out;
                    }
                    shard.dedupMap.erase(it);
                }
                try {
                    if (shard.slots.empty()) {
                        shard.slots.resize(kShardCapacity);
                        shard.slotGenerations.resize(kShardCapacity, 0u);
                        shard.slotKeys.resize(kShardCapacity);
                    }
                    uint32_t localSlot = 0u;
                    if (!shard.freeList.empty()) {
                        localSlot = shard.freeList.back();
                        shard.freeList.pop_back();
                    } else if (shard.nextAllocCursor < kShardCapacity) {
                        localSlot = shard.nextAllocCursor++;
                    } else {
                        localSlot = shard.evictCursor;
                        shard.evictCursor = (shard.evictCursor + 1u) % kShardCapacity;
                        if (shard.slots[localSlot]) {
                            RemoveRecordFromIndicesLocked(shard, *shard.slots[localSlot], localSlot);
                            shard.dedupMap.erase(shard.slotKeys[localSlot]);
                            evicted = std::move(shard.slots[localSlot]);
                            shard.slotKeys[localSlot] = {};
                            shard.liveCount.fetch_sub(1u, std::memory_order_release);
                        }
                    }
                    uint32_t gen = (shard.slotGenerations[localSlot] + 1u) & 0x0FFFFFFFu;
                    if (gen == 0u) {
                        gen = 1u;
                    }
                    auto rec = std::make_shared<MirrorViewRecord>();
                    rec->resource = resource;
                    rec->counter = counter;
                    rec->lazyHandle = lazyHandle;
                    rec->counterLazyHandle = counterLazyHandle;
                    if (srvDesc) {
                        rec->srv = *srvDesc;
                    }
                    if (uavDesc) {
                        rec->uav = *uavDesc;
                    }
                    if (uavShadow && uavShadow->shadowResource) {
                        rec->uavShadow = *uavShadow;
                    }
                    if (deferredUmaTex) {
                        rec->deferredUmaTex = std::make_shared<DeferredUmaTexMirrorDesc>(*deferredUmaTex);
                    }
                    rec->contentHash = hash;
                    rec->generation = gen;
                    rec->encodedStride = encodedStride;
                    rec->kind = key.kind;
                    rec->useDefaultDesc = key.useDefaultDesc;

                    try {
                        AddRecordToIndicesLocked(shard, *rec, localSlot);
                        shard.dedupMap.emplace(key, localSlot);
                    } catch (const std::bad_alloc&) {
                        RemoveRecordFromIndicesLocked(shard, *rec, localSlot);
                        shard.dedupMap.erase(key);
                        throw;
                    }
                    shard.slotGenerations[localSlot] = gen;
                    shard.slotKeys[localSlot] = key;
                    shard.slots[localSlot] = std::move(rec);
                    shard.liveCount.fetch_add(1u, std::memory_order_release);

                    out.recordId = EncodeRecordId(shardIdx, localSlot);
                    out.generation = gen;
                    out.contentHash = hash;
                    out.ok = true;
                } catch (const std::bad_alloc&) {
                    out = {};
                }
            }
            evicted.reset();
            return out;
        }

        std::shared_ptr<const MirrorViewRecord> Lookup(uint32_t recordId, uint32_t expectedGen) const noexcept
        {
            if (recordId == 0u || expectedGen == 0u) {
                return nullptr;
            }
            const uint32_t raw = recordId - 1u;
            const uint32_t shardIdx = raw & (kShardCount - 1u);
            const uint32_t localSlot = raw >> 6u;
            if (localSlot >= kShardCapacity) {
                return nullptr;
            }
            const Shard& shard = shards_[shardIdx];
            std::shared_lock lock(shard.lock);
            if (localSlot >= shard.slots.size()) {
                return nullptr;
            }
            const auto& rec = shard.slots[localSlot];
            if (!rec || rec->generation != expectedGen) {
                return nullptr;
            }
            return rec;
        }

        void ForgetResource(ID3D12Resource* resource, bool allowComDeref = true) noexcept
        {
            if (!resource) {
                return;
            }
            ID3D12Resource* const unwrapped =
                allowComDeref ? ScarlettResource::UnwrapIfMaterialized(resource) : nullptr;
            std::shared_ptr<ScarlettResourceLazyHandle> targetLazy;
            if (allowComDeref) {
                if (auto* sr = ScarlettResource::TryFromResource(resource)) {
                targetLazy = sr->GetLazyHandle();
                }
            }
            const ScarlettResourceLazyHandle* const lazyPtr = targetLazy.get();
            for (uint32_t shardIdx = 0u; shardIdx < kShardCount; ++shardIdx) {
                Shard& shard = shards_[shardIdx];
                if (shard.liveCount.load(std::memory_order_acquire) == 0u) {
                    continue;
                }
                bool hasMatch = false;
                {
                    std::shared_lock readLock(shard.lock);
                    hasMatch = ShardHasMatchLocked(shard, resource, unwrapped, lazyPtr);
                }
                if (!hasMatch) {
                    continue;
                }
                for (;;) {
                    std::array<std::shared_ptr<const MirrorViewRecord>, 64u> dropped{};
                    size_t droppedCount = 0u;
                    bool more = false;
                    {
                        std::unique_lock writeLock(shard.lock);
                        std::array<uint32_t, 64u> matchedSlots{};
                        size_t matchedCount = 0u;
                        auto collectFrom = [&](const auto& indexMap, const auto* keyPtr) noexcept {
                            if (!keyPtr) {
                                return;
                            }
                            const auto idxIt = indexMap.find(keyPtr);
                            if (idxIt == indexMap.end()) {
                                return;
                            }
                            if (matchedCount >= matchedSlots.size()) {
                                more = true;
                                return;
                            }
                            const size_t avail = matchedSlots.size() - matchedCount;
                            matchedCount += idxIt->second.CopyBatch(
                                matchedSlots.data() + matchedCount, avail, more);
                        };
                        collectFrom(shard.resourceIndex, resource);
                        if (unwrapped && unwrapped != resource) {
                            collectFrom(shard.resourceIndex, unwrapped);
                        }
                        if (lazyPtr) {
                            collectFrom(shard.lazyIndex, lazyPtr);
                        }
                        bool madeProgress = false;
                        for (size_t i = 0u; i < matchedCount; ++i) {
                            const uint32_t slot = matchedSlots[i];
                            if (slot >= shard.slots.size() || !shard.slots[slot]) {
                                RemoveKeySlotLocked(shard.resourceIndex, resource, slot);
                                if (unwrapped && unwrapped != resource) {
                                    RemoveKeySlotLocked(shard.resourceIndex, unwrapped, slot);
                                }
                                if (lazyPtr) {
                                    RemoveKeySlotLocked(shard.lazyIndex, lazyPtr, slot);
                                }
                                madeProgress = true;
                                continue;
                            }
                            const auto& rec = shard.slots[slot];
                            RemoveRecordFromIndicesLocked(shard, *rec, slot);
                            shard.dedupMap.erase(shard.slotKeys[slot]);
                            dropped[droppedCount++] = std::move(shard.slots[slot]);
                            shard.slotKeys[slot] = {};
                            uint32_t gen = (shard.slotGenerations[slot] + 1u) & 0x0FFFFFFFu;
                            if (gen == 0u) {
                                gen = 1u;
                            }
                            shard.slotGenerations[slot] = gen;
                            shard.liveCount.fetch_sub(1u, std::memory_order_release);
                            try {
                                shard.freeList.push_back(slot);
                            } catch (const std::bad_alloc&) {
                            }
                            madeProgress = true;
                        }
                        if (!madeProgress) {
                            more = false;
                        }
                    }
                    for (size_t i = 0u; i < droppedCount; ++i) {
                        dropped[i].reset();
                    }
                    if (!more) {
                        break;
                    }
                }
            }
        }

    private:
        struct SmallSlotSet {
            static constexpr uint32_t kSmallCap = 4u;
            std::array<uint32_t, kSmallCap> inlineItems{};
            uint32_t smallCount = 0u;
            std::unique_ptr<std::unordered_set<uint32_t>> large;

            bool Empty() const noexcept
            {
                return large ? large->empty() : (smallCount == 0u);
            }

            void Insert(uint32_t slot)
            {
                if (large) {
                    large->insert(slot);
                    return;
                }
                for (uint32_t i = 0u; i < smallCount; ++i) {
                    if (inlineItems[i] == slot) {
                        return;
                    }
                }
                if (smallCount < kSmallCap) {
                    inlineItems[smallCount++] = slot;
                    return;
                }
                auto set = std::make_unique<std::unordered_set<uint32_t>>();
                set->reserve(kSmallCap * 2u);
                for (uint32_t i = 0u; i < smallCount; ++i) {
                    set->insert(inlineItems[i]);
                }
                set->insert(slot);
                large = std::move(set);
                smallCount = 0u;
            }

            void Erase(uint32_t slot) noexcept
            {
                if (large) {
                    large->erase(slot);
                    return;
                }
                for (uint32_t i = 0u; i < smallCount; ++i) {
                    if (inlineItems[i] == slot) {
                        inlineItems[i] = inlineItems[--smallCount];
                        return;
                    }
                }
            }

            size_t CopyBatch(uint32_t* out, size_t maxOut, bool& outMore) const noexcept
            {
                size_t copied = 0u;
                if (large) {
                    for (uint32_t v : *large) {
                        if (copied >= maxOut) {
                            outMore = true;
                            break;
                        }
                        out[copied++] = v;
                    }
                    return copied;
                }
                const size_t n = static_cast<size_t>(smallCount);
                copied = (std::min)(n, maxOut);
                for (size_t i = 0u; i < copied; ++i) {
                    out[i] = inlineItems[i];
                }
                if (n > copied) {
                    outMore = true;
                }
                return copied;
            }
        };

        static uint32_t EncodeRecordId(uint32_t shardIdx, uint32_t localSlot) noexcept
        {
            return ((localSlot << 6u) | (shardIdx & (kShardCount - 1u))) + 1u;
        }

        template<class KeyPtr>
        static void AddKeySlotLocked(std::unordered_map<KeyPtr, SmallSlotSet>& indexMap,
                                     std::type_identity_t<KeyPtr> keyPtr,
                                     uint32_t localSlot)
        {
            if (!keyPtr) {
                return;
            }
            indexMap[keyPtr].Insert(localSlot);
        }

        template<class KeyPtr>
        static void RemoveKeySlotLocked(std::unordered_map<KeyPtr, SmallSlotSet>& indexMap,
                                        std::type_identity_t<KeyPtr> keyPtr,
                                        uint32_t localSlot) noexcept
        {
            if (!keyPtr) {
                return;
            }
            const auto idxIt = indexMap.find(keyPtr);
            if (idxIt == indexMap.end()) {
                return;
            }
            idxIt->second.Erase(localSlot);
            if (idxIt->second.Empty()) {
                indexMap.erase(idxIt);
            }
        }

        struct Shard {
            mutable descriptor_bridge_detail::SrwLock lock;
            std::atomic<uint32_t> liveCount{0u};
            std::vector<std::shared_ptr<const MirrorViewRecord>> slots;
            std::vector<uint32_t> slotGenerations;
            std::vector<MirrorViewKey> slotKeys;
            std::unordered_map<MirrorViewKey, uint32_t, MirrorViewKeyHash> dedupMap;
            std::unordered_map<const ID3D12Resource*, SmallSlotSet> resourceIndex;
            std::unordered_map<const ScarlettResourceLazyHandle*, SmallSlotSet> lazyIndex;
            std::vector<uint32_t> freeList;
            uint32_t nextAllocCursor = 0u;
            uint32_t evictCursor = 0u;
        };

        static void AddRecordToIndicesLocked(Shard& shard, const MirrorViewRecord& rec, uint32_t localSlot)
        {
            const ID3D12Resource* const res = rec.resource.Get();
            const ID3D12Resource* const ctr = rec.counter.Get();
            const ID3D12Resource* const shadowSrc = rec.uavShadow.sourceNativeResource.Get();
            AddKeySlotLocked(shard.resourceIndex, res, localSlot);
            if (ctr && ctr != res) {
                AddKeySlotLocked(shard.resourceIndex, ctr, localSlot);
            }
            if (shadowSrc && shadowSrc != res && shadowSrc != ctr) {
                AddKeySlotLocked(shard.resourceIndex, shadowSrc, localSlot);
            }
            const ScarlettResourceLazyHandle* const lazy = rec.lazyHandle.get();
            const ScarlettResourceLazyHandle* const ctrLazy = rec.counterLazyHandle.get();
            AddKeySlotLocked(shard.lazyIndex, lazy, localSlot);
            if (ctrLazy && ctrLazy != lazy) {
                AddKeySlotLocked(shard.lazyIndex, ctrLazy, localSlot);
            }
        }

        static void RemoveRecordFromIndicesLocked(Shard& shard, const MirrorViewRecord& rec, uint32_t localSlot) noexcept
        {
            const ID3D12Resource* const res = rec.resource.Get();
            const ID3D12Resource* const ctr = rec.counter.Get();
            const ID3D12Resource* const shadowSrc = rec.uavShadow.sourceNativeResource.Get();
            RemoveKeySlotLocked(shard.resourceIndex, res, localSlot);
            if (ctr && ctr != res) {
                RemoveKeySlotLocked(shard.resourceIndex, ctr, localSlot);
            }
            if (shadowSrc && shadowSrc != res && shadowSrc != ctr) {
                RemoveKeySlotLocked(shard.resourceIndex, shadowSrc, localSlot);
            }
            const ScarlettResourceLazyHandle* const lazy = rec.lazyHandle.get();
            const ScarlettResourceLazyHandle* const ctrLazy = rec.counterLazyHandle.get();
            RemoveKeySlotLocked(shard.lazyIndex, lazy, localSlot);
            if (ctrLazy && ctrLazy != lazy) {
                RemoveKeySlotLocked(shard.lazyIndex, ctrLazy, localSlot);
            }
        }

        static bool ShardHasMatchLocked(const Shard& shard,
                                        const ID3D12Resource* resource,
                                        const ID3D12Resource* unwrapped,
                                        const ScarlettResourceLazyHandle* lazyPtr) noexcept
        {
            if (!shard.resourceIndex.empty()) {
                if (shard.resourceIndex.find(resource) != shard.resourceIndex.end()) {
                    return true;
                }
                if (unwrapped && unwrapped != resource &&
                    shard.resourceIndex.find(unwrapped) != shard.resourceIndex.end()) {
                    return true;
                }
            }
            if (lazyPtr && !shard.lazyIndex.empty() &&
                shard.lazyIndex.find(lazyPtr) != shard.lazyIndex.end()) {
                return true;
            }
            return false;
        }

        std::array<Shard, kShardCount> shards_{};
    };

    // Bridge-level 64-shard O(1) reverse index mapping native ID3D12Resource* -> (Heap*, slot)
    // for all strong NativeView entries stored across Heap::viewStripes_.
    // Lock hierarchy (strict): mutex_ -> ViewStripe::mutex -> heapMutex_ -> NativeViewResIndexShard::lock (leaf).
    static constexpr uint32_t kNativeViewResIndexShards = 64u;

    struct NativeViewResIndexEntry {
        Heap* heap = nullptr;
        UINT slot = 0u;

        bool operator==(const NativeViewResIndexEntry& other) const noexcept
        {
            return heap == other.heap && slot == other.slot;
        }
    };

    struct NativeViewResIndexEntryHash {
        size_t operator()(const NativeViewResIndexEntry& entry) const noexcept
        {
            uint64_t h = SplitMix64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(entry.heap)));
            h ^= SplitMix64(static_cast<uint64_t>(entry.slot) + 0x9E3779B97F4A7C15ull);
            return static_cast<size_t>(h);
        }
    };

    struct NativeViewSlotSet {
        static constexpr uint32_t kSmallCap = 4u;
        std::array<NativeViewResIndexEntry, kSmallCap> inlineItems{};
        uint32_t smallCount = 0u;
        std::unique_ptr<std::unordered_set<NativeViewResIndexEntry, NativeViewResIndexEntryHash>> large;

        bool Empty() const noexcept
        {
            return large ? large->empty() : (smallCount == 0u);
        }

        bool Insert(const NativeViewResIndexEntry& entry)
        {
            if (large) {
                return large->insert(entry).second;
            }
            for (uint32_t i = 0u; i < smallCount; ++i) {
                if (inlineItems[i] == entry) {
                    return false;
                }
            }
            if (smallCount < kSmallCap) {
                inlineItems[smallCount++] = entry;
                return true;
            }
            auto set = std::make_unique<
                std::unordered_set<NativeViewResIndexEntry, NativeViewResIndexEntryHash>>();
            set->reserve(kSmallCap * 2u);
            for (uint32_t i = 0u; i < smallCount; ++i) {
                set->insert(inlineItems[i]);
            }
            const bool inserted = set->insert(entry).second;
            large = std::move(set);
            smallCount = 0u;
            return inserted;
        }

        bool Erase(const NativeViewResIndexEntry& entry) noexcept
        {
            if (large) {
                return large->erase(entry) != 0u;
            }
            for (uint32_t i = 0u; i < smallCount; ++i) {
                if (inlineItems[i] == entry) {
                    inlineItems[i] = inlineItems[--smallCount];
                    return true;
                }
            }
            return false;
        }

        size_t CopyBatch(NativeViewResIndexEntry* out, size_t maxOut, bool& outMore) const noexcept
        {
            size_t copied = 0u;
            if (large) {
                for (const NativeViewResIndexEntry& entry : *large) {
                    if (copied >= maxOut) {
                        outMore = true;
                        break;
                    }
                    out[copied++] = entry;
                }
                return copied;
            }
            const size_t n = static_cast<size_t>(smallCount);
            copied = (std::min)(n, maxOut);
            for (size_t i = 0u; i < copied; ++i) {
                out[i] = inlineItems[i];
            }
            if (n > copied) {
                outMore = true;
            }
            return copied;
        }
    };

    struct NativeViewResIndexShard {
        mutable descriptor_bridge_detail::SrwLock lock;
        std::unordered_map<const ID3D12Resource*, NativeViewSlotSet> entries;
    };

    NativeViewResIndexShard& NativeViewResIndexShardFor(const ID3D12Resource* resource) const noexcept
    {
        const uint64_t h = SplitMix64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resource)));
        return nativeViewResIndex_[static_cast<size_t>(h & (kNativeViewResIndexShards - 1u))];
    }

    void AddNativeViewIndexEntryLocked(const ID3D12Resource* res, Heap* heap, UINT slot) const
    {
        if (!res || !heap) {
            return;
        }
        auto& shard = NativeViewResIndexShardFor(res);
        std::unique_lock idxLock(shard.lock);
        if (shard.entries[res].Insert(NativeViewResIndexEntry{heap, slot})) {
            nativeViewResIndexTotal_.fetch_add(1ull, std::memory_order_release);
        }
    }

    void RemoveNativeViewIndexEntryLocked(const ID3D12Resource* res, Heap* heap, UINT slot) const noexcept
    {
        if (!res || !heap) {
            return;
        }
        auto& shard = NativeViewResIndexShardFor(res);
        std::unique_lock idxLock(shard.lock);
        const auto idxIt = shard.entries.find(res);
        if (idxIt == shard.entries.end()) {
            return;
        }
        if (idxIt->second.Erase(NativeViewResIndexEntry{heap, slot})) {
            nativeViewResIndexTotal_.fetch_sub(1ull, std::memory_order_release);
        }
        if (idxIt->second.Empty()) {
            shard.entries.erase(idxIt);
        }
    }

    void IndexNativeViewLocked(Heap* heap, UINT slot, const NativeView& view) const
    {
        const ID3D12Resource* const res = view.resource.Get();
        const ID3D12Resource* const ctr = view.counter.Get();
        AddNativeViewIndexEntryLocked(res, heap, slot);
        if (ctr && ctr != res) {
            try {
                AddNativeViewIndexEntryLocked(ctr, heap, slot);
            } catch (const std::bad_alloc&) {
                RemoveNativeViewIndexEntryLocked(res, heap, slot);
                throw;
            }
        }
    }

    void UnindexNativeViewLocked(Heap* heap, UINT slot, const NativeView& view) const noexcept
    {
        const ID3D12Resource* const res = view.resource.Get();
        const ID3D12Resource* const ctr = view.counter.Get();
        RemoveNativeViewIndexEntryLocked(res, heap, slot);
        if (ctr && ctr != res) {
            RemoveNativeViewIndexEntryLocked(ctr, heap, slot);
        }
    }

    std::shared_ptr<const NativeView> CommitNativeViewSlotLocked(
        Heap& heap,
        UINT index,
        std::unordered_map<UINT, std::shared_ptr<const NativeView>>::iterator entry,
        std::shared_ptr<const NativeView> newView) const
    {
        auto& stripe = heap.ViewStripe(index);
        std::shared_ptr<const NativeView> oldView = std::move(entry->second);
        const bool isDirectSlot = (index < heap.DirectVisibleCount());
        const bool oldIsDirectBufSrv = isDirectSlot && oldView && oldView->isBindlessUmaCandidate;
        const bool newIsDirectBufSrv = isDirectSlot && newView && newView->isBindlessUmaCandidate;
        const ID3D12Resource* const oldRes = oldView ? oldView->resource.Get() : nullptr;
        const ID3D12Resource* const oldCtr = oldView ? oldView->counter.Get() : nullptr;
        const ID3D12Resource* const newRes = newView ? newView->resource.Get() : nullptr;
        const ID3D12Resource* const newCtr = newView ? newView->counter.Get() : nullptr;
        if (oldRes != newRes || oldCtr != newCtr) {
            if (oldView) {
                UnindexNativeViewLocked(&heap, index, *oldView);
            }
            if (newView) {
                try {
                    IndexNativeViewLocked(&heap, index, *newView);
                } catch (const std::bad_alloc&) {
                    UnindexNativeViewLocked(&heap, index, *newView);
                    stripe.views.erase(entry);
                    if (oldIsDirectBufSrv) {
                        stripe.bufferSrvCount.fetch_sub(1u, std::memory_order_release);
                    }
                    heap.slotQuickKeys_[index].store(0u, std::memory_order_release);
                    heap.SetDirty(index, false);
                    throw;
                }
            }
        }
        if (newView) {
            entry->second = std::move(newView);
        } else {
            stripe.views.erase(entry);
        }
        if (oldIsDirectBufSrv != newIsDirectBufSrv) {
            if (newIsDirectBufSrv) {
                stripe.bufferSrvCount.fetch_add(1u, std::memory_order_release);
            } else {
                stripe.bufferSrvCount.fetch_sub(1u, std::memory_order_release);
            }
        }
        if (newIsDirectBufSrv) {
            const bool sameDirectBufSrv =
                oldIsDirectBufSrv &&
                oldRes == newRes &&
                oldView &&
                entry->second &&
                std::memcmp(&oldView->srv, &entry->second->srv, sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)) == 0;
            if (!sameDirectBufSrv &&
                !GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(newRes)) {
                bool shouldEnqueue = true;
                const uint64_t curFrameKey =
                    heap.lastBindlessBufferRefreshFrame_.load(std::memory_order_acquire);
                if (curFrameKey != 0ull && entry->second && newRes != nullptr) {
                    auto* dedup = heap.bindlessBufDedupKeys_.get();
                    if (dedup) {
                        uint64_t h = reinterpret_cast<uintptr_t>(newRes);
                        h ^= entry->second->srv.Buffer.FirstElement * 0x9E3779B97F4A7C15ull;
                        h ^= (static_cast<uint64_t>(entry->second->srv.Buffer.NumElements) << 32u) |
                             static_cast<uint64_t>(entry->second->srv.Buffer.StructureByteStride);
                        h ^= curFrameKey * 0xBF58476D1CE4E5B9ull;
                        h ^= h >> 30u;
                        h *= 0xBF58476D1CE4E5B9ull;
                        h ^= h >> 27u;
                        h *= 0x94D049BB133111EBull;
                        h ^= h >> 31u;
                        if (h == 0ull) {
                            h = 1ull;
                        }
                        const size_t bucket =
                            static_cast<size_t>(h) & (Heap::kBindlessBufDedupSlots - 1u);
                        const uint64_t prev = dedup[bucket].load(std::memory_order_relaxed);
                        if (prev == h) {
                            shouldEnqueue = false;
                        } else {
                            dedup[bucket].store(h, std::memory_order_relaxed);
                        }
                    }
                }
                if (shouldEnqueue) {
                    heap.EnqueueDirectBufferRefreshSlot(index);
                }
            }
        }
        return oldView;
    }

    std::shared_ptr<const NativeView> StoreNativeViewLocked(
        Heap& heap, UINT index, std::shared_ptr<NativeView> newView) const
    {
        if (newView) {
            newView->isBindlessUmaCandidate =
                IsDirectBufferSrvView(*newView) &&
                IsBindlessUmaBufferCandidate(newView->resource.Get());
        }
        auto& stripe = heap.ViewStripe(index);
        auto [entry, inserted] = stripe.views.try_emplace(index);
        (void)inserted;
        return CommitNativeViewSlotLocked(heap, index, entry, std::move(newView));
    }

    std::shared_ptr<const NativeView> StoreNativeViewLocked(
        Heap& heap, UINT index, std::shared_ptr<const NativeView> newView) const
    {
        auto& stripe = heap.ViewStripe(index);
        auto [entry, inserted] = stripe.views.try_emplace(index);
        (void)inserted;
        return CommitNativeViewSlotLocked(heap, index, entry, std::move(newView));
    }

    std::shared_ptr<const NativeView> ResetNativeViewLocked(Heap& heap, UINT index) const noexcept
    {
        std::shared_ptr<const NativeView> removed;
        if (!heap.slotQuickKeys_.empty() &&
            heap.slotQuickKeys_[index].load(std::memory_order_relaxed) != 0u) {
            heap.slotQuickKeys_[index].store(0u, std::memory_order_release);
            heap.SetDirty(index, false);
            auto& stripe = heap.ViewStripe(index);
            const auto viewIt = stripe.views.find(index);
            if (viewIt != stripe.views.end()) {
                removed = std::move(viewIt->second);
                stripe.views.erase(viewIt);
                if (removed) {
                    if (index < heap.DirectVisibleCount() && removed->isBindlessUmaCandidate) {
                        stripe.bufferSrvCount.fetch_sub(1u, std::memory_order_release);
                    }
                    UnindexNativeViewLocked(&heap, index, *removed);
                }
            }
        }
        return removed;
    }

    std::shared_ptr<const NativeView> ForceEraseNativeViewLocked(Heap& heap, UINT index) const noexcept
    {
        std::shared_ptr<const NativeView> removed;
        if (!heap.slotQuickKeys_.empty()) {
            heap.slotQuickKeys_[index].store(0u, std::memory_order_release);
            heap.SetDirty(index, false);
            auto& stripe = heap.ViewStripe(index);
            const auto viewIt = stripe.views.find(index);
            if (viewIt != stripe.views.end()) {
                removed = std::move(viewIt->second);
                stripe.views.erase(viewIt);
                if (removed) {
                    if (index < heap.DirectVisibleCount() && removed->isBindlessUmaCandidate) {
                        stripe.bufferSrvCount.fetch_sub(1u, std::memory_order_release);
                    }
                    UnindexNativeViewLocked(&heap, index, *removed);
                }
            }
        }
        return removed;
    }

    void PurgeNativeViewResource(ID3D12Resource* resource, bool allowComDeref = true) const noexcept
    {
        if (!resource || nativeViewResIndexTotal_.load(std::memory_order_acquire) == 0ull) {
            return;
        }
        ID3D12Resource* const unwrapped =
            allowComDeref ? ScarlettResource::UnwrapIfMaterialized(resource) : nullptr;
        std::array<const ID3D12Resource*, 2u> targets{};
        size_t targetCount = 0u;
        targets[targetCount++] = resource;
        if (unwrapped && unwrapped != resource) {
            targets[targetCount++] = unwrapped;
        }
        for (size_t t = 0u; t < targetCount; ++t) {
            const ID3D12Resource* const key = targets[t];
            for (;;) {
                std::array<NativeViewResIndexEntry, 64u> batch{};
                size_t batchCount = 0u;
                bool more = false;
                std::array<std::shared_ptr<const NativeView>, 64u> toRelease{};
                size_t releaseCount = 0u;
                {
                    BridgeSharedLockGuard bridgeLock(*this);
                    {
                        auto& shard = NativeViewResIndexShardFor(key);
                        std::shared_lock idxLock(shard.lock);
                        const auto idxIt = shard.entries.find(key);
                        if (idxIt != shard.entries.end()) {
                            batchCount = idxIt->second.CopyBatch(batch.data(), batch.size(), more);
                        }
                    }
                    if (batchCount == 0u) {
                        break;
                    }
                    bool madeProgress = false;
                    for (size_t i = 0u; i < batchCount; ++i) {
                        Heap* const heapPtr = batch[i].heap;
                        const UINT slot = batch[i].slot;
                        if (!heapPtr || !heapPtr->viewStripes_ || slot >= heapPtr->LogicalCount()) {
                            RemoveNativeViewIndexEntryLocked(key, heapPtr, slot);
                            madeProgress = true;
                            continue;
                        }
                        Heap& heap = *heapPtr;
                        auto& stripe = heap.ViewStripe(slot);
                        std::lock_guard viewLock(stripe.mutex);
                        const auto viewIt = stripe.views.find(slot);
                        if (viewIt == stripe.views.end() || !viewIt->second) {
                            RemoveNativeViewIndexEntryLocked(key, heapPtr, slot);
                            madeProgress = true;
                            continue;
                        }
                        const NativeView& view = *viewIt->second;
                        if (view.resource.Get() != key && view.counter.Get() != key) {
                            RemoveNativeViewIndexEntryLocked(key, heapPtr, slot);
                            madeProgress = true;
                            continue;
                        }
                        std::shared_ptr<const NativeView> removed = std::move(viewIt->second);
                        stripe.views.erase(viewIt);
                        if (slot < heap.DirectVisibleCount() && removed->isBindlessUmaCandidate) {
                            stripe.bufferSrvCount.fetch_sub(1u, std::memory_order_release);
                        }
                        UnindexNativeViewLocked(&heap, slot, *removed);
                        heap.slotQuickKeys_[slot].store(0u, std::memory_order_release);
                        heap.SetDirty(slot, false);
                        ClearNativeViewSlot(heap, slot);
                        heap.SetEncodedStride(slot, 0u);
                        heap.initialized_[slot].store(Heap::kSlotStateUninitialized, std::memory_order_release);
                        // Keep lastSyncedTokenSig_[slot] intact on VRAM eviction so SyncPlacedMirroredHeaps
                        // does not immediately re-materialize cold evicted bindless slots on the very next
                        // frame in an infinite eviction thrash loop. Title rewrites/updates clear sig via
                        // Publish(), and leased dynamic UI/draw tables always re-materialize on demand.
                        heap.InvalidateWriteMemo(slot);
                        toRelease[releaseCount++] = std::move(removed);
                        madeProgress = true;
                    }
                    if (!madeProgress) {
                        more = false;
                    }
                }
                for (size_t i = 0u; i < releaseCount; ++i) {
                    toRelease[i].reset();
                }
                if (!more) {
                    break;
                }
            }
        }
    }

    CpuMirrorRecordStore* EnsureCpuMirrorStore() noexcept
    {
        if (auto* existing = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
            return existing;
        }
        std::lock_guard<std::mutex> lock(cpuMirrorStoreInitMutex_);
        if (auto* existing = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
            return existing;
        }
        std::unique_ptr<CpuMirrorRecordStore> created(new (std::nothrow) CpuMirrorRecordStore());
        if (!created) {
            return nullptr;
        }
        CpuMirrorRecordStore* raw = created.get();
        cpuMirrorStore_ = std::move(created);
        cpuMirrorStorePtr_.store(raw, std::memory_order_release);
        return raw;
    }

    static bool IsValidCbvDesc(const D3D12_CONSTANT_BUFFER_VIEW_DESC& desc) noexcept
    {
        constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
        constexpr UINT maxBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
        return desc.BufferLocation != 0ull &&
            desc.BufferLocation % alignment == 0ull &&
            desc.SizeInBytes != 0u && desc.SizeInBytes <= maxBytes &&
            desc.SizeInBytes % alignment == 0u &&
            desc.BufferLocation <= UINT64_MAX - desc.SizeInBytes;
    }

    static bool IsStageableUnalignedCbvDesc(const D3D12_CONSTANT_BUFFER_VIEW_DESC& desc) noexcept
    {
        constexpr UINT maxBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
        if (desc.BufferLocation == 0ull || desc.SizeInBytes == 0u) {
            return false;
        }
        const UINT cappedSize = (std::min)(desc.SizeInBytes, maxBytes);
        return desc.BufferLocation <= UINT64_MAX - cappedSize;
    }

    bool StageUnalignedCbvToScratch(UINT64 srcAddr,
                                    UINT srcSize,
                                    D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc,
                                    ComPtr<ID3D12Resource>* outScratchResource) const noexcept
    {
        outDesc = {};
        if (outScratchResource) {
            outScratchResource->Reset();
        }
        if (!device_ || srcAddr == 0ull || srcSize == 0u) {
            return false;
        }
        constexpr UINT kAlignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
        constexpr UINT kMaxCbvBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
        const UINT copySize = (std::min)(srcSize, kMaxCbvBytes);
        if (srcAddr > UINT64_MAX - copySize) {
            return false;
        }
        const UINT alignedSize = (copySize + (kAlignment - 1u)) & ~(kAlignment - 1u);
        if (alignedSize == 0u || alignedSize > kMaxCbvBytes || alignedSize > kUnalignedCbvScratchBytes) {
            return false;
        }
        uint8_t* mapped = unalignedCbvScratchMapped_.load(std::memory_order_acquire);
        D3D12_GPU_VIRTUAL_ADDRESS gpuBase = unalignedCbvScratchGpuBase_.load(std::memory_order_acquire);
        if (!mapped || gpuBase == 0ull) {
            std::lock_guard<std::mutex> lock(unalignedCbvScratchMutex_);
            mapped = unalignedCbvScratchMapped_.load(std::memory_order_acquire);
            gpuBase = unalignedCbvScratchGpuBase_.load(std::memory_order_acquire);
            if (!mapped || gpuBase == 0ull) {
                D3D12_HEAP_PROPERTIES heapProps{};
                heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;
                D3D12_RESOURCE_DESC bufDesc{};
                bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bufDesc.Alignment = 0ull;
                bufDesc.Width = kUnalignedCbvScratchBytes;
                bufDesc.Height = 1u;
                bufDesc.DepthOrArraySize = 1u;
                bufDesc.MipLevels = 1u;
                bufDesc.Format = DXGI_FORMAT_UNKNOWN;
                bufDesc.SampleDesc = {1u, 0u};
                bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                bufDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
                ComPtr<ID3D12Resource> created;
                if (FAILED(device_->CreateCommittedResource(
                        &heapProps, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_GENERIC_READ,
                        nullptr, IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
                    return false;
                }
                void* ptr = nullptr;
                const D3D12_RANGE readRange{0u, 0u};
                if (FAILED(created->Map(0u, &readRange, &ptr)) || !ptr) {
                    return false;
                }
                const D3D12_GPU_VIRTUAL_ADDRESS va = created->GetGPUVirtualAddress();
                if (va == 0ull || (va % kAlignment) != 0ull) {
                    created->Unmap(0u, nullptr);
                    return false;
                }
                static_cast<void>(created->SetName(L"Scarlett unaligned CBV scratch"));
                unalignedCbvScratch_ = std::move(created);
                unalignedCbvScratchGpuBase_.store(va, std::memory_order_release);
                unalignedCbvScratchMapped_.store(static_cast<uint8_t*>(ptr), std::memory_order_release);
                mapped = static_cast<uint8_t*>(ptr);
                gpuBase = va;
            }
        }
        UINT64 sliceOffset = 0ull;
        for (;;) {
            UINT64 cur = unalignedCbvScratchCursor_.load(std::memory_order_relaxed);
            UINT64 off = cur % kUnalignedCbvScratchBytes;
            UINT64 next = cur + alignedSize;
            if (off + alignedSize > kUnalignedCbvScratchBytes) {
                off = 0ull;
                next = (cur - (cur % kUnalignedCbvScratchBytes)) + kUnalignedCbvScratchBytes + alignedSize;
            }
            if (unalignedCbvScratchCursor_.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                sliceOffset = off;
                break;
            }
        }
        const void* srcPtr = reinterpret_cast<const void*>(static_cast<uintptr_t>(srcAddr));
        if (!descriptor_bridge_detail::SehCopyMemory(mapped + sliceOffset, srcPtr, copySize)) {
            return false;
        }
        if (alignedSize > copySize) {
            std::memset(mapped + sliceOffset + copySize, 0, alignedSize - copySize);
        }
        outDesc.BufferLocation = gpuBase + sliceOffset;
        outDesc.SizeInBytes = alignedSize;
        if (outScratchResource) {
            *outScratchResource = unalignedCbvScratch_;
        }
        return true;
    }

    static uint32_t CbvTokenCheck(const CpuMirrorToken& tok) noexcept
    {
        uint64_t hash = SplitMix64(tok.cbv.gpuVa);
        hash = SplitMix64(hash ^ tok.cbv.titleAddr);
        hash = SplitMix64(hash ^ ((uint64_t{tok.cbv.titleSize} << 32u) | tok.cbv.alignedSize));
        const auto check = static_cast<uint32_t>(hash & 0x0FFFFFFFu);
        return check != 0u ? check : 1u;
    }

    static CpuMirrorToken BuildCbvMirrorToken(const D3D12_CONSTANT_BUFFER_VIEW_DESC& desc,
                                             UINT64 titleAddr, UINT titleSize) noexcept
    {
        CpuMirrorToken tok{};
        tok.magic = kCpuMirrorTokenMagic;
        tok.cbv.gpuVa = desc.BufferLocation;
        tok.cbv.alignedSize = desc.SizeInBytes;
        tok.cbv.titleSize = titleSize;
        tok.cbv.titleAddr = titleAddr;
        // The title can copy these 32 bytes while a descriptor is being updated.
        // Reject mixed payloads before handing a native GPU VA and size to D3D12.
        tok.kindAndGen = PackKindAndGen(kCpuMirrorKindCbv, CbvTokenCheck(tok));
        return tok;
    }

    bool InternSrvMirrorToken(ID3D12Resource* resource,
                              const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                              UINT encodedStride,
                              CpuMirrorToken& outToken,
                              const UavShadowEntry* uavShadow = nullptr) const noexcept
    {
        static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) <= 64u);
        outToken = {};
        CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store) {
            return false;
        }
        MirrorViewKey key{};
        key.kind = kCpuMirrorKindSrv;
        key.useDefaultDesc = (desc == nullptr);
        key.primaryPtr = reinterpret_cast<uintptr_t>(resource);
        key.counterPtr = 0u;
        D3D12_SHADER_RESOURCE_VIEW_DESC norm{};
        if (desc) {
            norm = NormalizeSrvDesc(*desc);
            key.descLen = static_cast<uint32_t>(sizeof(norm));
            std::memcpy(key.descBytes.data(), &norm, sizeof(norm));
        }
        const auto res = store->Intern(
            key, resource, nullptr, {}, {}, desc ? &norm : nullptr, nullptr, encodedStride, nullptr, uavShadow);
        if (!res.ok) {
            return false;
        }
        outToken.magic = kCpuMirrorTokenMagic;
        outToken.kindAndGen = PackKindAndGen(kCpuMirrorKindSrv, res.generation);
        outToken.view.recordId = res.recordId;
        outToken.view.encodedStride = encodedStride;
        outToken.view.contentHash = res.contentHash;
        outToken.view.reserved = 0ull;
        return true;
    }

    bool InternUavMirrorToken(ID3D12Resource* resource,
                              ID3D12Resource* counter,
                              const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                              UINT encodedStride,
                              CpuMirrorToken& outToken,
                              const UavShadowEntry* uavShadow = nullptr) const noexcept
    {
        static_assert(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) <= 64u);
        outToken = {};
        CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store) {
            return false;
        }
        MirrorViewKey key{};
        key.kind = kCpuMirrorKindUav;
        key.useDefaultDesc = (desc == nullptr);
        key.primaryPtr = reinterpret_cast<uintptr_t>(resource);
        key.counterPtr = reinterpret_cast<uintptr_t>(counter);
        D3D12_UNORDERED_ACCESS_VIEW_DESC norm{};
        if (desc) {
            norm = NormalizeUavDesc(*desc);
            key.descLen = static_cast<uint32_t>(sizeof(norm));
            std::memcpy(key.descBytes.data(), &norm, sizeof(norm));
        }
        const auto res = store->Intern(
            key, resource, counter, {}, {}, nullptr, desc ? &norm : nullptr, encodedStride, nullptr, uavShadow);
        if (!res.ok) {
            return false;
        }
        outToken.magic = kCpuMirrorTokenMagic;
        outToken.kindAndGen = PackKindAndGen(kCpuMirrorKindUav, res.generation);
        outToken.view.recordId = res.recordId;
        outToken.view.encodedStride = encodedStride;
        outToken.view.contentHash = res.contentHash;
        outToken.view.reserved = 0ull;
        return true;
    }

    bool InternLazySrvMirrorToken(const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
                                  const D3D12_SHADER_RESOURCE_VIEW_DESC* rawDesc,
                                  UINT encodedStride,
                                  CpuMirrorToken& outToken) const noexcept
    {
        outToken = {};
        CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store || !lazyHandle) {
            return false;
        }
        MirrorViewKey key{};
        key.kind = kCpuMirrorKindLazySrv;
        key.useDefaultDesc = (rawDesc == nullptr);
        key.primaryPtr = reinterpret_cast<uintptr_t>(lazyHandle.get());
        key.counterPtr = 0u;
        D3D12_SHADER_RESOURCE_VIEW_DESC norm{};
        if (rawDesc) {
            norm = NormalizeSrvDesc(*rawDesc);
            key.descLen = static_cast<uint32_t>(sizeof(norm));
            std::memcpy(key.descBytes.data(), &norm, sizeof(norm));
        }
        const auto res = store->Intern(
            key, nullptr, nullptr, lazyHandle, {}, rawDesc ? &norm : nullptr, nullptr, encodedStride);
        if (!res.ok) {
            return false;
        }
        outToken.magic = kCpuMirrorTokenMagic;
        outToken.kindAndGen = PackKindAndGen(kCpuMirrorKindLazySrv, res.generation);
        outToken.view.recordId = res.recordId;
        outToken.view.encodedStride = encodedStride;
        outToken.view.contentHash = res.contentHash;
        outToken.view.reserved = 0ull;
        return true;
    }

    bool InternLazyUavMirrorToken(const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
                                  const std::shared_ptr<ScarlettResourceLazyHandle>& counterLazyHandle,
                                  ID3D12Resource* eagerCounter,
                                  const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc,
                                  UINT encodedStride,
                                  CpuMirrorToken& outToken) const noexcept
    {
        outToken = {};
        CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store || !lazyHandle) {
            return false;
        }
        MirrorViewKey key{};
        key.kind = kCpuMirrorKindLazyUav;
        key.useDefaultDesc = (rawDesc == nullptr);
        key.primaryPtr = reinterpret_cast<uintptr_t>(lazyHandle.get());
        key.counterPtr = counterLazyHandle
            ? reinterpret_cast<uintptr_t>(counterLazyHandle.get())
            : reinterpret_cast<uintptr_t>(eagerCounter);
        D3D12_UNORDERED_ACCESS_VIEW_DESC norm{};
        if (rawDesc) {
            norm = NormalizeUavDesc(*rawDesc);
            key.descLen = static_cast<uint32_t>(sizeof(norm));
            std::memcpy(key.descBytes.data(), &norm, sizeof(norm));
        }
        const auto res = store->Intern(
            key, nullptr, eagerCounter, lazyHandle, counterLazyHandle, nullptr,
            rawDesc ? &norm : nullptr, encodedStride);
        if (!res.ok) {
            return false;
        }
        outToken.magic = kCpuMirrorTokenMagic;
        outToken.kindAndGen = PackKindAndGen(kCpuMirrorKindLazyUav, res.generation);
        outToken.view.recordId = res.recordId;
        outToken.view.encodedStride = encodedStride;
        outToken.view.contentHash = res.contentHash;
        outToken.view.reserved = 0ull;
        return true;
    }

    bool InternDeferredUmaTexMirrorToken(const DeferredUmaTexMirrorDesc& deferredDesc,
                                         CpuMirrorToken& outToken) const noexcept
    {
        static_assert(sizeof(DeferredUmaTexKeyPayload) <= sizeof(MirrorViewKey::descBytes));
        outToken = {};
        CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store || deferredDesc.titleAddr == 0ull || deferredDesc.backingBytes == 0ull) {
            return false;
        }
        MirrorViewKey key{};
        key.kind = kCpuMirrorKindDeferredUmaTex;
        key.useDefaultDesc = false;
        key.primaryPtr = deferredDesc.titleAddr;
        key.counterPtr = deferredDesc.backingBytes;
        DeferredUmaTexKeyPayload payload{};
        payload.scarlettAlignment = deferredDesc.scarlettDesc.Alignment;
        payload.scarlettWidth = deferredDesc.scarlettDesc.Width;
        payload.createFmt = static_cast<uint32_t>(deferredDesc.createFmt);
        payload.viewFmt = static_cast<uint32_t>(deferredDesc.viewFmt);
        payload.expectedDim = static_cast<uint32_t>(deferredDesc.expectedDim);
        payload.viewDim = static_cast<uint32_t>(deferredDesc.viewDim);
        payload.width = deferredDesc.width;
        payload.height = deferredDesc.height;
        payload.mostDetailedMip = deferredDesc.mostDetailedMip;
        payload.srvMipLevels = deferredDesc.srvMipLevels;
        payload.minResidentMip = deferredDesc.minResidentMip;
        const float normLod = (deferredDesc.minLodClamp == 0.0f) ? 0.0f : deferredDesc.minLodClamp;
        std::memcpy(&payload.minLodClampBits, &normLod, sizeof(payload.minLodClampBits));
        payload.shader4ComponentMapping = deferredDesc.shader4ComponentMapping;
        payload.scarlettDim = static_cast<uint32_t>(deferredDesc.scarlettDesc.Dimension);
        payload.scarlettHeight = deferredDesc.scarlettDesc.Height;
        payload.scarlettFormat = static_cast<uint32_t>(deferredDesc.scarlettDesc.Format);
        payload.scarlettSampleCount = deferredDesc.scarlettDesc.SampleDesc.Count;
        payload.scarlettSampleQuality = deferredDesc.scarlettDesc.SampleDesc.Quality;
        payload.scarlettLayout = static_cast<uint32_t>(deferredDesc.scarlettDesc.Layout);
        payload.scarlettFlags = static_cast<uint32_t>(deferredDesc.scarlettDesc.Flags);
        payload.depthOrArray = deferredDesc.depthOrArray;
        payload.mipLevels = deferredDesc.mipLevels;
        payload.scarlettDepthOrArray = deferredDesc.scarlettDesc.DepthOrArraySize;
        payload.scarlettMipLevels = deferredDesc.scarlettDesc.MipLevels;
        key.descLen = static_cast<uint32_t>(sizeof(payload));
        std::memcpy(key.descBytes.data(), &payload, sizeof(payload));
        const auto res = store->Intern(
            key, nullptr, nullptr, {}, {}, nullptr, nullptr, 0u, &deferredDesc);
        if (!res.ok) {
            return false;
        }
        outToken.magic = kCpuMirrorTokenMagic;
        outToken.kindAndGen = PackKindAndGen(kCpuMirrorKindDeferredUmaTex, res.generation);
        outToken.view.recordId = res.recordId;
        outToken.view.encodedStride = 0u;
        outToken.view.contentHash = res.contentHash;
        outToken.view.reserved = 0ull;
        return true;
    }

    HRESULT WriteConstantBufferViewImpl(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                        D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                        D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
                                        void* outDescBytes,
                                        UINT outDescMaxBytes,
                                        UINT* outDescBytesLen,
                                        bool* outMirrored,
                                        UINT64 cbvTitleAddr,
                                        UINT cbvTitleSize)
    {
        BridgeSharedLockGuard lock(*this);
        const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        if (!span.heap) {
            return E_INVALIDARG;
        }
        if (!CanMirror(span)) {
            return E_ACCESSDENIED;
        }
        ClearPendingRawSlot(*span.heap, span.index);
        if (span.heap->HasMetaBit(span.index)) {
            span.heap->InvalidateWriteMemo(span.index);
            std::unique_lock heapLock(span.heap->heapMutex_);
            if (!span.heap->uavShadowSlots_.empty() &&
                span.heap->EraseUavShadowLocked(span.index)) {
                span.heap->uavShadowCount_.store(
                    static_cast<uint32_t>(span.heap->uavShadowSlots_.size()), std::memory_order_release);
            }
            if (!span.heap->lazyUavSlots_.empty() &&
                span.heap->lazyUavSlots_.erase(span.index) != 0u) {
                span.heap->lazyUavCount_.store(
                    static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
            }
            if (!span.heap->lazySrvSlots_.empty() &&
                span.heap->lazySrvSlots_.erase(span.index) != 0u) {
                span.heap->lazySrvCount_.store(
                    static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
            }
            span.heap->ClearMetaBit(span.index);
        }
        std::unique_lock<std::recursive_mutex> viewLock;
        if (span.heap->viewStripes_) {
            viewLock = std::unique_lock(span.heap->ViewStripe(span.index).mutex);
            (void)ResetNativeViewLocked(*span.heap, span.index);
            span.heap->SetEncodedStride(span.index, 0u);
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
        device_->CreateConstantBufferView(desc, nativeSlot);
        if (span.heap->HasRawTwinStaging()) {
            WriteRawTwinCbvToHandles(
                *span.heap, desc, span.heap->RawTwinStagingCpuAt(span.index), {});
        }
        bool published = false;
        if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && span.heap->mirrorXboxCpu_) {
            if (desc != nullptr && desc->BufferLocation != 0ull) {
                const CpuMirrorToken cbvTok = BuildCbvMirrorToken(*desc, cbvTitleAddr, cbvTitleSize);
                published = Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored, &cbvTok, false);
            } else {
                published = Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored, nullptr, true);
            }
        } else {
            published = Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored);
        }
        if (!published) {
            return E_ACCESSDENIED;
        }
        if (outNativeCpu) {
            *outNativeCpu = nativeSlot;
        }
        return S_OK;
    }

    bool MaterializeCpuMirrorTokenIntoSlot(const CpuMirrorToken& tok,
                                           D3D12_CPU_DESCRIPTOR_HANDLE dstVis,
                                           D3D12_CPU_DESCRIPTOR_HANDLE dstStaging,
                                           ComPtr<ID3D12Resource>& outRetainedRes,
                                           ComPtr<ID3D12Resource>& outRetainedCounter,
                                           uint32_t& outEncodedStride,
                                           UavShadowEntry* outShadowEntry = nullptr,
                                           D3D12_SHADER_RESOURCE_VIEW_DESC* outSrvDesc = nullptr,
                                           bool halfViewOverride = false,
                                           const Heap* rawTwinHeap = nullptr,
                                           D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis = {},
                                           D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging = {},
                                           ComPtr<ID3D12Resource>* outExtraShadowRes = nullptr) const noexcept
    {
        outRetainedRes.Reset();
        outRetainedCounter.Reset();
        outEncodedStride = 0u;
        if (outExtraShadowRes) {
            outExtraShadowRes->Reset();
        }
        const bool writeRawTwin = (rawTwinHeap != nullptr) && (dstRawVis.ptr != 0u || dstRawStaging.ptr != 0u);
        if (outShadowEntry) {
            *outShadowEntry = {};
        }
        if (outSrvDesc) {
            *outSrvDesc = {};
        }
        if (tok.magic != kCpuMirrorTokenMagic) {
            return false;
        }
        CpuMirrorToken effectiveTok = tok;
        if (IsPendingRawToken(tok)) {
            CpuMirrorToken resolved{};
            if (!ResolvePendingRawToken(tok, true, resolved, nullptr)) {
                return false;
            }
            effectiveTok = resolved;
            if (effectiveTok.magic != kCpuMirrorTokenMagic) {
                return false;
            }
        }
        const uint8_t kind = UnpackKind(effectiveTok.kindAndGen);
        const uint32_t gen = UnpackGen(effectiveTok.kindAndGen);
        if (gen == 0u) {
            return false;
        }
        if (kind == kCpuMirrorKindCbv) {
            D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{effectiveTok.cbv.gpuVa, effectiveTok.cbv.alignedSize};
            if (gen != CbvTokenCheck(effectiveTok) ||
                (!IsValidCbvDesc(cbvDesc) && !IsStageableUnalignedCbvDesc(cbvDesc))) {
                return false;
            }
            bool restaged = false;
            if (cbvRestageFn_.load(std::memory_order_acquire) != nullptr &&
                effectiveTok.cbv.titleAddr != 0ull && effectiveTok.cbv.titleSize != 0u) {
                CbvRestageFn fn = nullptr;
                void* ctx = nullptr;
                {
                    std::shared_lock cbvLock(cbvRestageLock_);
                    fn = cbvRestageFn_.load(std::memory_order_relaxed);
                    ctx = cbvRestageCtx_;
                }
                if (fn) {
                    D3D12_CONSTANT_BUFFER_VIEW_DESC refreshed{};
                    if (FAILED(fn(ctx, effectiveTok.cbv.titleAddr, effectiveTok.cbv.titleSize, refreshed)) ||
                        !IsValidCbvDesc(refreshed)) {
                        return false;
                    }
                    cbvDesc = refreshed;
                    restaged = true;
                }
            }
            if (!restaged && !IsValidCbvDesc(cbvDesc)) {
                const UINT64 srcAddr =
                    (effectiveTok.cbv.titleAddr != 0ull) ? effectiveTok.cbv.titleAddr : cbvDesc.BufferLocation;
                const UINT srcSize =
                    (effectiveTok.cbv.titleSize != 0u) ? effectiveTok.cbv.titleSize : cbvDesc.SizeInBytes;
                D3D12_CONSTANT_BUFFER_VIEW_DESC staged{};
                ComPtr<ID3D12Resource> scratchRes;
                if (!StageUnalignedCbvToScratch(srcAddr, srcSize, staged, &scratchRes)) {
                    return false;
                }
                cbvDesc = staged;
                outRetainedRes = std::move(scratchRes);
            }
            if (dstStaging.ptr != 0u) {
                device_->CreateConstantBufferView(&cbvDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateConstantBufferView(&cbvDesc, dstVis);
            }
            if (writeRawTwin) {
                WriteRawTwinCbvToHandles(*rawTwinHeap, &cbvDesc, dstRawStaging, dstRawVis);
            }
            cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }
        CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store) {
            return false;
        }
        const std::shared_ptr<const MirrorViewRecord> rec = store->Lookup(effectiveTok.view.recordId, gen);
        if (!rec || rec->kind != kind) {
            return false;
        }
        if (kind == kCpuMirrorKindSrv) {
            const D3D12_SHADER_RESOURCE_VIEW_DESC* srvDesc = rec->useDefaultDesc ? nullptr : &rec->srv;
            D3D12_SHADER_RESOURCE_VIEW_DESC halfTwinSrv{};
            HalfViewReinterpretInfo halfInfo{};
            bool reinterpretedHalf = false;
            if (halfViewOverride && srvDesc != nullptr) {
                halfTwinSrv = *srvDesc;
                reinterpretedHalf = TryReinterpretBufferSrvForHalfView(halfTwinSrv, &halfInfo);
                if (reinterpretedHalf) {
                    srvDesc = &halfTwinSrv;
                }
            }
            if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                device_->CreateShaderResourceView(rec->resource.Get(), srvDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateShaderResourceView(rec->resource.Get(), srvDesc, dstVis);
            }
            if (writeRawTwin) {
                WriteRawTwinSrvToHandles(
                    *rawTwinHeap, rec->resource.Get(), srvDesc,
                    reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                    dstRawVis, outExtraShadowRes, outShadowEntry);
            }
            if (outShadowEntry && rec->uavShadow.shadowResource) {
                *outShadowEntry = rec->uavShadow;
            }
            if (outSrvDesc && srvDesc) {
                *outSrvDesc = *srvDesc;
            }
            outRetainedRes = rec->resource;
            outEncodedStride = reinterpretedHalf ? halfInfo.encodedStride : rec->encodedStride;
            cpuMirrorStats_.srvMirrored.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }
        if (kind == kCpuMirrorKindUav) {
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* uavDesc = rec->useDefaultDesc ? nullptr : &rec->uav;
            D3D12_UNORDERED_ACCESS_VIEW_DESC halfTwinUav{};
            HalfViewReinterpretInfo halfInfo{};
            bool reinterpretedHalf = false;
            if (halfViewOverride && uavDesc != nullptr) {
                halfTwinUav = *uavDesc;
                reinterpretedHalf = TryReinterpretBufferUavForHalfView(halfTwinUav, &halfInfo);
                if (reinterpretedHalf) {
                    uavDesc = &halfTwinUav;
                }
            }
            if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                device_->CreateUnorderedAccessView(rec->resource.Get(), rec->counter.Get(), uavDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateUnorderedAccessView(rec->resource.Get(), rec->counter.Get(), uavDesc, dstVis);
            }
            if (writeRawTwin) {
                WriteRawTwinUavToHandles(
                    *rawTwinHeap, rec->resource.Get(), uavDesc,
                    reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                    dstRawVis, outExtraShadowRes, outShadowEntry);
            }
            GpuWrittenResourceTracker::Instance().MarkUavWritten(rec->resource.Get(), uavDesc);
            if (outShadowEntry && rec->uavShadow.shadowResource) {
                *outShadowEntry = rec->uavShadow;
            }
            outRetainedRes = rec->resource;
            outRetainedCounter = rec->counter;
            outEncodedStride = reinterpretedHalf ? halfInfo.encodedStride : rec->encodedStride;
            cpuMirrorStats_.uavMirrored.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }
        if (kind == kCpuMirrorKindLazySrv) {
            if (!rec->lazyHandle) {
                return false;
            }
            ComPtr<ScarlettResource> sr = rec->lazyHandle->AcquireStrong();
            if (!sr) {
                return false;
            }
            ID3D12Resource* nativeRes = sr->NativeResourceIfMaterialized();
            if (!nativeRes) {
                nativeRes = sr->EnsureNative();
            }
            if (!nativeRes) {
                return false;
            }
            if (rec->resolvedLazySrvState.load(std::memory_order_acquire) == 2u &&
                rec->resolvedLazySrvExpectedNative == nativeRes &&
                !rec->resolvedLazySrvNeedsUnalignedShadow) {
                const D3D12_SHADER_RESOURCE_VIEW_DESC* cachedDesc =
                    rec->resolvedLazySrvUseDefault ? nullptr : &rec->resolvedLazySrvDesc;
                D3D12_SHADER_RESOURCE_VIEW_DESC halfTwinSrv{};
                HalfViewReinterpretInfo halfInfo{};
                bool reinterpretedHalf = false;
                if (halfViewOverride && cachedDesc != nullptr) {
                    halfTwinSrv = *cachedDesc;
                    reinterpretedHalf = TryReinterpretBufferSrvForHalfView(halfTwinSrv, &halfInfo);
                    if (reinterpretedHalf) {
                        cachedDesc = &halfTwinSrv;
                    }
                }
                if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                    device_->CreateShaderResourceView(nativeRes, cachedDesc, dstStaging);
                    device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                } else {
                    device_->CreateShaderResourceView(nativeRes, cachedDesc, dstVis);
                }
                if (writeRawTwin) {
                    WriteRawTwinSrvToHandles(
                        *rawTwinHeap, nativeRes, cachedDesc,
                        reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                        dstRawVis, outExtraShadowRes, outShadowEntry);
                }
                if (outSrvDesc && cachedDesc) {
                    *outSrvDesc = *cachedDesc;
                }
                outRetainedRes = nativeRes;
                outEncodedStride =
                    reinterpretedHalf ? halfInfo.encodedStride : rec->resolvedLazySrvEncodedStride;
                cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
                return true;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
            ScarlettViewReconcileResult srvDiag{};
            const D3D12_SHADER_RESOURCE_VIEW_DESC* effDesc = ReconcileDesktopSrvDesc(
                *device_.Get(), sr.Get(), rec->useDefaultDesc ? nullptr : &rec->srv,
                reconciled, DXGI_FORMAT_UNKNOWN, &srvDiag);
            if (srvDiag.descReadFailed || srvDiag.unsupportedOnDevice) {
                return false;
            }
            UINT encodedStride = ViewStride(effDesc);
            HalfViewReinterpretInfo halfInfo{};
            bool reinterpretedHalf = false;
            if (halfViewOverride && effDesc != nullptr) {
                if (effDesc != &reconciled) {
                    reconciled = *effDesc;
                }
                reinterpretedHalf = TryReinterpretBufferSrvForHalfView(reconciled, &halfInfo);
                if (reinterpretedHalf) {
                    effDesc = &reconciled;
                    encodedStride = halfInfo.encodedStride;
                }
            }
            ID3D12Resource* boundRes = nativeRes;
            ComPtr<ID3D12Resource> unalignedShadowRes;
            bool usedUnalignedShadow = false;
            if (effDesc != nullptr) {
                if (effDesc != &reconciled) {
                    reconciled = *effDesc;
                }
                if (TryConvertStructuredBufferSrvToRaw(reconciled)) {
                    effDesc = &reconciled;
                } else {
                    UINT64 startBytes = 0ull;
                    UINT64 spanBytes = 0ull;
                    bool needsShadow = false;
                    if (TryComputeRawBufferSrvRange(reconciled, startBytes, spanBytes, needsShadow) &&
                        needsShadow &&
                        GetOrCreateUnalignedRawBufferShadow(
                            nativeRes, startBytes, spanBytes, false, unalignedShadowRes)) {
                        if (outShadowEntry) {
                            *outShadowEntry = BuildBufferRangeShadowEntry(
                                unalignedShadowRes, nativeRes, startBytes, spanBytes, true);
                        }
                        reconciled = MakeOffsetZeroRawSrvDesc(spanBytes, reconciled.Shader4ComponentMapping);
                        boundRes = unalignedShadowRes.Get();
                        effDesc = &reconciled;
                        usedUnalignedShadow = true;
                    }
                }
            }
            if (!usedUnalignedShadow && !reinterpretedHalf &&
                rec->resolvedLazySrvState.load(std::memory_order_relaxed) == 0u) {
                uint8_t expected = 0u;
                if (rec->resolvedLazySrvState.compare_exchange_strong(
                        expected, 1u, std::memory_order_acq_rel)) {
                    rec->resolvedLazySrvExpectedNative = nativeRes;
                    rec->resolvedLazySrvUseDefault = (effDesc == nullptr);
                    if (effDesc != nullptr) {
                        rec->resolvedLazySrvDesc = *effDesc;
                    }
                    rec->resolvedLazySrvNeedsUnalignedShadow = false;
                    rec->resolvedLazySrvEncodedStride = encodedStride;
                    rec->resolvedLazySrvState.store(2u, std::memory_order_release);
                }
            }
            if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                device_->CreateShaderResourceView(boundRes, effDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateShaderResourceView(boundRes, effDesc, dstVis);
            }
            if (writeRawTwin) {
                WriteRawTwinSrvToHandles(
                    *rawTwinHeap, boundRes, effDesc,
                    reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                    dstRawVis, outExtraShadowRes, outShadowEntry);
            }
            if (outSrvDesc && effDesc) {
                *outSrvDesc = *effDesc;
            }
            outRetainedRes = boundRes;
            outEncodedStride = encodedStride;
            cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }
        if (kind == kCpuMirrorKindLazyUav) {
            if (!rec->lazyHandle) {
                return false;
            }
            ComPtr<ScarlettResource> sr = rec->lazyHandle->AcquireStrong();
            if (!sr) {
                return false;
            }
            ID3D12Resource* nativeRes = sr->NativeResourceIfMaterialized();
            if (!nativeRes) {
                nativeRes = sr->EnsureNative();
            }
            if (!nativeRes) {
                return false;
            }
            ComPtr<ScarlettResource> counterSr;
            ID3D12Resource* counterNative = rec->counter.Get();
            if (rec->counterLazyHandle) {
                counterSr = rec->counterLazyHandle->AcquireStrong();
                if (!counterSr) {
                    return false;
                }
                counterNative = counterSr->NativeResourceIfMaterialized();
                if (!counterNative) {
                    counterNative = counterSr->EnsureNative();
                }
                if (!counterNative) {
                    return false;
                }
            } else if (counterNative) {
                counterNative = ScarlettResource::Unwrap(counterNative);
            }
            D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
            ScarlettViewReconcileResult uavDiag{};
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* effDesc = ReconcileDesktopUavDesc(
                *device_.Get(), sr.Get(), rec->useDefaultDesc ? nullptr : &rec->uav,
                reconciled, DXGI_FORMAT_UNKNOWN, &uavDiag);
            if (uavDiag.descReadFailed) {
                return false;
            }
            const D3D12_RESOURCE_DESC resDesc = nativeRes->GetDesc();
            const bool needsShadow =
                !(resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
                uavDiag.requiresTypelessResource ||
                uavDiag.unsupportedOnDevice ||
                resDesc.SampleDesc.Count > 1u ||
                (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                 effDesc && effDesc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
                 effDesc->Texture2DArray.ArraySize != UINT_MAX &&
                 (UINT64{effDesc->Texture2DArray.FirstArraySlice} + UINT64{effDesc->Texture2DArray.ArraySize}) >
                     resDesc.DepthOrArraySize);
            if (!needsShadow) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC clampedDesc{};
                const D3D12_UNORDERED_ACCESS_VIEW_DESC* finalDesc =
                    ClampUavDescToResource(resDesc, effDesc, clampedDesc);
                UINT encodedStride = ViewStride(finalDesc);
                HalfViewReinterpretInfo halfInfo{};
                bool reinterpretedHalf = false;
                if (halfViewOverride && finalDesc != nullptr) {
                    if (finalDesc != &clampedDesc) {
                        clampedDesc = *finalDesc;
                    }
                    reinterpretedHalf = TryReinterpretBufferUavForHalfView(clampedDesc, &halfInfo);
                    if (reinterpretedHalf) {
                        finalDesc = &clampedDesc;
                        encodedStride = halfInfo.encodedStride;
                    }
                }
                ID3D12Resource* boundRes = nativeRes;
                ComPtr<ID3D12Resource> unalignedShadowRes;
                if (counterNative == nullptr && finalDesc != nullptr) {
                    if (finalDesc != &clampedDesc) {
                        clampedDesc = *finalDesc;
                    }
                    if (TryConvertStructuredBufferUavToRaw(clampedDesc)) {
                        finalDesc = &clampedDesc;
                    } else {
                        UINT64 startBytes = 0ull;
                        UINT64 spanBytes = 0ull;
                        bool needsUnalignedShadow = false;
                        if (TryComputeRawBufferUavRange(clampedDesc, startBytes, spanBytes, needsUnalignedShadow) &&
                            needsUnalignedShadow &&
                            GetOrCreateUnalignedRawBufferShadow(
                                nativeRes, startBytes, spanBytes, true, unalignedShadowRes)) {
                            if (outShadowEntry) {
                                *outShadowEntry = BuildBufferRangeShadowEntry(
                                    unalignedShadowRes, nativeRes, startBytes, spanBytes, false);
                            }
                            clampedDesc = MakeOffsetZeroRawUavDesc(spanBytes);
                            boundRes = unalignedShadowRes.Get();
                            finalDesc = &clampedDesc;
                        }
                    }
                }
                if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                    device_->CreateUnorderedAccessView(boundRes, counterNative, finalDesc, dstStaging);
                    device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                } else {
                    device_->CreateUnorderedAccessView(boundRes, counterNative, finalDesc, dstVis);
                }
                if (writeRawTwin) {
                    WriteRawTwinUavToHandles(
                        *rawTwinHeap, boundRes, finalDesc,
                        reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                        dstRawVis, outExtraShadowRes, outShadowEntry);
                }
                GpuWrittenResourceTracker::Instance().MarkUavWritten(boundRes, finalDesc);
                outRetainedRes = boundRes;
                outRetainedCounter = counterNative;
                outEncodedStride = encodedStride;
                cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
                return true;
            }
            const DXGI_FORMAT requestedViewFmt = !rec->useDefaultDesc
                ? TranslateScarlettFormatToDesktop(rec->uav.Format, ScarlettFormatUse::UnorderedAccess)
                : DXGI_FORMAT_UNKNOWN;
            D3D12_RESOURCE_DESC shadowDesc = resDesc;
            shadowDesc.Alignment = 0;
            shadowDesc.SampleDesc = {1u, 0u};
            shadowDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                shadowDesc.Format = DXGI_FORMAT_UNKNOWN;
                shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            } else {
                shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                shadowDesc.Format = MapShadowUavResourceFormat(shadowDesc.Format, requestedViewFmt);
                if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                    effDesc && effDesc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
                    const UINT64 requestedCount = effDesc->Texture2DArray.ArraySize == UINT_MAX
                        ? 1ull
                        : (std::max)(UINT64{1u}, UINT64{effDesc->Texture2DArray.ArraySize});
                    const UINT64 slices = UINT64{effDesc->Texture2DArray.FirstArraySlice} + requestedCount;
                    if (slices > shadowDesc.DepthOrArraySize && slices <= 2048ull) {
                        shadowDesc.DepthOrArraySize = static_cast<UINT16>(slices);
                    }
                }
            }
            const D3D12_HEAP_PROPERTIES defaultHeap{
                D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0u, 0u};
            ComPtr<ID3D12Resource> shadowResource;
            const D3D12_RESOURCE_STATES shadowInitialState =
                (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                    ? D3D12_RESOURCE_STATE_COMMON
                    : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (FAILED(device_->CreateCommittedResource(
                    &defaultHeap, D3D12_HEAP_FLAG_NONE, &shadowDesc, shadowInitialState,
                    nullptr, IID_PPV_ARGS(shadowResource.GetAddressOf()))) || !shadowResource) {
                return false;
            }
            static_cast<void>(shadowResource->SetName(L"Scarlett UAV shadow"));
            D3D12_UNORDERED_ACCESS_VIEW_DESC shadowInputDesc{};
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowRawInput = rec->useDefaultDesc ? nullptr : &rec->uav;
            if (!rec->useDefaultDesc) {
                shadowInputDesc = rec->uav;
                shadowInputDesc.Format = MapShadowUavViewFormat(requestedViewFmt);
                shadowRawInput = &shadowInputDesc;
            }
            D3D12_UNORDERED_ACCESS_VIEW_DESC shadowReconciled{};
            ScarlettViewReconcileResult shadowDiag{};
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc = ReconcileDesktopUavDesc(
                *device_.Get(), shadowResource.Get(), shadowRawInput, shadowReconciled, DXGI_FORMAT_UNKNOWN, &shadowDiag);
            if (shadowDiag.descReadFailed || shadowDiag.unsupportedOnDevice) {
                return false;
            }
            D3D12_UNORDERED_ACCESS_VIEW_DESC clampedShadowDesc{};
            shadowUavDesc = ClampUavDescToResource(shadowResource->GetDesc(), shadowUavDesc, clampedShadowDesc);
            ID3D12Resource* effectiveCounter = counterNative;
            if (effectiveCounter &&
                (shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                 !shadowUavDesc || shadowUavDesc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER ||
                 shadowUavDesc->Buffer.StructureByteStride == 0u ||
                 !(effectiveCounter->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
                effectiveCounter = nullptr;
            }
            UINT encodedStride = ViewStride(shadowUavDesc);
            HalfViewReinterpretInfo halfInfo{};
            bool reinterpretedHalf = false;
            if (halfViewOverride && shadowUavDesc != nullptr) {
                if (shadowUavDesc != &clampedShadowDesc) {
                    clampedShadowDesc = *shadowUavDesc;
                }
                reinterpretedHalf = TryReinterpretBufferUavForHalfView(clampedShadowDesc, &halfInfo);
                if (reinterpretedHalf) {
                    shadowUavDesc = &clampedShadowDesc;
                    encodedStride = halfInfo.encodedStride;
                }
            }
            if (effectiveCounter == nullptr && shadowUavDesc != nullptr) {
                if (shadowUavDesc != &clampedShadowDesc) {
                    clampedShadowDesc = *shadowUavDesc;
                }
                if (TryConvertStructuredBufferUavToRaw(clampedShadowDesc)) {
                    shadowUavDesc = &clampedShadowDesc;
                }
            }
            if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                device_->CreateUnorderedAccessView(shadowResource.Get(), effectiveCounter, shadowUavDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateUnorderedAccessView(shadowResource.Get(), effectiveCounter, shadowUavDesc, dstVis);
            }
            if (writeRawTwin) {
                WriteRawTwinUavToHandles(
                    *rawTwinHeap, shadowResource.Get(), shadowUavDesc,
                    reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                    dstRawVis, outExtraShadowRes, nullptr);
            }
            if (outShadowEntry) {
                *outShadowEntry = BuildUavShadowEntry(
                    shadowResource, nativeRes, resDesc,
                    rec->useDefaultDesc ? effDesc : &rec->uav, shadowUavDesc);
            }
            outRetainedRes = std::move(shadowResource);
            outRetainedCounter = effectiveCounter;
            outEncodedStride = encodedStride;
            cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }
        if (kind == kCpuMirrorKindDeferredUmaTex) {
            if (!rec->deferredUmaTex) {
                return false;
            }
            DeferredUmaTexMaterializeFn fn = nullptr;
            void* ctx = nullptr;
            if (deferredTexMatFn_.load(std::memory_order_acquire) != nullptr) {
                std::shared_lock texLock(deferredTexMatLock_);
                fn = deferredTexMatFn_.load(std::memory_order_relaxed);
                ctx = deferredTexMatCtx_;
            }
            if (!fn) {
                return false;
            }
            ComPtr<ID3D12Resource> res;
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            if (FAILED(fn(ctx, *rec->deferredUmaTex, true, res, srvDesc)) || !res) {
                return false;
            }
            if (dstStaging.ptr != 0u) {
                device_->CreateShaderResourceView(res.Get(), &srvDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateShaderResourceView(res.Get(), &srvDesc, dstVis);
            }
            if (writeRawTwin) {
                CopyNullRawTwinToHandle(*rawTwinHeap, dstRawStaging);
                CopyNullRawTwinToHandle(*rawTwinHeap, dstRawVis);
            }
            outRetainedRes = std::move(res);
            outEncodedStride = 0u;
            cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    struct BridgeSharedLockGuard final {
        const ScarlettDescriptorBridge& owner;
        bool acquired = false;
        const ScarlettDescriptorBridge* prevOwner = nullptr;
        uint32_t prevDepth = 0u;

        explicit BridgeSharedLockGuard(const ScarlettDescriptorBridge& bridge) noexcept
            : owner(bridge)
        {
            auto& st = ThreadSharedLockState();
            prevOwner = st.owner;
            prevDepth = st.depth;
            if (st.owner == &bridge && st.depth > 0u) {
                ++st.depth;
            } else {
                bridge.mutex_.lock_shared();
                acquired = true;
                st.owner = &bridge;
                st.depth = 1u;
            }
        }

        ~BridgeSharedLockGuard() noexcept
        {
            auto& st = ThreadSharedLockState();
            if (acquired) {
                st.owner = prevOwner;
                st.depth = prevDepth;
                owner.mutex_.unlock_shared();
            } else if (st.depth > 0u) {
                --st.depth;
            }
        }

        BridgeSharedLockGuard(const BridgeSharedLockGuard&) = delete;
        BridgeSharedLockGuard& operator=(const BridgeSharedLockGuard&) = delete;

    private:
        struct State {
            const ScarlettDescriptorBridge* owner = nullptr;
            uint32_t depth = 0u;
        };
        static State& ThreadSharedLockState() noexcept
        {
            thread_local State s{};
            return s;
        }
    };

    bool PreMaterializeDeferredUmaTexToken(const CpuMirrorToken& tok,
                                           ComPtr<ID3D12Resource>& outRes,
                                           D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc,
                                           UINT64* outTitleAddr = nullptr,
                                           bool allowCreate = true) const noexcept
    {
        outRes.Reset();
        outSrvDesc = {};
        if (outTitleAddr) {
            *outTitleAddr = 0ull;
        }
        if (tok.magic != kCpuMirrorTokenMagic ||
            UnpackKind(tok.kindAndGen) != kCpuMirrorKindDeferredUmaTex) {
            return false;
        }
        const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store) {
            return false;
        }
        const auto rec = store->Lookup(tok.view.recordId, UnpackGen(tok.kindAndGen));
        if (!rec || rec->kind != kCpuMirrorKindDeferredUmaTex || !rec->deferredUmaTex) {
            return false;
        }
        if (outTitleAddr) {
            *outTitleAddr = rec->deferredUmaTex->titleAddr;
        }
        DeferredUmaTexMaterializeFn fn = nullptr;
        void* ctx = nullptr;
        if (deferredTexMatFn_.load(std::memory_order_acquire) != nullptr) {
            std::shared_lock texLock(deferredTexMatLock_);
            fn = deferredTexMatFn_.load(std::memory_order_relaxed);
            ctx = deferredTexMatCtx_;
        }
        if (!fn) {
            return false;
        }
        if (FAILED(fn(ctx, *rec->deferredUmaTex, allowCreate, outRes, outSrvDesc)) || !outRes) {
            outRes.Reset();
            return false;
        }
        return true;
    }

    bool IsRestageableCbvToken(const CpuMirrorToken& tok) const noexcept
    {
        return tok.magic == kCpuMirrorTokenMagic &&
            UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv &&
            tok.cbv.titleAddr != 0ull &&
            tok.cbv.titleSize != 0u &&
            cbvRestageFn_.load(std::memory_order_acquire) != nullptr;
    }

    bool SyncDirectMirroredSlot(Heap& heap, UINT slot, const CpuMirrorToken& tok,
                                bool allowForceCbvRestage = true,
                                uint64_t sigOverride = 0ull,
                                uint64_t pendingSeq = 0ull,
                                bool rematerializeIfUninit = false) const noexcept
    {
        if (slot >= heap.LogicalCount() || heap.type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            return false;
        }
        const bool copyVisible = (slot < heap.DirectVisibleCount());
        const uint64_t sig = (sigOverride != 0ull)
            ? sigOverride
            : ((tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull);
        const bool forceCbvRestage = allowForceCbvRestage && (sig != 0ull) && IsRestageableCbvToken(tok);
        const bool isCbvTok =
            (sig != 0ull && tok.magic == kCpuMirrorTokenMagic &&
             UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv);
        std::atomic<uint64_t>* sigs = heap.EnsureLastSyncedTokenSigs();
        if (sigs && slot < heap.lastSyncedTokenSigCount_) {
            const bool slotStillNative =
                !rematerializeIfUninit || (sig == 0ull) ||
                heap.initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative;
            if (!forceCbvRestage && slotStillNative) {
                const uint64_t curSig = sigs[slot].load(std::memory_order_acquire);
                if (curSig == sig ||
                    (isCbvTok && curSig != 0ull && curSig != ComputeFailedTokenSig(sig) &&
                     (curSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask))) {
                    return false;
                }
            }
        } else if (sig == 0ull) {
            return false;
        }
        CpuMirrorToken effectiveTok = tok;
        const uint64_t effectivePendingSeq =
            (pendingSeq != 0ull) ? pendingSeq : (IsPendingRawToken(tok) ? tok.view.reserved : 0ull);
        if (IsPendingRawToken(tok)) {
            CpuMirrorToken resolved{};
            if (ResolvePendingRawToken(tok, true, resolved, nullptr)) {
                effectiveTok = resolved;
            } else {
                effectiveTok = CpuMirrorToken{};
            }
        }
        const bool effectiveValid = (effectiveTok.magic == kCpuMirrorTokenMagic);
        // Pre-materialize deferred UMA textures AND lazy SRV/UAV resources OUTSIDE
        // heap.ViewStripe(slot).mutex so any proactive VRAM eviction callback
        // (-> ForgetMirroredResource -> PurgeNativeViewResource) never contends on
        // or re-enters the stripe lock during resource allocation.
        const uint8_t effKind = effectiveValid ? UnpackKind(effectiveTok.kindAndGen) : 0u;
        const uint32_t effGen = effectiveValid ? UnpackGen(effectiveTok.kindAndGen) : 0u;
        const bool isDeferredUmaTex = (effectiveValid && effKind == kCpuMirrorKindDeferredUmaTex);
        ComPtr<ID3D12Resource> preMatDeferredRes;
        D3D12_SHADER_RESOURCE_VIEW_DESC preMatDeferredSrv{};
        UINT64 deferredTitleAddr = 0ull;
        bool preMatDeferredOk = false;
        if (isDeferredUmaTex) {
            preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
                effectiveTok, preMatDeferredRes, preMatDeferredSrv, &deferredTitleAddr);
            if (deferredTitleAddr != 0ull) {
                TrackDeferredVaSlot(deferredTitleAddr, heap.heapId_, slot, effectivePendingSeq);
            }
        }
        ComPtr<ScarlettResource> preMatLazyKeep;
        ComPtr<ScarlettResource> preMatLazyCounterKeep;
        if (effectiveValid && effGen != 0u &&
            (effKind == kCpuMirrorKindLazySrv || effKind == kCpuMirrorKindLazyUav)) {
            if (CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
                if (const auto rec = store->Lookup(effectiveTok.view.recordId, effGen);
                    rec && rec->kind == effKind) {
                    if (rec->lazyHandle) {
                        preMatLazyKeep = rec->lazyHandle->AcquireStrong();
                        if (preMatLazyKeep && !preMatLazyKeep->NativeResourceIfMaterialized()) {
                            (void)preMatLazyKeep->EnsureNative();
                        }
                    }
                    if (effKind == kCpuMirrorKindLazyUav && rec->counterLazyHandle) {
                        preMatLazyCounterKeep = rec->counterLazyHandle->AcquireStrong();
                        if (preMatLazyCounterKeep && !preMatLazyCounterKeep->NativeResourceIfMaterialized()) {
                            (void)preMatLazyCounterKeep->EnsureNative();
                        }
                    }
                }
            }
        }
        std::shared_ptr<const NativeView> displacedView;
        bool synced = true;
        {
            std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
            if (sigs && slot < heap.lastSyncedTokenSigCount_) {
                const bool slotStillNativeLocked =
                    !rematerializeIfUninit || (sig == 0ull) ||
                    heap.initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative;
                if (!forceCbvRestage && slotStillNativeLocked) {
                    const uint64_t curSig = sigs[slot].load(std::memory_order_acquire);
                    if (curSig == sig ||
                        (isCbvTok && curSig != 0ull && curSig != ComputeFailedTokenSig(sig) &&
                         (curSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask))) {
                        return false;
                    }
                }
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVis = copyVisible
                ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))}
                : D3D12_CPU_DESCRIPTOR_HANDLE{};
            const auto clearStaleUavShadowLocked = [&]() noexcept {
                if (heap.HasMetaBit(slot) &&
                    heap.uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                    std::unique_lock heapLock(heap.heapMutex_);
                    if (!heap.uavShadowSlots_.empty() && heap.EraseUavShadowLocked(slot)) {
                        heap.uavShadowCount_.store(
                            static_cast<uint32_t>(heap.uavShadowSlots_.size()), std::memory_order_release);
                        const bool stillHasMeta =
                            (!heap.lazyUavSlots_.empty() &&
                             heap.lazyUavSlots_.find(slot) != heap.lazyUavSlots_.end()) ||
                            (!heap.lazySrvSlots_.empty() &&
                             heap.lazySrvSlots_.find(slot) != heap.lazySrvSlots_.end());
                        if (!stillHasMeta) {
                            heap.ClearMetaBit(slot);
                        }
                    }
                }
            };
            if (!effectiveValid) {
                if (heap.nullDescriptor_.ptr != 0u) {
                    device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                    if (copyVisible) {
                        device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                    }
                }
                if (heap.HasRawTwinStaging()) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                }
                if (copyVisible && heap.HasRawTwinSlot(slot)) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                }
                clearStaleUavShadowLocked();
                displacedView = ResetNativeViewLocked(heap, slot);
                heap.SetEncodedStride(slot, 0u);
                heap.initialized_[slot].store(Heap::kSlotStateUninitialized, std::memory_order_release);
                heap.StoreLastSyncedTokenSig(slot, sig);
                heap.ClearDeferredTexPending(slot);
                cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                ComPtr<ID3D12Resource> retainedRes;
                ComPtr<ID3D12Resource> retainedCounter;
                uint32_t encodedStride = 0u;
                UavShadowEntry shadowEntry{};
                D3D12_SHADER_RESOURCE_VIEW_DESC materializedSrvDesc{};
                bool materializedOk = false;
                if (isDeferredUmaTex) {
                    if (preMatDeferredOk && preMatDeferredRes) {
                        if (dstStaging.ptr != 0u) {
                            device_->CreateShaderResourceView(
                                preMatDeferredRes.Get(), &preMatDeferredSrv, dstStaging);
                            if (copyVisible) {
                                device_->CopyDescriptorsSimple(
                                    1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            }
                        } else if (copyVisible) {
                            device_->CreateShaderResourceView(
                                preMatDeferredRes.Get(), &preMatDeferredSrv, dstVis);
                        }
                        if (heap.HasRawTwinStaging()) {
                            CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                        }
                        if (copyVisible && heap.HasRawTwinSlot(slot)) {
                            CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                        }
                        retainedRes = std::move(preMatDeferredRes);
                        encodedStride = 0u;
                        cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
                        materializedOk = true;
                    }
                } else {
                    const D3D12_CPU_DESCRIPTOR_HANDLE matPrimary = copyVisible ? dstVis : dstStaging;
                    const D3D12_CPU_DESCRIPTOR_HANDLE matStaging =
                        copyVisible ? dstStaging : D3D12_CPU_DESCRIPTOR_HANDLE{};
                    const D3D12_CPU_DESCRIPTOR_HANDLE rawPrimary = copyVisible
                        ? heap.RawTwinVisibleCpuAt(slot)
                        : heap.RawTwinStagingCpuAt(slot);
                    const D3D12_CPU_DESCRIPTOR_HANDLE rawStaging =
                        copyVisible ? heap.RawTwinStagingCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
                    const Heap* rawHeap =
                        (rawPrimary.ptr != 0u || rawStaging.ptr != 0u) ? &heap : nullptr;
                    if (matPrimary.ptr != 0u) {
                        materializedOk = MaterializeCpuMirrorTokenIntoSlot(
                            effectiveTok, matPrimary, matStaging,
                            retainedRes, retainedCounter, encodedStride, &shadowEntry,
                            &materializedSrvDesc, false, rawHeap, rawPrimary, rawStaging);
                    }
                }
                if (materializedOk) {
                    if (shadowEntry.shadowResource) {
                        std::unique_lock heapLock(heap.heapMutex_);
                        try {
                            heap.SetUavShadowLocked(slot, std::move(shadowEntry));
                            heap.SetMetaBit(slot);
                        } catch (const std::bad_alloc&) {
                        }
                    } else {
                        clearStaleUavShadowLocked();
                    }
                    if (retainedRes || retainedCounter) {
                        try {
                            auto view = std::make_shared<NativeView>();
                            view->resource = std::move(retainedRes);
                            view->counter = std::move(retainedCounter);
                            const uint8_t kind = UnpackKind(effectiveTok.kindAndGen);
                            view->unordered = (kind == kCpuMirrorKindUav || kind == kCpuMirrorKindLazyUav);
                            if (!view->unordered) {
                                view->srv = isDeferredUmaTex ? preMatDeferredSrv : materializedSrvDesc;
                            }
                            view->key = 0ull;
                            displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                            heap.SetDirty(slot, false);
                            heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                        } catch (const std::bad_alloc&) {
                            displacedView = ForceEraseNativeViewLocked(heap, slot);
                        }
                    } else {
                        displacedView = ResetNativeViewLocked(heap, slot);
                    }
                    heap.SetEncodedStride(slot, encodedStride);
                    if (encodedStride != 0u && heap.liveStrideMapped_.load(std::memory_order_acquire) == nullptr) {
                        (void)heap.AcquireLiveStrideBuffer(device_.Get());
                    }
                    heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                    heap.StoreLastSyncedTokenSig(slot, sig, forceCbvRestage);
                    heap.ClearDeferredTexPending(slot);
                } else {
                    if (heap.nullDescriptor_.ptr != 0u) {
                        device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                        if (copyVisible) {
                            device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                        }
                    }
                    if (heap.HasRawTwinStaging()) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                    }
                    if (copyVisible && heap.HasRawTwinSlot(slot)) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                    }
                    clearStaleUavShadowLocked();
                    displacedView = ResetNativeViewLocked(heap, slot);
                    heap.SetEncodedStride(slot, 0u);
                    heap.initialized_[slot].store(Heap::kSlotStateUninitialized, std::memory_order_release);
                    heap.StoreLastSyncedTokenSig(
                        slot, forceCbvRestage ? 0ull : ComputeFailedTokenSig(sig));
                    heap.ClearDeferredTexPending(slot);
                    cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        }
        displacedView.reset();
        return synced;
    }

    ID3D12Resource* GetOrCreateLazyUavTagBuffer(UINT64& outMaxSlots) noexcept
    {
        if (ID3D12Resource* existing = lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
            outMaxSlots = lazyUavTagMaxSlots_.load(std::memory_order_relaxed);
            return existing;
        }
        std::lock_guard<std::mutex> lock(lazyUavTagMutex_);
        if (!lazyUavTagBuffer_ && device_) {
            constexpr UINT64 kReservedBytes = 16ull << 20u;
            constexpr UINT64 kFallbackBytes = 64ull << 10u;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Alignment = 0ull;
            desc.Width = kReservedBytes;
            desc.Height = 1u;
            desc.DepthOrArraySize = 1u;
            desc.MipLevels = 1u;
            desc.Format = DXGI_FORMAT_UNKNOWN;
            desc.SampleDesc = {1u, 0u};
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

            ComPtr<ID3D12Resource> created;
            UINT64 bytes = kReservedBytes;
            HRESULT hr = device_->CreateReservedResource(
                &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(created.GetAddressOf()));
            if (FAILED(hr) || !created) {
                created.Reset();
                desc.Width = kFallbackBytes;
                bytes = kFallbackBytes;
                const D3D12_HEAP_PROPERTIES defaultHeap{
                    D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                    D3D12_MEMORY_POOL_UNKNOWN, 0u, 0u};
                hr = device_->CreateCommittedResource(
                    &defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr,
                    IID_PPV_ARGS(created.GetAddressOf()));
            }
            if (SUCCEEDED(hr) && created) {
                static_cast<void>(created->SetName(L"Scarlett lazy UAV tag buffer"));
                lazyUavTagMaxSlots_.store(bytes / 4ull, std::memory_order_relaxed);
                lazyUavTagBuffer_ = std::move(created);
                lazyUavTagBufferPtr_.store(lazyUavTagBuffer_.Get(), std::memory_order_release);
            }
        }
        outMaxSlots = lazyUavTagMaxSlots_.load(std::memory_order_relaxed);
        return lazyUavTagBuffer_.Get();
    }

    // Never-evicting content-deduplicated paged store for PendingRaw descriptors.
    // Packing the 1-based contentId into the high 32 bits of PendingRaw seq guarantees
    // copied PendingRaw tokens remain resolvable even after millions of staging overwrites.
    // Uses lock-free read-side open-addressed flat dedup tables (64 shards x 4096 entries,
    // zero per-write heap allocation) backed by immutable 4096-slot paged chunks.
    class PendingRawHistoryStore final {
    public:
        static constexpr size_t kShardCount = 64u;
        static constexpr size_t kShardSlots = 4096u;
        static constexpr size_t kShardSlotMask = kShardSlots - 1u;
        static constexpr size_t kMaxProbe = 16u;
        static constexpr size_t kChunkShift = 12u;
        static constexpr size_t kChunkSize = size_t{1} << kChunkShift;
        static constexpr size_t kChunkMask = kChunkSize - 1u;
        static constexpr size_t kMaxChunks = 256u; // Up to 1,048,576 unique raw descriptors.
        static constexpr size_t kEntryStripes = 256u;

        PendingRawHistoryStore() = default;
        ~PendingRawHistoryStore() noexcept
        {
            for (auto& shard : dedupShards_) {
                delete[] shard.table.exchange(nullptr, std::memory_order_relaxed);
            }
            for (auto& chunk : chunks_) {
                delete[] chunk.exchange(nullptr, std::memory_order_relaxed);
            }
        }
        PendingRawHistoryStore(const PendingRawHistoryStore&) = delete;
        PendingRawHistoryStore& operator=(const PendingRawHistoryStore&) = delete;

        uint32_t InternContent(bool isUav, const void* resBytes, uint8_t resLen,
                               const void* viewBytes, uint8_t viewLen,
                               uint64_t precomputedHash = 0ull) noexcept
        {
            if (!resBytes || !viewBytes || resLen == 0u || resLen > 56u ||
                viewLen == 0u || viewLen > 64u) {
                return 0u;
            }
            const uint8_t uavFlag = isUav ? 1u : 0u;
            const uint64_t h = (precomputedHash != 0ull)
                ? precomputedHash
                : HashPendingRawBytes(isUav, resBytes, resLen, viewBytes, viewLen);
            const uint64_t tag = (h != 0ull) ? h : 1ull;
            DedupShard& shard = dedupShards_[static_cast<size_t>(h) & (kShardCount - 1u)];
            const size_t bucket = static_cast<size_t>(h >> 6u) & kShardSlotMask;

            // Lock-free fast path: probe flat open-addressed shard table.
            // Raw descriptor bytes in chunks_ are write-once immutable before publication.
            if (const DedupEntry* tbl = shard.table.load(std::memory_order_acquire)) {
                for (size_t p = 0u; p < kMaxProbe; ++p) {
                    const DedupEntry& entry = tbl[(bucket + p) & kShardSlotMask];
                    const uint64_t entryTag = entry.tag.load(std::memory_order_acquire);
                    if (entryTag == 0ull) {
                        break;
                    }
                    if (entryTag == tag) {
                        const uint32_t id = entry.contentId.load(std::memory_order_acquire);
                        if (id != 0u &&
                            MatchesContentId(id, uavFlag, resBytes, resLen, viewBytes, viewLen)) {
                            return id;
                        }
                    }
                }
            }

            std::unique_lock wlock(shard.lock);
            DedupEntry* tbl = shard.table.load(std::memory_order_relaxed);
            if (!tbl) {
                tbl = new (std::nothrow) DedupEntry[kShardSlots]{};
                if (!tbl) {
                    return 0u;
                }
                shard.table.store(tbl, std::memory_order_release);
            }
            size_t emptyProbe = kMaxProbe;
            for (size_t p = 0u; p < kMaxProbe; ++p) {
                const DedupEntry& entry = tbl[(bucket + p) & kShardSlotMask];
                const uint64_t entryTag = entry.tag.load(std::memory_order_relaxed);
                if (entryTag == 0ull) {
                    emptyProbe = p;
                    break;
                }
                if (entryTag == tag) {
                    const uint32_t id = entry.contentId.load(std::memory_order_relaxed);
                    if (id != 0u &&
                        MatchesContentId(id, uavFlag, resBytes, resLen, viewBytes, viewLen)) {
                        return id;
                    }
                }
            }
            const uint32_t newId = nextContentId_.fetch_add(1u, std::memory_order_relaxed);
            const size_t idx = static_cast<size_t>(newId - 1u);
            const size_t chunkIdx = idx >> kChunkShift;
            if (newId == 0u || chunkIdx >= kMaxChunks) {
                return 0u;
            }
            Heap::PendingRawSlot* chunk = EnsureChunk(chunkIdx);
            if (!chunk) {
                return 0u;
            }
            Heap::PendingRawSlot& dst = chunk[idx & kChunkMask];
            // newId is private until published below via release stores.
            std::memcpy(dst.resBytes, resBytes, resLen);
            if (resLen < sizeof(dst.resBytes)) {
                std::memset(dst.resBytes + resLen, 0, sizeof(dst.resBytes) - resLen);
            }
            std::memcpy(dst.viewBytes, viewBytes, viewLen);
            if (viewLen < sizeof(dst.viewBytes)) {
                std::memset(dst.viewBytes + viewLen, 0, sizeof(dst.viewBytes) - viewLen);
            }
            dst.resLen = resLen;
            dst.viewLen = viewLen;
            dst.isUav = uavFlag;
            dst.state = Heap::kPendingStatePending;
            dst.reserved = 0u;
            dst.seq = uint64_t{newId} << 32u;
            dst.cachedMirrorToken = CpuMirrorToken{};

            const size_t insertOffset = (emptyProbe < kMaxProbe)
                ? emptyProbe
                : (static_cast<size_t>(shard.evictCursor++) & (kMaxProbe - 1u));
            DedupEntry& target = tbl[(bucket + insertOffset) & kShardSlotMask];
            target.contentId.store(newId, std::memory_order_release);
            target.tag.store(tag, std::memory_order_release);
            return newId;
        }

        void Insert(const Heap::PendingRawSlot& slot) noexcept
        {
            if (slot.seq == 0ull || slot.state == Heap::kPendingStateEmpty) {
                return;
            }
            if (slot.state == Heap::kPendingStateMaterializedOk) {
                UpdateMaterialized(slot.seq, true, slot.cachedMirrorToken, 0u);
            }
        }

        bool Lookup(uint64_t seq, Heap::PendingRawSlot& outSlot) const noexcept
        {
            const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
            if (contentId == 0u) {
                return false;
            }
            const size_t idx = static_cast<size_t>(contentId - 1u);
            const size_t chunkIdx = idx >> kChunkShift;
            if (chunkIdx >= kMaxChunks) {
                return false;
            }
            const Heap::PendingRawSlot* chunk = chunks_[chunkIdx].load(std::memory_order_acquire);
            if (!chunk) {
                return false;
            }
            std::shared_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
            const Heap::PendingRawSlot& src = chunk[idx & kChunkMask];
            if (src.state == Heap::kPendingStateEmpty) {
                return false;
            }
            outSlot = src;
            return true;
        }

        bool TryLookupMaterializedToken(uint64_t seq, CpuMirrorToken& outToken) const noexcept
        {
            outToken = {};
            const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
            if (contentId == 0u) {
                return false;
            }
            const size_t idx = static_cast<size_t>(contentId - 1u);
            const size_t chunkIdx = idx >> kChunkShift;
            if (chunkIdx >= kMaxChunks) {
                return false;
            }
            const Heap::PendingRawSlot* chunk = chunks_[chunkIdx].load(std::memory_order_acquire);
            if (!chunk) {
                return false;
            }
            std::shared_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
            const Heap::PendingRawSlot& src = chunk[idx & kChunkMask];
            if (src.state != Heap::kPendingStateMaterializedOk) {
                return false;
            }
            outToken = src.cachedMirrorToken;
            return outToken.magic == kCpuMirrorTokenMagic;
        }

        bool TryLookupMaterializedState(uint64_t seq, uint32_t curTopoEpochLow,
                                        uint8_t& outState, CpuMirrorToken& outToken) const noexcept
        {
            outState = Heap::kPendingStatePending;
            outToken = {};
            const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
            if (contentId == 0u) {
                return false;
            }
            const size_t idx = static_cast<size_t>(contentId - 1u);
            const size_t chunkIdx = idx >> kChunkShift;
            if (chunkIdx >= kMaxChunks) {
                return false;
            }
            const Heap::PendingRawSlot* chunk = chunks_[chunkIdx].load(std::memory_order_acquire);
            if (!chunk) {
                return false;
            }
            std::shared_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
            const Heap::PendingRawSlot& src = chunk[idx & kChunkMask];
            if (src.state == Heap::kPendingStateMaterializedOk &&
                src.cachedMirrorToken.magic == kCpuMirrorTokenMagic) {
                outState = Heap::kPendingStateMaterializedOk;
                outToken = src.cachedMirrorToken;
                return true;
            }
            if (src.state == Heap::kPendingStateMaterializedNull &&
                src.reserved == curTopoEpochLow) {
                outState = Heap::kPendingStateMaterializedNull;
                return true;
            }
            return false;
        }

        void UpdateMaterialized(uint64_t seq, bool ok, const CpuMirrorToken& realToken,
                                uint32_t failedEpoch = 0u) noexcept
        {
            const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
            if (contentId == 0u) {
                return;
            }
            const size_t idx = static_cast<size_t>(contentId - 1u);
            const size_t chunkIdx = idx >> kChunkShift;
            if (chunkIdx >= kMaxChunks) {
                return;
            }
            Heap::PendingRawSlot* chunk = chunks_[chunkIdx].load(std::memory_order_acquire);
            if (!chunk) {
                return;
            }
            std::unique_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
            Heap::PendingRawSlot& dst = chunk[idx & kChunkMask];
            dst.cachedMirrorToken = realToken;
            dst.reserved = ok ? 0u : failedEpoch;
            dst.state = ok ? Heap::kPendingStateMaterializedOk
                           : Heap::kPendingStateMaterializedNull;
        }

        bool ResetToPending(uint64_t seq) noexcept
        {
            const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
            if (contentId == 0u) {
                return false;
            }
            const size_t idx = static_cast<size_t>(contentId - 1u);
            const size_t chunkIdx = idx >> kChunkShift;
            if (chunkIdx >= kMaxChunks) {
                return false;
            }
            Heap::PendingRawSlot* chunk = chunks_[chunkIdx].load(std::memory_order_acquire);
            if (!chunk) {
                return false;
            }
            std::unique_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
            Heap::PendingRawSlot& dst = chunk[idx & kChunkMask];
            if (dst.state == Heap::kPendingStateEmpty) {
                return false;
            }
            dst.cachedMirrorToken = CpuMirrorToken{};
            dst.reserved = 0u;
            dst.state = Heap::kPendingStatePending;
            return true;
        }

    private:
        struct DedupEntry {
            std::atomic<uint64_t> tag{0ull};
            std::atomic<uint32_t> contentId{0u};
            uint32_t pad = 0u;
        };
        static_assert(sizeof(DedupEntry) == 16u, "DedupEntry must be 16 bytes");

        struct DedupShard {
            mutable descriptor_bridge_detail::SrwLock lock{};
            std::atomic<DedupEntry*> table{nullptr};
            uint32_t evictCursor = 0u;
            uint32_t pad0_ = 0u;
            uint8_t pad_[64u - sizeof(descriptor_bridge_detail::SrwLock) -
                         sizeof(std::atomic<DedupEntry*>) - 8u]{};
        };
        static_assert(sizeof(DedupShard) == 64u, "DedupShard must span one cache line");

        struct EntryStripe {
            mutable descriptor_bridge_detail::SrwLock lock{};
        };

        bool MatchesContentId(uint32_t id, uint8_t uavFlag,
                              const void* resBytes, uint8_t resLen,
                              const void* viewBytes, uint8_t viewLen) const noexcept
        {
            const size_t idx = static_cast<size_t>(id - 1u);
            const size_t chunkIdx = idx >> kChunkShift;
            if (chunkIdx >= kMaxChunks) {
                return false;
            }
            const Heap::PendingRawSlot* chunk = chunks_[chunkIdx].load(std::memory_order_acquire);
            if (!chunk) {
                return false;
            }
            const Heap::PendingRawSlot& src = chunk[idx & kChunkMask];
            return src.isUav == uavFlag &&
                   src.resLen == resLen &&
                   src.viewLen == viewLen &&
                   std::memcmp(src.resBytes, resBytes, resLen) == 0 &&
                   std::memcmp(src.viewBytes, viewBytes, viewLen) == 0;
        }

        Heap::PendingRawSlot* EnsureChunk(size_t chunkIdx) noexcept
        {
            Heap::PendingRawSlot* existing = chunks_[chunkIdx].load(std::memory_order_acquire);
            if (existing) {
                return existing;
            }
            std::lock_guard<std::mutex> lock(chunkAllocMutex_);
            existing = chunks_[chunkIdx].load(std::memory_order_relaxed);
            if (existing) {
                return existing;
            }
            auto* created = new (std::nothrow) Heap::PendingRawSlot[kChunkSize]{};
            if (!created) {
                return nullptr;
            }
            chunks_[chunkIdx].store(created, std::memory_order_release);
            return created;
        }

        std::atomic<uint32_t> nextContentId_{1u};
        uint8_t nextContentIdPad_[60]{};
        std::mutex chunkAllocMutex_;
        std::array<std::atomic<Heap::PendingRawSlot*>, kMaxChunks> chunks_{};
        std::array<DedupShard, kShardCount> dedupShards_{};
        std::array<EntryStripe, kEntryStripes> entryStripes_{};
    };

    class UnalignedRawBufferShadowPool final {
    public:
        static constexpr UINT64 kMaxSingleBytes = 16ull * 1024ull * 1024ull;
        static constexpr UINT64 kMaxTotalBytes = 128ull * 1024ull * 1024ull;
        static constexpr size_t kMaxEntries = 512u;

        bool GetOrCreate(ID3D12Device* device,
                         ID3D12Resource* srcRes,
                         UINT64 startBytes,
                         UINT64 spanBytes,
                         bool allowUav,
                         ComPtr<ID3D12Resource>& outShadow) noexcept
        {
            outShadow.Reset();
            if (!device || !srcRes || spanBytes == 0ull || spanBytes > kMaxSingleBytes) {
                return false;
            }
            const UINT64 alignedBytes = (spanBytes + 255ull) & ~255ull;
            if (alignedBytes == 0ull || alignedBytes > kMaxSingleBytes) {
                return false;
            }
            const Key key{srcRes, startBytes, alignedBytes, allowUav ? 1u : 0u};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto it = entries_.find(key);
                if (it != entries_.end() && it->second.shadow) {
                    it->second.lastUse = ++clock_;
                    outShadow = it->second.shadow;
                    return true;
                }
            }
            D3D12_HEAP_PROPERTIES heapProps{};
            heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Alignment = 0ull;
            desc.Width = alignedBytes;
            desc.Height = 1u;
            desc.DepthOrArraySize = 1u;
            desc.MipLevels = 1u;
            desc.Format = DXGI_FORMAT_UNKNOWN;
            desc.SampleDesc = {1u, 0u};
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            // Always set ALLOW_UNORDERED_ACCESS so existing buffer-shadow callers
            // transitioning COMMON <-> UNORDERED_ACCESS stay valid on D3D12.
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            (void)allowUav;
            ComPtr<ID3D12Resource> created;
            if (FAILED(device->CreateCommittedResource(
                    &heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                    nullptr, IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
                return false;
            }
            static_cast<void>(created->SetName(
                allowUav ? L"Scarlett unaligned raw UAV shadow" : L"Scarlett unaligned raw SRV shadow"));
            std::vector<ComPtr<ID3D12Resource>> evicted;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto it = entries_.find(key);
                if (it != entries_.end() && it->second.shadow) {
                    it->second.lastUse = ++clock_;
                    outShadow = it->second.shadow;
                    return true;
                }
                while ((entries_.size() >= kMaxEntries || totalBytes_ + alignedBytes > kMaxTotalBytes) &&
                       !entries_.empty()) {
                    auto oldest = entries_.begin();
                    for (auto cur = entries_.begin(); cur != entries_.end(); ++cur) {
                        if (cur->second.lastUse < oldest->second.lastUse) {
                            oldest = cur;
                        }
                    }
                    if (totalBytes_ >= oldest->second.bytes) {
                        totalBytes_ -= oldest->second.bytes;
                    } else {
                        totalBytes_ = 0ull;
                    }
                    evicted.push_back(std::move(oldest->second.shadow));
                    entries_.erase(oldest);
                }
                try {
                    entries_.emplace(key, Entry{created, alignedBytes, ++clock_});
                    totalBytes_ += alignedBytes;
                } catch (const std::bad_alloc&) {
                }
            }
            evicted.clear();
            outShadow = std::move(created);
            return true;
        }

        void ForgetResource(ID3D12Resource* srcRes, bool allowComDeref = true) noexcept
        {
            if (!srcRes) {
                return;
            }
            ID3D12Resource* unwrapped =
                allowComDeref ? ScarlettResource::UnwrapIfMaterialized(srcRes) : nullptr;
            std::vector<ComPtr<ID3D12Resource>> dropped;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto it = entries_.begin(); it != entries_.end();) {
                    if (it->first.srcRes == srcRes ||
                        (unwrapped != nullptr && it->first.srcRes == unwrapped)) {
                        if (totalBytes_ >= it->second.bytes) {
                            totalBytes_ -= it->second.bytes;
                        } else {
                            totalBytes_ = 0ull;
                        }
                        dropped.push_back(std::move(it->second.shadow));
                        it = entries_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            dropped.clear();
        }

    private:
        struct Key {
            ID3D12Resource* srcRes = nullptr;
            UINT64 startBytes = 0ull;
            UINT64 alignedBytes = 0ull;
            uint32_t allowUav = 0u;
            bool operator==(const Key& o) const noexcept
            {
                return srcRes == o.srcRes && startBytes == o.startBytes &&
                       alignedBytes == o.alignedBytes && allowUav == o.allowUav;
            }
        };

        struct KeyHash {
            size_t operator()(const Key& k) const noexcept
            {
                uint64_t h = SplitMix64(reinterpret_cast<uintptr_t>(k.srcRes));
                h = SplitMix64(h ^ k.startBytes);
                h = SplitMix64(h ^ (k.alignedBytes ^ uint64_t{k.allowUav}));
                return static_cast<size_t>(h);
            }
        };

        struct Entry {
            ComPtr<ID3D12Resource> shadow;
            UINT64 bytes = 0ull;
            uint64_t lastUse = 0ull;
        };

        mutable std::mutex mutex_;
        std::unordered_map<Key, Entry, KeyHash> entries_;
        UINT64 totalBytes_ = 0ull;
        uint64_t clock_ = 0ull;
    };

    bool GetOrCreateUnalignedRawBufferShadow(ID3D12Resource* srcRes,
                                             UINT64 startBytes,
                                             UINT64 spanBytes,
                                             bool allowUav,
                                             ComPtr<ID3D12Resource>& outShadow) const noexcept
    {
        return unalignedRawShadows_.GetOrCreate(device_.Get(), srcRes, startBytes, spanBytes, allowUav, outShadow);
    }

    bool IsCpuMirrorTokenLive(const CpuMirrorToken& tok) const noexcept
    {
        if (tok.magic != kCpuMirrorTokenMagic) {
            return false;
        }
        const uint8_t kind = UnpackKind(tok.kindAndGen);
        const uint32_t gen = UnpackGen(tok.kindAndGen);
        if (gen == 0u) {
            return false;
        }
        if (kind == kCpuMirrorKindCbv) {
            return gen == CbvTokenCheck(tok);
        }
        const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store) {
            return false;
        }
        const auto rec = store->Lookup(tok.view.recordId, gen);
        return rec != nullptr && rec->kind == kind;
    }

    static uint64_t HashPendingRawBytes(bool isUav, const void* resBytes, uint8_t resLen,
                                        const void* viewBytes, uint8_t viewLen) noexcept
    {
        uint64_t h = (isUav ? 0xD6E8FEB86659FD93ull : 0x9E3779B97F4A7C15ull) ^
            (uint64_t{resLen} << 8u) ^ uint64_t{viewLen};
        auto mixBuf = [&](const void* ptr, uint8_t len) noexcept {
            const auto* p = static_cast<const uint8_t*>(ptr);
            uint8_t off = 0u;
            while (off + 8u <= len) {
                uint64_t w = 0ull;
                std::memcpy(&w, p + off, 8u);
                h ^= w;
                h *= 0xBF58476D1CE4E5B9ull;
                h ^= h >> 31u;
                off = static_cast<uint8_t>(off + 8u);
            }
            if (off < len) {
                uint64_t tail = 0ull;
                std::memcpy(&tail, p + off, len - off);
                h ^= tail;
                h *= 0x94D049BB133111EBull;
                h ^= h >> 27u;
            }
        };
        mixBuf(resBytes, resLen);
        mixBuf(viewBytes, viewLen);
        return h;
    }

    static CpuMirrorToken BuildPendingRawMirrorToken(uint64_t heapId, UINT slotIndex, uint64_t seq,
                                                     bool isUav, uint64_t contentHash) noexcept
    {
        CpuMirrorToken tok{};
        tok.magic = kCpuMirrorTokenMagic;
        uint32_t gen28 = static_cast<uint32_t>(seq & 0x0FFFFFFFull);
        if (gen28 == 0u) {
            gen28 = 1u;
        }
        tok.kindAndGen = PackKindAndGen(isUav ? kCpuMirrorKindLazyUav : kCpuMirrorKindLazySrv, gen28);
        tok.view.recordId = kPendingRawRecordFlag | (slotIndex & 0x7FFFFFFFu);
        tok.view.encodedStride = static_cast<uint32_t>(heapId & 0xFFFFFFFFull);
        tok.view.contentHash = contentHash;
        tok.view.reserved = seq;
        return tok;
    }

    uint32_t AllocatePendingRawLocalSeq() const noexcept
    {
        struct TlSeqBatch {
            const ScarlettDescriptorBridge* owner = nullptr;
            uint32_t next = 0u;
            uint32_t remaining = 0u;
        };
        static thread_local TlSeqBatch tlBatch{};
        constexpr uint32_t kBatch = 256u;
        if (tlBatch.owner != this || tlBatch.remaining == 0u) {
            uint32_t base = static_cast<uint32_t>(
                nextPendingRawSeq_.fetch_add(kBatch, std::memory_order_relaxed));
            if (base == 0u) {
                base = static_cast<uint32_t>(
                    nextPendingRawSeq_.fetch_add(kBatch, std::memory_order_relaxed));
                if (base == 0u) {
                    base = 1u;
                }
            }
            tlBatch.owner = this;
            tlBatch.next = base;
            tlBatch.remaining = kBatch;
        }
        const uint32_t id = tlBatch.next++;
        --tlBatch.remaining;
        if (id == 0u) {
            return AllocatePendingRawLocalSeq();
        }
        return id;
    }

    Heap* FindHeapByLowIdLocked(uint32_t heapIdLow) const noexcept
    {
        if (heapIdLow == 0u) {
            return nullptr;
        }
        for (Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
            if (heap && static_cast<uint32_t>(heap->heapId_ & 0xFFFFFFFFull) == heapIdLow) {
                return heap;
            }
        }
        return nullptr;
    }

    Heap* FindHeapByIdLocked(uint64_t heapId) const noexcept
    {
        if (heapId == 0ull) {
            return nullptr;
        }
        for (Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
            if (heap && heap->heapId_ == heapId) {
                return heap;
            }
        }
        return nullptr;
    }

    void ClearPendingRawSlot(Heap& heap, UINT index) const noexcept
    {
        Heap::PendingRawSlot* slot = heap.GetPendingRawSlot(index);
        if (!slot) {
            return;
        }
        if (slot->state == Heap::kPendingStateEmpty && !heap.IsPendingRawDirty(index)) {
            return;
        }
        uint64_t spilledSeq = 0ull;
        CpuMirrorToken spilledTok{};
        {
            std::unique_lock stripeLock(heap.PendingRawStripe(index).lock);
            if (slot->state == Heap::kPendingStateMaterializedOk && slot->seq != 0ull && heap.mirrorXboxCpu_) {
                spilledSeq = slot->seq;
                spilledTok = slot->cachedMirrorToken;
            }
            slot->state = Heap::kPendingStateEmpty;
            std::atomic_ref<uint64_t>(slot->seq).store(0ull, std::memory_order_release);
            slot->cachedMirrorToken = CpuMirrorToken{};
            heap.ClearPendingRawDirty(index);
            heap.ClearDeferredTexPending(index);
        }
        if (spilledSeq != 0ull) {
            pendingRawHistory_.UpdateMaterialized(spilledSeq, true, spilledTok, 0u);
        }
    }

    void ClearPendingRawRange(Heap& heap, UINT index, UINT count) const noexcept
    {
        if (!heap.pendingRawPages_ || count == 0u || index >= heap.LogicalCount()) {
            return;
        }
        const UINT clamped = (std::min)(count, heap.LogicalCount() - index);
        for (UINT i = 0u; i < clamped; ++i) {
            ClearPendingRawSlot(heap, index + i);
        }
    }

    bool InternTokenFromPendingResult(const PendingRawMaterializeResult& res,
                                      CpuMirrorToken& outToken) const noexcept
    {
        outToken = {};
        if (!res.ok) {
            return false;
        }
        if (res.resolvedMirrorToken.magic == kCpuMirrorTokenMagic) {
            outToken = res.resolvedMirrorToken;
            return true;
        }
        if (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
            return false;
        }
        if (res.isDeferredUmaTex) {
            return InternDeferredUmaTexMirrorToken(res.deferredUmaTex, outToken);
        }
        if (res.isUav) {
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* descPtr = res.useDefaultDesc ? nullptr : &res.uavDesc;
            const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(descPtr);
            const UavShadowEntry* shadowPtr = res.uavShadow.shadowResource ? &res.uavShadow : nullptr;
            if (res.resource) {
                if (ComPtr<ScarlettResource> sr = ScarlettResource::AcquireFromResource(res.resource.Get())) {
                    if (!sr->IsMaterialized()) {
                        std::shared_ptr<ScarlettResourceLazyHandle> counterHandle;
                        ID3D12Resource* eagerCounter = res.counter.Get();
                        if (eagerCounter) {
                            if (ComPtr<ScarlettResource> csr = ScarlettResource::AcquireFromResource(eagerCounter)) {
                                if (!csr->IsMaterialized()) {
                                    counterHandle = csr->GetLazyHandle();
                                    eagerCounter = nullptr;
                                } else {
                                    eagerCounter = csr->NativeResourceIfMaterialized();
                                }
                            }
                        }
                        return InternLazyUavMirrorToken(
                            sr->GetLazyHandle(), counterHandle, eagerCounter, descPtr, stride, outToken);
                    }
                    ID3D12Resource* nat = sr->NativeResourceIfMaterialized();
                    return InternUavMirrorToken(nat, res.counter.Get(), descPtr, stride, outToken, shadowPtr);
                }
                return InternUavMirrorToken(res.resource.Get(), res.counter.Get(), descPtr, stride, outToken, shadowPtr);
            }
            if (res.isNull && descPtr) {
                return InternUavMirrorToken(nullptr, nullptr, descPtr, 0u, outToken);
            }
            return false;
        }
        const D3D12_SHADER_RESOURCE_VIEW_DESC* descPtr = res.useDefaultDesc ? nullptr : &res.srvDesc;
        const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(descPtr);
        const UavShadowEntry* shadowPtr = res.uavShadow.shadowResource ? &res.uavShadow : nullptr;
        if (res.resource) {
            if (ComPtr<ScarlettResource> sr = ScarlettResource::AcquireFromResource(res.resource.Get())) {
                if (!sr->IsMaterialized()) {
                    return InternLazySrvMirrorToken(sr->GetLazyHandle(), descPtr, stride, outToken);
                }
                ID3D12Resource* nat = sr->NativeResourceIfMaterialized();
                return InternSrvMirrorToken(nat, descPtr, stride, outToken, shadowPtr);
            }
            return InternSrvMirrorToken(res.resource.Get(), descPtr, stride, outToken, shadowPtr);
        }
        if (descPtr) {
            return InternSrvMirrorToken(nullptr, descPtr, 0u, outToken);
        }
        return false;
    }

    void CommitPendingResultToNativeSlot(Heap& heap, UINT slot, uint64_t expectedSeq,
                                         const PendingRawMaterializeResult& res,
                                         const CpuMirrorToken& realTok,
                                         bool allowDeferredTexCreate = true,
                                         bool* outAttemptedDeferredCreate = nullptr) const noexcept
    {
        if (outAttemptedDeferredCreate) {
            *outAttemptedDeferredCreate = false;
        }
        if (res.wroteDirect || !device_ || slot >= heap.LogicalCount()) {
            return;
        }
        ComPtr<ID3D12Resource> deferredMatRes;
        D3D12_SHADER_RESOURCE_VIEW_DESC deferredMatSrv{};
        bool hasDeferredMat = false;
        if (res.ok && res.isDeferredUmaTex &&
            realTok.magic == kCpuMirrorTokenMagic) {
            hasDeferredMat = PreMaterializeDeferredUmaTexToken(
                realTok, deferredMatRes, deferredMatSrv, nullptr, /*allowCreate=*/false);
            if (!hasDeferredMat && allowDeferredTexCreate) {
                if (outAttemptedDeferredCreate) {
                    *outAttemptedDeferredCreate = true;
                }
                hasDeferredMat = PreMaterializeDeferredUmaTexToken(
                    realTok, deferredMatRes, deferredMatSrv, nullptr, /*allowCreate=*/true);
            }
        }
        std::shared_ptr<const NativeView> displacedView;
        {
            std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
            if (Heap::PendingRawSlot* cur = heap.GetPendingRawSlot(slot)) {
                if (std::atomic_ref<uint64_t>(cur->seq).load(std::memory_order_acquire) != expectedSeq) {
                    return;
                }
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
            const bool copyVisible = (slot < heap.DirectVisibleCount());
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVis = copyVisible
                ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))}
                : D3D12_CPU_DESCRIPTOR_HANDLE{};
            const auto updateSlotShadowLocked = [&](const UavShadowEntry& sh) noexcept {
                if (sh.shadowResource) {
                    std::unique_lock heapLock(heap.heapMutex_);
                    try {
                        UavShadowEntry shCopy = sh;
                        heap.SetUavShadowLocked(slot, std::move(shCopy));
                        heap.SetMetaBit(slot);
                    } catch (const std::bad_alloc&) {
                    }
                } else if (heap.HasMetaBit(slot) &&
                           heap.uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                    std::unique_lock heapLock(heap.heapMutex_);
                    if (!heap.uavShadowSlots_.empty() && heap.EraseUavShadowLocked(slot)) {
                        heap.uavShadowCount_.store(
                            static_cast<uint32_t>(heap.uavShadowSlots_.size()), std::memory_order_release);
                        const bool stillHasMeta =
                            (!heap.lazyUavSlots_.empty() &&
                             heap.lazyUavSlots_.find(slot) != heap.lazyUavSlots_.end()) ||
                            (!heap.lazySrvSlots_.empty() &&
                             heap.lazySrvSlots_.find(slot) != heap.lazySrvSlots_.end());
                        if (!stillHasMeta) {
                            heap.ClearMetaBit(slot);
                        }
                    }
                }
            };
            const auto syncMirrorSigLocked = [&](bool committedOk) noexcept {
                if (!copyVisible || !heap.mirrorXboxCpu_ ||
                    heap.cpuRanges_[0].increment < sizeof(CpuMirrorToken) ||
                    heap.cpuRanges_[0].base == 0ull) {
                    return;
                }
                CpuMirrorToken mirrorTok{};
                const void* srcPtr = reinterpret_cast<const void*>(
                    static_cast<SIZE_T>(heap.cpuRanges_[0].At(slot)));
                const bool readOk = heap.mirrorRangeValidated_
                    ? (std::memcpy(&mirrorTok, srcPtr, sizeof(mirrorTok)), true)
                    : descriptor_bridge_detail::SehCopyMemory(&mirrorTok, srcPtr, sizeof(mirrorTok));
                if (readOk && mirrorTok.magic == kCpuMirrorTokenMagic) {
                    const uint64_t tokSig = ComputeCpuMirrorTokenSig(mirrorTok);
                    (void)heap.EnsureLastSyncedTokenSigs();
                    heap.StoreLastSyncedTokenSig(
                        slot, committedOk ? tokSig : ComputeFailedTokenSig(tokSig));
                }
            };
            if (!res.ok) {
                if (heap.nullDescriptor_.ptr != 0u) {
                    device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                    if (copyVisible) {
                        device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                    }
                }
                if (heap.HasRawTwinStaging()) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                }
                if (copyVisible && heap.HasRawTwinSlot(slot)) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                }
                updateSlotShadowLocked(UavShadowEntry{});
                displacedView = ResetNativeViewLocked(heap, slot);
                heap.SetEncodedStride(slot, 0u);
                heap.initialized_[slot].store(
                    heap.nullDescriptor_.ptr ? Heap::kSlotStateNative : Heap::kSlotStateUninitialized,
                    std::memory_order_release);
                syncMirrorSigLocked(false);
                heap.ClearDeferredTexPending(slot);
            } else if (res.isDeferredUmaTex) {
                updateSlotShadowLocked(UavShadowEntry{});
                if (hasDeferredMat && deferredMatRes) {
                    device_->CreateShaderResourceView(deferredMatRes.Get(), &deferredMatSrv, dstStaging);
                    if (copyVisible) {
                        device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                    }
                    if (heap.HasRawTwinStaging()) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                    }
                    if (copyVisible && heap.HasRawTwinSlot(slot)) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                    }
                    try {
                        auto view = std::make_shared<NativeView>();
                        view->resource = std::move(deferredMatRes);
                        view->srv = deferredMatSrv;
                        view->unordered = false;
                        displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                        heap.SetDirty(slot, false);
                        heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                    } catch (const std::bad_alloc&) {
                        displacedView = ForceEraseNativeViewLocked(heap, slot);
                    }
                    syncMirrorSigLocked(true);
                    heap.ClearDeferredTexPending(slot);
                } else {
                    const D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = MakeNullDeferredTexSrvDesc(res.deferredUmaTex);
                    device_->CreateShaderResourceView(nullptr, &nullSrv, dstStaging);
                    if (copyVisible) {
                        device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                    }
                    if (heap.HasRawTwinStaging()) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                    }
                    if (copyVisible && heap.HasRawTwinSlot(slot)) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                    }
                    displacedView = ResetNativeViewLocked(heap, slot);
                    if (!allowDeferredTexCreate) {
                        // Speculative bulk sweep deferred VRAM creation: leave mirror sig at 0
                        // and enqueue into deferredTexPendingBits_ so bindless shaders always get
                        // their world textures materialized by DrainDeferredTexPendingLocked.
                        if (copyVisible) {
                            (void)heap.EnsureLastSyncedTokenSigs();
                            heap.StoreLastSyncedTokenSig(slot, 0ull);
                            heap.SetDeferredTexPending(slot);
                        }
                    } else {
                        syncMirrorSigLocked(false);
                        heap.ClearDeferredTexPending(slot);
                    }
                }
                heap.SetEncodedStride(slot, 0u);
                heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
            } else if (res.isUav) {
                ID3D12Resource* natRes = res.resource.Get();
                ID3D12Resource* natCounter = res.counter.Get();
                if (natRes) {
                    natRes = ScarlettResource::UnwrapIfMaterialized(natRes);
                }
                if (natCounter) {
                    natCounter = ScarlettResource::UnwrapIfMaterialized(natCounter);
                }
                const D3D12_UNORDERED_ACCESS_VIEW_DESC* uavPtr = res.useDefaultDesc ? nullptr : &res.uavDesc;
                if (natRes || res.isNull) {
                    device_->CreateUnorderedAccessView(natRes, natCounter, uavPtr, dstStaging);
                    if (copyVisible) {
                        device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                    }
                    UavShadowEntry slotShadow = res.uavShadow;
                    if (heap.HasRawTwinStaging() || (copyVisible && heap.HasRawTwinSlot(slot))) {
                        WriteRawTwinUavToHandles(
                            heap, natRes, uavPtr,
                            heap.RawTwinStagingCpuAt(slot),
                            copyVisible ? heap.RawTwinVisibleCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{},
                            nullptr, &slotShadow);
                    }
                    if (natRes) {
                        GpuWrittenResourceTracker::Instance().MarkUavWritten(natRes, uavPtr);
                    }
                    const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(uavPtr);
                    if (natRes || natCounter) {
                        try {
                            auto view = std::make_shared<NativeView>();
                            view->resource = natRes;
                            view->counter = natCounter;
                            if (uavPtr) {
                                view->uav = *uavPtr;
                            }
                            view->unordered = true;
                            displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                            heap.SetDirty(slot, false);
                            heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                        } catch (const std::bad_alloc&) {
                            displacedView = ForceEraseNativeViewLocked(heap, slot);
                        }
                    } else {
                        displacedView = ResetNativeViewLocked(heap, slot);
                    }
                    heap.SetEncodedStride(slot, stride);
                    updateSlotShadowLocked(slotShadow);
                    heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                    syncMirrorSigLocked(true);
                    heap.ClearDeferredTexPending(slot);
                } else if (heap.nullDescriptor_.ptr != 0u) {
                    device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                    if (copyVisible) {
                        device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                    }
                    if (heap.HasRawTwinStaging()) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                    }
                    if (copyVisible && heap.HasRawTwinSlot(slot)) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                    }
                    updateSlotShadowLocked(UavShadowEntry{});
                    displacedView = ResetNativeViewLocked(heap, slot);
                    heap.SetEncodedStride(slot, 0u);
                    heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                    syncMirrorSigLocked(false);
                    heap.ClearDeferredTexPending(slot);
                }
            } else {
                ID3D12Resource* natRes = res.resource.Get();
                if (natRes) {
                    natRes = ScarlettResource::UnwrapIfMaterialized(natRes);
                }
                const D3D12_SHADER_RESOURCE_VIEW_DESC* srvPtr = res.useDefaultDesc ? nullptr : &res.srvDesc;
                device_->CreateShaderResourceView(natRes, srvPtr, dstStaging);
                if (copyVisible) {
                    device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                }
                UavShadowEntry slotShadow = res.uavShadow;
                if (heap.HasRawTwinStaging() || (copyVisible && heap.HasRawTwinSlot(slot))) {
                    WriteRawTwinSrvToHandles(
                        heap, natRes, srvPtr,
                        heap.RawTwinStagingCpuAt(slot),
                        copyVisible ? heap.RawTwinVisibleCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{},
                        nullptr, &slotShadow);
                }
                const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(srvPtr);
                if (natRes) {
                    try {
                        auto view = std::make_shared<NativeView>();
                        view->resource = natRes;
                        if (srvPtr) {
                            view->srv = *srvPtr;
                        }
                        view->unordered = false;
                        displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                        heap.SetDirty(slot, false);
                        heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                    } catch (const std::bad_alloc&) {
                        displacedView = ForceEraseNativeViewLocked(heap, slot);
                    }
                } else {
                    displacedView = ResetNativeViewLocked(heap, slot);
                }
                heap.SetEncodedStride(slot, stride);
                updateSlotShadowLocked(slotShadow);
                heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                syncMirrorSigLocked(natRes != nullptr || res.isNull);
                heap.ClearDeferredTexPending(slot);
            }
        }
        displacedView.reset();
    }

    bool CommitCachedMirrorTokenToNativeSlot(Heap& heap, UINT slot, uint64_t expectedSeq,
                                             const CpuMirrorToken& realTok,
                                             bool allowDeferredTexCreate = true,
                                             bool* outAttemptedDeferredCreate = nullptr) const noexcept
    {
        if (outAttemptedDeferredCreate) {
            *outAttemptedDeferredCreate = false;
        }
        if (!device_ || slot >= heap.LogicalCount() || realTok.magic != kCpuMirrorTokenMagic) {
            return false;
        }
        const uint8_t effKind = UnpackKind(realTok.kindAndGen);
        const uint32_t effGen = UnpackGen(realTok.kindAndGen);
        if (effGen == 0u) {
            return false;
        }
        const bool isDeferredUmaTex = (effKind == kCpuMirrorKindDeferredUmaTex);
        ComPtr<ID3D12Resource> preMatDeferredRes;
        D3D12_SHADER_RESOURCE_VIEW_DESC preMatDeferredSrv{};
        D3D12_SHADER_RESOURCE_VIEW_DESC nullDeferredSrv{};
        bool hasNullDeferredSrv = false;
        UINT64 deferredTitleAddr = 0ull;
        bool preMatDeferredOk = false;
        if (isDeferredUmaTex) {
            preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
                realTok, preMatDeferredRes, preMatDeferredSrv, &deferredTitleAddr, /*allowCreate=*/false);
            if (!preMatDeferredOk && allowDeferredTexCreate) {
                if (outAttemptedDeferredCreate) {
                    *outAttemptedDeferredCreate = true;
                }
                preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
                    realTok, preMatDeferredRes, preMatDeferredSrv, &deferredTitleAddr, /*allowCreate=*/true);
            }
            if (!preMatDeferredOk) {
                const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
                const auto rec = store ? store->Lookup(realTok.view.recordId, effGen) : nullptr;
                if (!rec || rec->kind != kCpuMirrorKindDeferredUmaTex || !rec->deferredUmaTex) {
                    return false;
                }
                nullDeferredSrv = MakeNullDeferredTexSrvDesc(*rec->deferredUmaTex);
                hasNullDeferredSrv = true;
            }
            if (deferredTitleAddr != 0ull) {
                TrackDeferredVaSlot(deferredTitleAddr, heap.heapId_, slot, expectedSeq);
            }
        }
        ComPtr<ScarlettResource> preMatLazyKeep;
        ComPtr<ScarlettResource> preMatLazyCounterKeep;
        if (effKind == kCpuMirrorKindLazySrv || effKind == kCpuMirrorKindLazyUav) {
            if (const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
                if (const auto rec = store->Lookup(realTok.view.recordId, effGen);
                    rec && rec->kind == effKind) {
                    if (rec->lazyHandle) {
                        preMatLazyKeep = rec->lazyHandle->AcquireStrong();
                        if (preMatLazyKeep && !preMatLazyKeep->NativeResourceIfMaterialized()) {
                            (void)preMatLazyKeep->EnsureNative();
                        }
                    }
                    if (effKind == kCpuMirrorKindLazyUav && rec->counterLazyHandle) {
                        preMatLazyCounterKeep = rec->counterLazyHandle->AcquireStrong();
                        if (preMatLazyCounterKeep && !preMatLazyCounterKeep->NativeResourceIfMaterialized()) {
                            (void)preMatLazyCounterKeep->EnsureNative();
                        }
                    }
                }
            }
        }
        std::shared_ptr<const NativeView> displacedView;
        bool committed = true;
        {
            std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
            if (Heap::PendingRawSlot* cur = heap.GetPendingRawSlot(slot)) {
                if (std::atomic_ref<uint64_t>(cur->seq).load(std::memory_order_acquire) != expectedSeq) {
                    return true;
                }
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
            const bool copyVisible = (slot < heap.DirectVisibleCount());
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVis = copyVisible
                ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))}
                : D3D12_CPU_DESCRIPTOR_HANDLE{};
            const auto updateSlotShadowLocked = [&](const UavShadowEntry& sh) noexcept {
                if (sh.shadowResource) {
                    std::unique_lock heapLock(heap.heapMutex_);
                    try {
                        UavShadowEntry shCopy = sh;
                        heap.SetUavShadowLocked(slot, std::move(shCopy));
                        heap.SetMetaBit(slot);
                    } catch (const std::bad_alloc&) {
                    }
                } else if (heap.HasMetaBit(slot) &&
                           heap.uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                    std::unique_lock heapLock(heap.heapMutex_);
                    if (!heap.uavShadowSlots_.empty() && heap.EraseUavShadowLocked(slot)) {
                        heap.uavShadowCount_.store(
                            static_cast<uint32_t>(heap.uavShadowSlots_.size()), std::memory_order_release);
                        const bool stillHasMeta =
                            (!heap.lazyUavSlots_.empty() &&
                             heap.lazyUavSlots_.find(slot) != heap.lazyUavSlots_.end()) ||
                            (!heap.lazySrvSlots_.empty() &&
                             heap.lazySrvSlots_.find(slot) != heap.lazySrvSlots_.end());
                        if (!stillHasMeta) {
                            heap.ClearMetaBit(slot);
                        }
                    }
                }
            };
            const auto syncMirrorSigLocked = [&](bool committedOk) noexcept {
                if (!copyVisible || !heap.mirrorXboxCpu_ ||
                    heap.cpuRanges_[0].increment < sizeof(CpuMirrorToken) ||
                    heap.cpuRanges_[0].base == 0ull) {
                    return;
                }
                CpuMirrorToken mirrorTok{};
                const void* srcPtr = reinterpret_cast<const void*>(
                    static_cast<SIZE_T>(heap.cpuRanges_[0].At(slot)));
                const bool readOk = heap.mirrorRangeValidated_
                    ? (std::memcpy(&mirrorTok, srcPtr, sizeof(mirrorTok)), true)
                    : descriptor_bridge_detail::SehCopyMemory(&mirrorTok, srcPtr, sizeof(mirrorTok));
                if (readOk && mirrorTok.magic == kCpuMirrorTokenMagic) {
                    const uint64_t tokSig = ComputeCpuMirrorTokenSig(mirrorTok);
                    (void)heap.EnsureLastSyncedTokenSigs();
                    heap.StoreLastSyncedTokenSig(
                        slot, committedOk ? tokSig : ComputeFailedTokenSig(tokSig));
                }
            };
            if (isDeferredUmaTex) {
                updateSlotShadowLocked(UavShadowEntry{});
                if (preMatDeferredOk && preMatDeferredRes) {
                    if (dstStaging.ptr != 0u) {
                        device_->CreateShaderResourceView(preMatDeferredRes.Get(), &preMatDeferredSrv, dstStaging);
                        if (copyVisible) {
                            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                        }
                    } else if (copyVisible) {
                        device_->CreateShaderResourceView(preMatDeferredRes.Get(), &preMatDeferredSrv, dstVis);
                    }
                    try {
                        auto view = std::make_shared<NativeView>();
                        view->resource = std::move(preMatDeferredRes);
                        view->srv = preMatDeferredSrv;
                        view->unordered = false;
                        displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                        heap.SetDirty(slot, false);
                        heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                    } catch (const std::bad_alloc&) {
                        displacedView = ForceEraseNativeViewLocked(heap, slot);
                    }
                    syncMirrorSigLocked(true);
                    heap.ClearDeferredTexPending(slot);
                } else if (hasNullDeferredSrv) {
                    if (dstStaging.ptr != 0u) {
                        device_->CreateShaderResourceView(nullptr, &nullDeferredSrv, dstStaging);
                        if (copyVisible) {
                            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                        }
                    } else if (copyVisible) {
                        device_->CreateShaderResourceView(nullptr, &nullDeferredSrv, dstVis);
                    }
                    displacedView = ResetNativeViewLocked(heap, slot);
                    if (!allowDeferredTexCreate) {
                        if (copyVisible) {
                            (void)heap.EnsureLastSyncedTokenSigs();
                            heap.StoreLastSyncedTokenSig(slot, 0ull);
                            heap.SetDeferredTexPending(slot);
                        }
                    } else {
                        syncMirrorSigLocked(false);
                        heap.ClearDeferredTexPending(slot);
                    }
                } else {
                    committed = false;
                }
                if (committed) {
                    heap.SetEncodedStride(slot, 0u);
                    heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                }
            } else {
                ComPtr<ID3D12Resource> retainedRes;
                ComPtr<ID3D12Resource> retainedCounter;
                uint32_t encodedStride = 0u;
                UavShadowEntry shadowEntry{};
                D3D12_SHADER_RESOURCE_VIEW_DESC matSrvDesc{};
                const D3D12_CPU_DESCRIPTOR_HANDLE matPrimary = copyVisible ? dstVis : dstStaging;
                const D3D12_CPU_DESCRIPTOR_HANDLE matStaging =
                    copyVisible ? dstStaging : D3D12_CPU_DESCRIPTOR_HANDLE{};
                if (matPrimary.ptr != 0u &&
                    MaterializeCpuMirrorTokenIntoSlot(
                        realTok, matPrimary, matStaging,
                        retainedRes, retainedCounter, encodedStride,
                        &shadowEntry, &matSrvDesc)) {
                    if (retainedRes || retainedCounter) {
                        try {
                            auto view = std::make_shared<NativeView>();
                            view->resource = std::move(retainedRes);
                            view->counter = std::move(retainedCounter);
                            view->unordered = (effKind == kCpuMirrorKindUav || effKind == kCpuMirrorKindLazyUav);
                            if (!view->unordered) {
                                view->srv = matSrvDesc;
                            }
                            displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                            heap.SetDirty(slot, false);
                            heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                        } catch (const std::bad_alloc&) {
                            displacedView = ForceEraseNativeViewLocked(heap, slot);
                        }
                    } else {
                        displacedView = ResetNativeViewLocked(heap, slot);
                    }
                    heap.SetEncodedStride(slot, encodedStride);
                    updateSlotShadowLocked(shadowEntry);
                    heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                    syncMirrorSigLocked(true);
                    heap.ClearDeferredTexPending(slot);
                } else {
                    committed = false;
                }
            }
        }
        displacedView.reset();
        return committed;
    }

    UINT DrainDeferredTexPendingLocked(Heap& heap,
                                       UINT maxCreates,
                                       LONGLONG qpcBudgetTicks,
                                       UINT* outSynced = nullptr) const noexcept
    try
    {
        if (outSynced) {
            *outSynced = 0u;
        }
        const UINT directSlots = heap.DirectVisibleCount();
        if (!device_ || directSlots == 0u || !heap.deferredTexPendingBits_ ||
            heap.deferredTexPendingCount_.load(std::memory_order_acquire) == 0ull) {
            return 0u;
        }
        const UINT totalWords = (directSlots + 63u) >> 6u;
        if (totalWords == 0u) {
            return 0u;
        }
        const UINT startWord = heap.deferredTexDrainCursor_.load(std::memory_order_relaxed) % totalWords;
        LARGE_INTEGER startQpc{};
        if (qpcBudgetTicks > 0LL) {
            QueryPerformanceCounter(&startQpc);
        }
        UINT createdCount = 0u;
        UINT syncedCount = 0u;
        bool budgetHit = false;
        UINT nextCursorWord = startWord;

        const auto drainWord = [&](UINT w) noexcept {
            const UINT wordBase = w << 6u;
            if (wordBase >= directSlots) {
                return;
            }
            const UINT rem = directSlots - wordBase;
            const uint64_t mask = (rem >= 64u) ? ~0ull : ((uint64_t{1} << rem) - 1ull);
            uint64_t claimed = heap.ClaimDeferredTexPendingWord(w, mask);
            while (claimed != 0ull) {
                if (budgetHit) {
                    heap.RestoreDeferredTexPendingBits(w, claimed);
                    nextCursorWord = w;
                    return;
                }
                const UINT bitIdx = static_cast<UINT>(std::countr_zero(claimed));
                const uint64_t slotBit = uint64_t{1} << bitIdx;
                claimed &= claimed - 1ull;
                const UINT slot = wordBase + bitIdx;
                Heap::PendingRawSlot* entry = heap.GetPendingRawSlot(slot);
                if (!entry) {
                    continue;
                }
                CpuMirrorToken cachedTok{};
                uint64_t snapSeq = 0ull;
                {
                    std::shared_lock stripeLock(heap.PendingRawStripe(slot).lock);
                    if (entry->state != Heap::kPendingStateMaterializedOk ||
                        entry->cachedMirrorToken.magic != kCpuMirrorTokenMagic ||
                        UnpackKind(entry->cachedMirrorToken.kindAndGen) != kCpuMirrorKindDeferredUmaTex) {
                        continue;
                    }
                    cachedTok = entry->cachedMirrorToken;
                    snapSeq = entry->seq;
                }
                ComPtr<ID3D12Resource> matRes;
                D3D12_SHADER_RESOURCE_VIEW_DESC matSrv{};
                UINT64 deferredTitleAddr = 0ull;
                bool matOk = PreMaterializeDeferredUmaTexToken(
                    cachedTok, matRes, matSrv, &deferredTitleAddr, /*allowCreate=*/false);
                if (!matOk) {
                    if (createdCount >= maxCreates) {
                        heap.RestoreDeferredTexPendingBits(w, claimed | slotBit);
                        nextCursorWord = w;
                        budgetHit = true;
                        return;
                    }
                    matOk = PreMaterializeDeferredUmaTexToken(
                        cachedTok, matRes, matSrv, &deferredTitleAddr, /*allowCreate=*/true);
                    ++createdCount;
                }
                if (deferredTitleAddr != 0ull) {
                    TrackDeferredVaSlot(deferredTitleAddr, heap.heapId_, slot, snapSeq);
                }
                std::shared_ptr<const NativeView> displacedView;
                {
                    std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
                    if (std::atomic_ref<uint64_t>(entry->seq).load(std::memory_order_acquire) != snapSeq) {
                        continue;
                    }
                    const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
                    const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
                        static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))};
                    uint64_t tokSig = 0ull;
                    if (heap.mirrorXboxCpu_ &&
                        heap.cpuRanges_[0].increment >= sizeof(CpuMirrorToken) &&
                        heap.cpuRanges_[0].base != 0ull) {
                        CpuMirrorToken mirrorTok{};
                        const void* srcPtr = reinterpret_cast<const void*>(
                            static_cast<SIZE_T>(heap.cpuRanges_[0].At(slot)));
                        const bool readOk = heap.mirrorRangeValidated_
                            ? (std::memcpy(&mirrorTok, srcPtr, sizeof(mirrorTok)), true)
                            : descriptor_bridge_detail::SehCopyMemory(&mirrorTok, srcPtr, sizeof(mirrorTok));
                        if (readOk && mirrorTok.magic == kCpuMirrorTokenMagic) {
                            tokSig = ComputeCpuMirrorTokenSig(mirrorTok);
                        }
                    }
                    if (matOk && matRes) {
                        device_->CreateShaderResourceView(matRes.Get(), &matSrv, dstStaging);
                        device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                        if (heap.HasRawTwinStaging()) {
                            CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                        }
                        if (heap.HasRawTwinSlot(slot)) {
                            CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                        }
                        try {
                            auto view = std::make_shared<NativeView>();
                            view->resource = std::move(matRes);
                            view->srv = matSrv;
                            view->unordered = false;
                            displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                            heap.SetDirty(slot, false);
                            heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                        } catch (const std::bad_alloc&) {
                            displacedView = ForceEraseNativeViewLocked(heap, slot);
                        }
                        heap.SetEncodedStride(slot, 0u);
                        heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                        if (tokSig != 0ull) {
                            (void)heap.EnsureLastSyncedTokenSigs();
                            heap.StoreLastSyncedTokenSig(slot, tokSig);
                        }
                        ++syncedCount;
                        cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
                        cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                    } else if (tokSig != 0ull) {
                        (void)heap.EnsureLastSyncedTokenSigs();
                        heap.StoreLastSyncedTokenSig(slot, ComputeFailedTokenSig(tokSig));
                    }
                }
                displacedView.reset();
                if (qpcBudgetTicks > 0LL && (createdCount & 3u) == 0u && createdCount > 0u) {
                    LARGE_INTEGER nowQpc{};
                    QueryPerformanceCounter(&nowQpc);
                    if (nowQpc.QuadPart - startQpc.QuadPart >= qpcBudgetTicks) {
                        budgetHit = true;
                    }
                }
            }
        };

        const UINT totalL0 = (totalWords + 63u) >> 6u;
        const UINT startL0 = startWord >> 6u;
        if (heap.deferredTexPendingL0Bits_ != nullptr && heap.deferredTexPendingL0WordCount_ > 0u) {
            const UINT clampedL0 = (std::min)(totalL0, heap.deferredTexPendingL0WordCount_);
            for (UINT pass = 0u; pass < clampedL0 && !budgetHit; ++pass) {
                const UINT l0 = (startL0 + pass) % clampedL0;
                uint64_t l0Bits = heap.deferredTexPendingL0Bits_[l0].load(std::memory_order_acquire);
                while (l0Bits != 0ull && !budgetHit) {
                    const UINT w = (l0 << 6u) + static_cast<UINT>(std::countr_zero(l0Bits));
                    l0Bits &= l0Bits - 1ull;
                    if (w < totalWords) {
                        drainWord(w);
                    }
                }
            }
        } else {
            for (UINT pass = 0u; pass < totalWords && !budgetHit; ++pass) {
                const UINT w = (startWord + pass) % totalWords;
                drainWord(w);
            }
        }
        if (budgetHit) {
            heap.deferredTexDrainCursor_.store(nextCursorWord, std::memory_order_relaxed);
        } else {
            heap.deferredTexDrainCursor_.store(0u, std::memory_order_relaxed);
        }
        if (outSynced) {
            *outSynced = syncedCount;
        }
        return syncedCount;
    }
    catch (...) {
        if (outSynced) {
            *outSynced = 0u;
        }
        return 0u;
    }

    bool MaterializePendingRawSlotLocked(Heap& heap, UINT slotIndex, bool commitNativeSlot,
                                         CpuMirrorToken* outRealToken,
                                         PendingRawMaterializeResult* outResult,
                                         bool allowDeferredTexCreate = true,
                                         bool* outAttemptedDeferredCreate = nullptr) const noexcept
    {
        if (outAttemptedDeferredCreate) {
            *outAttemptedDeferredCreate = false;
        }
        if (outRealToken) {
            *outRealToken = {};
        }
        if (slotIndex >= heap.LogicalCount()) {
            return false;
        }
        Heap::PendingRawSlot* entry = heap.GetPendingRawSlot(slotIndex);
        if (!entry) {
            heap.ClearPendingRawDirty(slotIndex);
            return false;
        }
        PendingRawWriteRequest req{};
        uint64_t snapSeq = 0ull;
        bool needDecode = false;
        bool hasCachedReadyTok = false;
        CpuMirrorToken cachedReadyTok{};
        const uint32_t curTopoEpochLow =
            static_cast<uint32_t>(vaTopologyEpoch_.load(std::memory_order_acquire) & 0xFFFFFFFFull);
        {
            std::shared_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
            if (entry->state == Heap::kPendingStateEmpty) {
                heap.ClearPendingRawDirty(slotIndex);
                return false;
            }
            if (entry->state == Heap::kPendingStateMaterializedOk && !outResult &&
                (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire) ||
                 IsCpuMirrorTokenLive(entry->cachedMirrorToken))) {
                if (outRealToken) {
                    *outRealToken = entry->cachedMirrorToken;
                }
                heap.ClearPendingRawDirty(slotIndex);
                if (!commitNativeSlot ||
                    heap.initialized_[slotIndex].load(std::memory_order_acquire) == Heap::kSlotStateNative) {
                    return true;
                }
                if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
                    entry->cachedMirrorToken.magic == kCpuMirrorTokenMagic) {
                    hasCachedReadyTok = true;
                    cachedReadyTok = entry->cachedMirrorToken;
                }
            } else if (entry->state == Heap::kPendingStateMaterializedNull &&
                       entry->reserved == curTopoEpochLow) {
                heap.ClearPendingRawDirty(slotIndex);
                if (commitNativeSlot &&
                    heap.initialized_[slotIndex].load(std::memory_order_acquire) == Heap::kSlotStatePendingRaw) {
                    snapSeq = entry->seq;
                } else {
                    return false;
                }
            } else {
                needDecode = true;
            }
            if (needDecode || (entry->state == Heap::kPendingStateMaterializedOk &&
                               (outResult != nullptr ||
                                (commitNativeSlot &&
                                 heap.initialized_[slotIndex].load(std::memory_order_acquire) != Heap::kSlotStateNative)))) {
                needDecode = true;
                std::memcpy(req.resBytes, entry->resBytes, entry->resLen);
                std::memcpy(req.viewBytes, entry->viewBytes, entry->viewLen);
                req.resLen = entry->resLen;
                req.viewLen = entry->viewLen;
                req.isUav = (entry->isUav != 0u);
                req.destination = static_cast<SIZE_T>(
                    heap.mirrorXboxCpu_ ? heap.cpuRanges_[0].At(slotIndex) : heap.cpuRanges_[1].At(slotIndex));
                snapSeq = entry->seq;
            }
        }
        if (!needDecode) {
            PendingRawMaterializeResult nullRes{};
            CommitPendingResultToNativeSlot(heap, slotIndex, snapSeq, nullRes, CpuMirrorToken{});
            return false;
        }
        if (hasCachedReadyTok &&
            CommitCachedMirrorTokenToNativeSlot(
                heap, slotIndex, snapSeq, cachedReadyTok,
                allowDeferredTexCreate, outAttemptedDeferredCreate)) {
            return true;
        }
        if (!outResult && cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
            uint8_t histState = Heap::kPendingStatePending;
            CpuMirrorToken histTok{};
            if (pendingRawHistory_.TryLookupMaterializedState(snapSeq, curTopoEpochLow, histState, histTok)) {
                if (histState == Heap::kPendingStateMaterializedOk && IsCpuMirrorTokenLive(histTok)) {
                    bool seqMatched = false;
                    {
                        std::unique_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
                        if (entry->seq == snapSeq) {
                            seqMatched = true;
                            entry->cachedMirrorToken = histTok;
                            entry->reserved = 0u;
                            entry->state = Heap::kPendingStateMaterializedOk;
                            heap.ClearPendingRawDirty(slotIndex);
                        }
                    }
                    if (!commitNativeSlot ||
                        !seqMatched ||
                        CommitCachedMirrorTokenToNativeSlot(
                            heap, slotIndex, snapSeq, histTok,
                            allowDeferredTexCreate, outAttemptedDeferredCreate)) {
                        if (outRealToken) {
                            *outRealToken = histTok;
                        }
                        return true;
                    }
                } else if (histState == Heap::kPendingStateMaterializedNull) {
                    bool seqMatched = false;
                    {
                        std::unique_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
                        if (entry->seq == snapSeq) {
                            seqMatched = true;
                            entry->cachedMirrorToken = CpuMirrorToken{};
                            entry->reserved = curTopoEpochLow;
                            entry->state = Heap::kPendingStateMaterializedNull;
                            heap.ClearPendingRawDirty(slotIndex);
                        }
                    }
                    if (commitNativeSlot && seqMatched) {
                        PendingRawMaterializeResult nullRes{};
                        CommitPendingResultToNativeSlot(heap, slotIndex, snapSeq, nullRes, CpuMirrorToken{});
                    }
                    return false;
                }
            }
        }
        PendingRawMaterializeFn fn = nullptr;
        void* ctx = nullptr;
        {
            std::shared_lock cbLock(pendingRawMatLock_);
            fn = pendingRawMatFn_.load(std::memory_order_relaxed);
            ctx = pendingRawMatCtx_;
        }
        if (!fn) {
            heap.SetPendingRawDirty(slotIndex);
            return false;
        }
        PendingRawMaterializeResult matRes{};
        const bool allowDirectCommit = commitNativeSlot && !cpuCopyMirrorEnabled_.load(std::memory_order_acquire);
        (void)fn(ctx, req, allowDirectCommit, matRes);
        CpuMirrorToken realTok{};
        if (matRes.ok && !matRes.wroteDirect && cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
            (void)InternTokenFromPendingResult(matRes, realTok);
        }
        bool seqMatched = false;
        {
            std::unique_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
            if (entry->seq == snapSeq) {
                seqMatched = true;
                entry->cachedMirrorToken = realTok;
                entry->reserved = matRes.ok ? 0u : curTopoEpochLow;
                entry->state = matRes.ok ? Heap::kPendingStateMaterializedOk
                                         : Heap::kPendingStateMaterializedNull;
                heap.ClearPendingRawDirty(slotIndex);
            }
        }
        pendingRawHistory_.UpdateMaterialized(snapSeq, matRes.ok, realTok, curTopoEpochLow);
        if (seqMatched && commitNativeSlot && !matRes.wroteDirect) {
            CommitPendingResultToNativeSlot(
                heap, slotIndex, snapSeq, matRes, realTok,
                allowDeferredTexCreate, outAttemptedDeferredCreate);
        }
        if (matRes.ok && matRes.isDeferredUmaTex && matRes.deferredUmaTex.titleAddr != 0ull) {
            TrackDeferredVaSlot(
                matRes.deferredUmaTex.titleAddr,
                seqMatched ? heap.heapId_ : 0ull,
                seqMatched ? slotIndex : 0u,
                snapSeq);
        }
        if (outRealToken) {
            *outRealToken = realTok;
        }
        if (outResult) {
            *outResult = std::move(matRes);
            return outResult->ok;
        }
        return matRes.ok;
    }

    UINT MaterializePendingRawRangeLocked(Heap& heap, UINT index, UINT count,
                                          bool allowDeferredTexCreate = true,
                                          LONGLONG qpcBudgetTicks = 0LL,
                                          UINT maxDeferredCreates = UINT_MAX) const noexcept
    {
        if (count == 0u || index >= heap.LogicalCount() ||
            !heap.pendingRawDirtyBits_ || heap.pendingRawDirtyCount_.load(std::memory_order_acquire) == 0ull) {
            return 0u;
        }
        const UINT clamped = (std::min)(count, heap.LogicalCount() - index);
        const UINT last = index + clamped - 1u;
        const UINT firstWord = index >> 6u;
        const UINT lastWord = (std::min)(last >> 6u, heap.pendingRawDirtyWordCount_ - 1u);
        UINT materializedCount = 0u;
        bool curAllowDeferredCreate = allowDeferredTexCreate;
        UINT deferredCreates = 0u;
        LARGE_INTEGER budgetStartQpc{};
        bool hasBudgetStart = false;
        const auto processWord = [&](UINT w) noexcept {
            const UINT wordBase = w << 6u;
            const UINT loBit = (w == firstWord) ? (index & 63u) : 0u;
            const UINT hiBit = (w == lastWord) ? (last & 63u) : 63u;
            const uint64_t loMask = (~0ull) << loBit;
            const uint64_t hiMask = (hiBit >= 63u) ? ~0ull : ((uint64_t{1} << (hiBit + 1u)) - 1ull);
            uint64_t claimed = heap.ClaimPendingRawDirtyWord(w, loMask & hiMask);
            while (claimed != 0ull) {
                const UINT slot = wordBase + static_cast<UINT>(std::countr_zero(claimed));
                claimed &= claimed - 1ull;
                bool attemptedTexCreate = false;
                (void)MaterializePendingRawSlotLocked(
                    heap, slot, true, nullptr, nullptr, curAllowDeferredCreate, &attemptedTexCreate);
                ++materializedCount;
                if (attemptedTexCreate && curAllowDeferredCreate) {
                    ++deferredCreates;
                    if (deferredCreates >= maxDeferredCreates) {
                        curAllowDeferredCreate = false;
                    } else if (qpcBudgetTicks > 0LL) {
                        if (!hasBudgetStart) {
                            QueryPerformanceCounter(&budgetStartQpc);
                            hasBudgetStart = true;
                        } else if ((deferredCreates & 3u) == 0u) {
                            LARGE_INTEGER nowQpc{};
                            QueryPerformanceCounter(&nowQpc);
                            if (nowQpc.QuadPart - budgetStartQpc.QuadPart >= qpcBudgetTicks) {
                                curAllowDeferredCreate = false;
                            }
                        }
                    }
                }
            }
        };
        if (heap.pendingRawDirtyL0Bits_ != nullptr && heap.pendingRawDirtyL0WordCount_ > 0u &&
            (lastWord - firstWord) >= 16u) {
            const UINT firstL0 = firstWord >> 6u;
            const UINT lastL0 = (std::min)(lastWord >> 6u, heap.pendingRawDirtyL0WordCount_ - 1u);
            for (UINT l0 = firstL0; l0 <= lastL0; ++l0) {
                uint64_t l0Bits = heap.pendingRawDirtyL0Bits_[l0].load(std::memory_order_acquire);
                while (l0Bits != 0ull) {
                    const UINT w = (l0 << 6u) + static_cast<UINT>(std::countr_zero(l0Bits));
                    l0Bits &= l0Bits - 1ull;
                    if (w >= firstWord && w <= lastWord) {
                        processWord(w);
                    }
                }
            }
        } else {
            for (UINT w = firstWord; w <= lastWord; ++w) {
                processWord(w);
            }
        }
        return materializedCount;
    }

    bool ResolvePendingRawToken(const CpuMirrorToken& tok,
                                bool allowMaterialize,
                                CpuMirrorToken& outRealToken,
                                PendingRawMaterializeResult* outResult) const noexcept
    {
        outRealToken = {};
        if (!IsPendingRawToken(tok)) {
            return false;
        }
        const UINT srcSlot = tok.view.recordId & ~kPendingRawRecordFlag;
        const uint32_t heapIdLow = tok.view.encodedStride;
        const uint64_t seq = tok.view.reserved;
        if (seq == 0ull) {
            return false;
        }
        const uint32_t curTopoEpochLow =
            static_cast<uint32_t>(vaTopologyEpoch_.load(std::memory_order_acquire) & 0xFFFFFFFFull);
        BridgeSharedLockGuard lock(*this);
        if (Heap* srcHeap = FindHeapByLowIdLocked(heapIdLow)) {
            if (srcSlot < srcHeap->LogicalCount()) {
                if (Heap::PendingRawSlot* entry = srcHeap->GetPendingRawSlot(srcSlot)) {
                    bool matchedPending = false;
                    {
                        std::shared_lock stripeLock(srcHeap->PendingRawStripe(srcSlot).lock);
                        if (entry->seq == seq) {
                            if (entry->state == Heap::kPendingStateMaterializedOk && !outResult &&
                                IsCpuMirrorTokenLive(entry->cachedMirrorToken)) {
                                outRealToken = entry->cachedMirrorToken;
                                return outRealToken.magic == kCpuMirrorTokenMagic;
                            }
                            if (entry->state == Heap::kPendingStateMaterializedNull &&
                                entry->reserved == curTopoEpochLow) {
                                return false;
                            }
                            if (entry->state != Heap::kPendingStateEmpty) {
                                matchedPending = true;
                            }
                        }
                    }
                    if (matchedPending) {
                        if (!allowMaterialize) {
                            return false;
                        }
                        if (!outResult) {
                            CpuMirrorToken histTok{};
                            if (pendingRawHistory_.TryLookupMaterializedToken(seq, histTok) &&
                                IsCpuMirrorTokenLive(histTok)) {
                                {
                                    std::unique_lock stripeLock(srcHeap->PendingRawStripe(srcSlot).lock);
                                    if (entry->seq == seq) {
                                        entry->cachedMirrorToken = histTok;
                                        entry->reserved = 0u;
                                        entry->state = Heap::kPendingStateMaterializedOk;
                                        srcHeap->ClearPendingRawDirty(srcSlot);
                                    }
                                }
                                outRealToken = histTok;
                                return true;
                            }
                        }
                        if (MaterializePendingRawSlotLocked(*srcHeap, srcSlot, false, &outRealToken, outResult)) {
                            return outResult ? true : (outRealToken.magic == kCpuMirrorTokenMagic);
                        }
                        // If concurrently overwritten, check history below before returning false.
                    }
                }
            }
        }
        Heap::PendingRawSlot hist{};
        if (!pendingRawHistory_.Lookup(seq, hist)) {
            return false;
        }
        if (hist.state == Heap::kPendingStateMaterializedOk && !outResult &&
            IsCpuMirrorTokenLive(hist.cachedMirrorToken)) {
            outRealToken = hist.cachedMirrorToken;
            return outRealToken.magic == kCpuMirrorTokenMagic;
        }
        if (hist.state == Heap::kPendingStateMaterializedNull &&
            hist.reserved == curTopoEpochLow) {
            return false;
        }
        if (!allowMaterialize) {
            return false;
        }
        PendingRawMaterializeFn fn = nullptr;
        void* ctx = nullptr;
        {
            std::shared_lock cbLock(pendingRawMatLock_);
            fn = pendingRawMatFn_.load(std::memory_order_relaxed);
            ctx = pendingRawMatCtx_;
        }
        if (!fn) {
            return false;
        }
        PendingRawWriteRequest req{};
        std::memcpy(req.resBytes, hist.resBytes, hist.resLen);
        std::memcpy(req.viewBytes, hist.viewBytes, hist.viewLen);
        req.resLen = hist.resLen;
        req.viewLen = hist.viewLen;
        req.isUav = (hist.isUav != 0u);
        req.destination = 0u;
        PendingRawMaterializeResult matRes{};
        (void)fn(ctx, req, false, matRes);
        CpuMirrorToken realTok{};
        if (matRes.ok && cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
            (void)InternTokenFromPendingResult(matRes, realTok);
        }
        pendingRawHistory_.UpdateMaterialized(seq, matRes.ok, realTok, curTopoEpochLow);
        if (matRes.ok && matRes.isDeferredUmaTex && matRes.deferredUmaTex.titleAddr != 0ull) {
            TrackDeferredVaSlot(matRes.deferredUmaTex.titleAddr, 0ull, 0u, seq);
        }
        outRealToken = realTok;
        if (outResult) {
            *outResult = std::move(matRes);
            return outResult->ok;
        }
        return matRes.ok && (outRealToken.magic == kCpuMirrorTokenMagic);
    }

    std::mutex nullHeapMutex_;
    std::unordered_map<UINT, std::array<ComPtr<ID3D12DescriptorHeap>, 2>> nullHeaps_;
    std::unordered_map<UINT, ComPtr<ID3D12DescriptorHeap>> nullRawHeaps_;
    std::atomic<UINT> translatedViewHeapLimit_{0u};
    std::atomic<UINT> translatedRawViewsBase_{0u};
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12Resource> lazyUavTagBuffer_;
    std::atomic<ID3D12Resource*> lazyUavTagBufferPtr_{nullptr};
    std::atomic<UINT64> lazyUavTagMaxSlots_{0ull};
    std::atomic<uint64_t> nextLazyUavTagSlot_{1ull};
    mutable std::mutex lazyUavTagMutex_;
    static inline std::atomic<uint64_t> nextNativeViewKey_{2u};
    static inline std::atomic<uint64_t> nextHeapId_{1ull};
    mutable descriptor_bridge_detail::StripedSharedMutex mutex_;
    std::vector<Heap*> heaps_;
    std::array<std::vector<Heap*>, D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES> heapsByType_;
    std::atomic<bool> cpuCopyMirrorEnabled_{false};
    mutable std::mutex cpuMirrorStoreInitMutex_;
    std::unique_ptr<CpuMirrorRecordStore> cpuMirrorStore_;
    std::atomic<CpuMirrorRecordStore*> cpuMirrorStorePtr_{nullptr};
    mutable descriptor_bridge_detail::SrwLock cbvRestageLock_;
    std::atomic<CbvRestageFn> cbvRestageFn_{nullptr};
    void* cbvRestageCtx_ = nullptr;
    mutable descriptor_bridge_detail::SrwLock deferredTexMatLock_;
    std::atomic<DeferredUmaTexMaterializeFn> deferredTexMatFn_{nullptr};
    void* deferredTexMatCtx_ = nullptr;
    mutable descriptor_bridge_detail::SrwLock pendingRawMatLock_;
    std::atomic<PendingRawMaterializeFn> pendingRawMatFn_{nullptr};
    void* pendingRawMatCtx_ = nullptr;
    mutable descriptor_bridge_detail::SrwLock bindlessBufFilterLock_;
    std::atomic<BindlessBufferUmaFilterFn> bindlessBufFilterFn_{nullptr};
    void* bindlessBufFilterCtx_ = nullptr;
    uint8_t pendingRawSeqPad0_[56]{};
    mutable std::atomic<uint64_t> nextPendingRawSeq_{1ull};
    uint8_t pendingRawSeqPad1_[56]{};
    mutable std::atomic<uint64_t> shaderVisiblePendingRawDirtyCount_{0ull};
    uint8_t pendingRawSeqPad1b_[56]{};
    mutable std::atomic<uint64_t> shaderVisiblePendingRawEpoch_{1ull};
    mutable std::atomic<ID3D12DescriptorHeap*> lastMatCleanHeap_{nullptr};
    mutable std::atomic<uint64_t> lastMatCleanEpoch_{0ull};
    uint8_t pendingRawSeqPad2_[56]{};
    mutable std::atomic<LONGLONG> lastBulkDeferredTexCreateQpc_{0LL};
    uint8_t pendingRawSeqPad3_[56]{};
    mutable std::atomic<uint64_t> shaderVisibleDeferredTexPendingCount_{0ull};
    uint8_t pendingRawSeqPad4_[56]{};
    uint8_t pendingRawSeqPad5_[56]{};
    mutable PendingRawHistoryStore pendingRawHistory_{};
    mutable std::atomic<uint64_t> vaTopologyEpoch_{1ull};
    mutable std::atomic<uint64_t> directMirrorCacheEpoch_{1ull};
    mutable std::atomic<uint64_t> bindlessDirectBufferEpoch_{1ull};
    mutable std::atomic<ID3D12DescriptorHeap*> lastBindlessCleanHeap_{nullptr};
    mutable std::atomic<uint64_t> lastBindlessCleanFrame_{0ull};
    mutable std::atomic<uint64_t> lastBindlessCleanEpoch_{0ull};
    mutable SamplerMirrorStore samplerMirrorStore_{};
    mutable std::mutex samplerSyncMutex_;
    mutable UnalignedRawBufferShadowPool unalignedRawShadows_{};
    mutable CpuMirrorStatCounters cpuMirrorStats_{};
    mutable std::array<NativeViewResIndexShard, kNativeViewResIndexShards> nativeViewResIndex_{};
    mutable std::atomic<uint64_t> nativeViewResIndexTotal_{0ull};

    static constexpr UINT64 kUnalignedCbvScratchBytes = 4ull * 1024ull * 1024ull;
    mutable std::mutex unalignedCbvScratchMutex_;
    mutable ComPtr<ID3D12Resource> unalignedCbvScratch_;
    mutable std::atomic<uint8_t*> unalignedCbvScratchMapped_{nullptr};
    mutable std::atomic<D3D12_GPU_VIRTUAL_ADDRESS> unalignedCbvScratchGpuBase_{0ull};
    mutable std::atomic<UINT64> unalignedCbvScratchCursor_{0ull};


    struct DeferredVaSlotRef {
        uint64_t heapId = 0ull;
        UINT slot = 0u;
        uint64_t pendingSeq = 0ull;
    };
    mutable descriptor_bridge_detail::SrwLock deferredVaIndexMutex_;
    mutable std::unordered_map<UINT64, std::vector<DeferredVaSlotRef>> deferredVaSlotIndex_;
    mutable std::atomic<uint64_t> deferredVaSlotCount_{0ull};

    struct DirectCbvQueueFence {
        ComPtr<ID3D12Fence> fence;
        UINT64 value = 0ull;
    };
    mutable std::mutex directCbvRetireMutex_;
    mutable std::vector<DirectCbvQueueFence> directCbvLatestFences_;
    mutable std::vector<DirectCbvQueueFence> directCbvDrainingFences_;
    mutable std::atomic<uint32_t> directCbvActiveGen_{0u};
    mutable std::atomic<bool> directCbvHasDrainingGen_{false};

    bool IsBindlessUmaBufferCandidate(ID3D12Resource* res) const noexcept
    {
        if (!res) {
            return false;
        }
        if (GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(res)) {
            return false;
        }
        if (bindlessBufFilterFn_.load(std::memory_order_acquire) != nullptr) {
            BindlessBufferUmaFilterFn fn = nullptr;
            void* ctx = nullptr;
            {
                std::shared_lock lock(bindlessBufFilterLock_);
                fn = bindlessBufFilterFn_.load(std::memory_order_relaxed);
                ctx = bindlessBufFilterCtx_;
            }
            if (fn) {
                return fn(ctx, res);
            }
        }
        return true;
    }

    void RetireCompletedDirectCbvBoundsLocked(bool allowFlip) const noexcept
    {
        if (!allowFlip && !directCbvHasDrainingGen_.load(std::memory_order_acquire)) {
            return;
        }
        std::unique_lock<std::mutex> lock(directCbvRetireMutex_, std::try_to_lock);
        if (!lock.owns_lock()) {
            return;
        }
        const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
        if (directCbvHasDrainingGen_.load(std::memory_order_relaxed)) {
            bool allDone = true;
            for (const auto& entry : directCbvDrainingFences_) {
                if (entry.fence && entry.fence->GetCompletedValue() < entry.value) {
                    allDone = false;
                    break;
                }
            }
            if (allDone) {
                const uint32_t drainingGen = 1u - (directCbvActiveGen_.load(std::memory_order_relaxed) & 1u);
                for (Heap* heap : viewHeaps) {
                    if (heap) {
                        heap->ClearDirectCbvBoundGeneration(drainingGen);
                    }
                }
                directCbvDrainingFences_.clear();
                directCbvHasDrainingGen_.store(false, std::memory_order_release);
            }
        }
        if (allowFlip && !directCbvHasDrainingGen_.load(std::memory_order_relaxed) &&
            !directCbvLatestFences_.empty()) {
            const uint32_t curActive = directCbvActiveGen_.load(std::memory_order_relaxed) & 1u;
            bool anyActiveBits = false;
            for (Heap* heap : viewHeaps) {
                if (heap && heap->directCbvGenHasBits_[curActive].load(std::memory_order_acquire) != 0u) {
                    anyActiveBits = true;
                    break;
                }
            }
            if (anyActiveBits) {
                const uint32_t nextGen = 1u - curActive;
                directCbvActiveGen_.store(nextGen, std::memory_order_release);
                for (Heap* heap : viewHeaps) {
                    if (heap) {
                        heap->directCbvActiveGen_.store(nextGen, std::memory_order_release);
                    }
                }
                try {
                    directCbvDrainingFences_ = directCbvLatestFences_;
                    directCbvHasDrainingGen_.store(true, std::memory_order_release);
                } catch (...) {
                    // On OOM keep draining conservative (bits stay set).
                }
                // If GPU already finished all snapshotted fences (e.g. Present waited), retire immediately.
                if (directCbvHasDrainingGen_.load(std::memory_order_relaxed)) {
                    bool alreadyDone = true;
                    for (const auto& entry : directCbvDrainingFences_) {
                        if (entry.fence && entry.fence->GetCompletedValue() < entry.value) {
                            alreadyDone = false;
                            break;
                        }
                    }
                    if (alreadyDone) {
                        for (Heap* heap : viewHeaps) {
                            if (heap) {
                                heap->ClearDirectCbvBoundGeneration(curActive);
                            }
                        }
                        directCbvDrainingFences_.clear();
                        directCbvHasDrainingGen_.store(false, std::memory_order_release);
                    }
                }
            }
        }
    }
};

} // namespace pc_compat
