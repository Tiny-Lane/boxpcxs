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

    static GpuWrittenResourceTracker& Instance() noexcept
    {
        static GpuWrittenResourceTracker s_instance;
        return s_instance;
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
        Shard& shard = ShardFor(native);
        AcquireSRWLockExclusive(&shard.lock);
        try {
            auto& entry = shard.entries[native];
            if (!entry.initialized) {
                entry.initialized = true;
                shard.count.fetch_add(1u, std::memory_order_release);
                totalTracked_.fetch_add(1u, std::memory_order_relaxed);
            }
            if (!entry.wholeResource) {
                if (begin == 0ull && end == UINT64_MAX) {
                    entry.wholeResource = true;
                    entry.ranges.clear();
                } else {
                    AddRangeLocked(entry, begin, end);
                }
            }
        } catch (...) {
        }
        ReleaseSRWLockExclusive(&shard.lock);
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
        const UINT64 span = static_cast<UINT64>(desc->Buffer.NumElements) * elemBytes;
        constexpr UINT64 kMaxBoundedBufferUavSpanBytes = 64ull * 1024ull * 1024ull;
        if (span >= kMaxBoundedBufferUavSpanBytes) {
            return;
        }
        const UINT64 end = (span > UINT64_MAX - begin) ? UINT64_MAX : (begin + span);
        MarkWritten(native, begin, end);
    }

    // Copies the resource's GPU-written byte ranges under a single shared lock so hot
    // per-page loops can test membership lock-free without millions of lock acquisitions.
    [[nodiscard]] bool GetRangeSnapshot(
        ID3D12Resource* native,
        std::vector<ByteRange>& outRanges,
        bool& outWholeResource) const noexcept
    {
        outRanges.clear();
        outWholeResource = false;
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
        bool found = false;
        AcquireSRWLockShared(&shard.lock);
        const auto it = shard.entries.find(native);
        if (it != shard.entries.end()) {
            const Entry& e = it->second;
            if (e.wholeResource) {
                outWholeResource = true;
                found = true;
            } else if (!e.ranges.empty()) {
                try {
                    outRanges = e.ranges;
                    found = true;
                } catch (...) {
                    outRanges.clear();
                    found = false;
                }
            }
        }
        ReleaseSRWLockShared(&shard.lock);
        return found;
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
                for (const ByteRange& r : e.ranges) {
                    if (offset < r.end && end > r.begin) {
                        hit = true;
                        break;
                    }
                }
            }
        }
        ReleaseSRWLockShared(&shard.lock);
        return hit;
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
            shard.entries.erase(it);
            shard.count.fetch_sub(1u, std::memory_order_release);
            totalTracked_.fetch_sub(1u, std::memory_order_relaxed);
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

private:
    static constexpr size_t kShardCount = 64u;
    static constexpr size_t kMaxRanges = 512u;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    struct Entry {
        std::vector<ByteRange> ranges;
        bool wholeResource = false;
        bool initialized = false;
    };

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) Shard {
        mutable SRWLOCK lock = SRWLOCK_INIT;
        std::atomic<uint32_t> count{0u};
        std::unordered_map<const ID3D12Resource*, Entry> entries;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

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

    static void AddRangeLocked(Entry& entry, UINT64 begin, UINT64 end) noexcept
    {
        UINT64 mergedBegin = begin;
        UINT64 mergedEnd = end;
        size_t writeIdx = 0u;
        for (size_t i = 0u; i < entry.ranges.size(); ++i) {
            const ByteRange r = entry.ranges[i];
            if (mergedBegin <= r.end && r.begin <= mergedEnd) {
                mergedBegin = (std::min)(mergedBegin, r.begin);
                mergedEnd = (std::max)(mergedEnd, r.end);
            } else {
                entry.ranges[writeIdx++] = r;
            }
        }
        entry.ranges.resize(writeIdx);
        try {
            entry.ranges.push_back(ByteRange{mergedBegin, mergedEnd});
        } catch (...) {
            return;
        }
        std::sort(entry.ranges.begin(), entry.ranges.end(),
                  [](const ByteRange& a, const ByteRange& b) noexcept { return a.begin < b.begin; });
        // Never escalate to wholeResource on range-count cap; instead coalesce the two
        // closest adjacent intervals so giant shared placed buffers keep CPU ranges intact.
        while (entry.ranges.size() > kMaxRanges) {
            size_t bestIdx = 0u;
            UINT64 bestGap = UINT64_MAX;
            for (size_t i = 0u; i + 1u < entry.ranges.size(); ++i) {
                const UINT64 gap = (entry.ranges[i + 1u].begin > entry.ranges[i].end)
                    ? (entry.ranges[i + 1u].begin - entry.ranges[i].end)
                    : 0ull;
                if (gap < bestGap) {
                    bestGap = gap;
                    bestIdx = i;
                }
            }
            entry.ranges[bestIdx].end = (std::max)(entry.ranges[bestIdx].end, entry.ranges[bestIdx + 1u].end);
            entry.ranges.erase(entry.ranges.begin() + static_cast<ptrdiff_t>(bestIdx + 1u));
        }
    }

    std::array<Shard, kShardCount> shards_{};
    std::atomic<uint64_t> totalTracked_{0u};
};

} // namespace pc_compat
