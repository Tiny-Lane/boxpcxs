#pragma once

#include "memory/scarlett_writable_buffer_tiles.h"
#include "memory/scarlett_writable_buffer_use.h"

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace pc_compat {

// Tracks Desktop ID3D12Resource instances (and byte ranges for buffers) that have
// been genuinely written by GPU work (bound UAVs, GPU-to-GPU copies, resolves,
// clears). Used by UMA copy commands to distinguish CPU-written upload rings from
// GPU-written buffers without misclassifying resources that merely had offline
// UAV views created at initialization.
class GpuWrittenResourceTracker final {
public:
    struct ByteRange {
        UINT64 begin = 0ull;
        UINT64 end = 0ull;
    };

    // Unified CPU/GPU data ownership state for tracked Desktop resources.
    enum class ResourceOwnership : uint8_t {
        CpuOwned = 0u,
        GpuPartial = 1u,
        GpuWhole = 2u,
    };

    struct OwnershipSnapshot {
        ResourceOwnership ownership = ResourceOwnership::CpuOwned;
        uint64_t writeEpoch = 0ull;
        uint64_t readbackPublishEpoch = 0ull;
        bool rangeWritten = false;
    };

    struct DiagSnapshot {
        uint64_t roProbes = 0ull;
        uint64_t negProbes = 0ull;
        uint64_t exclWrites = 0ull;
        uint64_t maxRangesLen = 0ull;
    };

    static GpuWrittenResourceTracker& Instance() noexcept
    {
        // Native private-data retirement callbacks can run during device
        // teardown. Keep the process-wide identity table alive until exit.
        static auto* const instance = new GpuWrittenResourceTracker();
        return *instance;
    }

    static UINT64 EstimateFormatElementBytes(DXGI_FORMAT fmt) noexcept
    {
        switch (fmt) {
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT:
        case DXGI_FORMAT_A8_UNORM:
            return 1ull;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SNORM:
        case DXGI_FORMAT_R8G8_SINT:
            return 2ull;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
            return 4ull;
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
            return 8ull;
        case DXGI_FORMAT_R32G32B32_TYPELESS:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32B32_SINT:
            return 12ull;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            return 16ull;
        default:
            return 0ull;
        }
    }

    using NativeTitleSpanResolverFn = bool (*)(
        void* ctx,
        const ID3D12Resource* native,
        UINT64& outTitleBase,
        UINT64& outSpanBytes) noexcept;

    void SetNativeTitleSpanResolver(NativeTitleSpanResolverFn fn, void* ctx) noexcept
    {
        AcquireSRWLockExclusive(&titleResolverLock_);
        titleSpanResolverFn_ = fn;
        titleSpanResolverCtx_ = ctx;
        ReleaseSRWLockExclusive(&titleResolverLock_);
    }

    // Registers or updates the title VA span for an unwrapped native resource so
    // MarkWritten can clip PAGE_GRAPHICS_READONLY / EXECUTE_READ sub-ranges even
    // before or outside a registry lookup.
    void RegisterNativeTitleSpan(
        const ID3D12Resource* native,
        UINT64 titleBase,
        UINT64 spanBytes) noexcept
    {
        if (!native || titleBase < 0x10000ull || spanBytes == 0ull) {
            return;
        }
        Shard& shard = ShardFor(native);
        AcquireSRWLockExclusive(&shard.lock);
        try {
            auto& entry = GetOrCreateEntryLocked(shard, native);
            if (entry.cachedTitleBase != titleBase || entry.cachedBufferBytes != spanBytes) {
                entry.cachedTitleBase = titleBase;
                entry.cachedBufferBytes = spanBytes;
                entry.gpuRoChecked = false;
                entry.hasGpuRoSubranges = false;
                entry.cachedGpuRoXmemGen = 0ull;
                entry.gpuRoRanges.clear();
            }
        } catch (...) {
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

    // Returns [begin, end) with any XMem GPU-read-only sub-ranges
    // (PAGE_GRAPHICS_READONLY | PAGE_GRAPHICS_EXECUTE | PAGE_GRAPHICS_EXECUTE_READ
    // without WRITE bits) subtracted. Returns false if the entire input is GPU-RO.
    [[nodiscard]] bool QueryClippedGpuWritableSubranges(
        ID3D12Resource* native,
        UINT64 begin,
        UINT64 end,
        std::vector<ByteRange>& outWritable) noexcept
    {
        outWritable.clear();
        if (!native || begin >= end) {
            return false;
        }
        std::vector<ByteRange> roRanges;
        UINT64 bufBytes = 0ull;
        const bool hasRo = EnsureAndCopyGpuRoRanges(native, roRanges, bufBytes);
        const UINT64 effEnd = (end == UINT64_MAX && bufBytes > 0ull) ? bufBytes : end;
        if (begin >= effEnd) {
            return false;
        }
        try {
            if (!hasRo || roRanges.empty()) {
                outWritable.push_back(ByteRange{begin, effEnd});
                return true;
            }
            SubtractIntervals(begin, effEnd, roRanges, outWritable);
            return !outWritable.empty();
        } catch (...) {
            outWritable.clear();
            return false;
        }
    }

    // An empty GPU-written interval list alone cannot establish CPU ownership.
    [[nodiscard]] bool IsXMemGpuReadOnlyRange(
        ID3D12Resource* native, UINT64 begin, UINT64 end) noexcept
    {
        if (!native || begin >= end) {
            return false;
        }
        std::vector<ByteRange> readOnly;
        UINT64 bufferBytes = 0ull;
        if (!EnsureAndCopyGpuRoRanges(native, readOnly, bufferBytes) || end > bufferBytes) {
            return false;
        }
        const auto first = std::upper_bound(readOnly.begin(), readOnly.end(), begin,
            [](UINT64 value, const ByteRange& range) noexcept { return value < range.end; });
        return first != readOnly.end() && first->begin <= begin && end <= first->end;
    }

    void MarkWritten(ID3D12Resource* native, UINT64 begin = 0ull, UINT64 end = UINT64_MAX) noexcept
    {
        if (!native || begin >= end) {
            return;
        }
        RecordWrite(native, begin, end);
    }

    // Preserve the recorder's immediate hazards. Migration takes ownership
    // from the matching native submission, which may never be enqueued.
    void MarkRecordedWrite(ID3D12Resource* native, UINT64 begin, UINT64 end) noexcept
    {
        if (native && begin < end) RecordWrite(native, begin, end, true);
    }

    [[nodiscard]] bool HasUnprovenMigrationOwnership(const ID3D12Resource* native) const noexcept
    {
        const auto& shard = ShardFor(native);
        AcquireSRWLockShared(&shard.lock);
        const auto found = shard.entries.find(native);
        const bool unproven = found != shard.entries.end() &&
            found->second.migrationOwnershipUnproven.load(std::memory_order_relaxed);
        ReleaseSRWLockShared(&shard.lock);
        return unproven;
    }

    void MarkUnprovenMigrationOwnership(ID3D12Resource* native) noexcept
    {
        auto& shard = ShardFor(native);
        AcquireSRWLockExclusive(&shard.lock);
        try {
            GetOrCreateEntryLocked(shard, native).migrationOwnershipUnproven.store(true, std::memory_order_relaxed);
        } catch (...) {
            InvalidateUnknownWrites();
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

    // Content changed, but no additional byte range became GPU-owned.
    void AdvanceWriteEpoch(ID3D12Resource* native) noexcept
    {
        if (native) RecordWrite(native, 0ull, 0ull);
    }

    // The twin registry holds its own lock across registration. Tracker
    // methods never acquire that registry lock, including on write failure.
    [[nodiscard]] bool RegisterAliasSource(ID3D12Resource* native) noexcept
    {
        Shard& shard = ShardFor(native);
        AcquireSRWLockExclusive(&shard.lock);
        bool registered = false;
        try {
            GetOrCreateEntryLocked(shard, native).aliasSource = true;
            registered = true;
        } catch (...) {
        }
        ReleaseSRWLockExclusive(&shard.lock);
        return registered;
    }

    void UnregisterAliasSource(ID3D12Resource* native) noexcept
    {
        Shard& shard = ShardFor(native);
        AcquireSRWLockExclusive(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            it->second.aliasSource = false;
            if (it->second.writeEpoch.load(std::memory_order_acquire) == 0ull || it->second.forgotten) {
                EraseEntryLocked(shard, it);
            }
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

    // Unknown writes invalidate alias copies without claiming CPU-owned bytes.
    void InvalidateUnknownWrites() noexcept
    {
        const auto epoch = NextWriteEpoch();
        auto previous = unknownWriteEpoch_.load(std::memory_order_relaxed);
        while (previous < epoch && !unknownWriteEpoch_.compare_exchange_weak(
                   previous, epoch, std::memory_order_release, std::memory_order_relaxed)) {}
        aliasWriteEpoch_.fetch_add(1ull, std::memory_order_release);
    }

    [[nodiscard]] uint64_t AliasWriteEpoch() const noexcept
    {
        return aliasWriteEpoch_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint64_t GlobalWriteEpoch() const noexcept
    {
        return globalWriteEpoch_.load(std::memory_order_acquire);
    }

    // Per-shard monotonic mutation epoch for native's shard (64x fewer false
    // invalidations than GlobalWriteEpoch when caching negative/positive snapshots).
    [[nodiscard]] uint64_t ShardWriteEpoch(const ID3D12Resource* native) const noexcept
    {
        if (!native) {
            return 0ull;
        }
        return ShardFor(native).writeEpoch.load(std::memory_order_acquire);
    }

    // Monotonic epoch bumped ONLY when previously GPU-written ranges are
    // reclaimed back to CPU ownership (ClearWrittenRange or Forget of a
    // resource with tracked GPU-written ranges). New GPU writes never revoke
    // CPU-clean UMA cache entries and therefore do not bump this epoch.
    [[nodiscard]] uint64_t CpuReclaimEpoch() const noexcept
    {
        return cpuReclaimEpoch_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint64_t QueryAliasWriteEpoch(const ID3D12Resource* native) const noexcept
    {
        return (std::max)(QueryWriteEpoch(native), unknownWriteEpoch_.load(std::memory_order_acquire));
    }

    [[nodiscard]] DiagSnapshot SnapshotDiag() const noexcept
    {
        DiagSnapshot out{};
        for (const Shard& shard : shards_) {
            out.roProbes += shard.diagRoProbes.load(std::memory_order_relaxed);
            out.negProbes += shard.diagNegProbes.load(std::memory_order_relaxed);
            out.exclWrites += shard.diagExclWrites.load(std::memory_order_relaxed);
            const uint64_t m = shard.diagMaxRangesLen.load(std::memory_order_relaxed);
            if (m > out.maxRangesLen) {
                out.maxRangesLen = m;
            }
        }
        return out;
    }

private:
    uint64_t NextWriteEpoch() noexcept
    {
        return globalWriteEpoch_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
    }

    struct XMemRegionMetaAbi {
        UINT32 structSize;
        UINT8 mappingCategory;
        UINT8 memoryType;
        UINT16 flags;
        DWORD originalProtect;
        DWORD originalAllocType;
        ULONGLONG xmemFlags;
        ULONGLONG physicalFlags;
        UINT64 regionBase;
        UINT64 regionSize;
    };
    static_assert(sizeof(XMemRegionMetaAbi) == 48u);

    using PfnQueryXMemMeta = BOOL(WINAPI*)(UINT64 address, XMemRegionMetaAbi* outMetadata);
    using PfnQueryXMemGen = UINT64(WINAPI*)();

    struct XMemCompatProcs {
        PfnQueryXMemMeta queryMeta = nullptr;
        PfnQueryXMemGen queryGen = nullptr;
    };

    static XMemCompatProcs ResolveXMemProcs() noexcept
    {
        static SRWLOCK s_lock = SRWLOCK_INIT;
        static std::atomic<HMODULE> s_cachedModule{nullptr};
        static XMemCompatProcs s_cachedProcs{};
        if (s_cachedModule.load(std::memory_order_acquire) != nullptr) {
            return s_cachedProcs;
        }
        // Pin xmem.dll once loaded so cached function pointers can never dangle
        // even if a unit test unloads its own LoadLibrary handle.
        HMODULE hXmem = nullptr;
        if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"xmem.dll", &hXmem) || !hXmem) {
            return {};
        }
        AcquireSRWLockExclusive(&s_lock);
        if (s_cachedModule.load(std::memory_order_relaxed) == nullptr) {
            XMemCompatProcs resolved{};
            resolved.queryMeta = reinterpret_cast<PfnQueryXMemMeta>(
                ::GetProcAddress(hXmem, "XMemCompatQueryRegionMetadata"));
            resolved.queryGen = reinterpret_cast<PfnQueryXMemGen>(
                ::GetProcAddress(hXmem, "XMemCompatGetMappingGeneration"));
            s_cachedProcs = resolved;
            s_cachedModule.store(hXmem, std::memory_order_release);
        }
        const XMemCompatProcs out = s_cachedProcs;
        ReleaseSRWLockExclusive(&s_lock);
        return out;
    }

    static bool QueryXMemGpuReadOnlySubRanges(
        UINT64 titleBase,
        UINT64 spanBytes,
        std::vector<ByteRange>& outRoRanges,
        UINT64& outXmemGen) noexcept
    {
        outRoRanges.clear();
        outXmemGen = 0ull;
        if (titleBase < 0x10000ull || spanBytes == 0ull || spanBytes > UINT64_MAX - titleBase) {
            return false;
        }
        const XMemCompatProcs procs = ResolveXMemProcs();
        if (!procs.queryMeta) {
            return false;
        }
        outXmemGen = procs.queryGen ? procs.queryGen() : 1ull;
        if (outXmemGen == 0ull) {
            outXmemGen = 1ull;
        }
        constexpr DWORD kGpuRoMask = 0x00001000u | 0x00004000u | 0x00008000u; // RO | EXEC | EXEC_READ
        constexpr DWORD kGpuRwMask = 0x00002000u | 0x00010000u;               // RW | EXEC_RW
        constexpr uint32_t kMaxWalkRegions = 64u;
        const UINT64 endVa = titleBase + spanBytes;
        UINT64 cursor = titleBase;
        for (uint32_t step = 0u; step < kMaxWalkRegions && cursor < endVa; ++step) {
            XMemRegionMetaAbi meta{};
            meta.structSize = static_cast<UINT32>(sizeof(meta));
            if (!procs.queryMeta(cursor, &meta) || meta.regionSize == 0ull ||
                meta.regionBase > cursor ||
                meta.regionSize > UINT64_MAX - meta.regionBase) {
                break;
            }
            const UINT64 segEnd = (std::min)(endVa, meta.regionBase + meta.regionSize);
            if (segEnd <= cursor) {
                break;
            }
            const bool isGpuRo =
                ((meta.originalProtect & kGpuRoMask) != 0u) &&
                ((meta.originalProtect & kGpuRwMask) == 0u);
            if (isGpuRo) {
                const UINT64 relBegin = cursor - titleBase;
                const UINT64 relEnd = segEnd - titleBase;
                try {
                    if (!outRoRanges.empty() && outRoRanges.back().end >= relBegin) {
                        outRoRanges.back().end = (std::max)(outRoRanges.back().end, relEnd);
                    } else {
                        outRoRanges.push_back(ByteRange{relBegin, relEnd});
                    }
                } catch (...) {
                    outRoRanges.clear();
                    return false;
                }
            }
            cursor = segEnd;
        }
        return true;
    }

    static void SubtractIntervals(
        UINT64 begin,
        UINT64 end,
        const std::vector<ByteRange>& subtractSorted,
        std::vector<ByteRange>& out)
    {
        UINT64 cur = begin;
        for (const auto& sub : subtractSorted) {
            if (sub.end <= cur) {
                continue;
            }
            if (sub.begin >= end) {
                break;
            }
            if (sub.begin > cur) {
                out.push_back(ByteRange{cur, (std::min)(sub.begin, end)});
            }
            if (sub.end >= end) {
                cur = end;
                break;
            }
            cur = sub.end;
        }
        if (cur < end) {
            out.push_back(ByteRange{cur, end});
        }
    }

    // Resolves and caches XMem GPU-read-only sub-ranges completely outside shard.lock
    // so MarkWritten never nests XMem or registry locks inside shard.lock.
    bool EnsureAndCopyGpuRoRanges(
        const ID3D12Resource* native,
        std::vector<ByteRange>& outRoRanges,
        UINT64& outBufferBytes) noexcept
    {
        outRoRanges.clear();
        outBufferBytes = 0ull;
        if (!native) {
            return false;
        }
        const XMemCompatProcs procs = ResolveXMemProcs();
        if (!procs.queryMeta) {
            return false;
        }
        UINT64 curXmemGen = procs.queryGen ? procs.queryGen() : 1ull;
        if (curXmemGen == 0ull) {
            curXmemGen = 1ull;
        }

        Shard& shard = ShardFor(native);
        UINT64 knownBase = 0ull;
        UINT64 knownBytes = 0ull;
        bool needProbe = true;
        if (shard.count.load(std::memory_order_acquire) != 0u) {
            AcquireSRWLockShared(&shard.lock);
            const auto it = shard.entries.find(native);
            if (it != shard.entries.end()) {
                const Entry& e = it->second;
                knownBase = e.cachedTitleBase;
                knownBytes = e.cachedBufferBytes;
                if (e.gpuRoChecked &&
                    (knownBase < 0x10000ull || knownBytes == 0ull ||
                     !e.hasGpuRoSubranges || e.cachedGpuRoXmemGen == curXmemGen)) {
                    needProbe = false;
                    outBufferBytes = e.cachedBufferBytes;
                    if (e.hasGpuRoSubranges) {
                        try {
                            outRoRanges = e.gpuRoRanges;
                        } catch (...) {
                            outRoRanges.clear();
                        }
                    }
                }
            }
            ReleaseSRWLockShared(&shard.lock);
        }
        if (!needProbe) {
            return !outRoRanges.empty();
        }

        if (knownBase < 0x10000ull || knownBytes == 0ull) {
            NativeTitleSpanResolverFn resolverFn = nullptr;
            void* resolverCtx = nullptr;
            AcquireSRWLockShared(&titleResolverLock_);
            resolverFn = titleSpanResolverFn_;
            resolverCtx = titleSpanResolverCtx_;
            ReleaseSRWLockShared(&titleResolverLock_);
            if (resolverFn) {
                UINT64 resolvedBase = 0ull;
                UINT64 resolvedBytes = 0ull;
                if (resolverFn(resolverCtx, native, resolvedBase, resolvedBytes) &&
                    resolvedBase >= 0x10000ull && resolvedBytes > 0ull) {
                    knownBase = resolvedBase;
                    knownBytes = resolvedBytes;
                }
            }
        }
        if (knownBase < 0x10000ull || knownBytes == 0ull) {
            // Negative-cache non-XMem resources (e.g. textures, RTs, DSVs) at curXmemGen
            // if an entry already exists, avoiding repeated resolver + registry locks.
            if (shard.count.load(std::memory_order_acquire) != 0u) {
                AcquireSRWLockExclusive(&shard.lock);
                const auto it = shard.entries.find(native);
                if (it != shard.entries.end() &&
                    (it->second.cachedTitleBase < 0x10000ull || it->second.cachedBufferBytes == 0ull)) {
                    it->second.gpuRoChecked = true;
                    it->second.cachedGpuRoXmemGen = curXmemGen;
                    it->second.hasGpuRoSubranges = false;
                    it->second.gpuRoRanges.clear();
                }
                ReleaseSRWLockExclusive(&shard.lock);
            }
            return false;
        }

        std::vector<ByteRange> queriedRo;
        UINT64 queriedGen = curXmemGen;
        if (!QueryXMemGpuReadOnlySubRanges(knownBase, knownBytes, queriedRo, queriedGen)) {
            return false;
        }

        AcquireSRWLockExclusive(&shard.lock);
        try {
            auto& entry = GetOrCreateEntryLocked(shard, native);
            entry.cachedTitleBase = knownBase;
            entry.cachedBufferBytes = knownBytes;
            entry.cachedGpuRoXmemGen = queriedGen;
            entry.gpuRoChecked = true;
            entry.hasGpuRoSubranges = !queriedRo.empty();
            entry.gpuRoRanges = queriedRo;
        } catch (...) {
        }
        ReleaseSRWLockExclusive(&shard.lock);

        outBufferBytes = knownBytes;
        outRoRanges = std::move(queriedRo);
        return !outRoRanges.empty();
    }

    void RecordWrite(ID3D12Resource* native, UINT64 begin, UINT64 end, bool hasRecording = false) noexcept
    {
        if (begin < end) {
            if (const auto tiles = GetWritableBufferTileLayout(*native)) {
                RecordTiledWrite(*native, *tiles, begin, end, hasRecording);
                return;
            }
        }
        Shard& shard = ShardFor(native);
        UINT64 knownBase = 0ull;
        UINT64 knownBytes = 0ull;
        bool needProbe = (begin < end);

        // Shared-lock fast path (zero XMem queries, zero VirtualQuery, zero exclusive lock):
        // 1) If [begin, end) is empty, wholeResource is set, or [begin, end) is already
        //    covered by e.ranges, adding any clipped subset is a guaranteed no-op regardless
        //    of XMem mapping generation or GPU-RO sub-ranges.
        // 2) Once e.gpuRoChecked is cached for this resource registration (reset by
        //    RegisterNativeTitleSpan/ForgetResource/RetireNativeResource), an already-covered
        //    clipped range likewise needs no XMem re-probe or exclusive lock.
        if (shard.count.load(std::memory_order_acquire) != 0u) {
            AcquireSRWLockShared(&shard.lock);
            const auto it = shard.entries.find(native);
            if (it != shard.entries.end()) {
                Entry& e = it->second;
                const bool alreadyCovered = (begin >= end) || e.wholeResource ||
                    IsRangeContainedLocked(e, begin, end) ||
                    (e.gpuRoChecked && IsClippedRangeAlreadyCoveredLocked(e, begin, end));
                if (alreadyCovered) {
                    if (begin < end && !hasRecording)
                        e.migrationOwnershipUnproven.store(true, std::memory_order_relaxed);
                    AdvanceEntryWriteEpochLocked(e);
                    ReleaseSRWLockShared(&shard.lock);
                    return;
                }
                knownBase = e.cachedTitleBase;
                knownBytes = e.cachedBufferBytes;
                if (e.gpuRoChecked) {
                    needProbe = false;
                }
            }
            ReleaseSRWLockShared(&shard.lock);
        }

        const XMemCompatProcs procs = (begin < end) ? ResolveXMemProcs() : XMemCompatProcs{};
        if (!procs.queryMeta) {
            needProbe = false;
        }
        UINT64 curXmemGen = 0ull;
        if (needProbe) {
            curXmemGen = procs.queryGen ? procs.queryGen() : 1ull;
            if (curXmemGen == 0ull) {
                curXmemGen = 1ull;
            }
        }

        for (int attempt = 0; attempt < 2; ++attempt) {
            std::vector<ByteRange> queriedRo;
            UINT64 queriedGen = curXmemGen;
            bool probedSpan = false;
            bool probedNegative = false;
            if (needProbe && begin < end && procs.queryMeta != nullptr) {
                if (knownBase < 0x10000ull || knownBytes == 0ull) {
                    NativeTitleSpanResolverFn resolverFn = nullptr;
                    void* resolverCtx = nullptr;
                    AcquireSRWLockShared(&titleResolverLock_);
                    resolverFn = titleSpanResolverFn_;
                    resolverCtx = titleSpanResolverCtx_;
                    ReleaseSRWLockShared(&titleResolverLock_);
                    if (resolverFn) {
                        UINT64 resolvedBase = 0ull;
                        UINT64 resolvedBytes = 0ull;
                        if (resolverFn(resolverCtx, native, resolvedBase, resolvedBytes) &&
                            resolvedBase >= 0x10000ull && resolvedBytes > 0ull) {
                            knownBase = resolvedBase;
                            knownBytes = resolvedBytes;
                        }
                    }
                }
                if (knownBase >= 0x10000ull && knownBytes > 0ull) {
                    shard.diagRoProbes.fetch_add(1ull, std::memory_order_relaxed);
                    probedSpan = QueryXMemGpuReadOnlySubRanges(
                        knownBase, knownBytes, queriedRo, queriedGen);
                } else {
                    shard.diagNegProbes.fetch_add(1ull, std::memory_order_relaxed);
                    probedNegative = true;
                }
            }

            bool retryWithProbe = false;
            AcquireSRWLockExclusive(&shard.lock);
            shard.diagExclWrites.fetch_add(1ull, std::memory_order_relaxed);
            try {
                const bool existedBefore = shard.entries.find(native) != shard.entries.end();
                auto& entry = GetOrCreateEntryLocked(shard, native);
                if (probedSpan) {
                    entry.cachedTitleBase = knownBase;
                    entry.cachedBufferBytes = knownBytes;
                    entry.cachedGpuRoXmemGen = queriedGen;
                    entry.gpuRoChecked = true;
                    entry.hasGpuRoSubranges = !queriedRo.empty();
                    entry.gpuRoRanges = std::move(queriedRo);
                } else if (probedNegative &&
                           (entry.cachedTitleBase < 0x10000ull || entry.cachedBufferBytes == 0ull)) {
                    entry.gpuRoChecked = true;
                    entry.cachedGpuRoXmemGen = curXmemGen;
                    entry.hasGpuRoSubranges = false;
                    entry.gpuRoRanges.clear();
                } else if (!needProbe && attempt == 0 && begin < end && procs.queryMeta != nullptr &&
                           !entry.wholeResource && !entry.gpuRoChecked) {
                    // Rare race: ForgetResource or RegisterNativeTitleSpan invalidated
                    // gpuRoChecked between our shared-lock check and this exclusive lock.
                    knownBase = entry.cachedTitleBase;
                    knownBytes = entry.cachedBufferBytes;
                    curXmemGen = procs.queryGen ? procs.queryGen() : 1ull;
                    if (curXmemGen == 0ull) {
                        curXmemGen = 1ull;
                    }
                    needProbe = true;
                    retryWithProbe = true;
                }
                if (!retryWithProbe) {
                    if (begin < end && !hasRecording)
                        entry.migrationOwnershipUnproven.store(true, std::memory_order_relaxed);
                    AdvanceEntryWriteEpochLocked(entry);
                    const bool rangesChanged = AddClippedRangesLocked(entry, begin, end);
                    if (rangesChanged) {
                        const uint64_t rLen = static_cast<uint64_t>(entry.ranges.size());
                        uint64_t curMax = shard.diagMaxRangesLen.load(std::memory_order_relaxed);
                        while (rLen > curMax && !shard.diagMaxRangesLen.compare_exchange_weak(
                                   curMax, rLen, std::memory_order_relaxed)) {}
                    }
                    if (!existedBefore || rangesChanged) {
                        shard.writeEpoch.fetch_add(1ull, std::memory_order_release);
                    }
                }
            } catch (...) {
                InvalidateUnknownWrites();
                retryWithProbe = false;
            }
            ReleaseSRWLockExclusive(&shard.lock);
            if (!retryWithProbe) {
                return;
            }
        }
    }

    void RecordTiledWrite(ID3D12Resource& native, const WritableBufferTileLayout& tiles,
        UINT64 begin, UINT64 end, bool hasRecording) noexcept
    {
        auto& shard = ShardFor(&native);
        AcquireSRWLockExclusive(&shard.lock);
        try {
            const bool existed = shard.entries.contains(&native);
            auto& entry = GetOrCreateEntryLocked(shard, &native);
            if (!hasRecording) entry.migrationOwnershipUnproven.store(true, std::memory_order_relaxed);
            AdvanceEntryWriteEpochLocked(entry);
            bool changed = false;
            if (!entry.wholeResource) {
                try {
                    if (!begin && end >= tiles.NativeBytes()) {
                        entry.wholeResource = true;
                        entry.ranges.clear();
                        changed = true;
                    } else {
                        tiles.VisitAliasedRanges(begin, end, [&](UINT64 first, UINT64 last) {
                            if (!IsRangeContainedLocked(entry, first, last)) {
                                AddRangeLocked(entry, first, last);
                                changed = true;
                            }
                        });
                    }
                } catch (...) {
                    // Never expose some physical aliases as CPU-owned after
                    // a partial interval allocation failure.
                    entry.wholeResource = true;
                    entry.ranges.clear();
                    entry.migrationOwnershipUnproven.store(true, std::memory_order_relaxed);
                    changed = true;
                }
            }
            if (!existed || changed) shard.writeEpoch.fetch_add(1ull, std::memory_order_release);
        } catch (...) {
            InvalidateUnknownWrites();
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

public:
    // Reclaims [begin, end) back to CPU ownership after a verified CPU write
    // (e.g. RO-guard fault, WriteWatch dirty sub-page, or explicit UMA upload)
    // overwrites bytes previously marked GPU-written. Disjoint GPU-written
    // intervals outside [begin, end) remain protected. When wholeResource was
    // set, splits around [begin, end) using resourceBytes (UINT64_MAX if unknown).
    // Returns true if any GPU-written byte in [begin, end) was cleared.
    bool ClearWrittenRange(
        ID3D12Resource* native,
        UINT64 begin,
        UINT64 end,
        UINT64 resourceBytes = UINT64_MAX) noexcept
    {
        if (!native || begin >= end) {
            return false;
        }
        if (totalTracked_.load(std::memory_order_relaxed) == 0u) {
            return false;
        }
        Shard& shard = ShardFor(native);
        if (shard.count.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        const auto tiles = GetWritableBufferTileLayout(*native);
        bool cleared = false;
        AcquireSRWLockExclusive(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            Entry& entry = it->second;
            if (tiles && (entry.wholeResource || !entry.ranges.empty())) {
                try {
                    // Reclaim all virtual aliases atomically. Keep the old
                    // protection if allocating any split interval fails.
                    auto ranges = entry.wholeResource ? std::vector<ByteRange>{{0ull, tiles->NativeBytes()}} : entry.ranges;
                    bool changed = false;
                    tiles->VisitAliasedRanges(begin, end, [&](UINT64 first, UINT64 last) {
                        changed |= SubtractRange(ranges, first, last);
                    });
                    if (changed) {
                        entry.ranges.swap(ranges);
                        entry.wholeResource = false;
                        cleared = true;
                    }
                } catch (...) {
                }
            } else if (entry.wholeResource) {
                const UINT64 limit = (resourceBytes == 0ull) ? UINT64_MAX : resourceBytes;
                if (begin < limit) {
                    const UINT64 clampedEnd = (std::min)(end, limit);
                    try {
                        std::vector<ByteRange> split;
                        split.reserve(2u);
                        if (begin > 0ull) {
                            split.push_back(ByteRange{0ull, begin});
                        }
                        if (clampedEnd < limit) {
                            split.push_back(ByteRange{clampedEnd, limit});
                        }
                        entry.ranges = std::move(split);
                        entry.wholeResource = false;
                        cleared = true;
                    } catch (...) {
                        // Fail safe on OOM: preserve GPU-written protection.
                    }
                }
            } else if (!entry.ranges.empty()) {
                try {
                    cleared = SubtractRange(entry.ranges, begin, end);
                } catch (...) {
                }
            }
            if (cleared) {
                // Refresh clears recorder-side hazards here. The CPU upload
                // clears the migration intervals when its native list is admitted.
                cpuReclaimEpoch_.fetch_add(1ull, std::memory_order_release);
                shard.writeEpoch.fetch_add(1ull, std::memory_order_release);
            }
        }
        ReleaseSRWLockExclusive(&shard.lock);
        return cleared;
    }

    // Records completion of a GPU->CPU readback publication for a tracked
    // resource without revoking GPU-written range protection.
    void RecordReadbackPublished(ID3D12Resource* native) noexcept
    {
        RecordReadbackPublished(native, UINT64_MAX);
    }

    void RecordReadbackPublished(ID3D12Resource* native, uint64_t snapshotEpoch) noexcept
    {
        if (!native || totalTracked_.load(std::memory_order_relaxed) == 0u) {
            return;
        }
        Shard& shard = ShardFor(native);
        if (shard.count.load(std::memory_order_acquire) == 0u) {
            return;
        }
        AcquireSRWLockExclusive(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            auto& entry = it->second;
            const uint64_t curWriteEpoch = entry.writeEpoch.load(std::memory_order_acquire);
            entry.readbackPublishEpoch = (std::max)(
                entry.readbackPublishEpoch, (std::min)(snapshotEpoch, curWriteEpoch));
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

    [[nodiscard]] uint64_t QueryWriteEpoch(const ID3D12Resource* native) const noexcept
    {
        if (!native || totalTracked_.load(std::memory_order_relaxed) == 0u) {
            return 0ull;
        }
        const Shard& shard = ShardFor(native);
        if (shard.count.load(std::memory_order_acquire) == 0u) {
            return 0ull;
        }
        uint64_t epoch = 0ull;
        AcquireSRWLockShared(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            epoch = it->second.writeEpoch.load(std::memory_order_acquire);
        }
        ReleaseSRWLockShared(&shard.lock);
        return epoch;
    }

    [[nodiscard]] OwnershipSnapshot QueryOwnership(
        const ID3D12Resource* native,
        UINT64 offset = 0ull,
        UINT64 bytes = UINT64_MAX) const noexcept
    {
        OwnershipSnapshot out{};
        if (!native || totalTracked_.load(std::memory_order_relaxed) == 0u) {
            return out;
        }
        const Shard& shard = ShardFor(native);
        if (shard.count.load(std::memory_order_acquire) == 0u) {
            return out;
        }
        const UINT64 end = (bytes > UINT64_MAX - offset) ? UINT64_MAX : (offset + bytes);
        AcquireSRWLockShared(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            const Entry& e = it->second;
            out.writeEpoch = e.writeEpoch.load(std::memory_order_acquire);
            out.readbackPublishEpoch = e.readbackPublishEpoch;
            if (e.wholeResource) {
                out.ownership = ResourceOwnership::GpuWhole;
                out.rangeWritten = (bytes > 0ull);
            } else if (!e.ranges.empty()) {
                out.ownership = ResourceOwnership::GpuPartial;
                if (bytes > 0ull) {
                    const auto first = std::upper_bound(e.ranges.begin(), e.ranges.end(), offset,
                        [](UINT64 value, const ByteRange& r) noexcept { return value < r.end; });
                    out.rangeWritten = (first != e.ranges.end() && first->begin < end);
                }
            }
        }
        ReleaseSRWLockShared(&shard.lock);
        return out;
    }

    void MarkUavWritten(ID3D12Resource* native, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc) noexcept
    {
        if (!native) {
            return;
        }
        if (!desc || desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
            MarkWritten(native, 0ull, UINT64_MAX);
            return;
        }
        UINT64 elemBytes = 0ull;
        if ((desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0) {
            elemBytes = 4ull;
        } else if (desc->Buffer.StructureByteStride > 0u) {
            elemBytes = static_cast<UINT64>(desc->Buffer.StructureByteStride);
        } else {
            elemBytes = EstimateFormatElementBytes(desc->Format);
        }
        if (elemBytes == 0ull || desc->Buffer.NumElements == 0u) {
            // Unbounded/zero-element buffer UAV (e.g., giant bindless RAW view over a shared
            // placed heap): do not mark the whole buffer GPU-written or CPU sub-buffers inside
            // the same placed resource will be permanently starved of UMA refreshes.
            return;
        }
        if (desc->Buffer.FirstElement > UINT64_MAX / elemBytes) {
            return;
        }
        const UINT64 begin = desc->Buffer.FirstElement * elemBytes;
        const UINT64 numElements = static_cast<UINT64>(desc->Buffer.NumElements);
        const UINT64 span = (numElements > UINT64_MAX / elemBytes)
            ? UINT64_MAX
            : (numElements * elemBytes);
        // Wide-span RAW/bindless buffer UAVs (>= 64 MiB) cover shared UMA arenas that
        // also host CPU-written upload rings and UI/video buffers; marking them
        // GPU-written permanently starves CPU->GPU UMA refreshes across the arena.
        constexpr UINT64 kMaxBoundedBufferUavSpanBytes = 64ull * 1024ull * 1024ull;
        if (span >= kMaxBoundedBufferUavSpanBytes) {
            return;
        }
        const UINT64 end = (span > UINT64_MAX - begin) ? UINT64_MAX : (begin + span);
        MarkWritten(native, begin, end);
    }

    // Copies the resource's GPU-written byte ranges under a single shared lock so hot
    // per-page loops can test membership lock-free without millions of lock acquisitions.
    // S_FALSE means no recorded writes; allocation failure is not a clean resource.
    [[nodiscard]] HRESULT GetRangeSnapshot(
        ID3D12Resource* native,
        std::vector<ByteRange>& outRanges,
        bool& outWholeResource) const noexcept
    {
        outRanges.clear();
        outWholeResource = false;
        if (!native) {
            return S_FALSE;
        }
        if (totalTracked_.load(std::memory_order_relaxed) == 0u) {
            return S_FALSE;
        }
        const Shard& shard = ShardFor(native);
        if (shard.count.load(std::memory_order_acquire) == 0u) {
            return S_FALSE;
        }
        HRESULT result = S_FALSE;
        AcquireSRWLockShared(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            const Entry& e = it->second;
            if (e.wholeResource) {
                outWholeResource = true;
                result = S_OK;
            } else if (!e.ranges.empty()) {
                try {
                    outRanges = e.ranges;
                    result = S_OK;
                } catch (...) {
                    outRanges.clear();
                    result = E_OUTOFMEMORY;
                }
            }
        }
        ReleaseSRWLockShared(&shard.lock);
        return result;
    }

    [[nodiscard]] bool IsWholeResourceWritten(const ID3D12Resource* native) const noexcept
    {
        if (!native) {
            return false;
        }
        if (totalTracked_.load(std::memory_order_relaxed) == 0u) {
            return false;
        }
        const Shard& shard = ShardFor(native);
        if (shard.count.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        bool whole = false;
        AcquireSRWLockShared(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            whole = it->second.wholeResource;
        }
        ReleaseSRWLockShared(&shard.lock);
        return whole;
    }

    [[nodiscard]] bool IsRangeWritten(ID3D12Resource* native, UINT64 offset, UINT64 bytes) const noexcept
    {
        if (!native || bytes == 0ull) {
            return false;
        }
        if (totalTracked_.load(std::memory_order_relaxed) == 0u) {
            return false;
        }
        const Shard& shard = ShardFor(native);
        if (shard.count.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        const UINT64 end = (bytes > UINT64_MAX - offset) ? UINT64_MAX : (offset + bytes);
        bool hit = false;
        AcquireSRWLockShared(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            const Entry& e = it->second;
            if (e.wholeResource) {
                hit = true;
            } else {
                const auto first = std::upper_bound(e.ranges.begin(), e.ranges.end(), offset,
                    [](UINT64 value, const ByteRange& r) noexcept { return value < r.end; });
                hit = first != e.ranges.end() && first->begin < end;
            }
        }
        ReleaseSRWLockShared(&shard.lock);
        return hit;
    }

    // Used when the last native owner releases the allocation, or when a pool
    // has exclusive ownership and reassigns it. Erase even a detached alias
    // marker. Use the pointer only as an identity.
    void RetireNativeResource(ID3D12Resource* native) noexcept
    {
        if (!native) return;
        auto& shard = ShardFor(native);
        AcquireSRWLockExclusive(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            if (it->second.wholeResource || !it->second.ranges.empty())
                cpuReclaimEpoch_.fetch_add(1ull, std::memory_order_release);
            if (it->second.aliasSource)
                aliasWriteEpoch_.fetch_add(1ull, std::memory_order_release);
            EraseEntryLocked(shard, it);
            shard.writeEpoch.fetch_add(1ull, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

    void ForgetResource(ID3D12Resource* native) noexcept
    {
        if (!native) {
            return;
        }
        if (totalTracked_.load(std::memory_order_relaxed) == 0u) {
            return;
        }
        Shard& shard = ShardFor(native);
        if (shard.count.load(std::memory_order_acquire) == 0u) {
            return;
        }
        AcquireSRWLockExclusive(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            const bool hadWrittenRanges = it->second.wholeResource || !it->second.ranges.empty();
            if (it->second.aliasSource) {
                // A detached twin can still hold this native resource alive.
                // Keep its epoch until the last twin releases it.
                it->second.forgotten = true;
                it->second.wholeResource = false;
                it->second.ranges.clear();
                it->second.readbackPublishEpoch = 0ull;
                it->second.cachedTitleBase = 0ull;
                it->second.cachedBufferBytes = 0ull;
                it->second.cachedGpuRoXmemGen = 0ull;
                it->second.gpuRoChecked = false;
                it->second.hasGpuRoSubranges = false;
                it->second.gpuRoRanges.clear();
            } else {
                EraseEntryLocked(shard, it);
            }
            if (hadWrittenRanges) {
                cpuReclaimEpoch_.fetch_add(1ull, std::memory_order_release);
            }
            shard.writeEpoch.fetch_add(1ull, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

private:
    static constexpr size_t kShardCount = 64u;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    struct Entry {
        std::vector<ByteRange> ranges;
        std::vector<ByteRange> gpuRoRanges;
        std::atomic<uint64_t> writeEpoch{0ull};
        uint64_t readbackPublishEpoch = 0ull;
        UINT64 cachedTitleBase = 0ull;
        UINT64 cachedBufferBytes = 0ull;
        UINT64 cachedGpuRoXmemGen = 0ull;
        bool wholeResource = false;
        bool aliasSource = false;
        bool forgotten = false;
        bool gpuRoChecked = false;
        bool hasGpuRoSubranges = false;
        std::atomic<bool> migrationOwnershipUnproven{false};
    };

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    using EntryMap = std::unordered_map<const ID3D12Resource*, Entry>;
    struct alignas(64) Shard {
        mutable SRWLOCK lock = SRWLOCK_INIT;
        std::atomic<uint32_t> count{0u};
        std::atomic<uint64_t> writeEpoch{0ull};
        std::atomic<uint64_t> diagRoProbes{0ull};
        std::atomic<uint64_t> diagNegProbes{0ull};
        std::atomic<uint64_t> diagExclWrites{0ull};
        std::atomic<uint64_t> diagMaxRangesLen{0ull};
        EntryMap entries;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    Entry& GetOrCreateEntryLocked(Shard& shard, const ID3D12Resource* native)
    {
        const auto [it, inserted] = shard.entries.try_emplace(native);
        if (inserted) {
            shard.count.fetch_add(1u, std::memory_order_release);
            totalTracked_.fetch_add(1u, std::memory_order_relaxed);
        }
        return it->second;
    }

    void EraseEntryLocked(Shard& shard, EntryMap::iterator it) noexcept
    {
        shard.entries.erase(it);
        shard.count.fetch_sub(1u, std::memory_order_release);
        totalTracked_.fetch_sub(1u, std::memory_order_relaxed);
    }

    static size_t ShardIndex(const ID3D12Resource* native) noexcept
    {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(native)) >> 4u;
        x ^= x >> 33u;
        x *= 0xFF51AFD7ED558CCDull;
        x ^= x >> 33u;
        return static_cast<size_t>(x) & (kShardCount - 1u);
    }

    Shard& ShardFor(const ID3D12Resource* native) noexcept
    {
        return shards_[ShardIndex(native)];
    }

    const Shard& ShardFor(const ID3D12Resource* native) const noexcept
    {
        return shards_[ShardIndex(native)];
    }

    static void AddRangeLocked(Entry& entry, UINT64 begin, UINT64 end)
    {
        // Sorted, disjoint, non-adjacent intervals. A gap is CPU-owned;
        // merging across it would suppress legitimate CPU uploads forever.
        auto& ranges = entry.ranges;
        if (!ranges.empty()) {
            auto& back = ranges.back();
            if (begin > back.end) {
                ranges.push_back(ByteRange{begin, end});
                return;
            }
            if (begin >= back.begin) {
                if (end > back.end) {
                    back.end = end;
                }
                return;
            }
        }
        const auto first = std::lower_bound(ranges.begin(), ranges.end(), begin,
            [](const ByteRange& r, UINT64 value) noexcept { return r.end < value; });
        if (first == ranges.end() || first->begin > end) {
            // Insertion has the strong exception guarantee for ByteRange.
            ranges.insert(first, ByteRange{begin, end});
            return;
        }
        begin = (std::min)(begin, first->begin);
        auto last = first;
        while (last != ranges.end() && last->begin <= end) {
            end = (std::max)(end, last->end);
            ++last;
        }
        *first = ByteRange{begin, end};
        ranges.erase(first + 1, last);
    }

    // Returns true iff [begin, end) is completely covered by a single merged
    // interval in entry.ranges (or entry.wholeResource).
    static bool IsRangeContainedLocked(const Entry& entry, UINT64 begin, UINT64 end) noexcept
    {
        if (begin >= end || entry.wholeResource) {
            return true;
        }
        const size_t n = entry.ranges.size();
        if (n == 0u) {
            return false;
        }
        if (n == 1u) {
            const auto& r = entry.ranges[0];
            return r.begin <= begin && r.end >= end;
        }
        const auto it = std::upper_bound(entry.ranges.begin(), entry.ranges.end(), begin,
            [](UINT64 value, const ByteRange& r) noexcept { return value < r.end; });
        return it != entry.ranges.end() && it->begin <= begin && it->end >= end;
    }

    // Zero-allocation check: returns true iff every writable sub-interval of
    // [begin, effEnd) \ entry.gpuRoRanges is already contained in entry.ranges.
    static bool IsClippedRangeAlreadyCoveredLocked(
        const Entry& entry,
        UINT64 begin,
        UINT64 end) noexcept
    {
        if (begin >= end || entry.wholeResource) {
            return true;
        }
        if (!entry.hasGpuRoSubranges || entry.gpuRoRanges.empty()) {
            return IsRangeContainedLocked(entry, begin, end);
        }
        const UINT64 effEnd = (end == UINT64_MAX && entry.cachedBufferBytes > 0ull)
            ? entry.cachedBufferBytes
            : end;
        if (begin >= effEnd) {
            return true;
        }
        UINT64 cur = begin;
        for (const auto& sub : entry.gpuRoRanges) {
            if (sub.end <= cur) {
                continue;
            }
            if (sub.begin >= effEnd) {
                break;
            }
            if (sub.begin > cur) {
                const UINT64 segEnd = (std::min)(sub.begin, effEnd);
                if (!IsRangeContainedLocked(entry, cur, segEnd)) {
                    return false;
                }
            }
            if (sub.end >= effEnd) {
                return true;
            }
            cur = sub.end;
        }
        if (cur < effEnd) {
            return IsRangeContainedLocked(entry, cur, effEnd);
        }
        return true;
    }

    // Zero-temporary-vector addition of [begin, effEnd) \ entry.gpuRoRanges into entry.ranges.
    static bool AddClippedRangesLocked(Entry& entry, UINT64 begin, UINT64 end)
    {
        if (entry.wholeResource || begin >= end) {
            return false;
        }
        if (!entry.hasGpuRoSubranges || entry.gpuRoRanges.empty()) {
            if (begin == 0ull && end == UINT64_MAX) {
                entry.wholeResource = true;
                entry.ranges.clear();
                return true;
            }
            if (IsRangeContainedLocked(entry, begin, end)) {
                return false;
            }
            AddRangeLocked(entry, begin, end);
            return true;
        }
        const UINT64 effEnd = (end == UINT64_MAX && entry.cachedBufferBytes > 0ull)
            ? entry.cachedBufferBytes
            : end;
        if (begin >= effEnd) {
            return false;
        }
        bool changed = false;
        UINT64 cur = begin;
        for (const auto& sub : entry.gpuRoRanges) {
            if (sub.end <= cur) {
                continue;
            }
            if (sub.begin >= effEnd) {
                break;
            }
            if (sub.begin > cur) {
                const UINT64 segEnd = (std::min)(sub.begin, effEnd);
                if (!IsRangeContainedLocked(entry, cur, segEnd)) {
                    AddRangeLocked(entry, cur, segEnd);
                    changed = true;
                }
            }
            if (sub.end >= effEnd) {
                cur = effEnd;
                break;
            }
            cur = sub.end;
        }
        if (cur < effEnd && !IsRangeContainedLocked(entry, cur, effEnd)) {
            AddRangeLocked(entry, cur, effEnd);
            changed = true;
        }
        return changed;
    }

    // Monotonically advances entry.writeEpoch (safe under either shared or exclusive shard lock).
    void AdvanceEntryWriteEpochLocked(Entry& entry) noexcept
    {
        const uint64_t newEpoch = NextWriteEpoch();
        uint64_t prev = entry.writeEpoch.load(std::memory_order_relaxed);
        while (prev < newEpoch && !entry.writeEpoch.compare_exchange_weak(
                   prev, newEpoch, std::memory_order_release, std::memory_order_relaxed)) {}
        if (entry.aliasSource) {
            aliasWriteEpoch_.fetch_add(1ull, std::memory_order_release);
        }
    }

    static bool SubtractRange(std::vector<ByteRange>& ranges, UINT64 begin, UINT64 end)
    {
        auto it = std::upper_bound(ranges.begin(), ranges.end(), begin,
            [](UINT64 value, const ByteRange& r) noexcept { return value < r.end; });
        if (it == ranges.end() || it->begin >= end) {
            return false;
        }
        // Single interval strictly containing [begin, end) splits into two.
        if (it->begin < begin && it->end > end) {
            const ByteRange right{end, it->end};
            it = ranges.insert(it + 1, right);
            (it - 1)->end = begin;
            return true;
        }
        if (it->begin < begin) {
            it->end = begin;
            ++it;
        }
        auto eraseBegin = it;
        while (it != ranges.end() && it->end <= end) {
            ++it;
        }
        if (it != ranges.end() && it->begin < end) {
            it->begin = end;
        }
        if (eraseBegin != it) {
            ranges.erase(eraseBegin, it);
        }
        return true;
    }

    mutable SRWLOCK titleResolverLock_ = SRWLOCK_INIT;
    NativeTitleSpanResolverFn titleSpanResolverFn_ = nullptr;
    void* titleSpanResolverCtx_ = nullptr;
    std::array<Shard, kShardCount> shards_{};
    std::atomic<uint64_t> totalTracked_{0u};
    uint8_t globalWriteEpochPad0_[56]{};
    std::atomic<uint64_t> globalWriteEpoch_{0ull};
    uint8_t globalWriteEpochPad1_[56]{};
    std::atomic<uint64_t> unknownWriteEpoch_{0ull};
    std::atomic<uint64_t> aliasWriteEpoch_{0ull};
    std::atomic<uint64_t> cpuReclaimEpoch_{0ull};
};

} // namespace pc_compat
