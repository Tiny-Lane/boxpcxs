#pragma once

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

    void MarkWritten(ID3D12Resource* native, UINT64 begin = 0ull, UINT64 end = UINT64_MAX) noexcept
    {
        if (!native || begin >= end) {
            return;
        }
        RecordWrite(native, begin, end);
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
            if (it->second.writeEpoch == 0ull || it->second.forgotten) {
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

private:
    uint64_t NextWriteEpoch() noexcept
    {
        return globalWriteEpoch_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
    }

    void RecordWrite(ID3D12Resource* native, UINT64 begin, UINT64 end) noexcept
    {
        Shard& shard = ShardFor(native);
        AcquireSRWLockExclusive(&shard.lock);
        try {
            auto& entry = GetOrCreateEntryLocked(shard, native);
            entry.writeEpoch = NextWriteEpoch();
            if (entry.aliasSource) {
                aliasWriteEpoch_.fetch_add(1ull, std::memory_order_release);
            }
            if (!entry.wholeResource && begin < end) {
                if (begin == 0ull && end == UINT64_MAX) {
                    entry.wholeResource = true;
                    entry.ranges.clear();
                } else {
                    AddRangeLocked(entry, begin, end);
                }
            }
            shard.writeEpoch.fetch_add(1ull, std::memory_order_release);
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
        bool cleared = false;
        AcquireSRWLockExclusive(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            Entry& entry = it->second;
            if (entry.wholeResource) {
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
                cleared = SubtractRangeLocked(entry, begin, end);
            }
            if (cleared) {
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
            entry.readbackPublishEpoch = (std::max)(
                entry.readbackPublishEpoch, (std::min)(snapshotEpoch, entry.writeEpoch));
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
            epoch = it->second.writeEpoch;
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
            out.writeEpoch = e.writeEpoch;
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

    // Called from the final native allocation lifetime tag. At this point
    // no COM owner can access the resource; erase even a detached alias marker.
    // Do not dereference the dying native object.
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
        uint64_t writeEpoch = 0ull;
        uint64_t readbackPublishEpoch = 0ull;
        bool wholeResource = false;
        bool aliasSource = false;
        bool forgotten = false;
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

    static bool SubtractRangeLocked(Entry& entry, UINT64 begin, UINT64 end) noexcept
    {
        auto& ranges = entry.ranges;
        auto it = std::upper_bound(ranges.begin(), ranges.end(), begin,
            [](UINT64 value, const ByteRange& r) noexcept { return value < r.end; });
        if (it == ranges.end() || it->begin >= end) {
            return false;
        }
        // Single interval strictly containing [begin, end) splits into two.
        if (it->begin < begin && it->end > end) {
            const ByteRange right{end, it->end};
            try {
                it = ranges.insert(it + 1, right);
                (it - 1)->end = begin;
                return true;
            } catch (...) {
                return false;
            }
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

    std::array<Shard, kShardCount> shards_{};
    std::atomic<uint64_t> totalTracked_{0u};
    std::atomic<uint64_t> globalWriteEpoch_{0ull};
    std::atomic<uint64_t> unknownWriteEpoch_{0ull};
    std::atomic<uint64_t> aliasWriteEpoch_{0ull};
    std::atomic<uint64_t> cpuReclaimEpoch_{0ull};
};

} // namespace pc_compat
