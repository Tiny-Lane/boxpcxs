#include "scarlett_gpu_written_tracker.h"
#include "memory/scarlett_writable_buffer_tiles.h"

namespace pc_compat {

void GpuWrittenResourceTracker::RecordTiledWrite(ID3D12Resource& native, const WritableBufferTileLayout& tiles,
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

bool GpuWrittenResourceTracker::ClearWrittenRange(
    ID3D12Resource* native,
    UINT64 begin,
    UINT64 end,
    UINT64 resourceBytes) noexcept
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

} // namespace pc_compat
