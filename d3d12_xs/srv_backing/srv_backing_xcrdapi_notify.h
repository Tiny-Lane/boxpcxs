#pragma once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "../../common/pc_compat_config.h"
#include "../../common/pc_compat_hash.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../memory/scarlett_memory_domains.h"
#include "../uma_upload/uma_upload_memory.h"
#include "srv_backing_layout.h"
#include "../uma_upload/uma_upload_detile.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cwchar>

namespace pc_compat::srv_backing {

// =============================================================================
// 1. Dynamic XCRDAPI.dll Write-Completion Push-Notification Consumer
//    (Zero static import: resolves via GetModuleHandleA("XCRDAPI.dll")).
// =============================================================================

struct XcrdapiWriteRangePod {
    void* destVa;
    uint64_t byteSize;
};

using PfnXcrdapiWriteNotifyCallback = void(WINAPI*)(
    void* destVa,
    uint64_t byteSize,
    void* userContext);
using PfnXcrdapiRegisterWriteNotifyCallback = BOOL(WINAPI*)(
    PfnXcrdapiWriteNotifyCallback callback,
    void* userContext);
using PfnXcrdapiDrainCompletedWriteRanges = uint32_t(WINAPI*)(
    XcrdapiWriteRangePod* outRanges,
    uint32_t maxRanges,
    uint64_t* ioCursor);
using XcrdapiExtraRangeListenerFn = void(*)(uint64_t va, uint64_t bytes) noexcept;
using XcrdapiExtraInvalidateListenerFn = void(*)() noexcept;

struct XcrdapiNotifyStats {
    uint64_t drainedRanges = 0ull;
    uint64_t drainedBytes = 0ull;
    uint64_t dirtyHits = 0ull;
    uint64_t cleanSkips = 0ull;
    uint64_t currentEpoch = 0ull;
    bool connected = false;
};

// Visit additional address spans for one write. Both texture and buffer dirty
// tracking consume this observation so neither re-queries XMem for the same alias.
template<class Visitor>
bool VisitXcrdapiWriteAliases(uint64_t va, uint64_t bytes, Visitor visit) noexcept
{
    if (bytes == 0ull || bytes > UINT64_MAX - va) return false;
    constexpr uint64_t kFastPage = 64ull * 1024ull;
    constexpr uint64_t kSlowPage = 4ull * 1024ull;
    const auto streamingCanonicalSpan = [](uint64_t start, uint64_t end) noexcept -> uint64_t {
        uint64_t firstA = 0, firstB = 0, lastA = 0, lastB = 0;
        const uint64_t startPage = start & ~(kFastPage - 1ull);
        const uint64_t endPage = (end - 1ull) & ~(kFastPage - 1ull);
        if (!ResolveStreamingPoolPeerPages(start, firstA, firstB) || firstA < 0x10000ull ||
            !ResolveStreamingPoolPeerPages(end - 1ull, lastA, lastB) || lastA < firstA) {
            return 0ull;
        }
        if (firstA == startPage && lastA == endPage) return start;
        if (firstB != startPage || lastB != endPage || lastA - firstA != lastB - firstB) return 0ull;
        return firstA + (start - firstB);
    };
    const uint64_t end = va + bytes;
    const bool maybeStreaming = IsAddressInStreamingPagePool(va, bytes);
    const uint64_t canonical = maybeStreaming ? streamingCanonicalSpan(va, end) : 0ull;
    if (canonical && canonical != va) visit(canonical, bytes);

    UINT64 cpu = va;
    const DWORD state = mapped_identity::QueryUmaRange(va, static_cast<SIZE_T>(bytes), &cpu);
    if (state == MEM_COMMIT && cpu != va && cpu != canonical) {
        visit(cpu, bytes);
    }
    if (state != MEM_RESERVE && (!maybeStreaming || canonical)) return true;
    // A range that crosses a pool boundary or contains mixed mappings needs
    // smaller observations. Very large writes invalidate consumers conservatively.
    if (bytes > 256ull * 1024ull * 1024ull) return false;

    for (uint64_t start = va; start < end;) {
        const uint64_t count = (std::min)(end - start, kFastPage - start % kFastPage);
        const uint64_t chunkEnd = start + count;
        const uint64_t canon = canonical ? canonical + (start - va)
            : (maybeStreaming ? streamingCanonicalSpan(start, chunkEnd) : 0ull);
        if (!canonical && canon && canon != start) visit(canon, count);
        if (state == MEM_RESERVE) {
            const auto emit = [&](uint64_t base, uint64_t size, uint64_t peer) noexcept {
                if (peer != base && (!canon || peer != canon + (base - start))) visit(peer, size);
            };
            UINT64 peer = start;
            const DWORD part = mapped_identity::QueryUmaRange(start, static_cast<SIZE_T>(count), &peer);
            if (part == MEM_COMMIT) {
                emit(start, count, peer);
            } else if (part == MEM_RESERVE && count > kSlowPage - start % kSlowPage) {
                for (uint64_t sub = start; sub < chunkEnd;) {
                    const uint64_t size = (std::min)(chunkEnd - sub, kSlowPage - sub % kSlowPage);
                    UINT64 subPeer = sub;
                    if (mapped_identity::QueryUmaRange(sub, static_cast<SIZE_T>(size), &subPeer) == MEM_COMMIT) {
                        emit(sub, size, subPeer);
                    }
                    sub += size;
                }
            }
        }
        start = chunkEnd;
    }
    return true;
}

class XcrdapiDirtyRangeTracker final {
public:
    static constexpr size_t kPageTableSize = 16384u;
    static_assert((kPageTableSize & (kPageTableSize - 1u)) == 0u);
    static constexpr size_t kPageTableMask = kPageTableSize - 1u;
    static constexpr uint64_t kPageShift = 16u; // 64 KiB streaming page granularity
    static constexpr uint64_t kMaxPagesPerRange = 2048ull;
    static constexpr uint32_t kDrainBatchSize = 256u;

    static XcrdapiDirtyRangeTracker& Instance() noexcept
    {
        static auto* s_instance = new XcrdapiDirtyRangeTracker();
        return *s_instance;
    }

    bool IsConnected() const noexcept
    {
        return callbackConnected_.load(std::memory_order_acquire) ||
               drainFn_.load(std::memory_order_acquire) != nullptr;
    }

    bool IsCallbackConnected() const noexcept
    {
        return callbackConnected_.load(std::memory_order_acquire);
    }

    uint64_t CurrentEpoch() const noexcept
    {
        return globalEpoch_.load(std::memory_order_acquire);
    }

    // Registers optional secondary listeners (e.g. UMA buffer refresh tracker) so
    // d3d12_xs installs only one XCRDAPI.dll write-notification consumer process-wide.
    void RegisterExtraListeners(
        XcrdapiExtraRangeListenerFn onRange,
        XcrdapiExtraInvalidateListenerFn onInvalidate) noexcept
    {
        const auto prevRange = extraRangeListener_.load(std::memory_order_acquire);
        const bool hadRange = prevRange != nullptr;
        if (onInvalidate && extraInvalidateListener_.load(std::memory_order_relaxed) != onInvalidate) {
            extraInvalidateListener_.store(onInvalidate, std::memory_order_release);
        }
        if (onRange && prevRange != onRange) {
            extraRangeListener_.store(onRange, std::memory_order_release);
        }
        // If XCRDAPI writes were already recorded before this listener registered,
        // conservatively invalidate the secondary tracker once so early writes are not missed.
        if (!hadRange && onInvalidate && nextEpoch_.load(std::memory_order_acquire) > 0ull) {
            onInvalidate();
        }
    }

    // Ensures push callback (or ring-drain fallback) is hooked to XCRDAPI.dll,
    // and drains pending ring entries when operating in fallback mode.
    uint32_t DrainThrottled(bool force = false) noexcept
    {
        EnsureConnected();
        if (callbackConnected_.load(std::memory_order_acquire)) {
            return 0u;
        }
        PfnXcrdapiDrainCompletedWriteRanges fn = drainFn_.load(std::memory_order_acquire);
        if (!fn) {
            return 0u;
        }
        return DrainFromRing(fn, force);
    }

    // Records a direct CPU texture/resource write (e.g. ID3D12Resource::Unmap on
    // a DEFAULT-heap Xbox UMA texture) into the dirty-range epoch table and its
    // UMA alias so streaming and placed texture rechecks refresh promptly.
    void RecordCpuWriteRange(uint64_t va, uint64_t byteSize) noexcept
    {
        if (va < 0x10000ull || byteSize == 0ull) {
            return;
        }
        RecordCompletedRange(va, byteSize);
    }

private:
    static void WINAPI OnPushWriteNotify(void* destVa, uint64_t byteSize, void* /*userContext*/) noexcept
    {
        const uint64_t va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(destVa));
        if (va < 0x10000ull || byteSize == 0ull) {
            return;
        }
        Instance().RecordCompletedRange(va, byteSize);
    }

    void RecordCompletedRange(uint64_t va, uint64_t sz) noexcept
    {
        const uint64_t epoch = nextEpoch_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        MarkRangeWithAlias(va, sz, epoch, extraRangeListener_.load(std::memory_order_acquire),
            extraInvalidateListener_.load(std::memory_order_acquire));
        AtomicMaxRelease(globalEpoch_, epoch);
        drainedRanges_.fetch_add(1ull, std::memory_order_relaxed);
        drainedBytes_.fetch_add(sz, std::memory_order_relaxed);
    }

    void MarkRangeWithAlias(uint64_t va, uint64_t sz, uint64_t epoch,
                            XcrdapiExtraRangeListenerFn onRange,
                            XcrdapiExtraInvalidateListenerFn onInvalidate) noexcept
    {
        const auto apply = [&](uint64_t address, uint64_t size) noexcept {
            MarkRangePages(address, size, epoch);
            if (onRange) onRange(address, size);
        };
        apply(va, sz);
        if (!VisitXcrdapiWriteAliases(va, sz, apply)) {
            AtomicMaxRelease(bulkResetEpoch_, epoch);
            if (onInvalidate) onInvalidate();
        }
    }

    uint32_t DrainFromRing(PfnXcrdapiDrainCompletedWriteRanges fn, bool force) noexcept
    {
        if (!force) {
            const uint64_t nowMs = ::GetTickCount64();
            const uint64_t lastMs = lastDrainMs_.load(std::memory_order_relaxed);
            if (nowMs == lastMs) {
                return 0u;
            }
        }
        if (draining_.test_and_set(std::memory_order_acquire)) {
            return 0u;
        }

        uint32_t totalDrained = 0u;
        bool drainedToEmpty = false;
        XcrdapiWriteRangePod batch[kDrainBatchSize]{};
        const auto rangeListener = extraRangeListener_.load(std::memory_order_acquire);
        const auto invListener = extraInvalidateListener_.load(std::memory_order_acquire);
        for (uint32_t round = 0u; round < 4u; ++round) {
            const uint64_t previousCursor = cursor_;
            const uint32_t n = fn(batch, kDrainBatchSize, &cursor_);
            const bool lostRanges = cursor_ < previousCursor ||
                cursor_ - previousCursor > n;
            if (n == 0u && !lostRanges) {
                drainedToEmpty = true;
                break;
            }
            totalDrained += n;
            // Publish after all page marks so readers cannot snapshot an epoch
            // whose dirty records are missing.
            const uint64_t epoch = nextEpoch_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (lostRanges) {
                AtomicMaxRelease(bulkResetEpoch_, epoch);
                if (invListener) {
                    invListener();
                }
            }
            uint64_t batchBytes = 0ull;
            for (uint32_t i = 0u; i < n; ++i) {
                const uint64_t va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(batch[i].destVa));
                const uint64_t sz = batch[i].byteSize;
                if (va < 0x10000ull || sz == 0ull) {
                    continue;
                }
                batchBytes += sz;
                MarkRangeWithAlias(va, sz, epoch, rangeListener, invListener);
            }
            AtomicMaxRelease(globalEpoch_, epoch);
            drainedRanges_.fetch_add(n, std::memory_order_relaxed);
            drainedBytes_.fetch_add(batchBytes, std::memory_order_relaxed);
            if (n < kDrainBatchSize) {
                drainedToEmpty = true;
                break;
            }
        }
        // Only stamp the 1ms throttle once the ring is actually empty; if more than
        // 4 * kDrainBatchSize ranges were queued, allow the next call to continue immediately.
        if (drainedToEmpty) {
            lastDrainMs_.store(::GetTickCount64(), std::memory_order_relaxed);
        }
        draining_.clear(std::memory_order_release);
        return totalDrained;
    }

public:

    // Lock-free O(pages) query checking whether DirectStorage wrote any 64 KiB page
    // intersecting [va, va + bytes) after sinceEpoch.
    bool WasRangeWrittenSince(uint64_t va, uint64_t bytes, uint64_t sinceEpoch) const noexcept
    {
        if (va == 0ull || bytes == 0ull) {
            return false;
        }
        const uint64_t curGlobal = globalEpoch_.load(std::memory_order_acquire);
        if (curGlobal == 0ull || curGlobal <= sinceEpoch) {
            cleanSkips_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        if (bulkResetEpoch_.load(std::memory_order_acquire) > sinceEpoch) {
            dirtyHits_.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }
        const uint64_t endVa = (bytes > UINT64_MAX - va) ? UINT64_MAX : (va + bytes - 1ull);
        const uint64_t firstPage = va >> kPageShift;
        const uint64_t lastPage = endVa >> kPageShift;
        if (lastPage < firstPage || (lastPage - firstPage) >= kMaxPagesPerRange) {
            dirtyHits_.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }
        for (uint64_t p = firstPage; p <= lastPage; ++p) {
            const uint64_t pe = pageEpochs_[HashPage(p) & kPageTableMask].load(std::memory_order_acquire);
            if (pe > sinceEpoch) {
                dirtyHits_.fetch_add(1ull, std::memory_order_relaxed);
                return true;
            }
        }
        cleanSkips_.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    XcrdapiNotifyStats SnapshotStats() const noexcept
    {
        return XcrdapiNotifyStats{
            drainedRanges_.load(std::memory_order_relaxed),
            drainedBytes_.load(std::memory_order_relaxed),
            dirtyHits_.load(std::memory_order_relaxed),
            cleanSkips_.load(std::memory_order_relaxed),
            globalEpoch_.load(std::memory_order_acquire),
            IsConnected(),
        };
    }

private:
    XcrdapiDirtyRangeTracker() noexcept = default;

    static size_t HashPage(uint64_t pageIndex) noexcept
    {
        return static_cast<size_t>(pc_compat::hash::SplitMix64(pageIndex));
    }

    static void AtomicMaxRelease(std::atomic<uint64_t>& dst, uint64_t val) noexcept
    {
        uint64_t cur = dst.load(std::memory_order_relaxed);
        while (cur < val) {
            if (dst.compare_exchange_weak(
                    cur, val, std::memory_order_release, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    void MarkRangePages(uint64_t va, uint64_t bytes, uint64_t epoch) noexcept
    {
        const uint64_t endVa = (bytes > UINT64_MAX - va) ? UINT64_MAX : (va + bytes - 1ull);
        const uint64_t firstPage = va >> kPageShift;
        const uint64_t lastPage = endVa >> kPageShift;
        if (lastPage < firstPage || (lastPage - firstPage) >= kMaxPagesPerRange) {
            AtomicMaxRelease(bulkResetEpoch_, epoch);
            return;
        }
        for (uint64_t p = firstPage; p <= lastPage; ++p) {
            AtomicMaxRelease(pageEpochs_[HashPage(p) & kPageTableMask], epoch);
        }
    }

    void EnsureConnected() noexcept
    {
        if (callbackConnected_.load(std::memory_order_acquire) ||
            drainFn_.load(std::memory_order_acquire) != nullptr) {
            return;
        }
        const uint64_t nowMs = ::GetTickCount64();
        const uint64_t prevProbeMs = lastModuleProbeMs_.load(std::memory_order_relaxed);
        if (prevProbeMs != 0ull && nowMs >= prevProbeMs && (nowMs - prevProbeMs) < 64ull) {
            return;
        }
        HMODULE hMod = ::GetModuleHandleA("XCRDAPI.dll");
        if (!hMod) {
            lastModuleProbeMs_.store(nowMs, std::memory_order_relaxed);
            return;
        }
        if (hMod == checkedModule_.load(std::memory_order_acquire)) {
            return;
        }
        AcquireSRWLockExclusive(&connectLock_);
        if (!callbackConnected_.load(std::memory_order_acquire) &&
            drainFn_.load(std::memory_order_acquire) == nullptr &&
            hMod != checkedModule_.load(std::memory_order_acquire)) {
            const auto regFn = reinterpret_cast<PfnXcrdapiRegisterWriteNotifyCallback>(
                ::GetProcAddress(hMod, "XcrdapiRegisterWriteNotifyCallback"));
            const auto drainFn = reinterpret_cast<PfnXcrdapiDrainCompletedWriteRanges>(
                ::GetProcAddress(hMod, "XcrdapiDrainCompletedWriteRanges"));
            if (regFn != nullptr && regFn(&OnPushWriteNotify, nullptr) != FALSE) {
                callbackConnected_.store(true, std::memory_order_release);
            } else if (drainFn != nullptr) {
                DrainFromRing(drainFn, true);
                drainFn_.store(drainFn, std::memory_order_release);
            } else {
                checkedModule_.store(hMod, std::memory_order_release);
            }
        }
        ReleaseSRWLockExclusive(&connectLock_);
    }

    SRWLOCK connectLock_ = SRWLOCK_INIT;
    std::atomic<bool> callbackConnected_{false};
    std::atomic<PfnXcrdapiDrainCompletedWriteRanges> drainFn_{nullptr};
    std::atomic<HMODULE> checkedModule_{nullptr};
    std::atomic<uint64_t> lastModuleProbeMs_{0ull};
    std::atomic<XcrdapiExtraRangeListenerFn> extraRangeListener_{nullptr};
    std::atomic<XcrdapiExtraInvalidateListenerFn> extraInvalidateListener_{nullptr};
    std::atomic_flag draining_ = ATOMIC_FLAG_INIT;
    uint64_t cursor_ = 0ull;
    std::atomic<uint64_t> lastDrainMs_{0ull};
    std::atomic<uint64_t> nextEpoch_{0ull};
    std::atomic<uint64_t> globalEpoch_{0ull};
    std::atomic<uint64_t> bulkResetEpoch_{0ull};
    std::array<std::atomic<uint64_t>, kPageTableSize> pageEpochs_{};
    mutable std::atomic<uint64_t> drainedRanges_{0ull};
    mutable std::atomic<uint64_t> drainedBytes_{0ull};
    mutable std::atomic<uint64_t> dirtyHits_{0ull};
    mutable std::atomic<uint64_t> cleanSkips_{0ull};
};

// =============================================================================
// 2. Mip-on-Demand Virtual Page Presence Probing & Clamping
// =============================================================================

inline bool IsMipOnDemandEnabled() noexcept
{
    static const bool s_enabled =
        pc_compat::ReadEnvBoolFlag(L"PC_COMPAT_D3D12_MIP_ON_DEMAND", true);
    return s_enabled;
}

inline constexpr UINT64 kMipOnDemandMinTotalBytes = 64ull * 1024ull;

inline bool IsValidBaseMipForFormat(
    D3D12_RESOURCE_DIMENSION dim,
    UINT64 fullWidth,
    UINT fullHeight,
    UINT baseMip,
    bool isBcFormat) noexcept
{
    if (!isBcFormat) {
        return true;
    }
    if (dim == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        return false;
    }
    const UINT64 w = (baseMip >= 64u) ? 1ull : (std::max)(1ull, fullWidth >> baseMip);
    const UINT h = (baseMip >= 32u) ? 1u : (std::max)(1u, fullHeight >> baseMip);
    return (w >= 4ull) && (h >= 4u) && ((w & 3ull) == 0ull) && ((h & 3u) == 0u);
}

// Finds the coarsest legal baseMip (highest mip index) whose dimensions satisfy
// D3D12 BC 4x4 alignment constraints (or layout.mipLevels - 1 for non-BC formats).
inline UINT ComputeCoarsestValidBaseMip(
    D3D12_RESOURCE_DIMENSION dim,
    UINT64 fullWidth,
    UINT fullHeight,
    UINT effectiveMips,
    bool isBcFormat) noexcept
{
    if (effectiveMips <= 1u) {
        return 0u;
    }
    for (UINT m = effectiveMips; m-- > 0u;) {
        if (IsValidBaseMipForFormat(dim, fullWidth, fullHeight, m, isBcFormat)) {
            return m;
        }
    }
    return 0u;
}

// Returns the exact byte span [0 .. heldBytes) occupied by mips [baseMip .. mipLevels - 1]
// across all slices. For tiled RDNA2 textures where mip 0 sits at the highest offset and
// unstreamed top mips can alias neighboring textures in virtual memory, clamping probes,
// dirty checks, and hashes to heldBytes prevents reading or hashing adjacent textures.
inline UINT64 ComputeHeldBytesForBaseMip(
    const ScarlettTextureLayout& layout,
    UINT baseMip) noexcept
{
    if (layout.totalSizeBytes == 0u || layout.mipLevels == 0u) {
        return 0ull;
    }
    if (baseMip == 0u) {
        return static_cast<UINT64>(layout.totalSizeBytes);
    }
    const UINT clampedBase = (baseMip < layout.mipLevels) ? baseMip : (layout.mipLevels - 1u);
    const size_t lastSliceOff = (layout.slices > 1u)
        ? static_cast<size_t>(layout.slices - 1u) * layout.arrayStrideBytes
        : 0u;
    size_t maxEnd = 0u;
    for (UINT m = clampedBase; m < layout.mipLevels; ++m) {
        const auto& mip = layout.mips[m];
        size_t mipEnd = mip.offsetBytes + layout.SubresourceBytes(mip);
        if (mip.inMipTail && layout.MinResidentBytes() > mipEnd) {
            mipEnd = layout.MinResidentBytes();
        }
        const size_t sliceEnd = (mipEnd <= layout.totalSizeBytes && lastSliceOff <= layout.totalSizeBytes - mipEnd)
            ? (lastSliceOff + mipEnd)
            : layout.totalSizeBytes;
        if (sliceEnd > maxEnd) {
            maxEnd = sliceEnd;
        }
    }
    if (maxEnd == 0u || maxEnd > layout.totalSizeBytes) {
        maxEnd = layout.totalSizeBytes;
    }
    return static_cast<UINT64>(maxEnd);
}

// Computes the coarsest legal baseMip that covers requestedMinMip without discarding
// resident tail mips (tailMip..mipLevels-1 share offset 0) or violating BC 4x4 alignment.
inline UINT ComputeHeldBaseMip(
    const ScarlettTextureLayout& layout,
    D3D12_RESOURCE_DIMENSION dim,
    UINT64 fullWidth,
    UINT fullHeight,
    bool isBcFormat,
    UINT requestedMinMip) noexcept
{
    const bool isTiledLayout = (layout.pattern2d != nullptr || layout.pattern3d != nullptr);
    if (!IsMipOnDemandEnabled() || !isTiledLayout || layout.mipLevels <= 1u || requestedMinMip == 0u) {
        return 0u;
    }
    UINT base = (requestedMinMip < layout.mipLevels) ? requestedMinMip : (layout.mipLevels - 1u);
    if (layout.firstTailMip < layout.mipLevels && base > layout.firstTailMip) {
        base = layout.firstTailMip;
    }
    while (base > 0u && !IsValidBaseMipForFormat(dim, fullWidth, fullHeight, base, isBcFormat)) {
        --base;
    }
    return base;
}

inline bool ScanUmaSpanHasNonZeroBytesSeh(UINT64 cpuVa, size_t len) noexcept
{
    if (cpuVa == 0ull || len == 0u) {
        return false;
    }
    __try {
        const auto* ptr = reinterpret_cast<const uint8_t*>(static_cast<UINT_PTR>(cpuVa));
        size_t i = 0u;
        while (i + 8u <= len) {
            uint64_t word = 0ull;
            std::memcpy(&word, ptr + i, sizeof(word));
            if (word != 0ull) {
                return true;
            }
            i += 8u;
        }
        while (i < len) {
            if (ptr[i] != 0u) {
                return true;
            }
            ++i;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return false;
}

// Checks whether any committed byte in mips [startMip .. endMipExclusive) is non-zero.
// Stops immediately at the first non-zero 64-bit word. Used to prevent replacing a
// visible coarse texture with newly-mapped but still all-zero fine mip pages.
inline bool HasNonZeroBytesInMipRange(
    const ScarlettTextureLayout& layout,
    UINT64 baseVa,
    UINT startMip,
    UINT endMipExclusive) noexcept
{
    if (baseVa == 0ull || layout.mipLevels == 0u || layout.totalSizeBytes == 0u ||
        startMip >= layout.mipLevels) {
        return false;
    }
    const UINT endMip = (endMipExclusive < layout.mipLevels) ? endMipExclusive : layout.mipLevels;
    if (startMip >= endMip) {
        return false;
    }
    for (UINT m = startMip; m < endMip; ++m) {
        const auto& mip = layout.mips[m];
        const size_t subBytes = layout.SubresourceBytes(mip);
        if (subBytes == 0u) {
            continue;
        }
        if (m > startMip && mip.inMipTail) {
            const auto& prevMip = layout.mips[m - 1u];
            if (prevMip.inMipTail &&
                mip.offsetBytes == prevMip.offsetBytes &&
                subBytes == layout.SubresourceBytes(prevMip)) {
                continue;
            }
        }
        for (UINT slice = 0u; slice < layout.slices; ++slice) {
            const size_t sliceOff = static_cast<size_t>(slice) * layout.arrayStrideBytes;
            if (mip.offsetBytes > layout.totalSizeBytes || sliceOff > layout.totalSizeBytes - mip.offsetBytes) {
                continue;
            }
            const size_t off = sliceOff + mip.offsetBytes;
            const size_t len = (std::min)(subBytes, layout.totalSizeBytes - off);
            if (len == 0u || static_cast<UINT64>(off) > UINT64_MAX - baseVa) {
                continue;
            }
            const auto probe = QueryUmaRangeStateFastCached(
                baseVa + static_cast<UINT64>(off), len);
            if (!probe.readable) {
                continue;
            }
            const UINT64 readVa = (probe.cpuVa != 0ull)
                ? probe.cpuVa
                : (baseVa + static_cast<UINT64>(off));
            if (ScanUmaSpanHasNonZeroBytesSeh(readVa, len)) {
                return true;
            }
        }
    }
    return false;
}

// Probes which top mip levels of [titleAddr .. titleAddr + layout.totalSizeBytes) are
// actually backed by committed/readable virtual pages (via lock-free Tier-1 xmem
// bitmap + Tier-2 VirtualQuery interval cache).
// Outputs:
//   outAllocatedBaseMip : clamped base mip level to allocate (0 = full-res; >0 = clamped)
//   outResolvedBaseVa   : resolved CPU VA corresponding to titleAddr (alias-resolved if needed)
//   outAnyMipMapped     : true if at least one mip in [outAllocatedBaseMip, mips) is committed
//   outHeldBytes        : optional byte span owned by [outAllocatedBaseMip .. mips - 1]
using ForeignTextureRangeOverlapFn =
    bool (*)(const void* ctx, UINT64 rangeStart, UINT64 rangeEnd) noexcept;

inline void ProbeMipOnDemandActiveBase(
    const ScarlettTextureLayout& layout,
    D3D12_RESOURCE_DIMENSION dim,
    UINT64 fullWidth,
    UINT fullHeight,
    bool isBcFormat,
    UINT64 titleAddr,
    UINT minMipFloor,
    UINT& outAllocatedBaseMip,
    UINT64& outResolvedBaseVa,
    bool& outAnyMipMapped,
    UINT64* outHeldBytes = nullptr,
    ForeignTextureRangeOverlapFn isForeignRangeFn = nullptr,
    const void* isForeignRangeCtx = nullptr) noexcept
{
    outAllocatedBaseMip = 0u;
    outResolvedBaseVa = titleAddr;
    outAnyMipMapped = false;
    if (outHeldBytes) {
        *outHeldBytes = static_cast<UINT64>(layout.totalSizeBytes);
    }
    if (titleAddr == 0ull || layout.mipLevels == 0u || layout.totalSizeBytes == 0u) {
        return;
    }

    const UINT viewedHeldBase = ComputeHeldBaseMip(
        layout, dim, fullWidth, fullHeight, isBcFormat, minMipFloor);
    const bool isTiledLayout = (layout.pattern2d != nullptr || layout.pattern3d != nullptr);
    const bool allowClamp =
        IsMipOnDemandEnabled() &&
        isTiledLayout &&
        layout.mipLevels > 1u &&
        (viewedHeldBase > 0u || layout.totalSizeBytes >= kMipOnDemandMinTotalBytes);

    const UINT64 aliasedAddr = TranslateScarlettUmaAliasCached(titleAddr);
    const bool hasDistinctAlias = (aliasedAddr != 0ull && aliasedAddr != titleAddr);
    // Never probe unviewed top mips [0 .. viewedHeldBase - 1] on tiled streaming textures:
    // Streaming titles may alias unstreamed top mip VAs with neighboring resident textures.
    const UINT startMip = (viewedHeldBase > 0u)
        ? viewedHeldBase
        : ((minMipFloor < layout.mipLevels) ? minMipFloor : (layout.mipLevels - 1u));

    auto isMipCommitted = [&](UINT level, UINT64 baseVa, UINT64& outCpuBase) noexcept -> bool {
        const auto& m = layout.mips[level];
        if (layout.SubresourceBytes(m) == 0u) {
            return false;
        }
        outCpuBase = baseVa;
        for (UINT slice = 0u; slice < layout.slices; ++slice) {
            const size_t sliceOff = static_cast<size_t>(slice) * layout.arrayStrideBytes;
            if (m.offsetBytes > layout.totalSizeBytes || sliceOff > layout.totalSizeBytes - m.offsetBytes) {
                return false;
            }
            const size_t off = sliceOff + m.offsetBytes;
            const size_t len = (std::min)(layout.SubresourceBytes(m), layout.totalSizeBytes - off);
            if (len == 0u || static_cast<UINT64>(off) > UINT64_MAX - baseVa) {
                return false;
            }
            // Reject only non-tail top mips whose exact byte span overlaps a foreign
            // placed texture; never reject higher-offset resident mip-tails because a
            // neighbor texture sits inside an unstreamed top-mip VA hole.
            const UINT64 mipStartVa = baseVa + static_cast<UINT64>(off);
            const UINT64 mipEndVa = (static_cast<UINT64>(len) > UINT64_MAX - mipStartVa)
                ? UINT64_MAX
                : (mipStartVa + static_cast<UINT64>(len));
            if (isForeignRangeFn != nullptr &&
                level < layout.firstTailMip &&
                isForeignRangeFn(isForeignRangeCtx, mipStartVa, mipEndVa)) {
                return false;
            }
            const auto probe = QueryUmaRangeStateFastCached(
                mipStartVa, len);
            if (!probe.readable) {
                return false;
            }
            if (slice == 0u && probe.cpuVa != 0ull && probe.cpuVa >= static_cast<UINT64>(off)) {
                outCpuBase = probe.cpuVa - static_cast<UINT64>(off);
            }
        }
        return true;
    };

    UINT firstMapped = layout.mipLevels;
    UINT64 resolvedBase = titleAddr;
    for (UINT m = startMip; m < layout.mipLevels; ++m) {
        UINT64 candidateBase = titleAddr;
        if (isMipCommitted(m, titleAddr, candidateBase)) {
            firstMapped = m;
            resolvedBase = candidateBase;
            break;
        }
        if (hasDistinctAlias && isMipCommitted(m, aliasedAddr, candidateBase)) {
            firstMapped = m;
            resolvedBase = candidateBase;
            break;
        }
    }

    if (firstMapped < layout.mipLevels) {
        outAnyMipMapped = true;
        outResolvedBaseVa = resolvedBase;
        if (!allowClamp || firstMapped == 0u) {
            outAllocatedBaseMip = 0u;
            if (outHeldBytes) {
                *outHeldBytes = static_cast<UINT64>(layout.totalSizeBytes);
            }
            return;
        }
        // Walk backward if necessary to satisfy BC 4x4 alignment on the clamped top mip.
        UINT validBase = firstMapped;
        if (layout.firstTailMip < layout.mipLevels && validBase > layout.firstTailMip) {
            validBase = layout.firstTailMip;
        }
        while (validBase > 0u && !IsValidBaseMipForFormat(dim, fullWidth, fullHeight, validBase, isBcFormat)) {
            --validBase;
        }
        outAllocatedBaseMip = validBase;
        if (outHeldBytes) {
            *outHeldBytes = ComputeHeldBytesForBaseMip(layout, validBase);
        }
        return;
    }

    // No mip is committed yet (pure MEM_RESERVE placeholder): clamp to the coarsest valid
    // stub mip so unmapped streaming textures do not reserve multi-MB dead VRAM.
    outAnyMipMapped = false;
    outResolvedBaseVa = hasDistinctAlias ? aliasedAddr : titleAddr;
    if (!allowClamp) {
        outAllocatedBaseMip = 0u;
        if (outHeldBytes) {
            *outHeldBytes = static_cast<UINT64>(layout.totalSizeBytes);
        }
        return;
    }
    UINT stubBase = ComputeCoarsestValidBaseMip(
        dim, fullWidth, fullHeight, layout.mipLevels, isBcFormat);
    if (layout.firstTailMip < layout.mipLevels && stubBase > layout.firstTailMip) {
        stubBase = layout.firstTailMip;
        while (stubBase > 0u && !IsValidBaseMipForFormat(dim, fullWidth, fullHeight, stubBase, isBcFormat)) {
            --stubBase;
        }
    }
    outAllocatedBaseMip = stubBase;
    if (outHeldBytes) {
        *outHeldBytes = ComputeHeldBytesForBaseMip(layout, stubBase);
    }
}

// Advances probedBaseMip past committed-but-all-zero top mips so unpopulated
// streaming top mips are never uploaded as (0,0,0,0) when a coarser mip/tail
// is already populated (or when the entire committed texture awaits async I/O).
// Returns true if any mip in [probedBaseMip, layout.mipLevels) contains non-zero
// committed bytes, outputting the finest valid base mip in outFirstNonZeroBaseMip.
// Returns false if every committed mip in [probedBaseMip, layout.mipLevels) is zero.
inline bool FindFirstNonZeroCommittedBaseMip(
    const ScarlettTextureLayout& layout,
    D3D12_RESOURCE_DIMENSION dim,
    UINT64 fullWidth,
    UINT fullHeight,
    bool isBcFormat,
    UINT64 resolvedBaseVa,
    UINT probedBaseMip,
    UINT& outFirstNonZeroBaseMip,
    UINT64* outHeldBytes = nullptr,
    bool alignBaseMipForClamp = true) noexcept
{
    outFirstNonZeroBaseMip = probedBaseMip;
    if (outHeldBytes) {
        *outHeldBytes = ComputeHeldBytesForBaseMip(layout, probedBaseMip);
    }
    if (resolvedBaseVa == 0ull || layout.mipLevels == 0u ||
        layout.totalSizeBytes == 0u || probedBaseMip >= layout.mipLevels) {
        return false;
    }
    const UINT nonTailEnd = (layout.firstTailMip < layout.mipLevels)
        ? layout.firstTailMip
        : layout.mipLevels;
    UINT foundMip = layout.mipLevels;
    for (UINT m = probedBaseMip; m < nonTailEnd; ++m) {
        if (HasNonZeroBytesInMipRange(layout, resolvedBaseVa, m, m + 1u)) {
            foundMip = m;
            break;
        }
    }
    if (foundMip == layout.mipLevels && nonTailEnd < layout.mipLevels) {
        const UINT tailStart = (probedBaseMip > nonTailEnd) ? probedBaseMip : nonTailEnd;
        if (HasNonZeroBytesInMipRange(layout, resolvedBaseVa, tailStart, layout.mipLevels)) {
            foundMip = nonTailEnd;
        }
    }
    if (foundMip >= layout.mipLevels) {
        return false;
    }
    UINT validBase = foundMip;
    if (layout.firstTailMip < layout.mipLevels && validBase > layout.firstTailMip) {
        validBase = layout.firstTailMip;
    }
    if (alignBaseMipForClamp) {
        while (validBase > probedBaseMip &&
               !IsValidBaseMipForFormat(dim, fullWidth, fullHeight, validBase, isBcFormat)) {
            --validBase;
        }
    }
    outFirstNonZeroBaseMip = validBase;
    if (outHeldBytes) {
        *outHeldBytes = ComputeHeldBytesForBaseMip(layout, validBase);
    }
    return true;
}

// Pure-SEH leaf helper (zero C++ unwind objects) for detiling a single subresource
// into a caller-provided scratch buffer without crashing on concurrent unmap/NOACCESS.
inline __declspec(noinline) bool DetileSubresourceToScratchSeh(
    const ScarlettTextureLayout& layout,
    UINT mipIdx,
    const std::byte* srcPtr,
    size_t availBytes,
    std::byte* dstScratch,
    size_t linearBytes,
    UINT rowBytes,
    UINT heightElements,
    UINT elemBytes,
    UINT slice) noexcept
{
    __try {
        return pc_compat::uma_upload_detail::TransferSubresource<false>(
            layout, mipIdx, srcPtr, availBytes,
            dstScratch, linearBytes,
            rowBytes, heightElements, 1u,
            elemBytes, /*expandB4G4R4A4=*/false, slice,
            pc_compat::uma_upload_detail::SubresourceSource::Physical);
    } __except (pc_compat::uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

// Detiles a single 2D packed-tail mip into a thread-local scratch buffer under SEH
// and returns true iff that specific mip contains at least one non-zero byte.
// Non-volume layouts only: volume callers must use per-depth raw scans.
// Distinguishes all-zero coarse mips (e.g. mip 4) sharing a 64 KiB packed XOR tail tile
// with another populated mip (e.g. mip 8) so UploadNonZeroSubresourcesOnly never overwrites
// neutral-gray-seeded distant mips with (0,0,0,0).
inline bool ScanPackedTailMipHasNonZeroBytesSeh(
    const ScarlettTextureLayout& layout,
    UINT slice,
    UINT mipIdx,
    UINT64 baseVa,
    bool* outExactScan = nullptr) noexcept
{
    if (outExactScan) *outExactScan = false;
    if (baseVa == 0ull || layout.volume || mipIdx >= layout.mipLevels || slice >= layout.slices ||
        layout.format.bytes == 0u) {
        return false;
    }
    const auto& mip = layout.mips[mipIdx];
    const size_t elemBytes = static_cast<size_t>(layout.format.bytes);
    if (mip.widthElements == 0u || mip.heightElements == 0u ||
        mip.widthElements > (SIZE_MAX / elemBytes)) {
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(mip.widthElements) * elemBytes;
    if (mip.heightElements > (SIZE_MAX / rowBytes)) {
        return false;
    }
    const size_t linearBytes = rowBytes * static_cast<size_t>(mip.heightElements);
    constexpr size_t kMaxPackedTailScratchBytes = 256u * 1024u;
    if (linearBytes == 0u || linearBytes > kMaxPackedTailScratchBytes) {
        // Fail closed: an unscannable mip is treated as unreadable/zero so
        // callers keep neutral-gray protection instead of assuming content.
        return false;
    }
    const size_t sliceOff = static_cast<size_t>(slice) * layout.arrayStrideBytes;
    const size_t srcOff = sliceOff + mip.offsetBytes;
    const size_t subBytes = layout.SubresourceBytes(mip);
    if (subBytes == 0u || srcOff >= layout.totalSizeBytes ||
        static_cast<UINT64>(srcOff) > UINT64_MAX - baseVa) {
        return false;
    }
    const size_t availBytes = (std::min)(subBytes, layout.totalSizeBytes - srcOff);
    const auto probe = QueryUmaRangeStateFastCached(baseVa + static_cast<UINT64>(srcOff), availBytes);
    if (!probe.readable) {
        return false;
    }
    const UINT64 readVa = (probe.cpuVa != 0ull) ? probe.cpuVa : (baseVa + static_cast<UINT64>(srcOff));
    static thread_local std::vector<std::byte> s_tailScratch;
    if (s_tailScratch.size() < linearBytes) {
        try {
            s_tailScratch.resize(linearBytes);
        } catch (...) {
            return false;
        }
    }
    const auto* srcPtr = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(readVa));
    if (!DetileSubresourceToScratchSeh(
            layout, mipIdx, srcPtr, availBytes,
            s_tailScratch.data(), linearBytes,
            static_cast<UINT>(rowBytes), mip.heightElements,
            static_cast<UINT>(elemBytes), slice)) {
        return false;
    }
    if (outExactScan) *outExactScan = (availBytes == subBytes && readVa == baseVa + srcOff);
    return pc_compat::uma_upload_detail::StreamFindFirstNonZeroUmaUnchecked(
        s_tailScratch.data(), linearBytes) < linearBytes;
}

// Returns true if ANY slice or coarser mip/tail in [startMip, endMipExclusive) is
// unreadable or contains all-zero bytes (early-exiting on the first non-zero byte
// of each populated subresource). Used before UploadTextureNow(..., skipZero=true)
// so partially-populated Texture2DArray/Cube slices and zero mip-tails are pre-seeded
// with neutral mid-gray instead of staying (0,0,0,0) in GPU VRAM.
inline bool HasAnyZeroOrUnreadableMipOrSlice(
    const ScarlettTextureLayout& layout,
    UINT64 baseVa,
    UINT startMip,
    UINT endMipExclusive) noexcept
{
    if (baseVa == 0ull || layout.mipLevels == 0u || layout.totalSizeBytes == 0u ||
        startMip >= layout.mipLevels) {
        return false;
    }
    const UINT endMip = (std::min)(endMipExclusive, layout.mipLevels);
    if (startMip >= endMip) {
        return false;
    }
    const UINT slices = layout.volume ? 1u : (std::max)(1u, layout.slices);
    const UINT nonTailEnd = (layout.firstTailMip < endMip) ? layout.firstTailMip : endMip;
    const bool packedShared2DTail =
        !layout.volume && (layout.pattern2d != nullptr || layout.xorEquation != nullptr);
    for (UINT slice = 0u; slice < slices; ++slice) {
        const size_t sliceOff = static_cast<size_t>(slice) * layout.arrayStrideBytes;
        for (UINT m = startMip; m < nonTailEnd; ++m) {
            const auto& mip = layout.mips[m];
            const size_t subBytes = layout.SubresourceBytes(mip);
            if (subBytes == 0u || mip.offsetBytes > layout.totalSizeBytes ||
                sliceOff > layout.totalSizeBytes - mip.offsetBytes) {
                return true;
            }
            const size_t off = sliceOff + mip.offsetBytes;
            const size_t len = (std::min)(subBytes, layout.totalSizeBytes - off);
            if (len == 0u || static_cast<UINT64>(off) > UINT64_MAX - baseVa) {
                return true;
            }
            const auto probe = QueryUmaRangeStateFastCached(baseVa + static_cast<UINT64>(off), len);
            if (!probe.readable) {
                return true;
            }
            const UINT64 readVa = (probe.cpuVa != 0ull) ? probe.cpuVa : (baseVa + static_cast<UINT64>(off));
            if (!ScanUmaSpanHasNonZeroBytesSeh(readVa, len)) {
                return true;
            }
        }
        if (nonTailEnd < endMip) {
            // First check whole packed tail tile once (fast reject when entire tail is unreadable/zero).
            const UINT tailStart = (startMip > nonTailEnd) ? startMip : nonTailEnd;
            const auto& tailMip = layout.mips[tailStart];
            const size_t tailOff = sliceOff + tailMip.offsetBytes;
            const size_t tailBytes = (layout.MinResidentBytes() > 0u)
                ? layout.MinResidentBytes()
                : layout.SubresourceBytes(tailMip);
            if (tailBytes == 0u || tailOff >= layout.totalSizeBytes ||
                static_cast<UINT64>(tailOff) > UINT64_MAX - baseVa) {
                return true;
            }
            const size_t len = (std::min)(tailBytes, layout.totalSizeBytes - tailOff);
            const auto probe = QueryUmaRangeStateFastCached(baseVa + static_cast<UINT64>(tailOff), len);
            if (!probe.readable) {
                return true;
            }
            const UINT64 readVa = (probe.cpuVa != 0ull) ? probe.cpuVa : (baseVa + static_cast<UINT64>(tailOff));
            if (!ScanUmaSpanHasNonZeroBytesSeh(readVa, len)) {
                return true;
            }
            // Tail tile has some non-zero bytes: verify EACH individual mip in [tailStart .. endMip)
            // so an all-zero mip sharing the 64 KiB packed tail tile with a populated coarser mip
            // (e.g. mip 4 zero while mip 8 non-zero) still triggers per-subresource neutral-gray protection.
            if (packedShared2DTail) {
                for (UINT m = tailStart; m < endMip; ++m) {
                    if (!ScanPackedTailMipHasNonZeroBytesSeh(layout, slice, m, baseVa)) {
                        return true;
                    }
                }
            } else if (!packedShared2DTail) {
                for (UINT m = tailStart; m < endMip; ++m) {
                    const auto& tm = layout.mips[m];
                    const size_t tmBytes = layout.SubresourceBytes(tm);
                    const size_t tmOff = sliceOff + tm.offsetBytes;
                    if (tmBytes == 0u || tmOff >= layout.totalSizeBytes ||
                        static_cast<UINT64>(tmOff) > UINT64_MAX - baseVa) {
                        return true;
                    }
                    const size_t tmLen = (std::min)(tmBytes, layout.totalSizeBytes - tmOff);
                    const auto tmProbe = QueryUmaRangeStateFastCached(baseVa + static_cast<UINT64>(tmOff), tmLen);
                    if (!tmProbe.readable) {
                        return true;
                    }
                    const UINT64 tmReadVa = (tmProbe.cpuVa != 0ull) ? tmProbe.cpuVa : (baseVa + static_cast<UINT64>(tmOff));
                    if (!ScanUmaSpanHasNonZeroBytesSeh(tmReadVa, tmLen)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

} // namespace pc_compat::srv_backing
