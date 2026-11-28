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
#include <cstdlib>
#include <cwchar>
#include <deque>
#include <vector>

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
    using BufferDirtyForwarderFn = void (*)(UINT64 va, UINT64 size);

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

    void RegisterBufferDirtyForwarder(BufferDirtyForwarderFn cb) noexcept
    {
        bufferDirtyForwarder_.store(cb, std::memory_order_release);
    }

    BufferDirtyForwarderFn BufferDirtyForwarder() const noexcept
    {
        return bufferDirtyForwarder_.load(std::memory_order_acquire);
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

        const BufferDirtyForwarderFn forwarder = bufferDirtyForwarder_.load(std::memory_order_acquire);
        uint32_t totalDrained = 0u;
        XcrdapiWriteRangePod batch[kDrainBatchSize]{};
        for (uint32_t round = 0u; round < 4u; ++round) {
            const uint32_t n = fn(batch, kDrainBatchSize, &cursor_);
            if (n == 0u) {
                break;
            }
            totalDrained += n;
            const uint64_t epoch = globalEpoch_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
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
                if (forwarder) {
                    forwarder(canonicalVa, sz);
                    if (va != canonicalVa) {
                        forwarder(va, sz);
                    }
                }
            }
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
    std::atomic<BufferDirtyForwarderFn> bufferDirtyForwarder_{nullptr};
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

struct MipOnDemandStats {
    uint64_t clampedAllocations = 0ull;
    uint64_t savedVramBytes = 0ull;
    uint64_t mipUpgrades = 0ull;
};

inline std::atomic<uint64_t> g_mipOnDemandClampedAllocs{0ull};
inline std::atomic<uint64_t> g_mipOnDemandSavedBytes{0ull};
inline std::atomic<uint64_t> g_mipOnDemandUpgrades{0ull};

inline MipOnDemandStats SnapshotMipOnDemandStats() noexcept
{
    return MipOnDemandStats{
        g_mipOnDemandClampedAllocs.load(std::memory_order_relaxed),
        g_mipOnDemandSavedBytes.load(std::memory_order_relaxed),
        g_mipOnDemandUpgrades.load(std::memory_order_relaxed),
    };
}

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

// Probes which top mip levels of [titleAddr .. titleAddr + layout.totalBytes) are
// actually backed by committed/readable virtual pages (via lock-free Tier-1 xmem
// bitmap + Tier-2 VirtualQuery interval cache).
// Outputs:
//   outAllocatedBaseMip : clamped base mip level to allocate (0 = full-res; >0 = clamped)
//   outResolvedBaseVa   : resolved CPU VA corresponding to titleAddr (alias-resolved if needed)
//   outAnyMipMapped     : true if at least one mip in [outAllocatedBaseMip, mips) is committed
inline void ProbeMipOnDemandActiveBase(
    const TextureLayout& layout,
    D3D12_RESOURCE_DIMENSION dim,
    UINT64 fullWidth,
    UINT fullHeight,
    bool isBcFormat,
    UINT64 titleAddr,
    UINT minMipFloor,
    UINT& outAllocatedBaseMip,
    UINT64& outResolvedBaseVa,
    bool& outAnyMipMapped) noexcept
{
    outAllocatedBaseMip = 0u;
    outResolvedBaseVa = titleAddr;
    outAnyMipMapped = false;
    if (titleAddr == 0ull || layout.mipLevels == 0u || layout.totalBytes == 0u) {
        return;
    }

    const bool allowClamp =
        IsMipOnDemandEnabled() &&
        layout.mipLevels > 1u &&
        layout.totalBytes >= kMipOnDemandMinTotalBytes;

    const UINT64 aliasedAddr = TranslateScarlettUmaAlias(titleAddr);
    const bool hasDistinctAlias = (aliasedAddr != 0ull && aliasedAddr != titleAddr);
    const UINT startMip = (minMipFloor < layout.mipLevels) ? minMipFloor : (layout.mipLevels - 1u);

    auto isMipCommitted = [&](UINT level, UINT64 baseVa, UINT64& outCpuBase) noexcept -> bool {
        const auto& m = layout.mips[level];
        if (m.sizeBytes == 0u) {
            return false;
        }
        outCpuBase = baseVa;
        for (UINT slice = 0u; slice < layout.slices; ++slice) {
            const size_t sliceOff = static_cast<size_t>(slice) * layout.arrayStrideBytes;
            if (m.offsetBytes > layout.totalBytes || sliceOff > layout.totalBytes - m.offsetBytes) {
                return false;
            }
            const size_t off = sliceOff + m.offsetBytes;
            const size_t len = (std::min)(m.sizeBytes, layout.totalBytes - off);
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
            return;
        }
        // Walk backward if necessary to satisfy BC 4x4 alignment on the clamped top mip.
        UINT validBase = firstMapped;
        while (validBase > 0u && !IsValidBaseMipForFormat(dim, fullWidth, fullHeight, validBase, isBcFormat)) {
            --validBase;
        }
        outAllocatedBaseMip = validBase;
        return;
    }

    // No mip is committed yet (pure MEM_RESERVE placeholder): clamp to the coarsest valid
    // stub mip so unmapped streaming textures do not reserve multi-MB dead VRAM.
    outAnyMipMapped = false;
    outResolvedBaseVa = hasDistinctAlias ? aliasedAddr : titleAddr;
    if (!allowClamp) {
        outAllocatedBaseMip = 0u;
        return;
    }
    outAllocatedBaseMip = ComputeCoarsestValidBaseMip(
        dim, fullWidth, fullHeight, layout.mipLevels, isBcFormat);
}

} // namespace pc_compat::srv_backing
