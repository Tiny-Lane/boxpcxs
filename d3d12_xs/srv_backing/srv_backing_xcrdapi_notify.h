#pragma once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "../uma_upload/uma_upload_memory.h"
#include "srv_backing_layout.h"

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

using PfnXcrdapiDrainCompletedWriteRanges = uint32_t(WINAPI*)(
    XcrdapiWriteRangePod* outRanges,
    uint32_t maxRanges,
    uint64_t* ioCursor);

struct XcrdapiNotifyStats {
    uint64_t drainedRanges = 0ull;
    uint64_t drainedBytes = 0ull;
    uint64_t dirtyHits = 0ull;
    uint64_t cleanSkips = 0ull;
    uint64_t currentEpoch = 0ull;
    bool connected = false;
};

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
        return drainFn_.load(std::memory_order_acquire) != nullptr;
    }

    uint64_t CurrentEpoch() const noexcept
    {
        return globalEpoch_.load(std::memory_order_acquire);
    }

    // Non-blocking drain: only one thread drains XCRDAPI at a time; contending
    // threads return immediately using the latest already-published page epochs.
    uint32_t DrainThrottled(bool force = false) noexcept
    {
        PfnXcrdapiDrainCompletedWriteRanges fn = ResolveDrainFn();
        if (!fn) {
            return 0u;
        }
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
        XcrdapiWriteRangePod batch[kDrainBatchSize]{};
        for (uint32_t round = 0u; round < 4u; ++round) {
            const uint64_t previousCursor = cursor_;
            const uint32_t n = fn(batch, kDrainBatchSize, &cursor_);
            const bool lostRanges = cursor_ < previousCursor ||
                cursor_ - previousCursor > n;
            if (n == 0u && !lostRanges) {
                break;
            }
            totalDrained += n;
            // Only the drainer writes epochs. Publish after all page marks so
            // readers cannot snapshot an epoch whose dirty records are missing.
            const uint64_t epoch = globalEpoch_.load(std::memory_order_relaxed) + 1ull;
            if (lostRanges) {
                AtomicMaxRelease(bulkResetEpoch_, epoch);
            }
            uint64_t batchBytes = 0ull;
            for (uint32_t i = 0u; i < n; ++i) {
                const uint64_t va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(batch[i].destVa));
                const uint64_t sz = batch[i].byteSize;
                if (va == 0ull || sz == 0ull) {
                    continue;
                }
                batchBytes += sz;
                const uint64_t aliasedVa = TranslateScarlettUmaAlias(va);
                const uint64_t canonicalVa = (aliasedVa != 0ull) ? aliasedVa : va;
                MarkRangePages(va, sz, epoch);
                if (canonicalVa != va) {
                    MarkRangePages(canonicalVa, sz, epoch);
                }
            }
            globalEpoch_.store(epoch, std::memory_order_release);
            drainedRanges_.fetch_add(n, std::memory_order_relaxed);
            drainedBytes_.fetch_add(batchBytes, std::memory_order_relaxed);
            if (n < kDrainBatchSize) {
                break;
            }
        }
        lastDrainMs_.store(::GetTickCount64(), std::memory_order_relaxed);
        draining_.clear(std::memory_order_release);
        return totalDrained;
    }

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
        uint64_t x = pageIndex + 0x9E3779B97F4A7C15ull;
        x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
        return static_cast<size_t>(x ^ (x >> 31u));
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

    PfnXcrdapiDrainCompletedWriteRanges ResolveDrainFn() noexcept
    {
        if (auto* cached = drainFn_.load(std::memory_order_acquire)) {
            return cached;
        }
        HMODULE hMod = ::GetModuleHandleA("XCRDAPI.dll");
        if (!hMod) {
            return nullptr;
        }
        if (hMod == checkedModule_.load(std::memory_order_acquire)) {
            return drainFn_.load(std::memory_order_acquire);
        }
        auto* fn = reinterpret_cast<PfnXcrdapiDrainCompletedWriteRanges>(
            ::GetProcAddress(hMod, "XcrdapiDrainCompletedWriteRanges"));
        if (fn) {
            drainFn_.store(fn, std::memory_order_release);
        }
        checkedModule_.store(hMod, std::memory_order_release);
        return fn;
    }

    std::atomic<PfnXcrdapiDrainCompletedWriteRanges> drainFn_{nullptr};
    std::atomic<HMODULE> checkedModule_{nullptr};
    std::atomic_flag draining_ = ATOMIC_FLAG_INIT;
    uint64_t cursor_ = 0ull;
    std::atomic<uint64_t> lastDrainMs_{0ull};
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
    static const bool s_enabled = []() noexcept {
        wchar_t buf[8]{};
        const DWORD len = ::GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_MIP_ON_DEMAND", buf, static_cast<DWORD>(std::size(buf)));
        // Enabled by default; set PC_COMPAT_D3D12_MIP_ON_DEMAND=0 to force full mip allocation.
        return !(len == 1u && buf[0] == L'0');
    }();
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
        if (layout.SubresourceBytes(mip) == 0u) {
            continue;
        }
        for (UINT slice = 0u; slice < layout.slices; ++slice) {
            const size_t sliceOff = static_cast<size_t>(slice) * layout.arrayStrideBytes;
            if (mip.offsetBytes > layout.totalSizeBytes || sliceOff > layout.totalSizeBytes - mip.offsetBytes) {
                continue;
            }
            const size_t off = sliceOff + mip.offsetBytes;
            const size_t len = (std::min)(layout.SubresourceBytes(mip), layout.totalSizeBytes - off);
            if (len == 0u || static_cast<UINT64>(off) > UINT64_MAX - baseVa) {
                continue;
            }
            const auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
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
    UINT64* outHeldBytes = nullptr) noexcept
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

    const UINT64 aliasedAddr = TranslateScarlettUmaAlias(titleAddr);
    const bool hasDistinctAlias = (aliasedAddr != 0ull && aliasedAddr != titleAddr);
    // Never probe unviewed top mips [0 .. viewedHeldBase - 1] on tiled streaming textures:
    // GTA VI aliases unstreamed top mip VAs with neighboring resident textures.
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
            const auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                baseVa + static_cast<UINT64>(off), len);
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

} // namespace pc_compat::srv_backing
