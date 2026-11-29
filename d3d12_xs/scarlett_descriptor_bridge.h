#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include "core/uma/uma_budget_trim.h"
#include "scarlett_render_binding.h"
#include "scarlett_resource_proxy.h"
#include "view_reconcile/common.h"
#include "view_reconcile/format_tables.h"
#include "view_reconcile/desc_synthesis.h"
#include "view_reconcile/half_views_types.h"
#include "view_reconcile/half_views.h"
#include "view_reconcile/rtv.h"
#include "view_reconcile/dsv.h"
#include "view_reconcile/srv.h"
#include "view_reconcile/uav.h"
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
    enum class BufferSrvInspectStatus : uint8_t {
        NotBuffer = 0u,
        ResolvedBuffer = 1u,
        UnresolvedLazy = 2u,
    };

    BufferSrvInspectStatus InspectCpuMirrorBufferSrvEx(const CpuMirrorToken& token,
                                                       D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                                                       ComPtr<ID3D12Resource>& resource) const noexcept
    {
        if (token.magic != kCpuMirrorTokenMagic) {
            return BufferSrvInspectStatus::NotBuffer;
        }
        CpuMirrorToken effectiveToken = token;
        if (IsPendingRawToken(token)) {
            if (UnpackKind(token.kindAndGen) != kCpuMirrorKindLazySrv) {
                return BufferSrvInspectStatus::NotBuffer;
            }
            CpuMirrorToken resolved{};
            if (!ResolvePendingRawToken(token, false, resolved, nullptr)) {
                return BufferSrvInspectStatus::UnresolvedLazy;
            }
            effectiveToken = resolved;
        }
        const auto kind = UnpackKind(effectiveToken.kindAndGen);
        if (kind != kCpuMirrorKindSrv && kind != kCpuMirrorKindLazySrv) {
            return BufferSrvInspectStatus::NotBuffer;
        }
        const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store) {
            return BufferSrvInspectStatus::UnresolvedLazy;
        }
        const auto record = store->Lookup(effectiveToken.view.recordId, UnpackGen(effectiveToken.kindAndGen));
        if (!record || record->kind != kind) {
            return BufferSrvInspectStatus::UnresolvedLazy;
        }
        if (record->srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
            return BufferSrvInspectStatus::NotBuffer;
        }
        desc = record->srv;
        if (kind == kCpuMirrorKindLazySrv && record->lazyHandle) {
            if (const auto proxy = record->lazyHandle->AcquireStrong()) {
                resource = proxy->NativeResourceIfMaterialized();
            }
            return resource ? BufferSrvInspectStatus::ResolvedBuffer
                            : BufferSrvInspectStatus::UnresolvedLazy;
        }
        if (record->uavShadow.readOnly && record->uavShadow.sourceNativeResource &&
            record->uavShadow.copyByteSize > 0ull) {
            resource = record->uavShadow.sourceNativeResource;
            D3D12_SHADER_RESOURCE_VIEW_DESC srcDesc{};
            srcDesc.Format = DXGI_FORMAT_R32_TYPELESS;
            srcDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srcDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            const UINT64 startDword = record->uavShadow.srcByteOffset / 4ull;
            const UINT64 endByte =
                (record->uavShadow.srcByteOffset <= (UINT64_MAX - record->uavShadow.copyByteSize))
                    ? (record->uavShadow.srcByteOffset + record->uavShadow.copyByteSize)
                    : UINT64_MAX;
            const UINT64 endDword = (endByte <= (UINT64_MAX - 3ull))
                ? ((endByte + 3ull) / 4ull)
                : (UINT64_MAX / 4ull);
            const UINT64 numDwords = (endDword > startDword) ? (endDword - startDword) : 1ull;
            srcDesc.Buffer.FirstElement = startDword;
            srcDesc.Buffer.NumElements = static_cast<UINT>(
                (std::min<UINT64>)(numDwords, static_cast<UINT64>(UINT_MAX)));
            srcDesc.Buffer.StructureByteStride = 0u;
            srcDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            desc = srcDesc;
            return BufferSrvInspectStatus::ResolvedBuffer;
        }
        resource = record->resource;
        return resource ? BufferSrvInspectStatus::ResolvedBuffer
                        : BufferSrvInspectStatus::NotBuffer;
    }

    void InspectCpuMirrorBufferSrv(const CpuMirrorToken& token,
                                   D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                                   ComPtr<ID3D12Resource>& resource) const noexcept
    {
        (void)InspectCpuMirrorBufferSrvEx(token, desc, resource);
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
        UINT64 poolPressureDrains = 0;
    };

    static UINT ResolveDynamicSlotCount(UINT translatedCap, UINT titleCount) noexcept;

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

    class DynamicTableLease;

    struct DynamicTablePool {
        std::mutex mutex;
        std::vector<uint64_t> takenBits;
        // Non-owning entries. A lease unlinks itself under mutex before deletion.
        std::array<DynamicTableLease*, 256u> reusableSrvLeases{};
        std::atomic<UINT64> srvReuseHits{0ull};
        UINT capacity = 0;
        std::atomic<UINT> freeCount{0};
        std::atomic<UINT> tooLong{UINT_MAX};
        UINT base = 0;
        UINT cursor = 0;
        // Lease slots return to the pool when their fence-tracked keepAlive batch
        // retires. When an allocation cannot find a free run, the queue layer
        // registers this drain (invoked outside pool->mutex) so completed batches
        // retire immediately instead of waiting for the background worker poll.
        using PressureDrainFn = void (*)(void* context, UINT requestedSlots) noexcept;
        static std::atomic<PressureDrainFn> s_pressureDrainFn;
        static std::atomic<void*> s_pressureDrainCtx;
        static std::atomic<UINT64> s_pressureDrainCount;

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
            return TryAllocateLocked(count, outBase);
        }

        // One pressure-drain retry after a failed AllocateDynamicSlice: harvest
        // completed fence batches, then re-attempt under the pool mutex. The failed
        // attempt may have pinned tooLong at this exact count, so restore
        // allocatability before the retry since released slots can only help.
        bool AllocateDynamicSliceWithDrain(UINT count, UINT& outBase) noexcept
        {
            const PressureDrainFn drain = s_pressureDrainFn.load(std::memory_order_acquire);
            if (!drain) {
                return false;
            }
            s_pressureDrainCount.fetch_add(1u, std::memory_order_relaxed);
            drain(s_pressureDrainCtx.load(std::memory_order_acquire), count);
            std::lock_guard lock(mutex);
            if (tooLong.load(std::memory_order_relaxed) == count) {
                tooLong.store(UINT_MAX, std::memory_order_release);
            }
            return TryAllocateLocked(count, outBase);
        }

    private:
        bool TryAllocateLocked(UINT count, UINT& outBase) noexcept
        {
            const UINT size = capacity;
            if (count >= tooLong.load(std::memory_order_relaxed) ||
                count > freeCount.load(std::memory_order_relaxed)) {
                return false;
            }
            const auto reserve = [&](UINT start) noexcept {
                SetRange(start, count, true);
                freeCount.fetch_sub(count, std::memory_order_relaxed);
                cursor = (start + count) % size;
                outBase = base + start;
            };
            // Use the tightest free run for small tables when the pool is under
            // pressure. This keeps longer runs available for contiguous tables.
            const UINT available = freeCount.load(std::memory_order_relaxed);
            if (count <= 32u && available <= size / 8u) {
                UINT bestStart = 0u;
                UINT bestLength = UINT_MAX;
                UINT freeLength = 0u;
                for (UINT pos = 0u; pos < size && bestLength != count;) {
                    const UINT bit = pos & 63u;
                    const UINT span = (std::min)(64u - bit, size - pos);
                    const uint64_t word = takenBits[pos >> 6u] >> bit;
                    if ((word & 1u) == 0u) {
                        const UINT run = (std::min)(span, static_cast<UINT>(std::countr_zero(word)));
                        freeLength += run;
                        pos += run;
                    } else {
                        if (freeLength >= count && freeLength < bestLength) {
                            bestStart = pos - freeLength;
                            bestLength = freeLength;
                        }
                        freeLength = 0u;
                        pos += (std::min)(span, static_cast<UINT>(std::countr_one(word)));
                    }
                }
                if (freeLength >= count && freeLength < bestLength) {
                    bestStart = size - freeLength;
                    bestLength = freeLength;
                }
                if (bestLength != UINT_MAX) {
                    reserve(bestStart);
                    return true;
                }
                tooLong.store(count, std::memory_order_release);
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
                            reserve(i - run);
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
                                reserve((i + localPos) - run);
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

    public:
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

        ULONG STDMETHODCALLTYPE Release() override;

    private:
        friend class ScarlettDescriptorBridge;
        bool TryAddLiveReference() noexcept;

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
        std::vector<CpuMirrorToken> reuseTokens_;
        uint64_t reuseEpoch_ = 0ull;
        UINT reuseBucket_ = UINT_MAX;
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
        // Drain pressure is process-global (registered once by the queue layer).
        out.poolPressureDrains = DynamicTablePool::s_pressureDrainCount.load(std::memory_order_relaxed);
        return out;
    }

    void ForgetMirroredResource(
        ID3D12Resource* resource,
        bool allowComDeref = true,
        bool enqueueRebind = true) noexcept
    {
        if (!resource) {
            return;
        }
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
        unalignedRawShadows_.ForgetResource(resource, allowComDeref);
        if (CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
            store->ForgetResource(resource, allowComDeref);
        }
        PurgeNativeViewResource(resource, allowComDeref, enqueueRebind);
        // Invalidate tables resolved while the view records and heap slots
        // were being removed, as well as tables cached before the purge.
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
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
                       std::unique_ptr<Heap>& out);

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
                                         std::span<const uint32_t> halfViewRelSlots = {}) const noexcept;

    // Allocate from the same non-title heap region used by translated tables.
    // The command list and its submission fence retain the returned lease.
    HRESULT CreateTranslatedRawRootView(ID3D12DescriptorHeap* visibleHeap,
        ID3D12Resource* resource, UINT64 offset, UINT64 bytes, bool unordered,
        D3D12_GPU_DESCRIPTOR_HANDLE& outGpu, ComPtr<DynamicTableLease>& outLease,
        UINT* outByteBias = nullptr, bool allowUnalignedBias = true) const noexcept;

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
            if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                std::shared_lock heapLock(matchedHeap->heapMutex_);
                for (const auto& kv : matchedHeap->uavShadowSlots_) {
                    if (kv.first >= directSlots) {
                        continue;
                    }
                    const UavShadowEntry& sh = kv.second;
                    if (!sh.readOnly || !sh.sourceNativeResource || sh.copyByteSize == 0ull ||
                        GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(
                            sh.sourceNativeResource.Get())) {
                        continue;
                    }
                    D3D12_SHADER_RESOURCE_VIEW_DESC srcDesc{};
                    srcDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                    srcDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    srcDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    const UINT64 startDword = sh.srcByteOffset / 4ull;
                    const UINT64 endByte = (sh.srcByteOffset <= (UINT64_MAX - sh.copyByteSize))
                        ? (sh.srcByteOffset + sh.copyByteSize)
                        : UINT64_MAX;
                    const UINT64 endDword = (endByte <= (UINT64_MAX - 3ull))
                        ? ((endByte + 3ull) / 4ull)
                        : (UINT64_MAX / 4ull);
                    const UINT64 numDwords = (endDword > startDword) ? (endDword - startDword) : 1ull;
                    srcDesc.Buffer.FirstElement = startDword;
                    srcDesc.Buffer.NumElements = static_cast<UINT>(
                        (std::min<UINT64>)(numDwords, static_cast<UINT64>(UINT_MAX)));
                    srcDesc.Buffer.StructureByteStride = 0u;
                    srcDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                    outEntries.push_back(
                        DirectBufferSrvEntry{kv.first, sh.sourceNativeResource, srcDesc});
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
        thread_local std::vector<UINT> dirtySlots;
        dirtySlots.clear();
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
                                 bool allowDeferredUmaTex = true) const noexcept;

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
                                 bool* outDeduplicated = nullptr) noexcept;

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
                                  bool* outMirrored = nullptr) const;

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
                                     UINT encodedStride = 0u) noexcept;

    HRESULT CreateShaderResourceViewWithNativeCpu(ID3D12Resource* resource,
                                                  const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
                                                  void* outDescBytes = nullptr,
                                                  UINT outDescMaxBytes = 0u,
                                                  UINT* outDescBytesLen = nullptr,
                                                  bool* outMirrored = nullptr,
                                                  bool skipReconcileForTrustedBuffer = false);

    HRESULT CreateUnorderedAccessView(ID3D12Resource* resource, ID3D12Resource* counter,
                                      const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
    {
        return CreateUnorderedAccessViewWithNativeCpu(resource, counter, desc, dest, nullptr);
    }

    HRESULT CreateUnorderedAccessViewWithNativeCpu(ID3D12Resource* resource, ID3D12Resource* counter,
                                                   const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                                   D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                   D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
                                                   const D3D12_RESOURCE_DESC* knownNativeDesc = nullptr);

    HRESULT RecordLazyShaderResourceView(ScarlettResource* sr,
                                         const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                         D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                         D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu = nullptr,
                                         void* outDescBytes = nullptr,
                                         UINT outDescMaxBytes = 0u,
                                         UINT* outDescBytesLen = nullptr,
                                         bool* outMirrored = nullptr);

    HRESULT RecordDeferredUmaTextureSrv(
        const DeferredUmaTexMirrorDesc& deferredDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE dest,
        D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu = nullptr,
        uint8_t* outDescBytes = nullptr,
        UINT outDescMaxBytes = 0u,
        UINT* outDescBytesLen = nullptr,
        bool* outMirrored = nullptr) noexcept;

    HRESULT RecordLazyUnorderedAccessView(ScarlettResource* sr, ID3D12Resource* counter,
                                          const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                          D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                          D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu = nullptr);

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
    HRESULT InitializeViewHeaps(Heap& heap, UINT increment);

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
                                  UavShadowEntry* outShadowEntry = nullptr) const noexcept;

    void WriteRawTwinUavToHandles(const Heap& heap,
                                  ID3D12Resource* resource,
                                  const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis,
                                  ComPtr<ID3D12Resource>* outShadowRes = nullptr,
                                  UavShadowEntry* outShadowEntry = nullptr) const noexcept;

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
        const bool lazy = desc && byteCount <= 64u;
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
    void UpgradeMaterializedLazySlotsInRange(Heap& heap, UINT index, UINT count) const noexcept;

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
        if (!lease) {
            return {};
        }
        if (!heap.dynamicPool_->AllocateDynamicSlice(count, base) &&
            !heap.dynamicPool_->AllocateDynamicSliceWithDrain(count, base)) {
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

    HRESULT CreateVisibleHeap(const D3D12_DESCRIPTOR_HEAP_DESC& desc, const HeapOptions& options, Heap& heap);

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
                                        bool requireRestoreCommon = false);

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
        bool* outClobberedGraphicsAndHeaps = nullptr) const noexcept;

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
                 const void* rawMirrorSource = nullptr) const;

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

    static uint64_t ComputeEvictedTokenSig(uint64_t sig) noexcept
    {
        if (sig == 0ull) {
            return 0ull;
        }
        uint64_t e = sig ^ 0xD6E8FEB86659FD93ull;
        if (e == 0ull || e == sig || e == ComputeFailedTokenSig(sig)) {
            e = (sig ^ 0xA0761D6478BD642Full) | 1ull;
        }
        return e;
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
        if (stateSig == 0ull || stateSig == baseSig ||
            stateSig == ComputeFailedTokenSig(baseSig) || stateSig == ComputeEvictedTokenSig(baseSig)) {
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

    void PurgeNativeViewResource(
        ID3D12Resource* resource,
        bool allowComDeref = true,
        bool enqueueRebind = true) const noexcept;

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
                                    ComPtr<ID3D12Resource>* outScratchResource) const noexcept;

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
                                        UINT cbvTitleSize);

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
                                           ComPtr<ID3D12Resource>* outExtraShadowRes = nullptr) const noexcept;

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
                                bool rematerializeIfUninit = false,
                                bool allowDeferredTexCreate = true) const noexcept;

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
                                             ComPtr<ID3D12Resource>& outShadow) const noexcept;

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
                                         bool* outAttemptedDeferredCreate = nullptr) const noexcept;

    static bool ReadCpuMirrorSlotToken(const Heap& heap, UINT slot, CpuMirrorToken& token) noexcept;
    static bool ReadPendingRawSlotSignature(const Heap& heap, UINT slot, uint64_t expectedSeq,
                                            uint64_t& signature) noexcept;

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
            uint64_t mirrorSig = 0ull;
            if (!ReadPendingRawSlotSignature(heap, slot, expectedSeq, mirrorSig)) {
                return false;
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
            const bool copyVisible = (slot < heap.DirectVisibleCount());
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVis = copyVisible
                ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))}
                : D3D12_CPU_DESCRIPTOR_HANDLE{};
            const auto* const sigs = copyVisible
                ? heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire)
                : nullptr;
            const uint64_t prevSig = (sigs && slot < heap.lastSyncedTokenSigCount_)
                ? sigs[slot].load(std::memory_order_acquire)
                : 0ull;
            const bool wasEvicted = (mirrorSig != 0ull && prevSig == ComputeEvictedTokenSig(mirrorSig));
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
                if (copyVisible && mirrorSig != 0ull) {
                    (void)heap.EnsureLastSyncedTokenSigs();
                    heap.StoreLastSyncedTokenSig(
                        slot, committedOk ? mirrorSig : ComputeFailedTokenSig(mirrorSig));
                    if (committedOk && wasEvicted) {
                        d3d12_internal::cmdlist3d::uma_internal::NoteColdBindlessSlotRestored();
                    }
                }
            };
            if (isDeferredUmaTex) {
                updateSlotShadowLocked(UavShadowEntry{});
                CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                if (copyVisible && heap.HasRawTwinSlot(slot)) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                }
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
                    heap.initialized_[slot].store(
                        (!preMatDeferredOk && !allowDeferredTexCreate)
                            ? Heap::kSlotStateUninitialized : Heap::kSlotStateNative,
                        std::memory_order_release);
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
                const D3D12_CPU_DESCRIPTOR_HANDLE rawPrimary = copyVisible
                    ? heap.RawTwinVisibleCpuAt(slot) : heap.RawTwinStagingCpuAt(slot);
                const D3D12_CPU_DESCRIPTOR_HANDLE rawStaging = copyVisible
                    ? heap.RawTwinStagingCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
                const Heap* rawHeap = (rawPrimary.ptr != 0u || rawStaging.ptr != 0u) ? &heap : nullptr;
                if (matPrimary.ptr != 0u &&
                    MaterializeCpuMirrorTokenIntoSlot(
                        realTok, matPrimary, matStaging,
                        retainedRes, retainedCounter, encodedStride,
                        &shadowEntry, &matSrvDesc, false, rawHeap, rawPrimary, rawStaging)) {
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
                    if (!ReadPendingRawSlotSignature(heap, slot, snapSeq, tokSig)) {
                        continue;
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
                            auto* const sigs = heap.EnsureLastSyncedTokenSigs();
                            const bool wasEvicted =
                                (sigs && slot < heap.lastSyncedTokenSigCount_ &&
                                 sigs[slot].load(std::memory_order_acquire) == ComputeEvictedTokenSig(tokSig));
                            heap.StoreLastSyncedTokenSig(slot, tokSig);
                            if (wasEvicted) {
                                d3d12_internal::cmdlist3d::uma_internal::NoteColdBindlessSlotRestored();
                            }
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
                                         bool* outAttemptedDeferredCreate = nullptr) const noexcept;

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
                                PendingRawMaterializeResult* outResult) const noexcept;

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
