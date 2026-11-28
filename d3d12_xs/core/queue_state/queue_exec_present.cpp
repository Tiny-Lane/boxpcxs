#include "queue_state_internal.h"
#include "../../memory/scarlett_texture_readback.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "../uma/uma_buffer_refresh.h"
#include "../uma/uma_sync_shared.h"

#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <deque>

namespace pc_compat::d3d12_internal {

struct ScarlettRecordedValueWait {
    UINT64 resolvedAddress = 0ull;
    UINT64 referenceValue = 0ull;
    UINT64 maskValue = ~0ull;
    UINT comparison = 7u;
    bool is64Bit = true;
};

struct ScarlettRecordedValueWrite {
    UINT64 resolvedAddress = 0ull;
    UINT64 value = 0ull;
    bool is64Bit = true;
    bool needsDeferredPublish = false;
};

bool CmdListHasRecordedValueWaits(const ScarlettCommandList* list) noexcept;
void CopyCmdListRecordedValueWaits(
    const ScarlettCommandList* list, std::vector<ScarlettRecordedValueWait>& out) noexcept;
void CopyCmdListRecordedValueWrites(
    const ScarlettCommandList* list, std::vector<ScarlettRecordedValueWrite>& out) noexcept;
void GetClearUavTelemetrySnapshot(
    UINT64& outUint, UINT64& outFloat, UINT64& outFloatRaw, UINT64& outSkipped) noexcept;

namespace binding_detail {
void AppendFastComputeSubmissionObjects(const ScarlettCommandList* list, std::vector<IUnknown*>& out) noexcept;
} // namespace binding_detail

using namespace queue_state_detail;

namespace {

StripedAtomicU64<16u> g_execReuseWaitTicks{};
StripedAtomicU64<16u> g_execMirrorSyncTicks{};
StripedAtomicU64<16u> g_execUploadSyncTicks{};

class BindlessWriteWatchAdapter final {
public:
    using PfnXMemQueryWriteWatch5 = BOOL(WINAPI*)(
        const void* address,
        SIZE_T sizeBytes,
        void** outDirtyPages,
        ULONG_PTR* inOutPageCount,
        BOOL resetDirty);
    using PfnXMemHasWriteWatch2 = BOOL(WINAPI*)(const void* address, SIZE_T sizeBytes);

    enum class Mode : uint8_t {
        Unknown = 0u,
        None = 1u,
        XMem = 2u,
        Win32 = 3u,
        MultiSegment = 4u,
    };

    static BOOL WINAPI HasWriteWatchCallback(LPCVOID addr, SIZE_T size) noexcept
    {
        ResolvedInfo info{};
        Instance().ResolveInfo(addr, size, info);
        return (info.mode == Mode::XMem ||
                info.mode == Mode::Win32 ||
                info.mode == Mode::MultiSegment) ? TRUE : FALSE;
    }

    static BOOL WINAPI QueryWriteWatchCallback(
        PVOID baseAddr,
        SIZE_T regionSize,
        PVOID* outAddrs,
        ULONG_PTR* inOutCount,
        LPDWORD outGranularity,
        BOOL reset) noexcept
    {
        if (!baseAddr || regionSize == 0u || !outAddrs || !inOutCount || *inOutCount == 0u) {
            return FALSE;
        }
        auto& inst = Instance();
        ResolvedInfo info{};
        inst.ResolveInfo(baseAddr, regionSize, info);
        const uintptr_t callerBase = reinterpret_cast<uintptr_t>(baseAddr);
        auto remapPagesToCaller = [callerBase, queryBase = info.queryBase](
            PVOID* pages, ULONG_PTR count) noexcept {
            if (queryBase == callerBase || count == 0u) {
                return;
            }
            for (ULONG_PTR i = 0u; i < count; ++i) {
                const uintptr_t p = reinterpret_cast<uintptr_t>(pages[i]);
                if (p >= queryBase) {
                    pages[i] = reinterpret_cast<PVOID>(callerBase + (p - queryBase));
                }
            }
        };

        if (info.mode == Mode::XMem) {
            const auto fn = inst.xmemQuery_.load(std::memory_order_acquire);
            if (!fn) {
                return FALSE;
            }
            const BOOL ok = fn(
                reinterpret_cast<const void*>(info.queryBase), regionSize, outAddrs, inOutCount, reset);
            if (ok && outGranularity != nullptr) {
                *outGranularity = 4096u;
            }
            if (!ok) {
                inst.Invalidate(baseAddr, regionSize);
            } else {
                remapPagesToCaller(outAddrs, *inOutCount);
            }
            return ok;
        }
        if (info.mode == Mode::Win32) {
            DWORD gran = 4096u;
            const UINT rc = ::GetWriteWatch(
                reset ? WRITE_WATCH_FLAG_RESET : 0u,
                reinterpret_cast<PVOID>(info.queryBase),
                regionSize,
                outAddrs,
                inOutCount,
                &gran);
            if (rc != 0u) {
                inst.Invalidate(baseAddr, regionSize);
                return FALSE;
            }
            remapPagesToCaller(outAddrs, *inOutCount);
            if (outGranularity != nullptr) {
                *outGranularity = (gran != 0u) ? gran : 4096u;
            }
            return TRUE;
        }
        if (info.mode == Mode::MultiSegment && info.segmentCount > 0u) {
            const auto fn = inst.xmemQuery_.load(std::memory_order_acquire);
            const ULONG_PTR capacity = *inOutCount;
            ULONG_PTR totalPages = 0u;
            DWORD effectiveGran = 4096u;
            for (uint8_t s = 0u; s < info.segmentCount && totalPages < capacity; ++s) {
                const Segment& seg = info.segments[s];
                ULONG_PTR segCount = capacity - totalPages;
                if (seg.useXmem) {
                    if (!fn || !fn(reinterpret_cast<const void*>(seg.base), seg.size,
                                   outAddrs + totalPages, &segCount, reset)) {
                        inst.Invalidate(baseAddr, regionSize);
                        return FALSE;
                    }
                } else {
                    DWORD segGran = 4096u;
                    if (::GetWriteWatch(
                            reset ? WRITE_WATCH_FLAG_RESET : 0u,
                            reinterpret_cast<PVOID>(seg.base),
                            seg.size,
                            outAddrs + totalPages,
                            &segCount,
                            &segGran) != 0u) {
                        inst.Invalidate(baseAddr, regionSize);
                        return FALSE;
                    }
                    if (segGran != 0u) {
                        effectiveGran = segGran;
                    }
                }
                remapPagesToCaller(outAddrs + totalPages, segCount);
                totalPages += segCount;
            }
            *inOutCount = totalPages;
            if (outGranularity != nullptr) {
                *outGranularity = effectiveGran;
            }
            return TRUE;
        }
        return FALSE;
    }

private:
    static constexpr size_t kShardCount = 16u;
    static constexpr size_t kSlotsPerShard = 8u;
    static constexpr size_t kMaxSegments = 16u;
    static constexpr UINT64 kProbeTtlMs = 4096ull;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    struct Segment {
        uintptr_t base = 0u;
        SIZE_T size = 0u;
        bool useXmem = false;
    };

    struct ResolvedInfo {
        uintptr_t queryBase = 0u;
        Mode mode = Mode::None;
        uint8_t segmentCount = 0u;
        std::array<Segment, kMaxSegments> segments{};
    };

    struct Entry {
        uintptr_t base = 0u;
        SIZE_T size = 0u;
        UINT64 lastProbeMs = 0ull;
        uint32_t xmemEpoch = 0u;
        uintptr_t queryBase = 0u;
        Mode mode = Mode::Unknown;
        uint8_t segmentCount = 0u;
        std::array<Segment, kMaxSegments> segments{};
    };

#pragma warning(push)
#pragma warning(disable : 4324)
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::array<Entry, kSlotsPerShard> entries{};
        uint32_t nextEvict = 0u;
    };
#pragma warning(pop)

    static BindlessWriteWatchAdapter& Instance() noexcept
    {
        static auto* s_adapter = new BindlessWriteWatchAdapter();
        return *s_adapter;
    }

    static size_t ShardIndex(uintptr_t base, SIZE_T size) noexcept
    {
        uintptr_t v = (base >> 12u) ^ (size >> 12u);
        v = (v ^ (v >> 30u)) * uintptr_t{0xBF58476D1CE4E5B9ull};
        v ^= v >> 27u;
        return static_cast<size_t>(v) & (kShardCount - 1u);
    }

    void EnsureXMemResolved() noexcept
    {
        if (xmemResolved_.load(std::memory_order_acquire)) {
            return;
        }
        if (HMODULE xmemMod = ::GetModuleHandleW(L"xmem.dll")) {
            const auto qFn = std::bit_cast<PfnXMemQueryWriteWatch5>(
                ::GetProcAddress(xmemMod, "XMemCompatQueryWriteWatch"));
            const auto hFn = std::bit_cast<PfnXMemHasWriteWatch2>(
                ::GetProcAddress(xmemMod, "XMemCompatHasWriteWatch"));
            xmemQuery_.store(qFn, std::memory_order_release);
            xmemHas_.store(hFn, std::memory_order_release);
            xmemResolved_.store(true, std::memory_order_release);
            if (qFn != nullptr && hFn != nullptr) {
                xmemResolveEpoch_.fetch_add(1u, std::memory_order_release);
            }
        }
    }

    bool ProbeCandidateRange(
        uintptr_t probeBase,
        SIZE_T size,
        PfnXMemHasWriteWatch2 hasFn,
        PfnXMemQueryWriteWatch5 queryFn,
        ResolvedInfo& out) const noexcept
    {
        out = ResolvedInfo{};
        out.queryBase = probeBase;
        if (probeBase < 0x10000u || size == 0u || size > (std::numeric_limits<uintptr_t>::max)() - probeBase) {
            return false;
        }
        const void* const probePtr = reinterpret_cast<const void*>(probeBase);
        if (hasFn != nullptr && queryFn != nullptr && hasFn(probePtr, size) != FALSE) {
            out.mode = Mode::XMem;
            return true;
        }

        // Walk VirtualQuery segments across the full range to verify every reservation
        // supports write-watch (avoiding false positives on multi-segment or MEM_MAPPED heaps).
        const uintptr_t rangeEnd = probeBase + size;
        uintptr_t cursor = probeBase;
        uintptr_t curAllocBase = 0u;
        uintptr_t curSpanStart = 0u;
        uintptr_t curSpanEnd = 0u;
        uint8_t segCount = 0u;
        std::array<Segment, kMaxSegments> segs{};

        auto finalizeSpan = [&]() noexcept -> bool {
            if (curSpanEnd <= curSpanStart) {
                return true;
            }
            if (segCount >= kMaxSegments) {
                return false;
            }
            const SIZE_T spanLen = static_cast<SIZE_T>(curSpanEnd - curSpanStart);
            const void* const spanPtr = reinterpret_cast<const void*>(curSpanStart);
            bool useXmem = false;
            if (hasFn != nullptr && queryFn != nullptr && hasFn(spanPtr, spanLen) != FALSE) {
                useXmem = true;
            } else {
                PVOID dummyPage = nullptr;
                ULONG_PTR dummyCount = 1u;
                DWORD dummyGran = 0u;
                const SIZE_T checkBytes = (std::min)(spanLen, SIZE_T{4096u});
                if (::GetWriteWatch(0u, const_cast<PVOID>(spanPtr), checkBytes,
                                    &dummyPage, &dummyCount, &dummyGran) != 0u) {
                    return false;
                }
            }
            segs[segCount++] = Segment{curSpanStart, spanLen, useXmem};
            return true;
        };

        while (cursor < rangeEnd) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (::VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) != sizeof(mbi) ||
                mbi.State == MEM_FREE ||
                mbi.Type != MEM_PRIVATE ||
                mbi.RegionSize == 0u) {
                return false;
            }
            const uintptr_t segBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const uintptr_t allocBase = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
            if (segBase > cursor || mbi.RegionSize <= (cursor - segBase)) {
                return false;
            }
            const uintptr_t segNext = (mbi.RegionSize > (std::numeric_limits<uintptr_t>::max)() - segBase)
                ? rangeEnd
                : (std::min)(rangeEnd, segBase + mbi.RegionSize);
            if (segNext <= cursor) {
                return false;
            }
            if (curSpanEnd == 0u) {
                curAllocBase = allocBase;
                curSpanStart = cursor;
                curSpanEnd = segNext;
            } else if (allocBase == curAllocBase && cursor == curSpanEnd) {
                curSpanEnd = segNext;
            } else {
                if (!finalizeSpan()) {
                    return false;
                }
                curAllocBase = allocBase;
                curSpanStart = cursor;
                curSpanEnd = segNext;
            }
            cursor = segNext;
        }
        if (!finalizeSpan() || segCount == 0u) {
            return false;
        }
        if (segCount == 1u) {
            out.mode = segs[0].useXmem ? Mode::XMem : Mode::Win32;
            return true;
        }
        out.mode = Mode::MultiSegment;
        out.segmentCount = segCount;
        out.segments = segs;
        return true;
    }

    void ResolveInfo(LPCVOID addr, SIZE_T size, ResolvedInfo& out) noexcept
    {
        out = ResolvedInfo{};
        if (!addr || size == 0u) {
            return;
        }
        EnsureXMemResolved();
        const uintptr_t base = reinterpret_cast<uintptr_t>(addr);
        const UINT64 nowMs = ::GetTickCount64();
        const uint32_t curXmemEpoch = xmemResolveEpoch_.load(std::memory_order_acquire);
        auto& shard = shards_[ShardIndex(base, size)];
        {
            AcquireSRWLockShared(&shard.lock);
            for (const auto& e : shard.entries) {
                if (e.base == base && e.size == size &&
                    e.xmemEpoch == curXmemEpoch &&
                    e.mode != Mode::Unknown) {
                    if (nowMs >= e.lastProbeMs && (nowMs - e.lastProbeMs) < kProbeTtlMs) {
                        out.queryBase = e.queryBase;
                        out.mode = e.mode;
                        out.segmentCount = e.segmentCount;
                        out.segments = e.segments;
                        ReleaseSRWLockShared(&shard.lock);
                        return;
                    }
                    break;
                }
            }
            ReleaseSRWLockShared(&shard.lock);
        }

        const auto hasFn = xmemHas_.load(std::memory_order_acquire);
        const auto queryFn = xmemQuery_.load(std::memory_order_acquire);
        ResolvedInfo probed{};
        probed.queryBase = base;
        if (!ProbeCandidateRange(base, size, hasFn, queryFn, probed)) {
            const UINT64 aliasVa = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(base));
            if (aliasVa >= 0x10000ull && aliasVa != static_cast<UINT64>(base)) {
                if (!ProbeCandidateRange(static_cast<uintptr_t>(aliasVa), size, hasFn, queryFn, probed)) {
                    probed = ResolvedInfo{};
                    probed.queryBase = base;
                }
            }
        }

        AcquireSRWLockExclusive(&shard.lock);
        bool updated = false;
        for (auto& e : shard.entries) {
            if (e.base == base && e.size == size) {
                e.lastProbeMs = nowMs;
                e.xmemEpoch = curXmemEpoch;
                e.queryBase = probed.queryBase;
                e.mode = probed.mode;
                e.segmentCount = probed.segmentCount;
                e.segments = probed.segments;
                updated = true;
                break;
            }
        }
        if (!updated) {
            auto& slot = shard.entries[shard.nextEvict & (kSlotsPerShard - 1u)];
            ++shard.nextEvict;
            slot = Entry{base, size, nowMs, curXmemEpoch, probed.queryBase,
                         probed.mode, probed.segmentCount, probed.segments};
        }
        ReleaseSRWLockExclusive(&shard.lock);
        out = probed;
    }

    void Invalidate(LPCVOID addr, SIZE_T size) noexcept
    {
        if (!addr || size == 0u) {
            return;
        }
        const uintptr_t base = reinterpret_cast<uintptr_t>(addr);
        auto& shard = shards_[ShardIndex(base, size)];
        AcquireSRWLockExclusive(&shard.lock);
        for (auto& e : shard.entries) {
            if (e.base == base && e.size == size) {
                e.mode = Mode::Unknown;
                e.lastProbeMs = 0ull;
                break;
            }
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

    std::atomic<bool> xmemResolved_{false};
    std::atomic<uint32_t> xmemResolveEpoch_{0u};
    std::atomic<PfnXMemQueryWriteWatch5> xmemQuery_{nullptr};
    std::atomic<PfnXMemHasWriteWatch2> xmemHas_{nullptr};
    std::array<Shard, kShardCount> shards_{};
};

template<typename T>
UINT32 SehCopyArrayPrefix(const std::byte* srcBase, UINT32 count, T* dst) noexcept
{
    if (!srcBase || !dst || count == 0u) {
        return 0u;
    }
    const UINT64 srcAddr = static_cast<UINT64>(reinterpret_cast<uintptr_t>(srcBase));
    const SIZE_T totalBytes = static_cast<SIZE_T>(count) * sizeof(T);
    if (SafeCopyUmaAddrZeroExcept(srcAddr, dst, totalBytes)) {
        return count;
    }
    UINT32 copied = 0u;
    for (; copied < count; ++copied) {
        const UINT64 elemOff = static_cast<UINT64>(copied) * sizeof(T);
        if (elemOff > (std::numeric_limits<UINT64>::max)() - srcAddr ||
            !SafeCopyUmaAddrZeroExcept(srcAddr + elemOff, dst + copied, sizeof(T))) {
            break;
        }
    }
    return copied;
}

using UmaTextureRange = std::pair<UINT64, UINT64>;

UINT64 UmaRangeEnd(UINT64 base, UINT64 bytes) noexcept
{
    return base + (std::min)(bytes, (std::numeric_limits<UINT64>::max)() - base);
}

UmaTextureRange TranslateUmaTextureRange(const UmaTextureRange& range) noexcept
{
    const UINT64 start = pc_compat::TranslateScarlettUmaAlias(range.first);
    // The exclusive end may be on an unmapped page.
    return {start, UmaRangeEnd(start, range.second - range.first)};
}

void CoalesceUmaTextureRanges(std::vector<UmaTextureRange>& ranges) noexcept
{
    std::sort(ranges.begin(), ranges.end());
    size_t mergedCount = 0u;
    for (const auto range : ranges) {
        if (mergedCount > 0u && range.first <= ranges[mergedCount - 1u].second) {
            auto& end = ranges[mergedCount - 1u].second;
            end = (std::max)(end, range.second);
        } else {
            ranges[mergedCount++] = range;
        }
    }
    ranges.resize(mergedCount);
}

bool RangeSpansEqual(std::span<const UmaTextureRange> a,
                     std::span<const UmaTextureRange> b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0u; i < a.size(); ++i) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

struct FlushGpuPageTableScratch {
    std::vector<UmaTextureRange> mapTitleRanges;
    std::vector<UmaTextureRange> mapCpuRanges;
    std::vector<UmaTextureRange> unmapTitleRanges;
    std::vector<UmaTextureRange> unmapCpuRanges;
    std::vector<ID3D12Resource*> invalidatedTexs;

    void Reset() noexcept
    {
        auto resetVec = [](auto& v, size_t maxCap) noexcept {
            if (v.capacity() > maxCap) {
                std::decay_t<decltype(v)>{}.swap(v);
            } else {
                v.clear();
            }
        };
        resetVec(mapTitleRanges, 512u);
        resetVec(mapCpuRanges, 512u);
        resetVec(unmapTitleRanges, 512u);
        resetVec(unmapCpuRanges, 512u);
        resetVec(invalidatedTexs, 1024u);
    }
};

FlushGpuPageTableScratch& AcquireFlushGpuPageTableScratch() noexcept
{
    static thread_local FlushGpuPageTableScratch tlScratch;
    return tlScratch;
}

size_t InvalidateUmaTextureRangesSplit(
    ActivePassSharedState& state,
    std::span<const UmaTextureRange> mapTitleRanges,
    std::span<const UmaTextureRange> mapCpuRanges,
    std::span<const UmaTextureRange> unmapTitleRanges,
    std::span<const UmaTextureRange> unmapCpuRanges,
    bool isFullFallback) noexcept
{
    const bool hasMap = !mapTitleRanges.empty() || !mapCpuRanges.empty();
    const bool hasUnmap = !unmapTitleRanges.empty() || !unmapCpuRanges.empty();
    if (!hasMap && !hasUnmap) {
        if (isFullFallback) {
            state.umaEvictionEpoch.fetch_add(1u, std::memory_order_release);
        }
        return 0u;
    }
    const auto overlapsRanges = [](std::span<const UmaTextureRange> ranges,
                                   UINT64 base, UINT64 end) noexcept {
        if (ranges.empty() || end <= ranges.front().first || base >= ranges.back().second) {
            return false;
        }
        if (ranges.size() == 1u) {
            return true;
        }
        const auto it = std::partition_point(ranges.begin(), ranges.end(),
            [base](const UmaTextureRange& range) { return range.second <= base; });
        return it != ranges.end() && it->first < end;
    };
    const bool needCpuCheck = !mapCpuRanges.empty() || !unmapCpuRanges.empty();
    const bool mapCpuMatchesTitle = RangeSpansEqual(mapTitleRanges, mapCpuRanges);
    const bool unmapCpuMatchesTitle = RangeSpansEqual(unmapTitleRanges, unmapCpuRanges);
    const auto classifyOverlap = [&](UINT64 baseVa, UINT64 backingBytes,
                                     bool& outHitUnmap, bool& outHitMap) noexcept {
        outHitUnmap = false;
        outHitMap = false;
        if (backingBytes == 0ull) {
            return;
        }
        if (isFullFallback) {
            outHitUnmap = true;
            return;
        }
        const UINT64 titleEnd = UmaRangeEnd(baseVa, backingBytes);
        outHitUnmap = overlapsRanges(unmapTitleRanges, baseVa, titleEnd);
        if (!outHitUnmap) {
            outHitMap = overlapsRanges(mapTitleRanges, baseVa, titleEnd);
        }
        if (!outHitUnmap && needCpuCheck) {
            const UINT64 cpuBase = pc_compat::TranslateScarlettUmaAlias(baseVa);
            const bool aliasDiffers = (cpuBase != baseVa);
            if (!unmapCpuRanges.empty() && (aliasDiffers || !unmapCpuMatchesTitle)) {
                const UINT64 cpuEnd = UmaRangeEnd(cpuBase, backingBytes);
                outHitUnmap = overlapsRanges(unmapCpuRanges, cpuBase, cpuEnd);
            }
            if (!outHitUnmap && !outHitMap && !mapCpuRanges.empty() &&
                (aliasDiffers || !mapCpuMatchesTitle)) {
                const UINT64 cpuEnd = UmaRangeEnd(cpuBase, backingBytes);
                outHitMap = overlapsRanges(mapCpuRanges, cpuBase, cpuEnd);
            }
        }
    };

    auto& scratch = AcquireFlushGpuPageTableScratch();
    auto& invalidatedTexs = scratch.invalidatedTexs;
    invalidatedTexs.clear();
    struct ScratchTexGuard {
        std::vector<ID3D12Resource*>& vec;
        ~ScratchTexGuard() noexcept
        {
            if (vec.capacity() > 1024u) {
                std::vector<ID3D12Resource*>{}.swap(vec);
            } else {
                vec.clear();
            }
        }
    } texGuard{invalidatedTexs};
    bool collectFailed = false;
    size_t invalidatedCount = 0u;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.gbufferUmaVaRanges.empty() && state.syncedUmaTextures.empty()) {
            if (isFullFallback) {
                state.umaEvictionEpoch.fetch_add(1u, std::memory_order_release);
            }
            return 0u;
        }
        for (auto it = state.gbufferUmaVaRanges.begin(); it != state.gbufferUmaVaRanges.end(); ) {
            bool hitUnmap = false;
            bool hitMap = false;
            classifyOverlap(it->second.first, it->second.second, hitUnmap, hitMap);
            if (hitUnmap) {
                ID3D12Resource* const tex = it->first;
                state.gbufferUmaUploadedMip.erase(tex);
                state.gbufferUmaUploadedCount.erase(tex);
                state.gbufferUmaUploadedEpoch.erase(tex);
                state.gbufferUmaZeroRetryFrame.erase(tex);
                it = state.gbufferUmaVaRanges.erase(it);
                ++invalidatedCount;
                if (tex != nullptr && !isFullFallback && !collectFailed) {
                    try {
                        invalidatedTexs.push_back(tex);
                    } catch (...) {
                        collectFailed = true;
                        invalidatedTexs.clear();
                    }
                }
            } else if (hitMap) {
                // Pool B new-mip map notification: keep resident tail mip state and VA range
                // intact so F4_UmaMipSync only probes newly mapped finer mips without re-uploading
                // already-resident coarser mips. Clear zero-retry cooldown for immediate re-probe.
                ID3D12Resource* const tex = it->first;
                state.gbufferUmaZeroRetryFrame.erase(tex);
                ++it;
                ++invalidatedCount;
                if (tex != nullptr && !isFullFallback && !collectFailed) {
                    try {
                        invalidatedTexs.push_back(tex);
                    } catch (...) {
                        collectFailed = true;
                        invalidatedTexs.clear();
                    }
                }
            } else {
                ++it;
            }
        }
        for (auto it = state.syncedUmaTextures.begin(); it != state.syncedUmaTextures.end(); ) {
            bool hitUnmap = false;
            bool hitMap = false;
            classifyOverlap(it->second.titleAddress, it->second.backingBytes, hitUnmap, hitMap);
            if (hitUnmap || hitMap) {
                ID3D12Resource* const tex = it->first;
                it = state.syncedUmaTextures.erase(it);
                ++invalidatedCount;
                if (tex != nullptr && !isFullFallback && !collectFailed) {
                    try {
                        invalidatedTexs.push_back(tex);
                    } catch (...) {
                        collectFailed = true;
                        invalidatedTexs.clear();
                    }
                }
            } else {
                ++it;
            }
        }
        if (invalidatedCount > 0u) {
            state.umaStreamingEpoch.fetch_add(1u, std::memory_order_release);
        }
        // Only bump the global umaEvictionEpoch on full-range fallback or OOM collection
        // fallback. Normal range-scoped Pool B updates notify only the overlapping textures.
        if (isFullFallback || (invalidatedCount > 0u && collectFailed)) {
            state.umaEvictionEpoch.fetch_add(1u, std::memory_order_release);
        }
    }
    if (!invalidatedTexs.empty()) {
        if (invalidatedTexs.size() > 1u) {
            std::sort(invalidatedTexs.begin(), invalidatedTexs.end());
            invalidatedTexs.erase(
                std::unique(invalidatedTexs.begin(), invalidatedTexs.end()),
                invalidatedTexs.end());
        }
        NotifyTargetedUmaTexturesInvalidated(
            std::span<ID3D12Resource* const>(invalidatedTexs.data(), invalidatedTexs.size()));
    }
    return invalidatedCount;
}

} // namespace

size_t InvalidateUmaTextureRanges(ActivePassSharedState& state,
                                  std::span<const std::pair<UINT64, UINT64>> titleRanges,
                                  std::span<const std::pair<UINT64, UINT64>> cpuRanges,
                                  bool isFullFallback,
                                  bool isUnmapOrRecycle) noexcept
{
    if (isFullFallback || isUnmapOrRecycle) {
        return InvalidateUmaTextureRangesSplit(
            state, {}, {}, titleRanges, cpuRanges, isFullFallback);
    }
    return InvalidateUmaTextureRangesSplit(
        state, titleRanges, cpuRanges, {}, {}, /*isFullFallback=*/false);
}

size_t ProcessFlushGpuPageTableInvalidations(
    ActivePassSharedState& state,
    UINT count,
    const void* ranges,
    UINT64 mappedPages,
    UINT64 unmappedPages)
{
    if (mappedPages == 0ull && unmappedPages == 0ull) {
        return 0u;
    }
    state.umaMappingEpoch.fetch_add(1u, std::memory_order_release);
    if (unmappedPages > 0ull) {
        state.umaUnmapEpoch.fetch_add(1u, std::memory_order_release);
    }
    struct ScarlettVmMappingOp {
        UINT32 op;
        UINT32 srcPageIndex;
        UINT32 numPages;
    };
    struct ScarlettVmRange {
        UINT64 dstGpuVa;
        UINT32 numOps;
        UINT32 reserved;
        const ScarlettVmMappingOp* pOps;
    };
    static_assert(sizeof(ScarlettVmMappingOp) == 12u, "ScarlettVmMappingOp ABI must be 12 bytes");
    static_assert(sizeof(ScarlettVmRange) == 24u, "ScarlettVmRange ABI must be 24 bytes");

    constexpr UINT32 kScarlettVmOpMap = 1u;
    constexpr UINT32 kMaxRanges = 1u << 20u;
    constexpr UINT32 kMaxOpsPerRange = 1u << 20u;
    constexpr UINT64 kPage64KiB = 65536ull;
    const UINT32 safeCount = (std::min)(static_cast<UINT32>(count), kMaxRanges);
    const auto* rangeBase = static_cast<const std::byte*>(ranges);
    std::array<ScarlettVmRange, 64> rangeChunk{};
    std::array<ScarlettVmMappingOp, 64> opChunk{};

    auto& scratch = AcquireFlushGpuPageTableScratch();
    struct ScratchResetGuard {
        FlushGpuPageTableScratch& s;
        ~ScratchResetGuard() noexcept { s.Reset(); }
    } scratchGuard{scratch};
    auto& mapTitleRanges = scratch.mapTitleRanges;
    auto& mapCpuRanges = scratch.mapCpuRanges;
    auto& unmapTitleRanges = scratch.unmapTitleRanges;
    auto& unmapCpuRanges = scratch.unmapCpuRanges;
    mapTitleRanges.clear();
    mapCpuRanges.clear();
    unmapTitleRanges.clear();
    unmapCpuRanges.clear();

    for (UINT32 ri = 0u; ri < safeCount; ) {
        const UINT32 batch = (std::min)(safeCount - ri, static_cast<UINT32>(rangeChunk.size()));
        const UINT32 readRanges = SehCopyArrayPrefix(
            rangeBase + static_cast<SIZE_T>(ri) * sizeof(ScarlettVmRange),
            batch,
            rangeChunk.data());
        if (readRanges == 0u) {
            break;
        }
        for (UINT32 rj = 0u; rj < readRanges; ++rj) {
            const ScarlettVmRange& r = rangeChunk[rj];
            if (r.dstGpuVa == 0ull || r.numOps == 0u || !r.pOps) {
                continue;
            }
            const UINT32 safeOps = (std::min)(r.numOps, kMaxOpsPerRange);
            const auto* opBase = reinterpret_cast<const std::byte*>(r.pOps);
            UINT64 curVa = r.dstGpuVa;
            bool vaOverflowed = false;
            for (UINT32 oi = 0u; oi < safeOps && !vaOverflowed; ) {
                const UINT32 opBatch = (std::min)(safeOps - oi, static_cast<UINT32>(opChunk.size()));
                const UINT32 readOps = SehCopyArrayPrefix(
                    opBase + static_cast<SIZE_T>(oi) * sizeof(ScarlettVmMappingOp),
                    opBatch,
                    opChunk.data());
                if (readOps == 0u) {
                    break;
                }
                for (UINT32 oj = 0u; oj < readOps; ++oj) {
                    const UINT64 np = static_cast<UINT64>(opChunk[oj].numPages);
                    if (np == 0ull) {
                        continue;
                    }
                    const UINT64 maxPages =
                        ((std::numeric_limits<UINT64>::max)() - curVa) / kPage64KiB;
                    const UINT64 clampedPages = (std::min)(np, maxPages);
                    if (clampedPages > 0ull) {
                        const UINT64 endVa = curVa + clampedPages * kPage64KiB;
                        auto& dstVec = (opChunk[oj].op == kScarlettVmOpMap)
                            ? mapTitleRanges
                            : unmapTitleRanges;
                        if (!dstVec.empty() && dstVec.back().second == curVa) {
                            dstVec.back().second = endVa;
                        } else {
                            dstVec.emplace_back(curVa, endVa);
                        }
                        curVa = endVa;
                    }
                    if (clampedPages < np) {
                        vaOverflowed = true;
                        break;
                    }
                }
                if (readOps < opBatch) {
                    break;
                }
                oi += readOps;
            }
        }
        if (readRanges < batch) {
            break;
        }
        ri += readRanges;
    }

    if (mapTitleRanges.empty() && unmapTitleRanges.empty()) {
        return 0u;
    }

    auto buildCpuAndCoalesce = [](std::vector<UmaTextureRange>& titleVec,
                                  std::vector<UmaTextureRange>& cpuVec) {
        if (titleVec.empty()) {
            return;
        }
        // Adjacent title ranges can map to different CPU aliases.
        cpuVec.reserve(titleVec.size());
        for (const auto& range : titleVec) {
            const auto cpuRange = TranslateUmaTextureRange(range);
            if (cpuRange.first < cpuRange.second) {
                cpuVec.push_back(cpuRange);
            }
        }
        CoalesceUmaTextureRanges(titleVec);
        CoalesceUmaTextureRanges(cpuVec);
    };
    buildCpuAndCoalesce(mapTitleRanges, mapCpuRanges);
    buildCpuAndCoalesce(unmapTitleRanges, unmapCpuRanges);
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    for (const auto& range : unmapTitleRanges) {
        if (range.first < range.second) {
            roGuard.DisarmRange(range.first, range.second - range.first);
            static_cast<void>(pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(
                range.first, range.second));
        }
    }
    for (const auto& range : mapTitleRanges) {
        if (range.first < range.second) {
            roGuard.DisarmRange(range.first, range.second - range.first);
        }
    }
    if (!unmapTitleRanges.empty()) {
        InvalidateUmaBufferPoolRanges(unmapTitleRanges.data(), unmapTitleRanges.size());
    }
    if (!mapTitleRanges.empty()) {
        InvalidateUmaBufferPoolRanges(mapTitleRanges.data(), mapTitleRanges.size());
    }
    for (const auto& range : unmapCpuRanges) {
        if (range.first < range.second) {
            static_cast<void>(pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(
                range.first, range.second));
        }
    }
    return InvalidateUmaTextureRangesSplit(
        state, mapTitleRanges, mapCpuRanges, unmapTitleRanges, unmapCpuRanges,
        /*isFullFallback=*/false);
}

namespace {

bool TryPublishDeferredCompletionQword(UINT64 resolvedAddress, UINT64 value) noexcept
{
    if (!IsWritableCompletionQword(resolvedAddress)) {
        return false;
    }
    __try {
        *reinterpret_cast<volatile UINT64*>(static_cast<UINT_PTR>(resolvedAddress)) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        InvalidateWritableCompletionCache(resolvedAddress);
        return false;
    }
}

__declspec(noinline) bool TryPublishDeferredCompletionDword(UINT64 resolvedAddress, UINT32 value) noexcept
{
    if (resolvedAddress == 0ull || (resolvedAddress % sizeof(UINT32)) != 0ull) {
        return false;
    }
    const UINT64 alignedQword = resolvedAddress & ~7ull;
    if (!IsWritableCompletionQword(alignedQword)) {
        return false;
    }
    __try {
        *reinterpret_cast<volatile UINT32*>(static_cast<UINT_PTR>(resolvedAddress)) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        InvalidateWritableCompletionCache(alignedQword);
        return false;
    }
}

__declspec(noinline) bool TryReadSyncMemoryValue(UINT64 resolvedAddress, bool is64Bit, UINT64& outValue) noexcept
{
    outValue = 0ull;
    if (resolvedAddress == 0ull) {
        return false;
    }
    __try {
        if (is64Bit) {
            outValue = *reinterpret_cast<const volatile UINT64*>(static_cast<UINT_PTR>(resolvedAddress));
        } else {
            outValue = static_cast<UINT64>(
                *reinterpret_cast<const volatile UINT32*>(static_cast<UINT_PTR>(resolvedAddress)));
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool IsProcessShuttingDownForQueueWorkers() noexcept
{
    using RtlDllShutdownInProgressFn = BOOLEAN(NTAPI*)();
    static const auto s_fn = reinterpret_cast<RtlDllShutdownInProgressFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress"));
    return s_fn != nullptr && s_fn() != FALSE;
}

struct PostSubmitCleanupBatch {
    std::vector<ComPtr<ID3D12Resource>> resources;
    std::vector<ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease>> leases;
    bool Empty() const noexcept { return resources.empty() && leases.empty(); }
};

std::atomic<HRESULT> g_observedDeviceRemovedReason{S_OK};

bool IsDeviceRemovedHResult(HRESULT hr) noexcept
{
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

bool IsDeviceRemovedObserved(HRESULT* outReason = nullptr) noexcept
{
    const HRESULT reason = g_observedDeviceRemovedReason.load(std::memory_order_acquire);
    if (FAILED(reason)) {
        if (outReason) {
            *outReason = reason;
        }
        return true;
    }
    return false;
}

void MarkDeviceRemovedObserved(HRESULT reason) noexcept
{
    if (!FAILED(reason)) {
        reason = DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT expected = S_OK;
    static_cast<void>(g_observedDeviceRemovedReason.compare_exchange_strong(
        expected, reason, std::memory_order_acq_rel, std::memory_order_acquire));
}

HANDLE AcquireQueueTlsWaitEvent() noexcept
{
    struct TlsEvent {
        HANDLE h = nullptr;
        TlsEvent() noexcept { h = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
        ~TlsEvent() noexcept
        {
            if (h) {
                CloseHandle(h);
                h = nullptr;
            }
        }
    };
    static thread_local TlsEvent tlEv;
    if (tlEv.h) {
        ResetEvent(tlEv.h);
    }
    return tlEv.h;
}

// Bounded, device-removed-aware wait for an ID3D12Fence value.
// Wakes immediately on normal GPU completion; polls GetDeviceRemovedReason() every 250ms
// while waiting so a TDR/hang aborts promptly instead of stalling for 16+ seconds.
HRESULT WaitFenceBoundedOrDeviceRemoved(
    ID3D12Fence* fence,
    UINT64 targetValue,
    ID3D12Device* dev,
    UINT32 hardTimeoutMs = 12000u) noexcept
{
    if (!fence || targetValue == 0ull) {
        return S_OK;
    }
    constexpr UINT64 kRemovedVal = (std::numeric_limits<UINT64>::max)();
    UINT64 completed = fence->GetCompletedValue();
    if (completed == kRemovedVal) {
        const HRESULT reason = (dev && FAILED(dev->GetDeviceRemovedReason()))
            ? dev->GetDeviceRemovedReason()
            : DXGI_ERROR_DEVICE_REMOVED;
        MarkDeviceRemovedObserved(reason);
        return reason;
    }
    if (completed >= targetValue) {
        return S_OK;
    }
    HRESULT observed = S_OK;
    if (IsDeviceRemovedObserved(&observed)) {
        return observed;
    }
    HANDLE const ev = AcquireQueueTlsWaitEvent();
    if (!ev) {
        return pc_compat::ScarlettCommandSubmission::WaitForSubmittedList(fence, targetValue);
    }
    const HRESULT setHr = fence->SetEventOnCompletion(targetValue, ev);
    if (FAILED(setHr)) {
        const HRESULT reason = (dev && FAILED(dev->GetDeviceRemovedReason()))
            ? dev->GetDeviceRemovedReason()
            : setHr;
        if (IsDeviceRemovedHResult(reason)) {
            MarkDeviceRemovedObserved(reason);
        }
        return reason;
    }
    constexpr DWORD kSliceMs = 250u;
    const UINT64 startTick = GetTickCount64();
    for (;;) {
        const DWORD wr = WaitForSingleObject(ev, kSliceMs);
        const HRESULT waitError = wr == WAIT_FAILED ? HRESULT_FROM_WIN32(GetLastError()) : S_OK;
        completed = fence->GetCompletedValue();
        if (completed == kRemovedVal) {
            const HRESULT reason = (dev && FAILED(dev->GetDeviceRemovedReason()))
                ? dev->GetDeviceRemovedReason()
                : DXGI_ERROR_DEVICE_REMOVED;
            MarkDeviceRemovedObserved(reason);
            return reason;
        }
        // A previous registration can signal this thread's event after it has been reused.
        if (completed >= targetValue) {
            return S_OK;
        }
        if (FAILED(waitError)) {
            return waitError;
        }
        if (IsDeviceRemovedObserved(&observed)) {
            return observed;
        }
        if (dev) {
            const HRESULT reason = dev->GetDeviceRemovedReason();
            if (FAILED(reason)) {
                MarkDeviceRemovedObserved(reason);
                return reason;
            }
        }
        const UINT64 elapsedMs = GetTickCount64() - startTick;
        if (elapsedMs >= static_cast<UINT64>(hardTimeoutMs)) {
            MarkDeviceRemovedObserved(DXGI_ERROR_DEVICE_HUNG);
            return DXGI_ERROR_DEVICE_HUNG;
        }
    }
}

class AsyncPostSubmitCleanup final {
public:
    static constexpr size_t kMaxQueuedBatches = 2048u;

    static AsyncPostSubmitCleanup* Instance() noexcept
    {
        // Intentionally leaked process-lifetime singleton so DLL teardown never joins under loader lock.
        static auto* s_instance = []() noexcept -> AsyncPostSubmitCleanup* {
            try {
                return new AsyncPostSubmitCleanup();
            } catch (...) {
                return nullptr;
            }
        }();
        return s_instance;
    }

    void Enqueue(PostSubmitCleanupBatch&& batch) noexcept
    {
        if (batch.Empty()) {
            return;
        }
        if (IsProcessShuttingDownForQueueWorkers()) {
            return; // Drops inline on return.
        }
        bool pushed = false;
        HANDLE eventToSignal = nullptr;
        AcquireSRWLockExclusive(&lock_);
        EnsureWorkerLocked();
        // Never fall back to synchronous COM teardown on the submit thread when device removal
        // has already been observed (KMD release locks can stall for many seconds during TDR).
        const bool allowPush = workerStarted_ &&
            (pending_.size() < kMaxQueuedBatches || IsDeviceRemovedObserved());
        if (allowPush) {
            try {
                pending_.push_back(std::move(batch));
                pushed = true;
                eventToSignal = wakeEvent_;
            } catch (...) {
                pushed = false;
            }
        }
        ReleaseSRWLockExclusive(&lock_);
        if (pushed && eventToSignal) {
            SetEvent(eventToSignal);
        }
    }

private:
    void EnsureWorkerLocked() noexcept
    {
        if (workerStarted_ || workerInitAttempted_) {
            return;
        }
        workerInitAttempted_ = true;
        wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!wakeEvent_) {
            return;
        }
        HANDLE thread = CreateThread(nullptr, 0u, &WorkerEntry, this, 0u, nullptr);
        if (!thread) {
            CloseHandle(wakeEvent_);
            wakeEvent_ = nullptr;
            return;
        }
        SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(thread);
        workerStarted_ = true;
    }

    static DWORD WINAPI WorkerEntry(LPVOID param) noexcept
    {
        static_cast<AsyncPostSubmitCleanup*>(param)->WorkerLoop();
        return 0u;
    }

    void WorkerLoop() noexcept
    {
        std::deque<PostSubmitCleanupBatch> local;
        for (;;) {
            if (IsProcessShuttingDownForQueueWorkers()) {
                return;
            }
            AcquireSRWLockExclusive(&lock_);
            if (!pending_.empty()) {
                local.swap(pending_);
            }
            HANDLE ev = wakeEvent_;
            ReleaseSRWLockExclusive(&lock_);
            if (!local.empty()) {
                // Destroy COM resources and DynamicTableLeases completely outside locks and off submit thread.
                local.clear();
                continue;
            }
            if (!ev) {
                return;
            }
            WaitForSingleObject(ev, 2000u);
        }
    }

    SRWLOCK lock_ = SRWLOCK_INIT;
    std::deque<PostSubmitCleanupBatch> pending_;
    HANDLE wakeEvent_ = nullptr;
    bool workerStarted_ = false;
    bool workerInitAttempted_ = false;
};

bool ValueWaitSatisfiedByValue(const ScarlettRecordedValueWait& wait, UINT64 value) noexcept
{
    const UINT64 mask = wait.is64Bit ? wait.maskValue : (wait.maskValue & 0xFFFFFFFFull);
    const UINT64 lhs = value & mask;
    const UINT64 rhs = wait.referenceValue & mask;
    switch (wait.comparison) {
    case 1u: return false;      // NEVER
    case 2u: return lhs < rhs;  // LESS
    case 3u: return lhs == rhs; // EQUAL
    case 4u: return lhs <= rhs; // LESS_EQUAL
    case 5u: return lhs > rhs;  // GREATER
    case 6u: return lhs != rhs; // NOT_EQUAL
    case 7u: return lhs >= rhs; // GREATER_EQUAL
    default: return true;       // ALWAYS
    }
}

struct RequiredCrossQueueFenceWait {
    ComPtr<ID3D12Fence> fence;
    UINT64 value = 0ull;
};

void AddRequiredFenceWait(
    std::vector<RequiredCrossQueueFenceWait>& outWaits,
    ID3D12Fence* fence,
    UINT64 value)
{
    if (!fence || value == 0ull) {
        return;
    }
    for (auto& existing : outWaits) {
        if (existing.fence.Get() == fence) {
            if (value > existing.value) {
                existing.value = value;
            }
            return;
        }
    }
    outWaits.push_back(RequiredCrossQueueFenceWait{ComPtr<ID3D12Fence>(fence), value});
}

class GpuValueSyncHub final {
public:
    static constexpr size_t kRingCapacity = 512u;

    struct Entry {
        UINT64 address = 0ull;
        UINT64 value = 0ull;
        ScarlettCommandQueue* producerQueue = nullptr;
        ComPtr<ID3D12Fence> producerFence;
        UINT64 producerFenceValue = 0ull;
        bool is64Bit = true;
    };

    static GpuValueSyncHub& Instance() noexcept
    {
        static GpuValueSyncHub s_hub;
        return s_hub;
    }

    void RecordBatchWrites(
        ScarlettCommandQueue* producerQueue,
        ID3D12Fence* producerFence,
        UINT64 producerFenceValue,
        const std::vector<ScarlettRecordedValueWrite>& writes) noexcept
    {
        if (!producerQueue || !producerFence || producerFenceValue == 0ull || writes.empty()) {
            return;
        }
        AcquireSRWLockExclusive(&lock_);
        for (const auto& w : writes) {
            if (w.resolvedAddress == 0ull) {
                continue;
            }
            Entry& slot = ring_[cursor_ % kRingCapacity];
            slot.address = w.resolvedAddress;
            slot.value = w.value;
            slot.producerQueue = producerQueue;
            slot.producerFence = producerFence;
            slot.producerFenceValue = producerFenceValue;
            slot.is64Bit = w.is64Bit;
            ++cursor_;
            if (count_ < kRingCapacity) {
                ++count_;
            }
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    void PurgeQueue(ScarlettCommandQueue* deadQueue) noexcept
    {
        if (!deadQueue) {
            return;
        }
        AcquireSRWLockExclusive(&lock_);
        for (size_t i = 0u; i < count_; ++i) {
            if (ring_[i].producerQueue == deadQueue) {
                ring_[i] = Entry{};
            }
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    bool TryResolveWait(
        ScarlettCommandQueue* consumerQueue,
        const ScarlettRecordedValueWait& wait,
        std::vector<RequiredCrossQueueFenceWait>& outFenceWaits) noexcept
    {
        if (wait.resolvedAddress == 0ull) {
            return true;
        }
        UINT64 memVal = 0ull;
        if (!TryReadSyncMemoryValue(wait.resolvedAddress, wait.is64Bit, memVal)) {
            // Unreadable or unmapped address: do not deadlock the queue.
            return true;
        }
        if (ValueWaitSatisfiedByValue(wait, memVal)) {
            return true;
        }
        bool satisfied = false;
        ComPtr<ID3D12Fence> neededFence;
        UINT64 neededValue = 0ull;
        AcquireSRWLockShared(&lock_);
        for (size_t step = 0u; step < count_; ++step) {
            const size_t idx = (cursor_ - 1u - step) % kRingCapacity;
            const Entry& e = ring_[idx];
            if (e.address != wait.resolvedAddress || !e.producerQueue) {
                continue;
            }
            if (!ValueWaitSatisfiedByValue(wait, e.value)) {
                continue;
            }
            satisfied = true;
            if (e.producerQueue != consumerQueue && e.producerFence && e.producerFenceValue > 0ull) {
                if (e.producerFence->GetCompletedValue() < e.producerFenceValue) {
                    neededFence = e.producerFence;
                    neededValue = e.producerFenceValue;
                }
            }
            break;
        }
        ReleaseSRWLockShared(&lock_);
        if (satisfied && neededFence) {
            try {
                AddRequiredFenceWait(outFenceWaits, neededFence.Get(), neededValue);
            } catch (...) {
            }
        }
        return satisfied;
    }

private:
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::array<Entry, kRingCapacity> ring_{};
    size_t cursor_ = 0u;
    size_t count_ = 0u;
};

HRESULT SignalImmediate(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
HRESULT WaitImmediate(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
void ExecuteCommandListsImmediate(
    ScarlettCommandQueue* self, UINT count, void* const* lists, UINT64 frameToken, UINT flags);
HRESULT SignalSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
HRESULT WaitSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
void ExecuteCommandListsSynchronousDispatch(
    ScarlettCommandQueue* self, UINT count, void* const* lists, UINT64 frameToken, UINT flags);

struct HeldQueueOp {
    enum class Kind : uint8_t { Exec, Signal, Wait };
    Kind kind = Kind::Exec;
    std::vector<ScarlettCommandList*> lists;
    std::vector<ScarlettRecordedValueWait> waits;
    UINT64 frameToken = 0ull;
    UINT flags = 0u;
    ComPtr<ID3D12Fence> fence;
    UINT64 fenceValue = 0ull;

    HeldQueueOp() = default;
    HeldQueueOp(HeldQueueOp&&) noexcept = default;
    HeldQueueOp& operator=(HeldQueueOp&&) noexcept = default;
    HeldQueueOp(const HeldQueueOp&) = delete;
    HeldQueueOp& operator=(const HeldQueueOp&) = delete;
    ~HeldQueueOp() noexcept
    {
        for (ScarlettCommandList* list : lists) {
            if (list) {
                ScarlettCommandList::Release(list);
            }
        }
    }
};

struct HeldQueueState {
    std::deque<HeldQueueOp> ops;
    std::vector<const ScarlettCommandList*> inFlightLists;
    bool draining = false;
    bool forceDrain = false;
    bool recheckNeeded = false;
};

class HeldQueueHub final {
public:
    static constexpr size_t kMaxHeldOpsPerQueue = 64u;

    static HeldQueueHub& Instance() noexcept
    {
        static HeldQueueHub s_hub;
        return s_hub;
    }

    bool HasAnyHeld() const noexcept
    {
        return totalHeldOps_.load(std::memory_order_acquire) != 0ull ||
               activeDrainingCount_.load(std::memory_order_acquire) != 0ull;
    }

    bool TryEnqueueIfQueueHeldOrDraining(
        ScarlettCommandQueue* queue,
        HeldQueueOp&& op) noexcept
    {
        if (IsDeviceRemovedObserved()) {
            return false;
        }
        std::unique_lock lock(mutex_);
        const auto it = queues_.find(queue);
        if (it == queues_.end() || !it->second || (it->second->ops.empty() && !it->second->draining)) {
            return false;
        }
        HeldQueueState& q = *it->second;
        try {
            q.ops.push_back(std::move(op));
            totalHeldOps_.fetch_add(1ull, std::memory_order_release);
            if (q.ops.size() >= kMaxHeldOpsPerQueue) {
                q.forceDrain = true;
            }
        } catch (...) {
            return false;
        }
        const bool canDrainNow = !q.draining;
        if (canDrainNow) {
            q.draining = true;
        } else {
            q.recheckNeeded = true;
        }
        lock.unlock();
        if (canDrainNow) {
            DrainQueueOwned(queue);
        }
        return true;
    }

    void EnqueueHeldExec(
        ScarlettCommandQueue* queue,
        UINT count,
        void* const* lists,
        UINT64 frameToken,
        UINT flags,
        std::vector<ScarlettRecordedValueWait>&& waits) noexcept
    {
        if (IsDeviceRemovedObserved()) {
            return;
        }
        HeldQueueOp op{};
        op.kind = HeldQueueOp::Kind::Exec;
        op.frameToken = frameToken;
        op.flags = flags;
        op.waits = std::move(waits);
        try {
            op.lists.reserve(count);
            for (UINT i = 0u; i < count; ++i) {
                auto* list = static_cast<ScarlettCommandList*>(lists[i]);
                if (list) {
                    ScarlettCommandList::AddRef(list);
                }
                op.lists.push_back(list);
            }
        } catch (...) {
            return;
        }
        bool shouldDrain = false;
        {
            std::lock_guard lock(mutex_);
            auto& ptr = queues_[queue];
            if (!ptr) {
                ptr = std::make_unique<HeldQueueState>();
            }
            ptr->ops.push_back(std::move(op));
            totalHeldOps_.fetch_add(1ull, std::memory_order_release);
            if (ptr->ops.size() >= kMaxHeldOpsPerQueue) {
                ptr->forceDrain = true;
            }
            if (!ptr->draining) {
                ptr->draining = true;
                shouldDrain = true;
            } else {
                ptr->recheckNeeded = true;
            }
        }
        if (shouldDrain) {
            DrainQueueOwned(queue);
        }
    }

    void ReleaseReadyQueues(bool forceAll) noexcept
    {
        if (!forceAll && !HasAnyHeld()) {
            return;
        }
        if (IsDeviceRemovedObserved()) {
            DiscardAllHeldOnDeviceRemoved();
            return;
        }
        std::vector<ScarlettCommandQueue*> toDrain;
        {
            std::lock_guard lock(mutex_);
            for (auto& [queue, state] : queues_) {
                if (!state || state->ops.empty()) {
                    continue;
                }
                if (forceAll) {
                    state->forceDrain = true;
                }
                if (!state->draining) {
                    state->draining = true;
                    try {
                        toDrain.push_back(queue);
                    } catch (...) {
                        state->draining = false;
                    }
                } else {
                    state->recheckNeeded = true;
                }
            }
        }
        for (ScarlettCommandQueue* q : toDrain) {
            DrainQueueOwned(q);
        }
        if (forceAll) {
            // Wait briefly for any concurrently draining queues to finish forced flush.
            std::unique_lock lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(200), [&]() {
                for (const auto& entry : queues_) {
                    if (entry.second && (!entry.second->ops.empty() || entry.second->draining)) {
                        return false;
                    }
                }
                return true;
            });
        }
    }

    void FlushQueue(ScarlettCommandQueue* queue, bool eraseAfter) noexcept
    {
        if (!queue) {
            return;
        }
        if (IsDeviceRemovedObserved()) {
            std::deque<HeldQueueOp> dropped;
            {
                std::lock_guard lock(mutex_);
                auto it = queues_.find(queue);
                if (it != queues_.end() && it->second) {
                    const size_t n = it->second->ops.size();
                    dropped.swap(it->second->ops);
                    it->second->forceDrain = false;
                    if (n > 0u) {
                        totalHeldOps_.fetch_sub(static_cast<uint64_t>(n), std::memory_order_acq_rel);
                    }
                    if (eraseAfter) {
                        queues_.erase(it);
                    }
                }
                cv_.notify_all();
            }
            return;
        }
        bool drainSelf = false;
        {
            std::unique_lock lock(mutex_);
            auto it = queues_.find(queue);
            if (it == queues_.end() || !it->second) {
                return;
            }
            HeldQueueState& q = *it->second;
            if (!q.ops.empty()) {
                q.forceDrain = true;
            }
            if (!q.draining && !q.ops.empty()) {
                q.draining = true;
                drainSelf = true;
            } else if (q.draining) {
                q.recheckNeeded = true;
                cv_.wait_for(lock, std::chrono::milliseconds(500), [&]() {
                    auto cur = queues_.find(queue);
                    return cur == queues_.end() || !cur->second ||
                           (!cur->second->draining && cur->second->ops.empty());
                });
            }
        }
        if (drainSelf) {
            DrainQueueOwned(queue);
        }
        if (eraseAfter) {
            std::lock_guard lock(mutex_);
            queues_.erase(queue);
        }
    }

    void FlushForCommandList(const ScarlettCommandList* list) noexcept
    {
        if (!list || !HasAnyHeld()) {
            return;
        }
        std::vector<ScarlettCommandQueue*> matchingQueues;
        {
            std::lock_guard lock(mutex_);
            for (auto& [queue, state] : queues_) {
                if (!state || (state->ops.empty() && state->inFlightLists.empty())) {
                    continue;
                }
                bool found = false;
                for (const ScarlettCommandList* l : state->inFlightLists) {
                    if (l == list) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                for (const auto& op : state->ops) {
                    if (op.kind == HeldQueueOp::Kind::Exec) {
                        for (const ScarlettCommandList* l : op.lists) {
                            if (l == list) {
                                found = true;
                                break;
                            }
                        }
                    }
                    if (found) {
                        break;
                    }
                }
                }
                if (found) {
                    try {
                        matchingQueues.push_back(queue);
                    } catch (...) {
                    }
                }
            }
        }
        for (ScarlettCommandQueue* q : matchingQueues) {
            FlushQueue(q, /*eraseAfter=*/false);
        }
    }

private:
    void DiscardAllHeldOnDeviceRemoved() noexcept
    {
        std::vector<HeldQueueOp> dropped;
        {
            std::lock_guard lock(mutex_);
            for (auto& [q, state] : queues_) {
                (void)q;
                if (!state || state->ops.empty()) {
                    continue;
                }
                const size_t n = state->ops.size();
                while (!state->ops.empty()) {
                    try {
                        dropped.push_back(std::move(state->ops.front()));
                    } catch (...) {
                    }
                    state->ops.pop_front();
                }
                state->forceDrain = false;
                if (n > 0u) {
                    totalHeldOps_.fetch_sub(static_cast<uint64_t>(n), std::memory_order_acq_rel);
                }
            }
            cv_.notify_all();
        }
    }

    void DrainQueueOwned(ScarlettCommandQueue* queue) noexcept
    {
        std::vector<RequiredCrossQueueFenceWait> fenceWaits;
        for (;;) {
            if (IsDeviceRemovedObserved()) {
                std::deque<HeldQueueOp> dropped;
                {
                    std::lock_guard lock(mutex_);
                    const auto it = queues_.find(queue);
                    if (it != queues_.end() && it->second) {
                        const size_t n = it->second->ops.size();
                        dropped.swap(it->second->ops);
                        it->second->draining = false;
                        it->second->forceDrain = false;
                        if (n > 0u) {
                            totalHeldOps_.fetch_sub(static_cast<uint64_t>(n), std::memory_order_acq_rel);
                        }
                    }
                    cv_.notify_all();
                }
                return;
            }
            HeldQueueOp op{};
            bool hasOp = false;
            fenceWaits.clear();
            {
                std::lock_guard lock(mutex_);
                const auto it = queues_.find(queue);
                if (it == queues_.end() || !it->second) {
                    cv_.notify_all();
                    return;
                }
                HeldQueueState& q = *it->second;
                q.recheckNeeded = false;
                if (q.ops.empty()) {
                    q.draining = false;
                    q.forceDrain = false;
                    cv_.notify_all();
                    return;
                }
                HeldQueueOp& front = q.ops.front();
                bool ready = q.forceDrain || (front.kind != HeldQueueOp::Kind::Exec);
                if (!ready) {
                    ready = true;
                    for (const auto& w : front.waits) {
                        if (!GpuValueSyncHub::Instance().TryResolveWait(queue, w, fenceWaits)) {
                            ready = false;
                            break;
                        }
                    }
                }
                if (!ready) {
                    if (q.recheckNeeded) {
                        continue;
                    }
                    q.draining = false;
                    cv_.notify_all();
                    return;
                }
                op = std::move(front);
                q.ops.pop_front();
                totalHeldOps_.fetch_sub(1ull, std::memory_order_acq_rel);
                if (q.ops.empty()) {
                    q.forceDrain = false;
                }
                q.inFlightLists.clear();
                if (op.kind == HeldQueueOp::Kind::Exec) {
                    try {
                        q.inFlightLists.reserve(op.lists.size());
                        for (const ScarlettCommandList* l : op.lists) {
                            q.inFlightLists.push_back(l);
                        }
                    } catch (...) {
                    }
                }
                activeDrainingCount_.fetch_add(1ull, std::memory_order_acq_rel);
                hasOp = true;
            }
            if (!hasOp) {
                return;
            }
            if (op.kind == HeldQueueOp::Kind::Signal) {
                static_cast<void>(SignalImmediate(queue, op.fence.Get(), op.fenceValue));
            } else if (op.kind == HeldQueueOp::Kind::Wait) {
                static_cast<void>(WaitImmediate(queue, op.fence.Get(), op.fenceValue));
            } else {
                for (const auto& fw : fenceWaits) {
                    if (fw.fence && fw.value > 0ull) {
                        static_cast<void>(queue->submission.WaitExternalFence(fw.fence.Get(), fw.value));
                    }
                }
                std::vector<void*> rawLists;
                try {
                    rawLists.reserve(op.lists.size());
                    for (ScarlettCommandList* l : op.lists) {
                        rawLists.push_back(l);
                    }
                } catch (...) {
                    rawLists.clear();
                }
                if (!rawLists.empty()) {
                    ExecuteCommandListsImmediate(
                        queue, static_cast<UINT>(rawLists.size()), rawLists.data(), op.frameToken, op.flags);
                }
            }
            {
                std::lock_guard lock(mutex_);
                const auto it = queues_.find(queue);
                if (it != queues_.end() && it->second) {
                    it->second->inFlightLists.clear();
                }
                activeDrainingCount_.fetch_sub(1ull, std::memory_order_acq_rel);
                cv_.notify_all();
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::unordered_map<ScarlettCommandQueue*, std::unique_ptr<HeldQueueState>> queues_;
    std::atomic<uint64_t> totalHeldOps_{0ull};
    std::atomic<uint64_t> activeDrainingCount_{0ull};
};

// Opt-in ordered asynchronous submission lane for closed independent command lists
// (PC_COMPAT_D3D12_ASYNC_SUBMIT=1, default OFF).
// Preserves strict FIFO ordering for Exec/Signal/Wait, delegates value-wait stalls
// to HeldQueueHub, and drains synchronously on PresentX, SuspendX, FlushGpuPageTableX,
// UMA range invalidation, list Reset/Release, and fallback batches.
struct OrderedAsyncOp {
    enum class Kind : uint8_t { Exec, Signal, Wait };

    uint64_t seq = 0ull;
    Kind kind = Kind::Exec;
    ScarlettCommandQueue* queue = nullptr;
    std::vector<void*> lists;
    UINT64 frameToken = 0ull;
    UINT flags = 0u;
    ComPtr<ID3D12Fence> fence;
    UINT64 fenceValue = 0ull;

    OrderedAsyncOp() = default;
    OrderedAsyncOp(OrderedAsyncOp&& other) noexcept
    {
        Swap(other);
    }
    OrderedAsyncOp& operator=(OrderedAsyncOp&& other) noexcept
    {
        OrderedAsyncOp replaced(std::move(other));
        Swap(replaced);
        return *this;
    }
    OrderedAsyncOp(const OrderedAsyncOp&) = delete;
    OrderedAsyncOp& operator=(const OrderedAsyncOp&) = delete;
    ~OrderedAsyncOp() noexcept
    {
        for (void* raw : lists) {
            if (raw) {
                ScarlettCommandList::Release(raw);
            }
        }
        lists.clear();
        fence.Reset();
        if (queue) {
            ScarlettCommandQueue::Release(queue);
        }
    }

private:
    void Swap(OrderedAsyncOp& other) noexcept
    {
        using std::swap;
        swap(seq, other.seq);
        swap(kind, other.kind);
        swap(queue, other.queue);
        lists.swap(other.lists);
        swap(frameToken, other.frameToken);
        swap(flags, other.flags);
        fence.Swap(other.fence);
        swap(fenceValue, other.fenceValue);
    }
};

class OrderedAsyncSubmitLane final {
public:
    enum class DrainReason : uint8_t { Present, PageTable, Fallback };

    static OrderedAsyncSubmitLane* Instance() noexcept
    {
        // Intentionally leaked process-lifetime singleton so DLL teardown never joins under loader lock.
        static auto* s_instance = []() noexcept -> OrderedAsyncSubmitLane* {
            try {
                return new OrderedAsyncSubmitLane();
            } catch (...) {
                return nullptr;
            }
        }();
        return s_instance;
    }

    static bool IsOnWorkerThread() noexcept
    {
        return OnWorkerFlag();
    }

    bool HasPendingOrInFlight() const noexcept
    {
        return pendingOrInFlight_.load(std::memory_order_acquire) != 0ull;
    }

    void SetQueueSuspended(const ScarlettCommandQueue* queue, bool suspended) noexcept
    {
        if (!queue) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (suspended) {
            try {
                suspendedQueues_.insert(queue);
            } catch (...) {
            }
        } else {
            suspendedQueues_.erase(queue);
        }
    }

    bool TryEnqueueExec(
        ScarlettCommandQueue* self,
        UINT count,
        void* const* lists,
        UINT64 frameToken,
        UINT flags) noexcept
    {
        if (!TranslatedOnlyModeEnabled() || !ScarlettGraphicsMockEnabled() ||
            !self || !self->desktop || !lists || count == 0u ||
            !(flags == 0u || flags == 3u) ||
            IsProcessShuttingDownForQueueWorkers() ||
            IsDeviceRemovedObserved() ||
            Enabled(L"PC_COMPAT_D3D12_SYNC_DEFERRED_COMPLETION") ||
            pc_compat::Scarlett3DFrameCapture::Instance().IsArmed()) {
            syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }

        const bool phaseProfile = Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
        const uint64_t enqueueStart = phaseProfile ? QueryTicks() : 0ull;

        for (UINT i = 0u; i < count; ++i) {
            void* const raw = lists[i];
            const void* const vtable = raw ? *static_cast<const void* const*>(raw) : nullptr;
            if (!IsScarlettCommandListVTable(vtable)) {
                syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
                return false;
            }
            const auto* list = static_cast<const ScarlettCommandList*>(raw);
            if (!list->desktop || !list->closed || FAILED(list->recordingStatus)) {
                syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
                return false;
            }
            std::span<const std::uint32_t> packets;
            if (!list->stream.Recorded(packets) || !packets.empty()) {
                syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
                return false;
            }
            for (UINT prev = 0u; prev < i; ++prev) {
                if (lists[prev] == raw) {
                    syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
                    return false;
                }
            }
        }

        // Ensure any deferred-open empty gen-1 list is natively closed before returning.
        for (UINT i = 0u; i < count; ++i) {
            static_cast<void>(RecordedPlacedBufferReadbacks(
                static_cast<const ScarlettCommandList*>(lists[i])));
        }

        OrderedAsyncOp op{};
        op.kind = OrderedAsyncOp::Kind::Exec;
        op.frameToken = frameToken;
        op.flags = flags;
        try {
            op.lists.reserve(count);
            for (UINT i = 0u; i < count; ++i) {
                ScarlettCommandList::AddRef(lists[i]);
                op.lists.push_back(lists[i]);
            }
        } catch (...) {
            syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        ScarlettCommandQueue::AddRef(self);
        op.queue = self;

        const uint32_t maxDepth = OrderedAsyncSubmitMaxDepth();
        bool enqueued = false;
        bool logWorkerStarted = false;
        uint64_t backpressureWaitTicks = 0ull;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (suspendedQueues_.find(self) != suspendedQueues_.end() ||
                !EnsureWorkerStartedLocked(logWorkerStarted)) {
                lock.unlock();
                syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
                return false;
            }
            if (ops_.size() >= static_cast<size_t>(maxDepth)) {
                backpressureWaits_.fetch_add(1ull, std::memory_order_relaxed);
                const uint64_t waitStart = phaseProfile ? QueryTicks() : 0ull;
                while (ops_.size() >= static_cast<size_t>(maxDepth) &&
                       !IsDeviceRemovedObserved() &&
                       !IsProcessShuttingDownForQueueWorkers() &&
                       !workerFailed_) {
                    spaceCv_.wait_for(lock, std::chrono::milliseconds(250));
                }
                if (phaseProfile) {
                    const uint64_t waitEnd = QueryTicks();
                    if (waitEnd > waitStart) {
                        backpressureWaitTicks = waitEnd - waitStart;
                    }
                }
                if (IsDeviceRemovedObserved() ||
                    IsProcessShuttingDownForQueueWorkers() ||
                    workerFailed_ ||
                    suspendedQueues_.find(self) != suspendedQueues_.end()) {
                    lock.unlock();
                    syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
                    return false;
                }
            }
            try {
                const uint64_t assignedSeq = nextSeq_;
                ops_.push_back(std::move(op));
                ops_.back().seq = assignedSeq;
                ++nextSeq_;
                const uint64_t curDepth =
                    pendingOrInFlight_.fetch_add(1ull, std::memory_order_release) + 1ull;
                RecordMaxDepth(curDepth);
                enqueued = true;
            } catch (...) {
                enqueued = false;
            }
        }
        if (logWorkerStarted) {
            pc_compat::Trace("[pc_compat] Scarlett ordered async submit worker started (maxDepth=%u)", maxDepth);
        }
        if (!enqueued) {
            syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        workerCv_.notify_one();
        enqueuedExec_.fetch_add(1ull, std::memory_order_relaxed);
        if (phaseProfile) {
            const uint64_t enqueueEnd = QueryTicks();
            if (enqueueEnd > enqueueStart) {
                const uint64_t totalTicks = enqueueEnd - enqueueStart;
                const uint64_t pureEnqueue =
                    (totalTicks > backpressureWaitTicks) ? (totalTicks - backpressureWaitTicks) : 0ull;
                callerEnqueueTicks_.fetch_add(pureEnqueue, std::memory_order_relaxed);
            }
            if (backpressureWaitTicks > 0ull) {
                callerWaitTicks_.fetch_add(backpressureWaitTicks, std::memory_order_relaxed);
            }
        }
        return true;
    }

    bool TryEnqueueFenceOpIfQueueActive(
        OrderedAsyncOp::Kind kind,
        ScarlettCommandQueue* self,
        ID3D12Fence* fence,
        UINT64 value) noexcept
    {
        if (!self || !fence || IsProcessShuttingDownForQueueWorkers() || IsDeviceRemovedObserved()) {
            return false;
        }
        const bool phaseProfile = Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
        const uint64_t startTicks = phaseProfile ? QueryTicks() : 0ull;
        bool enqueued = false;
        bool needFlushQueue = false;
        bool logWorkerStarted = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!HasQueueOpsLocked(self)) {
                return false;
            }
            if (suspendedQueues_.find(self) != suspendedQueues_.end() ||
                !EnsureWorkerStartedLocked(logWorkerStarted)) {
                needFlushQueue = true;
            } else {
                try {
                    ops_.emplace_back();
                    OrderedAsyncOp& slot = ops_.back();
                    slot.seq = nextSeq_++;
                    slot.kind = kind;
                    slot.fence = fence;
                    slot.fenceValue = value;
                    ScarlettCommandQueue::AddRef(self);
                    slot.queue = self;
                    const uint64_t curDepth =
                        pendingOrInFlight_.fetch_add(1ull, std::memory_order_release) + 1ull;
                    RecordMaxDepth(curDepth);
                    enqueued = true;
                } catch (...) {
                    needFlushQueue = true;
                }
            }
        }
        if (logWorkerStarted) {
            pc_compat::Trace(
                "[pc_compat] Scarlett ordered async submit worker started (maxDepth=%u)",
                OrderedAsyncSubmitMaxDepth());
        }
        if (enqueued) {
            workerCv_.notify_one();
            if (kind == OrderedAsyncOp::Kind::Signal) {
                enqueuedSignal_.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                enqueuedWait_.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (phaseProfile) {
                const uint64_t endTicks = QueryTicks();
                if (endTicks > startTicks) {
                    callerEnqueueTicks_.fetch_add(endTicks - startTicks, std::memory_order_relaxed);
                }
            }
            return true;
        }
        if (needFlushQueue) {
            FlushQueue(self, /*eraseAfter=*/false);
        }
        return false;
    }

    void DrainAll(DrainReason reason) noexcept
    {
        if (IsOnWorkerThread() || !HasPendingOrInFlight()) {
            return;
        }
        const bool phaseProfile = Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
        std::unique_lock<std::mutex> lock(mutex_);
        if (ops_.empty() && inFlightSeq_ == 0ull) {
            return;
        }
        const uint64_t targetSeq = !ops_.empty() ? ops_.back().seq : inFlightSeq_;
        switch (reason) {
        case DrainReason::Present:
            drainedByPresent_.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case DrainReason::PageTable:
            drainedByPageFlush_.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case DrainReason::Fallback:
            drainedByFallback_.fetch_add(1ull, std::memory_order_relaxed);
            break;
        }
        WaitForSeqLocked(lock, targetSeq, phaseProfile);
    }

    void FlushQueue(const ScarlettCommandQueue* queue, bool eraseAfter) noexcept
    {
        if (!queue) {
            return;
        }
        if (IsOnWorkerThread()) {
            if (eraseAfter) {
                std::lock_guard<std::mutex> lock(mutex_);
                suspendedQueues_.erase(queue);
            }
            return;
        }
        if (!eraseAfter && !HasPendingOrInFlight()) {
            return;
        }
        const bool phaseProfile = Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
        std::unique_lock<std::mutex> lock(mutex_);
        uint64_t targetSeq = (inFlightQueue_ == queue) ? inFlightSeq_ : 0ull;
        for (const auto& op : ops_) {
            if (op.queue == queue) {
                targetSeq = op.seq;
            }
        }
        if (targetSeq != 0ull) {
            drainedByQueueFlush_.fetch_add(1ull, std::memory_order_relaxed);
            WaitForSeqLocked(lock, targetSeq, phaseProfile);
        }
        if (eraseAfter) {
            suspendedQueues_.erase(queue);
        }
    }

    void FlushForCommandList(const ScarlettCommandList* list) noexcept
    {
        if (!list || IsOnWorkerThread() || !HasPendingOrInFlight()) {
            return;
        }
        const bool phaseProfile = Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
        const void* const targetPtr = static_cast<const void*>(list);
        std::unique_lock<std::mutex> lock(mutex_);
        uint64_t targetSeq = 0ull;
        if (inFlightSeq_ != 0ull) {
            if (inFlightAllLists_) {
                targetSeq = inFlightSeq_;
            } else {
                for (const void* p : inFlightLists_) {
                    if (p == targetPtr) {
                        targetSeq = inFlightSeq_;
                        break;
                    }
                }
            }
        }
        for (const auto& op : ops_) {
            if (op.kind != OrderedAsyncOp::Kind::Exec) {
                continue;
            }
            for (const void* p : op.lists) {
                if (p == targetPtr) {
                    targetSeq = op.seq;
                    break;
                }
            }
        }
        if (targetSeq == 0ull) {
            return;
        }
        drainedByListFlush_.fetch_add(1ull, std::memory_order_relaxed);
        WaitForSeqLocked(lock, targetSeq, phaseProfile);
    }

    OrderedAsyncSubmitTelemetry SnapshotTelemetry() const noexcept
    {
        OrderedAsyncSubmitTelemetry snap{};
        snap.enqueuedExec = enqueuedExec_.load(std::memory_order_relaxed);
        snap.enqueuedSignal = enqueuedSignal_.load(std::memory_order_relaxed);
        snap.enqueuedWait = enqueuedWait_.load(std::memory_order_relaxed);
        snap.syncFallback = syncFallback_.load(std::memory_order_relaxed);
        snap.drainedByPresent = drainedByPresent_.load(std::memory_order_relaxed);
        snap.drainedByListFlush = drainedByListFlush_.load(std::memory_order_relaxed);
        snap.drainedByPageFlush = drainedByPageFlush_.load(std::memory_order_relaxed);
        snap.drainedByQueueFlush = drainedByQueueFlush_.load(std::memory_order_relaxed);
        snap.drainedByFallback = drainedByFallback_.load(std::memory_order_relaxed);
        snap.backpressureWaits = backpressureWaits_.load(std::memory_order_relaxed);
        snap.maxObservedDepth = maxObservedDepth_.load(std::memory_order_relaxed);
        snap.callerEnqueueTicks = callerEnqueueTicks_.load(std::memory_order_relaxed);
        snap.callerWaitTicks = callerWaitTicks_.load(std::memory_order_relaxed);
        snap.workerBusyTicks = workerBusyTicks_.load(std::memory_order_relaxed);
        return snap;
    }

private:
    static bool& OnWorkerFlag() noexcept
    {
        static thread_local bool s_onWorker = false;
        return s_onWorker;
    }

    static uint64_t QueryTicks() noexcept
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart > 0 ? static_cast<uint64_t>(now.QuadPart) : 0ull;
    }

    void RecordMaxDepth(uint64_t depth) noexcept
    {
        uint64_t prev = maxObservedDepth_.load(std::memory_order_relaxed);
        while (prev < depth &&
               !maxObservedDepth_.compare_exchange_weak(
                   prev, depth, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }

    bool HasQueueOpsLocked(const ScarlettCommandQueue* queue) const noexcept
    {
        if (inFlightQueue_ == queue) {
            return true;
        }
        for (const auto& op : ops_) {
            if (op.queue == queue) {
                return true;
            }
        }
        return false;
    }

    bool EnsureWorkerStartedLocked(bool& outJustStarted) noexcept
    {
        outJustStarted = false;
        if (workerStarted_) {
            return true;
        }
        if (workerInitAttempted_ || IsProcessShuttingDownForQueueWorkers()) {
            return false;
        }
        workerInitAttempted_ = true;
        HANDLE thread = CreateThread(nullptr, 0u, &WorkerEntry, this, 0u, nullptr);
        if (!thread) {
            workerFailed_ = true;
            return false;
        }
        SetThreadPriority(thread, THREAD_PRIORITY_NORMAL);
        CloseHandle(thread);
        workerStarted_ = true;
        outJustStarted = true;
        return true;
    }

    static DWORD WINAPI WorkerEntry(LPVOID param) noexcept
    {
        static_cast<OrderedAsyncSubmitLane*>(param)->WorkerLoop();
        return 0u;
    }

    void WorkerLoop() noexcept;

    void WaitForSeqLocked(
        std::unique_lock<std::mutex>& lock,
        uint64_t targetSeq,
        bool phaseProfile) noexcept
    {
        if (completedSeq_ >= targetSeq || workerFailed_ || IsProcessShuttingDownForQueueWorkers()) {
            return;
        }
        const uint64_t waitStart = phaseProfile ? QueryTicks() : 0ull;
        while (completedSeq_ < targetSeq &&
               !workerFailed_ &&
               !IsProcessShuttingDownForQueueWorkers()) {
            doneCv_.wait_for(lock, std::chrono::milliseconds(250));
        }
        if (phaseProfile) {
            const uint64_t waitEnd = QueryTicks();
            if (waitEnd > waitStart) {
                callerWaitTicks_.fetch_add(waitEnd - waitStart, std::memory_order_relaxed);
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable workerCv_;
    std::condition_variable spaceCv_;
    std::condition_variable doneCv_;
    std::deque<OrderedAsyncOp> ops_;
    uint64_t nextSeq_ = 1ull;
    uint64_t completedSeq_ = 0ull;
    uint64_t inFlightSeq_ = 0ull;
    const ScarlettCommandQueue* inFlightQueue_ = nullptr;
    std::vector<const void*> inFlightLists_;
    bool inFlightAllLists_ = false;
    std::unordered_set<const ScarlettCommandQueue*> suspendedQueues_;
    bool workerStarted_ = false;
    bool workerInitAttempted_ = false;
    bool workerFailed_ = false;
    std::atomic<uint64_t> pendingOrInFlight_{0ull};
    std::atomic<uint64_t> enqueuedExec_{0ull};
    std::atomic<uint64_t> enqueuedSignal_{0ull};
    std::atomic<uint64_t> enqueuedWait_{0ull};
    std::atomic<uint64_t> syncFallback_{0ull};
    std::atomic<uint64_t> drainedByPresent_{0ull};
    std::atomic<uint64_t> drainedByListFlush_{0ull};
    std::atomic<uint64_t> drainedByPageFlush_{0ull};
    std::atomic<uint64_t> drainedByQueueFlush_{0ull};
    std::atomic<uint64_t> drainedByFallback_{0ull};
    std::atomic<uint64_t> backpressureWaits_{0ull};
    std::atomic<uint64_t> maxObservedDepth_{0ull};
    std::atomic<uint64_t> callerEnqueueTicks_{0ull};
    std::atomic<uint64_t> callerWaitTicks_{0ull};
    std::atomic<uint64_t> workerBusyTicks_{0ull};
};

void OrderedAsyncSubmitLane::WorkerLoop() noexcept
{
    OnWorkerFlag() = true;
    for (;;) {
        if (IsProcessShuttingDownForQueueWorkers()) {
            return;
        }
        OrderedAsyncOp op{};
        std::deque<OrderedAsyncOp> dropped;
        bool hasOp = false;
        bool shouldPollHeld = false;
        bool shouldDiscardHeld = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (ops_.empty()) {
                if (HeldQueueHub::Instance().HasAnyHeld()) {
                    if (IsDeviceRemovedObserved()) {
                        shouldDiscardHeld = true;
                    } else {
                        workerCv_.wait_for(lock, std::chrono::milliseconds(1), [&]() {
                            return !ops_.empty() || IsProcessShuttingDownForQueueWorkers();
                        });
                        if (ops_.empty() && !IsProcessShuttingDownForQueueWorkers()) {
                            shouldPollHeld = true;
                        }
                    }
                } else {
                    workerCv_.wait_for(lock, std::chrono::milliseconds(500), [&]() {
                        return !ops_.empty() || IsProcessShuttingDownForQueueWorkers();
                    });
                }
            }
            if (!ops_.empty()) {
                if (IsDeviceRemovedObserved()) {
                    const uint64_t lastDroppedSeq = ops_.back().seq;
                    const uint64_t dropCount = static_cast<uint64_t>(ops_.size());
                    dropped.swap(ops_);
                    completedSeq_ = lastDroppedSeq;
                    pendingOrInFlight_.fetch_sub(dropCount, std::memory_order_acq_rel);
                    spaceCv_.notify_all();
                    doneCv_.notify_all();
                    shouldDiscardHeld = HeldQueueHub::Instance().HasAnyHeld();
                } else {
                    op = std::move(ops_.front());
                    ops_.pop_front();
                    inFlightSeq_ = op.seq;
                    inFlightQueue_ = op.queue;
                    inFlightLists_.clear();
                    inFlightAllLists_ = false;
                    if (op.kind == OrderedAsyncOp::Kind::Exec) {
                        try {
                            inFlightLists_.reserve(op.lists.size());
                            for (void* raw : op.lists) {
                                inFlightLists_.push_back(raw);
                            }
                        } catch (...) {
                            inFlightLists_.clear();
                            inFlightAllLists_ = true;
                        }
                    }
                    spaceCv_.notify_one();
                    hasOp = true;
                }
            }
        }
        if (!dropped.empty()) {
            dropped.clear();
        }
        if (shouldDiscardHeld) {
            HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/true);
        }
        if (!hasOp) {
            if (shouldPollHeld) {
                HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/false);
            }
            continue;
        }

        const bool phaseProfile = Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
        const uint64_t busyStart = phaseProfile ? QueryTicks() : 0ull;
        const uint64_t finishedSeq = op.seq;
        if (op.queue) {
            switch (op.kind) {
            case OrderedAsyncOp::Kind::Exec:
                if (!op.lists.empty()) {
                    ExecuteCommandListsSynchronousDispatch(
                        op.queue,
                        static_cast<UINT>(op.lists.size()),
                        op.lists.data(),
                        op.frameToken,
                        op.flags);
                }
                break;
            case OrderedAsyncOp::Kind::Signal:
                if (op.fence) {
                    static_cast<void>(SignalSynchronousDispatch(
                        op.queue, op.fence.Get(), op.fenceValue));
                }
                break;
            case OrderedAsyncOp::Kind::Wait:
                if (op.fence) {
                    static_cast<void>(WaitSynchronousDispatch(
                        op.queue, op.fence.Get(), op.fenceValue));
                }
                break;
            }
        }
        if (phaseProfile) {
            const uint64_t busyEnd = QueryTicks();
            if (busyEnd > busyStart) {
                workerBusyTicks_.fetch_add(busyEnd - busyStart, std::memory_order_relaxed);
            }
        }

        // Release COM references on lists, fence, and queue outside mutex_ before
        // publishing completion to waiters in Reset/Release/PresentX.
        op = OrderedAsyncOp{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            completedSeq_ = finishedSeq;
            inFlightSeq_ = 0ull;
            inFlightQueue_ = nullptr;
            inFlightLists_.clear();
            inFlightAllLists_ = false;
            pendingOrInFlight_.fetch_sub(1ull, std::memory_order_acq_rel);
            doneCv_.notify_all();
        }
    }
}

// Strict Direct <-> Compute cross-queue GPU fence serializer.
// Eliminates D3D12 ERROR #1047 concurrent write hazards when Xbox titles rely on
// implicit/in-memory synchronization between ScarlettQueue_Direct and ScarlettQueue_Compute.
// Default ON in TranslatedOnlyMode; disable with PC_COMPAT_D3D12_CROSS_QUEUE_SYNC=0.
class CrossQueueWriteSerializer final {
public:
    static CrossQueueWriteSerializer& Instance() noexcept
    {
        static CrossQueueWriteSerializer* s_inst = new CrossQueueWriteSerializer();
        return *s_inst;
    }

    static bool EnabledByEnv() noexcept
    {
        static const bool enabled = []() noexcept {
            wchar_t val[8]{};
            const DWORD len = GetEnvironmentVariableW(
                L"PC_COMPAT_D3D12_CROSS_QUEUE_SYNC", val, static_cast<DWORD>(std::size(val)));
            if (len == 1u && val[0] == L'0') {
                return false;
            }
            return true;
        }();
        return enabled;
    }

    struct ScopedSubmit {
        CrossQueueWriteSerializer* owner = nullptr;
        ScarlettCommandQueue* queue = nullptr;
        ID3D12Fence* fence = nullptr;
        UINT64 nextSignalValue = 0ull;
        bool active = false;

        void Finish(bool succeeded) noexcept
        {
            if (!active || !owner) {
                return;
            }
            if (succeeded && fence && queue && nextSignalValue > 0ull) {
                const HRESULT sigHr = queue->submission.SignalExternalFence(fence, nextSignalValue);
                if (SUCCEEDED(sigHr)) {
                    owner->lastSignaledValue_ = nextSignalValue;
                    owner->lastWriterQueue_ = queue->desktop.Get();
                }
            }
            active = false;
            owner->mutex_.unlock();
        }

        ~ScopedSubmit() noexcept
        {
            Finish(false);
        }
    };

    ScopedSubmit BeginSubmit(
        ID3D12Device* device,
        ScarlettCommandQueue* queue,
        D3D12_COMMAND_LIST_TYPE queueType) noexcept
    {
        ScopedSubmit guard{};
        if (!device || !queue || !queue->desktop || !TranslatedOnlyModeEnabled() || !EnabledByEnv()) {
            return guard;
        }
        if (queueType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
            queueType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            return guard;
        }
        mutex_.lock();
        if (device_ != device || !fence_) {
            fence_.Reset();
            device_ = device;
            lastWriterQueue_ = nullptr;
            lastSignaledValue_ = 0ull;
            nextValue_ = 0ull;
            if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf()))) ||
                !fence_) {
                mutex_.unlock();
                return guard;
            }
        }
        if (lastWriterQueue_ != nullptr &&
            lastWriterQueue_ != queue->desktop.Get() &&
            lastSignaledValue_ > 0ull) {
            static_cast<void>(queue->submission.WaitExternalFence(fence_.Get(), lastSignaledValue_));
        }
        guard.owner = this;
        guard.queue = queue;
        guard.fence = fence_.Get();
        guard.nextSignalValue = ++nextValue_;
        guard.active = true;
        return guard;
    }

private:
    CrossQueueWriteSerializer() noexcept = default;

    std::mutex mutex_;
    ID3D12Device* device_ = nullptr;
    ComPtr<ID3D12Fence> fence_;
    ID3D12CommandQueue* lastWriterQueue_ = nullptr;
    UINT64 lastSignaledValue_ = 0ull;
    UINT64 nextValue_ = 0ull;
};

float HalfBitsToFloat(uint16_t h) noexcept
{
    const uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16u;
    const uint32_t exp = (h >> 10u) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t f = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            f = sign;
        } else {
            uint32_t m = mant;
            uint32_t e = 127u - 14u;
            while ((m & 0x0400u) == 0u) { m <<= 1u; --e; }
            m &= 0x03FFu;
            f = sign | (e << 23u) | (m << 13u);
        }
    } else if (exp == 31u) {
        f = sign | 0x7F800000u | (mant << 13u);
    } else {
        f = sign | ((exp + (127u - 15u)) << 23u) | (mant << 13u);
    }
    return std::bit_cast<float>(f);
}

} // namespace

// ---------------------------------------------------------------------------
// 1. ScarlettCommandQueue
// ---------------------------------------------------------------------------

void DumpDeviceRemovedForensics(ID3D12Device* dev, const char* contextTag) noexcept;
void GetTranslatedGraphicsTelemetrySnapshot(
    UINT64& execIndexed, UINT64& execInstanced, UINT64& execMesh, UINT64& skipped, UINT64& noOverlay) noexcept;

namespace {

HANDLE OpenDeviceFailFile() noexcept
{
    wchar_t telPath[1024]{};
    const DWORD tlen = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 24u));
    if (tlen == 0u || tlen >= std::size(telPath) - 24u) {
        return INVALID_HANDLE_VALUE;
    }
    wchar_t failPath[1056]{};
    std::swprintf(failPath, std::size(failPath), L"%ls.device_fail.txt", telPath);
    return CreateFileW(
        failPath,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
        nullptr);
}

void AppendToDeviceFailFile(const char* data, size_t len) noexcept
{
    if (!data || len == 0u) {
        return;
    }
    HANDLE fh = OpenDeviceFailFile();
    if (fh != INVALID_HANDLE_VALUE) {
        DWORD written = 0u;
        WriteFile(fh, data, static_cast<DWORD>(len), &written, nullptr);
        CloseHandle(fh);
    }
}

const char* RecentOpKindName(UINT8 kind) noexcept
{
    switch (kind) {
    case 1u: return "CS_DISP";
    case 2u: return "CS_IND";
    case 3u: return "GFX_DRAW";
    case 4u: return "GFX_IND";
    case 5u: return "GFX_MESH";
    case 6u: return "CLR_UAV";
    default: return "OP";
    }
}

const char* TrapDeviceRemovedReasonName(HRESULT hr) noexcept
{
    switch (hr) {
    case S_OK: return "S_OK";
    case DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case DXGI_ERROR_INVALID_CALL: return "DXGI_ERROR_INVALID_CALL";
    default: return "HRESULT_OTHER";
    }
}

const char* TrapBreadcrumbOpName(D3D12_AUTO_BREADCRUMB_OP op) noexcept
{
    switch (static_cast<UINT>(op)) {
    case 0u: return "SetMarker";
    case 1u: return "BeginEvent";
    case 2u: return "EndEvent";
    case 3u: return "DrawInstanced";
    case 4u: return "DrawIndexedInstanced";
    case 5u: return "ExecuteIndirect";
    case 6u: return "Dispatch";
    case 7u: return "CopyBufferRegion";
    case 8u: return "CopyTextureRegion";
    case 9u: return "CopyResource";
    case 10u: return "CopyTiles";
    case 11u: return "ResolveSubresource";
    case 12u: return "ClearRenderTargetView";
    case 13u: return "ClearUnorderedAccessView";
    case 14u: return "ClearDepthStencilView";
    case 15u: return "ResourceBarrier";
    case 16u: return "ExecuteBundle";
    case 17u: return "Present";
    case 18u: return "ResolveQueryData";
    case 19u: return "BeginSubmission";
    case 20u: return "EndSubmission";
    case 26u: return "WriteBufferImmediate";
    case 31u: return "BuildRaytracingAS";
    case 32u: return "EmitRaytracingASPostbuildInfo";
    case 33u: return "CopyRaytracingAS";
    case 34u: return "DispatchRays";
    case 42u: return "DispatchMesh";
    case 45u: return "Barrier";
    case 46u: return "BeginCommandList";
    case 47u: return "DispatchGraph";
    default: return "Op";
    }
}

struct TrapTextBuffer {
    char* data = nullptr;
    size_t cap = 0u;
    size_t pos = 0u;

    void AppendFmt(const char* fmt, ...) noexcept
    {
        if (!data || cap == 0u || pos >= cap - 1u) {
            return;
        }
        va_list args;
        va_start(args, fmt);
        const int n = std::vsnprintf(data + pos, cap - pos, fmt, args);
        va_end(args);
        if (n > 0) {
            const size_t avail = (cap - 1u) - pos;
            pos += (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
        }
    }
};

__declspec(noinline) void SafeFormatTrapDebugName(
    const char* nameA, const wchar_t* nameW, char* out, size_t outCap) noexcept
{
    if (!out || outCap == 0u) {
        return;
    }
    out[0] = '\0';
    __try {
        if (nameA && nameA[0] != '\0') {
            size_t i = 0u;
            for (; i + 1u < outCap && nameA[i] != '\0'; ++i) {
                const unsigned char ch = static_cast<unsigned char>(nameA[i]);
                out[i] = (ch >= 0x20u && ch < 0x7Fu) ? static_cast<char>(ch) : '?';
            }
            out[i] = '\0';
            return;
        }
        if (nameW && nameW[0] != L'\0') {
            size_t i = 0u;
            for (; i + 1u < outCap && nameW[i] != L'\0'; ++i) {
                const wchar_t ch = nameW[i];
                out[i] = (ch >= 0x20 && ch < 0x7F) ? static_cast<char>(ch) : '?';
            }
            out[i] = '\0';
            return;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = '\0';
    }
    std::snprintf(out, outCap, "<unnamed>");
}

#if defined(__ID3D12DeviceRemovedExtendedData_INTERFACE_DEFINED__)
template <class BreadcrumbNodeT>
__declspec(noinline) void SafeAppendTrapDredBreadcrumbs(
    const BreadcrumbNodeT* head, TrapTextBuffer* out) noexcept
{
    if (!out) {
        return;
    }
    if (!head) {
        out->AppendFmt("DRED_BREADCRUMBS nodes=0\r\n");
        return;
    }
    constexpr uint32_t kMaxSelected = 8u;
    constexpr uint32_t kMaxScan = 16384u;
    constexpr UINT32 kWindowHalf = 8u;
    const BreadcrumbNodeT* selected[kMaxSelected]{};
    uint32_t selectedCount = 0u;
    uint32_t scanned = 0u;
    __try {
        for (const BreadcrumbNodeT* node = head; node && scanned < kMaxScan; node = node->pNext, ++scanned) {
            const UINT32 done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0u;
            if (done > 0u && done < node->BreadcrumbCount && selectedCount < kMaxSelected) {
                selected[selectedCount++] = node;
            }
        }
        if (selectedCount == 0u) {
            for (const BreadcrumbNodeT* node = head; node && selectedCount < 4u; node = node->pNext) {
                selected[selectedCount++] = node;
            }
        }
        out->AppendFmt("DRED_BREADCRUMBS scanned=%u selected=%u\r\n", scanned, selectedCount);
        for (uint32_t idx = 0u; idx < selectedCount; ++idx) {
            const BreadcrumbNodeT* node = selected[idx];
            char listName[128]{};
            char queueName[128]{};
            SafeFormatTrapDebugName(node->pCommandListDebugNameA, node->pCommandListDebugNameW, listName, sizeof(listName));
            SafeFormatTrapDebugName(node->pCommandQueueDebugNameA, node->pCommandQueueDebugNameW, queueName, sizeof(queueName));
            const UINT32 cnt = node->BreadcrumbCount;
            const bool hasLast = (node->pLastBreadcrumbValue != nullptr);
            const UINT32 lastVal = hasLast ? *node->pLastBreadcrumbValue : 0u;
            out->AppendFmt("  node[%u] list=\"%s\" (%p) queue=\"%s\" (%p) count=%u lastVal=%u\r\n",
                           idx, listName, static_cast<const void*>(node->pCommandList),
                           queueName, static_cast<const void*>(node->pCommandQueue),
                           static_cast<unsigned>(cnt), static_cast<unsigned>(lastVal));
            const UINT32 pivot = hasLast ? ((lastVal <= cnt) ? lastVal : cnt) : 0u;
            const UINT32 winStart = (pivot > kWindowHalf) ? (pivot - kWindowHalf) : 0u;
            const UINT32 winEnd = (cnt - pivot > kWindowHalf) ? (pivot + kWindowHalf) : cnt;
            if (node->pCommandHistory && cnt > 0u) {
                for (UINT32 i = winStart; i < winEnd; ++i) {
                    const D3D12_AUTO_BREADCRUMB_OP op = node->pCommandHistory[i];
                    const char* tag = !hasLast ? "OP" : ((i < pivot) ? "DONE" : ((i == pivot) ? "NEXT" : "PEND"));
                    out->AppendFmt("    op[%u] %s %s(%u)\r\n",
                                   static_cast<unsigned>(i), tag,
                                   TrapBreadcrumbOpName(op), static_cast<unsigned>(op));
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->AppendFmt("DRED_BREADCRUMBS exception_during_walk\r\n");
    }
}

template <class AllocNodeT>
__declspec(noinline) void SafeAppendTrapDredAllocList(
    const char* label, const AllocNodeT* head, TrapTextBuffer* out) noexcept
{
    if (!out) {
        return;
    }
    uint32_t count = 0u;
    __try {
        for (const AllocNodeT* n = head; n && count < 16u; n = n->pNext, ++count) {
            char objName[128]{};
            SafeFormatTrapDebugName(n->ObjectNameA, n->ObjectNameW, objName, sizeof(objName));
            out->AppendFmt("  %s[%u] type=%u name=\"%s\"\r\n",
                           label, count, static_cast<unsigned>(n->AllocationType), objName);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->AppendFmt("  %s exception_during_walk\r\n", label);
    }
    if (count == 0u) {
        out->AppendFmt("  %s count=0\r\n", label);
    }
}

__declspec(noinline) void SafeAppendTrapDredSummary(ID3D12Device* dev, TrapTextBuffer* out) noexcept
{
    if (!dev || !out) {
        return;
    }
    ID3D12DeviceRemovedExtendedData* dred = nullptr;
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
    ID3D12DeviceRemovedExtendedData1* dred1 = nullptr;
#endif
#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
    ID3D12DeviceRemovedExtendedData2* dred2 = nullptr;
#endif
    __try {
#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData2),
                                          reinterpret_cast<void**>(&dred2))) && dred2) {
            dred1 = dred2;
            dred = dred2;
            out->AppendFmt("DRED_DEVICE_STATE state=%u\r\n",
                           static_cast<unsigned>(dred2->GetDeviceState()));
        }
#endif
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (!dred && SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData1),
                                                   reinterpret_cast<void**>(&dred1))) && dred1) {
            dred = dred1;
        }
#endif
        if (!dred) {
            static_cast<void>(dev->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData),
                                                  reinterpret_cast<void**>(&dred)));
        }
        if (!dred) {
            out->AppendFmt("DRED unavailable\r\n");
            return;
        }
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (dred1) {
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 ab1{};
            if (SUCCEEDED(dred1->GetAutoBreadcrumbsOutput1(&ab1))) {
                SafeAppendTrapDredBreadcrumbs(ab1.pHeadAutoBreadcrumbNode, out);
            } else {
                out->AppendFmt("DRED_BREADCRUMBS query_failed\r\n");
            }
        } else
#endif
        {
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT ab0{};
            if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&ab0))) {
                SafeAppendTrapDredBreadcrumbs(ab0.pHeadAutoBreadcrumbNode, out);
            } else {
                out->AppendFmt("DRED_BREADCRUMBS query_failed\r\n");
            }
        }
#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
        if (dred2) {
            D3D12_DRED_PAGE_FAULT_OUTPUT2 pf2{};
            if (SUCCEEDED(dred2->GetPageFaultAllocationOutput2(&pf2))) {
                out->AppendFmt("DRED_PAGE_FAULT va=0x%016llX flags=0x%X api=v2\r\n",
                               static_cast<unsigned long long>(pf2.PageFaultVA),
                               static_cast<unsigned>(pf2.PageFaultFlags));
                SafeAppendTrapDredAllocList("existing", pf2.pHeadExistingAllocationNode, out);
                SafeAppendTrapDredAllocList("recentFreed", pf2.pHeadRecentFreedAllocationNode, out);
            }
        } else
#endif
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (dred1) {
            D3D12_DRED_PAGE_FAULT_OUTPUT1 pf1{};
            if (SUCCEEDED(dred1->GetPageFaultAllocationOutput1(&pf1))) {
                out->AppendFmt("DRED_PAGE_FAULT va=0x%016llX api=v1\r\n",
                               static_cast<unsigned long long>(pf1.PageFaultVA));
                SafeAppendTrapDredAllocList("existing", pf1.pHeadExistingAllocationNode, out);
                SafeAppendTrapDredAllocList("recentFreed", pf1.pHeadRecentFreedAllocationNode, out);
            }
        } else
#endif
        {
            D3D12_DRED_PAGE_FAULT_OUTPUT pf0{};
            if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf0))) {
                out->AppendFmt("DRED_PAGE_FAULT va=0x%016llX api=v0\r\n",
                               static_cast<unsigned long long>(pf0.PageFaultVA));
                SafeAppendTrapDredAllocList("existing", pf0.pHeadExistingAllocationNode, out);
                SafeAppendTrapDredAllocList("recentFreed", pf0.pHeadRecentFreedAllocationNode, out);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->AppendFmt("DRED exception_during_query\r\n");
    }
    if (dred) {
        dred->Release();
    }
}
#endif

void WriteDeviceRemovedTrapFile(const char* data, size_t len) noexcept
{
    if (!data || len == 0u) {
        return;
    }
    wchar_t telPath[1024]{};
    const DWORD tlen = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 32u));
    if (tlen == 0u || tlen >= std::size(telPath) - 32u) {
        return;
    }
    wchar_t trapPath[1088]{};
    const wchar_t* lastSlash = nullptr;
    for (DWORD i = 0u; i < tlen; ++i) {
        if (telPath[i] == L'\\' || telPath[i] == L'/') {
            lastSlash = &telPath[i];
        }
    }
    if (lastSlash) {
        const size_t dirLen = static_cast<size_t>(lastSlash - telPath) + 1u;
        if (dirLen + 24u >= std::size(trapPath)) {
            return;
        }
        std::memcpy(trapPath, telPath, dirLen * sizeof(wchar_t));
        std::swprintf(trapPath + dirLen, std::size(trapPath) - dirLen, L"device_removed_trap.txt");
    } else {
        std::swprintf(trapPath, std::size(trapPath), L"device_removed_trap.txt");
    }
    HANDLE fh = CreateFileW(
        trapPath,
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
        nullptr);
    if (fh != INVALID_HANDLE_VALUE) {
        DWORD written = 0u;
        WriteFile(fh, data, static_cast<DWORD>(len), &written, nullptr);
        CloseHandle(fh);
    }
}

const char* CommandListTypeTag(UINT listType) noexcept
{
    switch (listType) {
    case static_cast<UINT>(D3D12_COMMAND_LIST_TYPE_DIRECT): return "Direct";
    case static_cast<UINT>(D3D12_COMMAND_LIST_TYPE_COMPUTE): return "Compute";
    case static_cast<UINT>(D3D12_COMMAND_LIST_TYPE_COPY): return "Copy";
    default: return "Other";
    }
}

constexpr size_t kDirectSubmitHistoryCapacity = 6u;
constexpr size_t kDirectSubmitHistoryMaxLists = 32u;
constexpr size_t kDirectSubmitHistoryMaxOps = 128u;
constexpr size_t kComputeSubmitHistoryCapacity = 8u;
constexpr size_t kComputeSubmitHistoryMaxLists = 16u;
constexpr size_t kComputeSubmitHistoryMaxOps = 96u;

static_assert(std::is_trivially_copyable_v<ScarlettCommandList::RecentOpTrace>,
              "RecentOpTrace must stay trivially copyable for fast history ring snapshots");

template<size_t kMaxOps>
struct SubmitListSnapshot {
    const void* listPtr = nullptr;
    const void* nativePtr = nullptr;
    UINT listType = 99u;
    UINT64 recGen = 0ull;
    UINT32 gbufferDraws = 0u;
    UINT32 clearDraws = 0u;
    UINT execProbeFlags = 0u;
    size_t leasesCount = 0u;
    bool lastCs = false;
    UINT32 recentOpTotal = 0u;
    UINT32 capturedOps = 0u;
    std::array<ScarlettCommandList::RecentOpTrace, kMaxOps> ops{};
};

template<size_t kMaxLists, size_t kMaxOps>
struct SubmitRecord {
    uint64_t submitSeq = 0ull;
    DWORD tid = 0u;
    UINT64 tickMs = 0ull;
    const void* queueWrapperPtr = nullptr;
    const void* queueNativePtr = nullptr;
    UINT queueType = 99u;
    UINT64 frameToken = 0ull;
    UINT flags = 0u;
    UINT totalLists = 0u;
    UINT capturedLists = 0u;
    std::array<SubmitListSnapshot<kMaxOps>, kMaxLists> lists{};
};

template<size_t kCapacity, size_t kMaxLists, size_t kMaxOps>
struct SubmitHistoryRing {
    std::mutex mutex;
    uint64_t totalSubmits = 0ull;
    size_t writeIndex = 0u;
    size_t count = 0u;
    std::array<SubmitRecord<kMaxLists, kMaxOps>, kCapacity> slots{};
};

using DirectSubmitHistoryRing = SubmitHistoryRing<
    kDirectSubmitHistoryCapacity, kDirectSubmitHistoryMaxLists, kDirectSubmitHistoryMaxOps>;
using ComputeSubmitHistoryRing = SubmitHistoryRing<
    kComputeSubmitHistoryCapacity, kComputeSubmitHistoryMaxLists, kComputeSubmitHistoryMaxOps>;

std::atomic<bool> g_submissionHistoryDumped{false};

template<typename RingT>
RingT* GetSubmitHistoryRing(bool createIfMissing) noexcept
{
    static std::atomic<RingT*> s_ring{nullptr};
    static SRWLOCK s_initLock = SRWLOCK_INIT;
    RingT* ring = s_ring.load(std::memory_order_acquire);
    if (ring || !createIfMissing) {
        return ring;
    }
    AcquireSRWLockExclusive(&s_initLock);
    ring = s_ring.load(std::memory_order_relaxed);
    if (!ring) {
        // Keep the ring immortal across DLL teardown to avoid loader-lock dtor hazards.
        ring = new (std::nothrow) RingT();
        if (ring) {
            s_ring.store(ring, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&s_initLock);
    return ring;
}

template<size_t kCapacity, size_t kMaxLists, size_t kMaxOps>
void RecordQueueSubmissionImpl(
    const ScarlettCommandQueue* self,
    D3D12_COMMAND_LIST_TYPE queueType,
    UINT count,
    void* const* lists,
    UINT64 frameToken,
    UINT flags) noexcept
{
    using RingT = SubmitHistoryRing<kCapacity, kMaxLists, kMaxOps>;
    RingT* ring = GetSubmitHistoryRing<RingT>(/*createIfMissing=*/true);
    if (!ring) {
        return;
    }
    std::lock_guard<std::mutex> lock(ring->mutex);
    auto& rec = ring->slots[ring->writeIndex];
    ring->writeIndex = (ring->writeIndex + 1u) % kCapacity;
    if (ring->count < kCapacity) {
        ++ring->count;
    }
    rec.submitSeq = ++ring->totalSubmits;
    rec.tid = GetCurrentThreadId();
    rec.tickMs = ::GetTickCount64();
    rec.queueWrapperPtr = static_cast<const void*>(self);
    rec.queueNativePtr = (self && self->desktop) ? static_cast<const void*>(self->desktop.Get()) : nullptr;
    rec.queueType = static_cast<UINT>(queueType);
    rec.frameToken = frameToken;
    rec.flags = flags;
    rec.totalLists = count;
    const UINT capLists = (count < static_cast<UINT>(kMaxLists))
        ? count
        : static_cast<UINT>(kMaxLists);
    rec.capturedLists = capLists;
    for (UINT i = 0u; i < capLists; ++i) {
        auto& snap = rec.lists[i];
        void* raw = lists ? lists[i] : nullptr;
        snap.listPtr = raw;
        snap.nativePtr = nullptr;
        snap.listType = 99u;
        snap.recGen = 0ull;
        snap.gbufferDraws = 0u;
        snap.clearDraws = 0u;
        snap.execProbeFlags = 0u;
        snap.leasesCount = 0u;
        snap.lastCs = false;
        snap.recentOpTotal = 0u;
        snap.capturedOps = 0u;
        const void* vtable = raw ? *static_cast<const void* const*>(raw) : nullptr;
        if (!raw || !IsScarlettCommandListVTable(vtable)) {
            continue;
        }
        const auto* list = static_cast<const ScarlettCommandList*>(raw);
        snap.nativePtr = static_cast<const void*>(list->desktop.Get());
        snap.listType = list->desktop ? static_cast<UINT>(list->desktop->GetType()) : 99u;
        snap.recGen = list->recordingGeneration;
        snap.gbufferDraws = list->recordedGBufferDraws;
        snap.clearDraws = list->recordedClearDraws;
        snap.execProbeFlags = list->execProbeFlags;
        snap.leasesCount = list->dynamicTableLeases.size();
        snap.lastCs = list->lastPipelineWasCompute;
        snap.recentOpTotal = list->recentOpTotal;
        if (list->recentOpTotal > 0u) {
            constexpr UINT32 kListCap = static_cast<UINT32>(ScarlettCommandList::kRecentOpTraceCapacity);
            const UINT32 availOps = (list->recentOpTotal < kListCap) ? list->recentOpTotal : kListCap;
            const UINT32 keep = (availOps < static_cast<UINT32>(kMaxOps))
                ? availOps
                : static_cast<UINT32>(kMaxOps);
            if (availOps > keep && keep >= 4u) {
                // Preserve both oldest available ops (head of the ring, often where early DRED
                // breadcrumbs hang) and newest ops (tail of the ring).
                const UINT32 headKeep = keep / 2u;
                const UINT32 tailKeep = keep - headKeep;
                const UINT32 oldestSeq = list->recentOpTotal - availOps;
                for (UINT32 oi = 0u; oi < headKeep; ++oi) {
                    snap.ops[oi] = list->recentOps[(oldestSeq + oi) % kListCap];
                }
                const UINT32 tailStartSeq = list->recentOpTotal - tailKeep;
                for (UINT32 oi = 0u; oi < tailKeep; ++oi) {
                    snap.ops[headKeep + oi] = list->recentOps[(tailStartSeq + oi) % kListCap];
                }
            } else {
                const UINT32 startSeq = list->recentOpTotal - keep;
                const UINT32 startIdx = startSeq % kListCap;
                const UINT32 firstPart = (std::min)(keep, kListCap - startIdx);
                std::memcpy(
                    snap.ops.data(),
                    &list->recentOps[startIdx],
                    static_cast<size_t>(firstPart) * sizeof(ScarlettCommandList::RecentOpTrace));
                if (firstPart < keep) {
                    std::memcpy(
                        snap.ops.data() + firstPart,
                        list->recentOps.data(),
                        static_cast<size_t>(keep - firstPart) * sizeof(ScarlettCommandList::RecentOpTrace));
                }
            }
            snap.capturedOps = keep;
        }
    }
}

class DeviceFailChunkWriter final {
public:
    DeviceFailChunkWriter() noexcept
        : fileHandle_(OpenDeviceFailFile()), traceEnabled_(pc_compat::TraceEnabled())
    {
    }

    ~DeviceFailChunkWriter() noexcept
    {
        Flush();
        if (fileHandle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(fileHandle_);
            fileHandle_ = INVALID_HANDLE_VALUE;
        }
    }

    void Flush() noexcept
    {
        if (pos_ == 0u) {
            return;
        }
        buf_[pos_] = '\0';
        if (fileHandle_ != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(fileHandle_, buf_, static_cast<DWORD>(pos_), &written, nullptr);
        }
        OutputDebugStringA(buf_);
        if (traceEnabled_) {
            pc_compat::Trace("%s", buf_);
        }
        pos_ = 0u;
    }

    void AppendFmt(const char* fmt, auto... args) noexcept
    {
        char line[512]{};
        const int n = std::snprintf(line, sizeof(line), fmt, args...);
        if (n <= 0) {
            return;
        }
        const size_t lineLen = (static_cast<size_t>(n) < sizeof(line) - 1u)
            ? static_cast<size_t>(n)
            : (sizeof(line) - 1u);
        if (pos_ + lineLen >= sizeof(buf_)) {
            Flush();
        }
        const size_t copyLen = (lineLen < sizeof(buf_) - 1u) ? lineLen : (sizeof(buf_) - 1u);
        std::memcpy(buf_ + pos_, line, copyLen);
        pos_ += copyLen;
    }

private:
    HANDLE fileHandle_ = INVALID_HANDLE_VALUE;
    bool traceEnabled_ = false;
    size_t pos_ = 0u;
    char buf_[4096]{};
};

template<size_t kMaxLists, size_t kMaxOps>
void FormatSingleSubmitRecord(
    DeviceFailChunkWriter& writer,
    size_t submitIndex,
    const SubmitRecord<kMaxLists, kMaxOps>& rec) noexcept
{
    writer.AppendFmt(
        "  submit[%zu] seq=%llu tid=%lu tickMs=%llu queue=%p queueWrap=%p qType=%u token=%llu flags=0x%X lists=%u/%u\r\n",
        submitIndex,
        static_cast<unsigned long long>(rec.submitSeq),
        static_cast<unsigned long>(rec.tid),
        static_cast<unsigned long long>(rec.tickMs),
        rec.queueNativePtr,
        rec.queueWrapperPtr,
        rec.queueType,
        static_cast<unsigned long long>(rec.frameToken),
        rec.flags,
        rec.capturedLists,
        rec.totalLists);
    for (UINT li = 0u; li < rec.capturedLists; ++li) {
        const auto& snap = rec.lists[li];
        writer.AppendFmt(
            "    list[%u]=%p native=%p dredName=ScarlettList_%s_%p type=%u recGen=%llu gb=%u clr=%u flags=0x%X leases=%zu lastCs=%u recentOps=%u captured=%u\r\n",
            li,
            snap.listPtr,
            snap.nativePtr,
            CommandListTypeTag(snap.listType),
            snap.listPtr,
            snap.listType,
            static_cast<unsigned long long>(snap.recGen),
            snap.gbufferDraws,
            snap.clearDraws,
            snap.execProbeFlags,
            snap.leasesCount,
            snap.lastCs ? 1u : 0u,
            snap.recentOpTotal,
            snap.capturedOps);
        for (UINT32 oi = 0u; oi < snap.capturedOps; ++oi) {
            const auto& op = snap.ops[oi];
            writer.AppendFmt(
                "      op[%u] %s sha=%02x%02x%02x%02x%02x%02x%02x%02x args=(%u,%u,%u) det=0x%llX\r\n",
                op.seq,
                RecentOpKindName(op.kind),
                static_cast<unsigned>(op.shaPrefix[0]), static_cast<unsigned>(op.shaPrefix[1]),
                static_cast<unsigned>(op.shaPrefix[2]), static_cast<unsigned>(op.shaPrefix[3]),
                static_cast<unsigned>(op.shaPrefix[4]), static_cast<unsigned>(op.shaPrefix[5]),
                static_cast<unsigned>(op.shaPrefix[6]), static_cast<unsigned>(op.shaPrefix[7]),
                op.x, op.y, op.z,
                static_cast<unsigned long long>(op.detail));
        }
    }
}

template<size_t kCapacity, size_t kMaxLists, size_t kMaxOps>
void DumpSingleSubmitHistoryRing(DeviceFailChunkWriter& writer, const char* sectionTag) noexcept
{
    using RingT = SubmitHistoryRing<kCapacity, kMaxLists, kMaxOps>;
    using RecordT = SubmitRecord<kMaxLists, kMaxOps>;
    RingT* ring = GetSubmitHistoryRing<RingT>(/*createIfMissing=*/false);
    if (!ring) {
        writer.AppendFmt(
            "[pc_compat][%s] totalSubmits=0 saved=0 capacity=%zu\r\n",
            sectionTag,
            kCapacity);
        return;
    }
    uint64_t totalSubmits = 0ull;
    size_t savedCount = 0u;
    std::unique_ptr<RecordT[]> copyBuf;
    {
        std::lock_guard<std::mutex> lock(ring->mutex);
        totalSubmits = ring->totalSubmits;
        savedCount = ring->count;
        if (savedCount > 0u) {
            copyBuf.reset(new (std::nothrow) RecordT[savedCount]);
            const size_t oldestIdx = (ring->count == kCapacity) ? ring->writeIndex : 0u;
            if (copyBuf) {
                for (size_t i = 0u; i < savedCount; ++i) {
                    copyBuf[i] = ring->slots[(oldestIdx + i) % kCapacity];
                }
            } else {
                // Fallback if heap allocation fails under OOM: stream directly while locked.
                writer.AppendFmt(
                    "[pc_compat][%s] totalSubmits=%llu saved=%zu capacity=%zu\r\n",
                    sectionTag,
                    static_cast<unsigned long long>(totalSubmits),
                    savedCount,
                    kCapacity);
                for (size_t i = 0u; i < savedCount; ++i) {
                    const auto& rec = ring->slots[(oldestIdx + i) % kCapacity];
                    FormatSingleSubmitRecord(writer, i, rec);
                }
                return;
            }
        }
    }
    writer.AppendFmt(
        "[pc_compat][%s] totalSubmits=%llu saved=%zu capacity=%zu\r\n",
        sectionTag,
        static_cast<unsigned long long>(totalSubmits),
        savedCount,
        kCapacity);
    for (size_t i = 0u; i < savedCount; ++i) {
        FormatSingleSubmitRecord(writer, i, copyBuf[i]);
    }
}

void DumpSubmissionHistoryOnce() noexcept
{
    if (g_submissionHistoryDumped.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    DeviceFailChunkWriter writer;
    DumpSingleSubmitHistoryRing<
        kDirectSubmitHistoryCapacity, kDirectSubmitHistoryMaxLists, kDirectSubmitHistoryMaxOps>(
        writer, "exec_device_removed_direct_history");
    DumpSingleSubmitHistoryRing<
        kComputeSubmitHistoryCapacity, kComputeSubmitHistoryMaxLists, kComputeSubmitHistoryMaxOps>(
        writer, "exec_device_removed_compute_history");
}

std::atomic<bool> g_firstExecDeviceRemovedTrapped{false};

void LogFirstExecuteDeviceRemovedTrap(
    ScarlettCommandQueue* self,
    ID3D12Device* queueDesktopDevice,
    HRESULT submitHr,
    HRESULT removedReason,
    UINT count,
    void* const* lists,
    UINT64 frameToken) noexcept
{
    ComPtr<ID3D12Device> fallbackDev;
    ID3D12Device* effectiveDev = queueDesktopDevice;
    if (!effectiveDev && self && self->desktop) {
        if (SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf()))) && fallbackDev) {
            effectiveDev = fallbackDev.Get();
            if (SUCCEEDED(removedReason)) {
                removedReason = effectiveDev->GetDeviceRemovedReason();
            }
        }
    }
    if (FAILED(removedReason)) {
        MarkDeviceRemovedObserved(removedReason);
    } else if (IsDeviceRemovedHResult(submitHr)) {
        MarkDeviceRemovedObserved(submitHr);
    }
    const uint64_t framesPresented = (self && self->activePassShared)
        ? static_cast<uint64_t>(self->activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed))
        : 0ull;
    const uint64_t frameCounter = (self && self->activePassShared)
        ? static_cast<uint64_t>(self->activePassShared->frameCounter.load(std::memory_order_relaxed))
        : 0ull;
    UINT64 gfxIdx = 0ull, gfxInst = 0ull, gfxMesh = 0ull, gfxSkip = 0ull, gfxNoOv = 0ull;
    GetTranslatedGraphicsTelemetrySnapshot(gfxIdx, gfxInst, gfxMesh, gfxSkip, gfxNoOv);
    UINT64 indDraw = 0ull, indIdx = 0ull, indDisp = 0ull, indMesh = 0ull, indSkip = 0ull;
    GetTranslatedIndirectTelemetrySnapshot(indDraw, indIdx, indDisp, indMesh, indSkip);
    const auto& csCounters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();
    const UINT64 csRec = csCounters.recorded.load(std::memory_order_relaxed);
    const UINT64 csSkip = csCounters.skipped.load(std::memory_order_relaxed);
    UINT64 clrUavUint = 0ull, clrUavFloat = 0ull, clrUavFloatRaw = 0ull, clrUavSkip = 0ull;
    GetClearUavTelemetrySnapshot(clrUavUint, clrUavFloat, clrUavFloatRaw, clrUavSkip);

    char buf[32768]{};
    size_t pos = 0u;
    auto appendFmt = [&](const char* fmt, auto... args) noexcept {
        if (pos >= sizeof(buf) - 1u) {
            return;
        }
        const int n = std::snprintf(buf + pos, sizeof(buf) - pos, fmt, args...);
        if (n > 0) {
            const size_t avail = (sizeof(buf) - 1u) - pos;
            pos += (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
        }
    };

    appendFmt(
        "[pc_compat][exec_device_removed_trap] tid=%lu queue=%p dev=%p submitHr=0x%08lX "
        "removedReason=0x%08lX(%s) token=%llu count=%u frames3d=%llu presents=%llu "
        "gfx(idx=%llu inst=%llu mesh=%llu skip=%llu noOv=%llu) "
        "ind(draw=%llu idx=%llu disp=%llu mesh=%llu skip=%llu) "
        "cs(rec=%llu skip=%llu) clearUav(u=%llu f=%llu fRaw=%llu skip=%llu)\r\n",
        static_cast<unsigned long>(GetCurrentThreadId()),
        static_cast<void*>(self ? self->desktop.Get() : nullptr),
        static_cast<void*>(effectiveDev),
        static_cast<DWORD>(submitHr),
        static_cast<DWORD>(removedReason),
        TrapDeviceRemovedReasonName(removedReason),
        static_cast<unsigned long long>(frameToken),
        count,
        static_cast<unsigned long long>(framesPresented),
        static_cast<unsigned long long>(frameCounter),
        static_cast<unsigned long long>(gfxIdx),
        static_cast<unsigned long long>(gfxInst),
        static_cast<unsigned long long>(gfxMesh),
        static_cast<unsigned long long>(gfxSkip),
        static_cast<unsigned long long>(gfxNoOv),
        static_cast<unsigned long long>(indDraw),
        static_cast<unsigned long long>(indIdx),
        static_cast<unsigned long long>(indDisp),
        static_cast<unsigned long long>(indMesh),
        static_cast<unsigned long long>(indSkip),
        static_cast<unsigned long long>(csRec),
        static_cast<unsigned long long>(csSkip),
        static_cast<unsigned long long>(clrUavUint),
        static_cast<unsigned long long>(clrUavFloat),
        static_cast<unsigned long long>(clrUavFloatRaw),
        static_cast<unsigned long long>(clrUavSkip));

#if defined(__ID3D12DeviceRemovedExtendedData_INTERFACE_DEFINED__)
    {
        TrapTextBuffer dredBuf{buf, sizeof(buf), pos};
        SafeAppendTrapDredSummary(effectiveDev, &dredBuf);
        pos = dredBuf.pos;
    }
#endif

    const UINT dumpCount = (count < 16u) ? count : 16u;
    for (UINT i = 0u; i < dumpCount; ++i) {
        void* raw = lists ? lists[i] : nullptr;
        const void* vtable = raw ? *static_cast<const void* const*>(raw) : nullptr;
        if (raw && IsScarlettCommandListVTable(vtable)) {
            const auto* list = static_cast<const ScarlettCommandList*>(raw);
            const UINT listType = list->desktop ? static_cast<UINT>(list->desktop->GetType()) : 99u;
            appendFmt(
                "  list[%u]=%p native=%p dredName=ScarlettList_%s_%p type=%u recGen=%llu gb=%u clr=%u flags=0x%X leases=%zu lastCs=%u recentOps=%u\r\n",
                i,
                static_cast<const void*>(list),
                static_cast<const void*>(list->desktop.Get()),
                CommandListTypeTag(listType),
                static_cast<const void*>(list),
                listType,
                static_cast<unsigned long long>(list->recordingGeneration),
                list->recordedGBufferDraws,
                list->recordedClearDraws,
                list->execProbeFlags,
                list->dynamicTableLeases.size(),
                list->lastPipelineWasCompute ? 1u : 0u,
                list->recentOpTotal);
            const UINT32 totalOps = list->recentOpTotal;
            const UINT32 keep = (totalOps < ScarlettCommandList::kRecentOpTraceCapacity)
                ? totalOps
                : static_cast<UINT32>(ScarlettCommandList::kRecentOpTraceCapacity);
            const UINT32 startSeq = totalOps - keep;
            for (UINT32 oi = 0u; oi < keep; ++oi) {
                const auto& op = list->recentOps[(startSeq + oi) % ScarlettCommandList::kRecentOpTraceCapacity];
                appendFmt(
                    "    op[%u] %s sha=%02x%02x%02x%02x%02x%02x%02x%02x args=(%u,%u,%u) det=0x%llX\r\n",
                    op.seq, RecentOpKindName(op.kind),
                    unsigned(op.shaPrefix[0]), unsigned(op.shaPrefix[1]),
                    unsigned(op.shaPrefix[2]), unsigned(op.shaPrefix[3]),
                    unsigned(op.shaPrefix[4]), unsigned(op.shaPrefix[5]),
                    unsigned(op.shaPrefix[6]), unsigned(op.shaPrefix[7]),
                    op.x, op.y, op.z,
                    static_cast<unsigned long long>(op.detail));
            }
        } else {
            appendFmt("  list[%u]=%p non-scarlett\r\n", i, raw);
        }
    }

    WriteDeviceRemovedTrapFile(buf, pos);
    AppendToDeviceFailFile(buf, pos);
    OutputDebugStringA(buf);
    if (pc_compat::TraceEnabled()) {
        pc_compat::Trace("%s", buf);
    }
    DumpSubmissionHistoryOnce();
    DumpDeviceRemovedForensics(effectiveDev, "execute_command_lists");
}

void LogDeviceRemovedOnce(
    ScarlettCommandQueue* self,
    const char* op,
    HRESULT opHr,
    UINT count,
    UINT64 frameToken) noexcept
{
    if (!self || !self->desktop) {
        return;
    }
    static std::atomic<bool> s_logged{false};
    if (s_logged.load(std::memory_order_acquire)) {
        return;
    }
    HRESULT reason = S_OK;
    ComPtr<ID3D12Device> dev;
    if (SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
        reason = dev->GetDeviceRemovedReason();
    }
    const bool isDeviceRemoved =
        FAILED(reason) ||
        opHr == DXGI_ERROR_DEVICE_REMOVED ||
        opHr == DXGI_ERROR_DEVICE_HUNG ||
        opHr == DXGI_ERROR_DEVICE_RESET ||
        opHr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
    if (!isDeviceRemoved) {
        return;
    }
    MarkDeviceRemovedObserved(FAILED(reason) ? reason : opHr);
    if (s_logged.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const uint64_t framesPresented = self->activePassShared
        ? static_cast<uint64_t>(self->activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed))
        : 0ull;
    const uint64_t frameCounter = self->activePassShared
        ? static_cast<uint64_t>(self->activePassShared->frameCounter.load(std::memory_order_relaxed))
        : 0ull;
    char msg[320]{};
    std::snprintf(
        msg,
        sizeof(msg),
        "[pc_compat][device_removed] op=%s hr=0x%08lX reason=0x%08lX queue=%p count=%u token=%llu frames3d=%llu presents=%llu\n",
        op ? op : "unknown",
        static_cast<DWORD>(opHr),
        static_cast<DWORD>(reason),
        static_cast<void*>(self->desktop.Get()),
        count,
        static_cast<unsigned long long>(frameToken),
        static_cast<unsigned long long>(framesPresented),
        static_cast<unsigned long long>(frameCounter));
    pc_compat::Trace("%s", msg);
    if (!pc_compat::TraceEnabled()) {
        OutputDebugStringA(msg);
    }
    if (!op || std::strcmp(op, "ExecuteCommandListsX") != 0) {
        DumpSubmissionHistoryOnce();
    }
}

} // namespace

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::QueryInterface(ScarlettCommandQueue* self, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!IsEqualIID(iid, __uuidof(ID3D12CommandQueue)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Pageable)) &&
        !IsEqualIID(iid, __uuidof(ID3D12DeviceChild)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Object)) &&
        !IsEqualIID(iid, __uuidof(IUnknown))) {
        return E_NOINTERFACE;
    }
    AddRef(self);
    *out = self;
    return S_OK;
}

ULONG STDMETHODCALLTYPE ScarlettCommandQueue::AddRef(ScarlettCommandQueue* self)
{
    return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE ScarlettCommandQueue::Release(ScarlettCommandQueue* self)
{
    const ULONG remaining = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (!remaining) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
            asyncLane->FlushQueue(self, /*eraseAfter=*/true);
        }
        HeldQueueHub::Instance().FlushQueue(self, /*eraseAfter=*/true);
        GpuValueSyncHub::Instance().PurgeQueue(self);
        delete self;
    }
    return remaining;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::GetPrivateData(
    ScarlettCommandQueue* self, REFGUID guid, UINT* pDataSize, void* pData)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->GetPrivateData(guid, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::SetPrivateData(
    ScarlettCommandQueue* self, REFGUID guid, UINT dataSize, const void* pData)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->SetPrivateData(guid, dataSize, pData);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::SetPrivateDataInterface(
    ScarlettCommandQueue* self, REFGUID guid, const IUnknown* pData)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->SetPrivateDataInterface(guid, pData);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::SetName(
    ScarlettCommandQueue* self, LPCWSTR name)
{
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->SetName(name);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::GetTimestampFrequency(ScarlettCommandQueue* self, UINT64* frequency)
{
    if (!frequency) {
        return E_POINTER;
    }
    const HRESULT hr = self->desktop->GetTimestampFrequency(frequency);
    static std::atomic<uint64_t> s_tsFreqTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_tsFreqTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett queue timestamp frequency=%llu -> 0x%08lX",
                         SUCCEEDED(hr) ? *frequency : 0ULL, static_cast<DWORD>(hr));
    }
    return hr;
}

namespace {

HRESULT SignalImmediate(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    if (!fence) {
        return E_POINTER;
    }
    HRESULT observedRemoved = S_OK;
    if (IsDeviceRemovedObserved(&observedRemoved)) {
        return observedRemoved;
    }
    const auto native = pc_compat::ScarlettFence::NativeReference(fence);
    const HRESULT hr = native.Get() != fence ? self->submission.SignalExternalFence(native.Get(), value)
        : self->submission.WithActiveQueue([fence, value](ID3D12CommandQueue* queue) {
            return queue->Signal(fence, value);
        });
    if (FAILED(hr)) {
        LogDeviceRemovedOnce(self, "Signal", hr, 1u, value);
    }
    static std::atomic<uint64_t> s_signalTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_signalTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett queue signal value=%llu -> 0x%08lX",
                         value, static_cast<DWORD>(hr));
    }
    return hr;
}

HRESULT WaitImmediate(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    HRESULT observedRemoved = S_OK;
    if (IsDeviceRemovedObserved(&observedRemoved)) {
        return observedRemoved;
    }
    const auto native = pc_compat::ScarlettFence::NativeReference(fence);
    return self->submission.WaitExternalFence(native.Get(), value);
}

HRESULT SignalSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    if (!fence) {
        return E_POINTER;
    }
    if (TranslatedOnlyModeEnabled() && HeldQueueHub::Instance().HasAnyHeld()) {
        HeldQueueOp op{};
        op.kind = HeldQueueOp::Kind::Signal;
        op.fence = fence;
        op.fenceValue = value;
        if (HeldQueueHub::Instance().TryEnqueueIfQueueHeldOrDraining(self, std::move(op))) {
            return S_OK;
        }
    }
    return SignalImmediate(self, fence, value);
}

HRESULT WaitSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    if (TranslatedOnlyModeEnabled() && fence && HeldQueueHub::Instance().HasAnyHeld()) {
        HeldQueueOp op{};
        op.kind = HeldQueueOp::Kind::Wait;
        op.fence = fence;
        op.fenceValue = value;
        if (HeldQueueHub::Instance().TryEnqueueIfQueueHeldOrDraining(self, std::move(op))) {
            return S_OK;
        }
    }
    return WaitImmediate(self, fence, value);
}

} // namespace

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::Signal(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    if (!fence) {
        return E_POINTER;
    }
    if (self && !OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            HRESULT observedRemoved = S_OK;
            if (IsDeviceRemovedObserved(&observedRemoved)) {
                return observedRemoved;
            }
            if (asyncLane->TryEnqueueFenceOpIfQueueActive(
                    OrderedAsyncOp::Kind::Signal, self, fence, value)) {
                return S_OK;
            }
        }
    }
    return SignalSynchronousDispatch(self, fence, value);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::Wait(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    if (self && fence && !OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            HRESULT observedRemoved = S_OK;
            if (IsDeviceRemovedObserved(&observedRemoved)) {
                return observedRemoved;
            }
            if (asyncLane->TryEnqueueFenceOpIfQueueActive(
                    OrderedAsyncOp::Kind::Wait, self, fence, value)) {
                return S_OK;
            }
        }
    }
    return WaitSynchronousDispatch(self, fence, value);
}

namespace {

template <typename SharedT>
D3D12_RESOURCE_STATES ResolvePresentPlaneInitialState(
    ID3D12Resource* titlePlaneRes,
    const SharedT* shared) noexcept
{
    if (!titlePlaneRes) {
        return D3D12_RESOURCE_STATE_COMMON;
    }
    ID3D12Resource* const nativeRes = pc_compat::ScarlettResource::Unwrap(titlePlaneRes);
    if (!nativeRes) {
        return D3D12_RESOURCE_STATE_COMMON;
    }
    if (shared != nullptr) {
        if constexpr (requires { shared->QueryTrackedResourceState(nativeRes); }) {
            return shared->QueryTrackedResourceState(nativeRes);
        } else if constexpr (requires { shared->LookupResourceState(nativeRes); }) {
            return shared->LookupResourceState(nativeRes);
        } else {
            (void)shared;
        }
    }
    // kScarlettClearRestoreCommon textures rest in COMMON and Scarlett present
    // planes transition to PRESENT (0 == D3D12_RESOURCE_STATE_COMMON) before PresentX.
    return D3D12_RESOURCE_STATE_COMMON;
}

} // namespace

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::PresentX(ScarlettCommandQueue* self, UINT count,
                                                         const pc_compat::ScarlettPresentPlane* planes, const void*)
{
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::Present);
        }
    }
    HRESULT observedRemoved = S_OK;
    if (IsDeviceRemovedObserved(&observedRemoved)) {
        if (TranslatedOnlyModeEnabled() && HeldQueueHub::Instance().HasAnyHeld()) {
            HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/true);
        }
        LogDeviceRemovedOnce(self, "PresentX", observedRemoved, count, 0ull);
        return observedRemoved;
    }
    if (TranslatedOnlyModeEnabled() && HeldQueueHub::Instance().HasAnyHeld()) {
        HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/true);
    }
    EnsureDirectStorageWriteNotifyHooked();
    if (self->activePassShared) {
        self->activePassShared->frameCounter.fetch_add(1u, std::memory_order_relaxed);
    }
    static std::atomic<uint64_t> s_presentTrace{0};
    const bool logPresent = pc_compat::ShouldSampleHotTrace(s_presentTrace);
    if (logPresent) {
        pc_compat::Trace("[pc_compat] Scarlett PresentX planes=%u resources=%u",
                         count, count && planes ? planes->resourceCount : 0u);
        if (TranslatedOnlyModeEnabled() && count == 1u && planes &&
            planes->resourceCount == 1u && planes->resources && planes->resources[0]) {
            if (auto* source = pc_compat::ScarlettResource::Unwrap(planes->resources[0])) {
                const auto desc = source->GetDesc();
                pc_compat::Trace("[pc_compat][translated-present-source] res=%p extent=%llux%u fmt=%u",
                    static_cast<const void*>(source), static_cast<unsigned long long>(desc.Width),
                    desc.Height, static_cast<UINT>(desc.Format));
            }
        }
    }
    const bool tracePerf = pc_compat::TraceEnabled();
    const bool timePresent = tracePerf || Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
    LARGE_INTEGER presentStart{};
    LARGE_INTEGER presentEnd{};
    const HRESULT hr = self->submission.WithActiveQueue([&](ID3D12CommandQueue* queue) -> HRESULT {
        if (count && !self->cachedDxgiFactory) {
            const auto& runtime = Runtime();
            if (!runtime.createDxgiFactory2) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            ComPtr<IDXGIFactory2> factory;
            const HRESULT status = runtime.createDxgiFactory2(0, IID_PPV_ARGS(factory.GetAddressOf()));
            if (FAILED(status)) {
                return status;
            }
            self->cachedDxgiFactory = std::move(factory);
        }
        if (timePresent) {
            QueryPerformanceCounter(&presentStart);
        }
        if (const auto* hudShared = self->activePassShared.get()) {
            const uint64_t gbCnt = hudShared->gbufferGeometryDrawsThisFrame.load(std::memory_order_relaxed);
            const uint64_t uiCnt = hudShared->uiDrawsThisFrame.load(std::memory_order_relaxed);
            const uint64_t trDraws = hudShared->translatedDrawsThisFrame.load(std::memory_order_relaxed);
            const uint64_t trMesh = hudShared->translatedMeshDrawsThisFrame.load(std::memory_order_relaxed);
            const uint64_t tr3d = hudShared->translated3dDrawsThisFrame.load(std::memory_order_relaxed);
            const uint64_t fIdx = hudShared->frameIndex.load(std::memory_order_relaxed) + 1ull;
            const bool translatedOnly = TranslatedOnlyModeEnabled();
            const uint64_t hudGbCnt = translatedOnly ? trMesh : (gbCnt + trMesh);
            const uint64_t hudUiCnt = translatedOnly
                ? (trDraws >= tr3d ? (trDraws - tr3d) : uiCnt)
                : uiCnt;
            const uint64_t hudTotCnt = translatedOnly ? trDraws : (gbCnt + uiCnt + trDraws);
            const bool is3dMode =
                (trMesh > 0ull) || (tr3d >= 8ull) || (gbCnt > 0ull) ||
                hudShared->deferredPassThisFrame.load(std::memory_order_relaxed);
            pc_compat::PresenterTelemetryInput panelTel{};
            panelTel.gbDraws = static_cast<uint32_t>(hudGbCnt > UINT32_MAX ? UINT32_MAX : hudGbCnt);
            panelTel.uiDraws = static_cast<uint32_t>(hudUiCnt > UINT32_MAX ? UINT32_MAX : hudUiCnt);
            panelTel.totalDraws = static_cast<uint32_t>(hudTotCnt > UINT32_MAX ? UINT32_MAX : hudTotCnt);
            panelTel.frameIndex = fIdx;
            panelTel.is3d = is3dMode;
            const auto bufStats = pc_compat::d3d12_internal::SnapshotUmaBufferRefreshStats();
            const auto& detileStats = pc_compat::d3d12_internal::cmdlist3d::uma_internal::GlobalUmaDetileTelemetry();
            const uint64_t totalDispatches =
                pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters()
                    .recorded.load(std::memory_order_relaxed);
            static std::atomic<uint64_t> s_prevPresentDispatches{0ull};
            const uint64_t prevDispatches =
                s_prevPresentDispatches.exchange(totalDispatches, std::memory_order_relaxed);
            const uint64_t frameDispatches =
                (totalDispatches >= prevDispatches) ? (totalDispatches - prevDispatches) : 0ull;
            panelTel.dispatchCount = static_cast<uint32_t>(
                frameDispatches > UINT32_MAX ? UINT32_MAX : frameDispatches);
            panelTel.meshDispatchCount = static_cast<uint32_t>(trMesh > UINT32_MAX ? UINT32_MAX : trMesh);
            panelTel.umaBufferSyncCount = bufStats.uploadHeapSyncs + bufStats.defaultHeapSyncs;
            panelTel.umaBufferSyncBytes = bufStats.uploadHeapBytes + bufStats.defaultHeapBytes;
            panelTel.umaTextureSyncCount = detileStats.gpuHits.load(std::memory_order_relaxed) +
                detileStats.cpuFallbackSmall.load(std::memory_order_relaxed) +
                detileStats.cpuFallbackFmt.load(std::memory_order_relaxed) +
                detileStats.cpuFallbackOther.load(std::memory_order_relaxed);
            panelTel.umaCacheHits = detileStats.fastCacheHits.load(std::memory_order_relaxed) +
                detileStats.matCacheHits.load(std::memory_order_relaxed) +
                bufStats.writeWatchSkips + bufStats.memoSkips;
            panelTel.umaCacheMisses = panelTel.umaBufferSyncCount + panelTel.umaTextureSyncCount;
            ComPtr<ID3D12Resource> renderTargetRes;
            if (is3dMode && self->activePassShared) {
                renderTargetRes = self->activePassShared->SnapshotHdrSceneTarget();
                if (!renderTargetRes) {
                    ComPtr<ID3D12Resource> gb0, gb1, gb2, gbDsv;
                    DXGI_FORMAT f0{}, f1{}, f2{}, fd{};
                    self->activePassShared->SnapshotGBufferTargets(gb0, f0, gb1, f1, gb2, f2, gbDsv, fd);
                    renderTargetRes = std::move(gb0);
                }
            }
            ID3D12Resource* dimSrc = renderTargetRes.Get();
            if (!dimSrc && count >= 1u && planes &&
                planes[0].resourceCount >= 1u && planes[0].resources && planes[0].resources[0]) {
                dimSrc = pc_compat::ScarlettResource::Unwrap(planes[0].resources[0]);
            }
            if (dimSrc) {
                const D3D12_RESOURCE_DESC dimDesc = dimSrc->GetDesc();
                if (dimDesc.Width > 0ull && dimDesc.Height > 0u) {
                    panelTel.renderWidth = static_cast<uint32_t>(
                        dimDesc.Width > UINT32_MAX ? UINT32_MAX : dimDesc.Width);
                    panelTel.renderHeight = dimDesc.Height;
                }
            }
            self->presenter.SetPanelTelemetry(panelTel);
        }
        pc_compat::uma_upload::WaitPendingAsyncUploadsOnQueue(queue);
        D3D12_RESOURCE_STATES plane0InitialState = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES plane1InitialState = D3D12_RESOURCE_STATE_COMMON;
        if (planes != nullptr) {
            if (count >= 1u && planes[0].resourceCount >= 1u && planes[0].resources && planes[0].resources[0]) {
                plane0InitialState = ResolvePresentPlaneInitialState(
                    planes[0].resources[0], self->activePassShared.get());
            }
            if (count >= 2u && planes[1].resourceCount >= 1u && planes[1].resources && planes[1].resources[0]) {
                plane1InitialState = ResolvePresentPlaneInitialState(
                    planes[1].resources[0], self->activePassShared.get());
            }
        }
        const HRESULT status = self->presenter.Present(
            queue, count, planes, self->cachedDxgiFactory.Get(),
            plane0InitialState, plane1InitialState);
        pc_compat::translated_gfx::LazyGraphicsPsoMaterializer::ResetFramePsoWaitBudget();
        if (timePresent) {
            QueryPerformanceCounter(&presentEnd);
        }
        return status;
    });
    if (logPresent || FAILED(hr)) {
        pc_compat::Trace("[pc_compat] Scarlett PresentX -> 0x%08lX", static_cast<DWORD>(hr));
    }
    if (FAILED(hr)) {
        LogDeviceRemovedOnce(self, "PresentX", hr, count, 0ull);
    }
    std::shared_ptr<pc_compat::ScarlettVramBudget> budget = self->vramBudget.lock();
    if (!budget) {
        budget = LookupVramBudgetForSharedState(self->activePassShared.get());
        if (!budget) {
            budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance();
        }
        if (budget) {
            self->vramBudget = budget;
        }
    }
    LARGE_INTEGER reclaimStart{}, reclaimEnd{};
    if (SUCCEEDED(hr) && budget) {
        if (timePresent) {
            QueryPerformanceCounter(&reclaimStart);
        }
        budget->RefreshMemoryInfo(false);
        budget->TriggerReclaimIfNeeded(0ull);
        if (timePresent) {
            QueryPerformanceCounter(&reclaimEnd);
        }
    }
    double recordedPresMs = 0.0;
    double recordedReclaimMs = 0.0;
    if (timePresent && SUCCEEDED(hr)) {
        const double msPerTick = 1000.0 / static_cast<double>(QueryPerfFreqCached());
        if (presentEnd.QuadPart > presentStart.QuadPart) {
            recordedPresMs = static_cast<double>(presentEnd.QuadPart - presentStart.QuadPart) * msPerTick;
        }
        if (reclaimEnd.QuadPart > reclaimStart.QuadPart) {
            recordedReclaimMs = static_cast<double>(reclaimEnd.QuadPart - reclaimStart.QuadPart) * msPerTick;
        }
    }
    if (tracePerf && SUCCEEDED(hr)) {
        static const LONGLONG kQpcFreq = []() noexcept {
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            return freq.QuadPart > 0 ? freq.QuadPart : 1LL;
        }();
        static std::atomic<uint64_t> s_perfPresentCount{0};
        static std::atomic<LONGLONG> s_firstPresentQpc{0};
        static std::atomic<LONGLONG> s_prevPresentQpc{0};
        const LONGLONG now = presentEnd.QuadPart;
        const uint64_t frameIdx = s_perfPresentCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        LONGLONG expectedFirst = 0;
        s_firstPresentQpc.compare_exchange_strong(expectedFirst, now, std::memory_order_relaxed);
        const LONGLONG firstQpc = (expectedFirst == 0) ? now : expectedFirst;
        const LONGLONG prevQpc = s_prevPresentQpc.exchange(now, std::memory_order_relaxed);
        const auto* shared = self->activePassShared.get();
        const uint64_t gbDraws = shared
            ? shared->gbufferGeometryDrawsThisFrame.load(std::memory_order_relaxed) : 0ull;
        const uint64_t trDraws = shared
            ? shared->translatedDrawsThisFrame.load(std::memory_order_relaxed) : 0ull;
        const uint64_t trMesh = shared
            ? shared->translatedMeshDrawsThisFrame.load(std::memory_order_relaxed) : 0ull;
        const uint64_t tr3d = shared
            ? shared->translated3dDrawsThisFrame.load(std::memory_order_relaxed) : 0ull;
        const bool translatedOnly = TranslatedOnlyModeEnabled();
        const uint64_t effectiveGbDraws = translatedOnly ? trMesh : (gbDraws + trMesh);
        const bool is3dPerfFrame = (trMesh > 0ull) || (tr3d >= 8ull) || (gbDraws > 0ull) ||
            (shared && shared->deferredPassThisFrame.load(std::memory_order_relaxed));
        if (frameIdx <= 8u || (frameIdx % 30u) == 0u || (frameIdx & (frameIdx - 1u)) == 0u ||
            (is3dPerfFrame && (frameIdx % 10u) == 0u)) {
            const double msPerTick = 1000.0 / static_cast<double>(kQpcFreq);
            const double dtMs = (prevQpc > 0 && now >= prevQpc)
                ? static_cast<double>(now - prevQpc) * msPerTick : 0.0;
            const double presMs = static_cast<double>(now - presentStart.QuadPart) * msPerTick;
            const double reclaimMs = (reclaimEnd.QuadPart > reclaimStart.QuadPart)
                ? static_cast<double>(reclaimEnd.QuadPart - reclaimStart.QuadPart) * msPerTick : 0.0;
            const double avgFps = (firstQpc > 0 && now > firstQpc)
                ? static_cast<double>(frameIdx - 1u) * static_cast<double>(kQpcFreq) /
                      static_cast<double>(now - firstQpc) : 0.0;
            pc_compat::Trace("[pc_compat][perf] Present #%llu dtMs=%.1f presMs=%.2f reclaimMs=%.2f avgFps=%.1f "
                             "gbDraws=%llu trDraws=%llu trMesh=%llu tr3d=%llu",
                             static_cast<unsigned long long>(frameIdx), dtMs, presMs, reclaimMs, avgFps,
                             static_cast<unsigned long long>(effectiveGbDraws),
                             static_cast<unsigned long long>(trDraws),
                             static_cast<unsigned long long>(trMesh),
                             static_cast<unsigned long long>(tr3d));
        }
        if (budget && (frameIdx <= 4u || (frameIdx % 15u) == 0u || (frameIdx & (frameIdx - 1u)) == 0u)) {
            const auto vs = budget->GetSnapshot();
            constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
            const char* umaMode = vs.isUma ? (vs.isCacheCoherentUma ? "ccUMA" : "UMA") : "discrete";
            pc_compat::Trace("[pc_compat][vram] #%llu mode=%s L1=%.1fMB L0=%.1fMB lazy=%.1fMB srvTex=%.1fMB "
                             "dxgiLocal=%.1f/%.1fMB dxgiNonLocal=%.1f/%.1fMB targetL1=%.1fMB reclaims=%llu",
                             static_cast<unsigned long long>(frameIdx),
                             umaMode,
                             static_cast<double>(vs.liveUmaL1Bytes) * kInvMiB,
                             static_cast<double>(vs.liveUmaL0Bytes) * kInvMiB,
                             static_cast<double>(vs.liveLazyDeferredUmaBytes) * kInvMiB,
                             static_cast<double>(vs.liveSrvTexL1Bytes) * kInvMiB,
                             static_cast<double>(vs.dxgiLocalUsageBytes) * kInvMiB,
                             static_cast<double>(vs.dxgiLocalBudgetBytes) * kInvMiB,
                             static_cast<double>(vs.dxgiNonLocalUsageBytes) * kInvMiB,
                             static_cast<double>(vs.dxgiNonLocalBudgetBytes) * kInvMiB,
                             static_cast<double>(vs.targetL1Bytes) * kInvMiB,
                             static_cast<unsigned long long>(vs.reclaimTriggers));
        }
    }
    if (SUCCEEDED(hr) && count && planes && planes->resourceCount > 0 && planes->resources) {
        auto& capture = pc_compat::Scarlett3DFrameCapture::Instance();
        if (capture.IsEnabled()) {
            const auto* shared = self->activePassShared.get();
            capture.OnPresent(count, planes->resources[0],
                pc_compat::ScarlettResource::Unwrap(planes->resources[0]),
                shared ? shared->frameCounter.load(std::memory_order_relaxed) : 0u,
                shared && shared->translated3dDrawsThisFrame.load(std::memory_order_relaxed) >= 100u);
        }
    }
    if (SUCCEEDED(hr) && self->activePassShared) {
        const UINT64 gbDrawsForTelemetry =
            self->activePassShared->gbufferGeometryDrawsThisFrame.load(std::memory_order_relaxed);
        const UINT64 trMeshForTelemetry =
            self->activePassShared->translatedMeshDrawsThisFrame.load(std::memory_order_relaxed);
        const UINT64 tr3dForTelemetry =
            self->activePassShared->translated3dDrawsThisFrame.load(std::memory_order_relaxed);
        const bool had3dActivityThisFrame =
            (trMeshForTelemetry > 0u) ||
            (tr3dForTelemetry >= 8u) ||
            (gbDrawsForTelemetry > 0u) ||
            self->activePassShared->deferredPassThisFrame.load(std::memory_order_relaxed);
        const UINT64 telemetry3dDraws = TranslatedOnlyModeEnabled()
            ? (trMeshForTelemetry > 0u ? trMeshForTelemetry : tr3dForTelemetry)
            : (gbDrawsForTelemetry + trMeshForTelemetry);
        if (had3dActivityThisFrame) {
            if (Enabled(L"PC_COMPAT_D3D12_GPU_PROBE")) {
                MaybeRunScene3DGpuProbe(self, count && planes && planes->resourceCount > 0 && planes->resources
                    ? pc_compat::ScarlettResource::Unwrap(planes->resources[0]) : nullptr);
            } else {
                self->activePassShared->scene3dFramesPresented.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        RecordPresentTelemetry(
            telemetry3dDraws,
            had3dActivityThisFrame,
            recordedPresMs,
            recordedReclaimMs);
        self->activePassShared->ResetFrameCounters();
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::SuspendX(ScarlettCommandQueue* self, UINT flags)
{
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            asyncLane->FlushQueue(self, /*eraseAfter=*/false);
        }
    }
    if (TranslatedOnlyModeEnabled() && HeldQueueHub::Instance().HasAnyHeld()) {
        HeldQueueHub::Instance().FlushQueue(self, /*eraseAfter=*/false);
    }
    const HRESULT hr = self->submission.Suspend(flags);
    if (SUCCEEDED(hr)) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
            asyncLane->SetQueueSuspended(self, true);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::ResumeX(ScarlettCommandQueue* self)
{
    const HRESULT hr = self->submission.Resume();
    if (SUCCEEDED(hr)) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
            asyncLane->SetQueueSuspended(self, false);
        }
    }
    return hr;
}

// Scarlett GPU page-table / tile-mapping flush called right after XMemMapPhysicalPagesScatter
// (observed at game_scarlett_master.exe+0xF2CC7F, return value ignored by caller).
HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::FlushGpuPageTableX(
    ScarlettCommandQueue* self, UINT count, const void* ranges, UINT64 gpuBase, UINT pageCount, UINT flags) try
{
    (void)flags;
    const bool mockEnabled = ScarlettGraphicsMockEnabled();
    if (mockEnabled && count > 0u && ranges != nullptr && gpuBase != 0ull && pageCount > 0u) {
        if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
            if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
                asyncLane && asyncLane->HasPendingOrInFlight()) {
                asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::PageTable);
            }
        }
        using PfnUpdateGpuPageMappings = BOOL (WINAPI*)(
            UINT32 NumRanges,
            const void* Ranges,
            UINT64 SrcPoolBaseVa,
            UINT32 SrcPoolPageCount,
            UINT64* OutMappedPages,
            UINT64* OutUnmappedPages);

        static std::atomic<PfnUpdateGpuPageMappings> s_updateFn{nullptr};
        PfnUpdateGpuPageMappings updateFn = s_updateFn.load(std::memory_order_acquire);
        if (!updateFn) {
            if (const HMODULE xmemMod = GetModuleHandleW(L"xmem.dll")) {
                updateFn = reinterpret_cast<PfnUpdateGpuPageMappings>(
                    GetProcAddress(xmemMod, "XMemCompatUpdateGpuPageMappings"));
                if (updateFn) {
                    s_updateFn.store(updateFn, std::memory_order_release);
                }
            }
        }

        UINT64 mappedPages = 0ull;
        UINT64 unmappedPages = 0ull;
        const BOOL ok = updateFn
            ? updateFn(count, ranges, gpuBase, pageCount, &mappedPages, &unmappedPages)
            : FALSE;

        if (self && self->activePassShared && (mappedPages > 0ull || unmappedPages > 0ull)) {
            static_cast<void>(ProcessFlushGpuPageTableInvalidations(
                *self->activePassShared, count, ranges, mappedPages, unmappedPages));
        }

        static std::atomic<UINT64> s_callCount{0};
        static std::atomic<UINT64> s_failCount{0};
        static std::atomic<UINT64> s_totalMapped{0};
        static std::atomic<UINT64> s_totalUnmapped{0};
        const UINT64 totalMapped =
            s_totalMapped.fetch_add(mappedPages, std::memory_order_relaxed) + mappedPages;
        const UINT64 totalUnmapped =
            s_totalUnmapped.fetch_add(unmappedPages, std::memory_order_relaxed) + unmappedPages;
        UINT64 callNum = 0ull;
        const bool logSample = ShouldSampleTrace(s_callCount, callNum);
        UINT64 failSample = 0ull;
        const bool logFail = !ok && ShouldSampleTrace(s_failCount, failSample);
        if (logSample || logFail) {
            pc_compat::Trace("[pc_compat][gpu_pt] FlushGpuPageTableX #%llu ranges=%u gpuBase=0x%llX poolPages=%u "
                             "ok=%u mapped=%llu unmapped=%llu totalMapped=%llu totalUnmapped=%llu",
                             static_cast<unsigned long long>(callNum),
                             count,
                             static_cast<unsigned long long>(gpuBase),
                             pageCount,
                             ok ? 1u : 0u,
                             static_cast<unsigned long long>(mappedPages),
                             static_cast<unsigned long long>(unmappedPages),
                             static_cast<unsigned long long>(totalMapped),
                             static_cast<unsigned long long>(totalUnmapped));
        }
    }
    return mockEnabled ? S_OK : E_NOTIMPL;
}
catch (const std::bad_alloc&) {
    // The mappings are already applied. Drop cached UMA contents if the batch could not be built.
    static_cast<void>(pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(
        0ull, (std::numeric_limits<UINT64>::max)()));
    if (self && self->activePassShared) {
        self->activePassShared->umaUnmapEpoch.fetch_add(1u, std::memory_order_release);
        self->activePassShared->InvalidateUmaTextureRange(0ull, (std::numeric_limits<UINT64>::max)());
    }
    return S_OK;
}

namespace {

void ExecuteCommandListsImmediate(ScarlettCommandQueue* self, UINT count,
                                  void* const* lists, UINT64 frameToken, UINT flags)
{
    auto& phase = GetPhaseProfileCounters();
    const bool phaseProfileEnabled = Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
    const auto queryNowTicks = []() noexcept -> UINT64 {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart > 0 ? static_cast<UINT64>(now.QuadPart) : 0ull;
    };
    bool shouldReleaseHeldQueues = false;
    {
    const UINT64 execStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
    UINT64 trapTicks = 0ull;
    bool subphasesAccounted = false;
    struct ExecListsPhaseAccountant {
        PhaseProfileCounters& counters;
        bool enabled;
        UINT64 startTicks;
        UINT64& trapTicksRef;
        bool& subphasesAccountedRef;
        decltype(queryNowTicks)& nowFn;
        ~ExecListsPhaseAccountant() noexcept
        {
            if (!enabled) {
                return;
            }
            const UINT64 endTicks = nowFn();
            const UINT64 rawElapsed = (endTicks >= startTicks) ? (endTicks - startTicks) : 0ull;
            const UINT64 accountedElapsed = (rawElapsed >= trapTicksRef) ? (rawElapsed - trapTicksRef) : 0ull;
            if (!subphasesAccountedRef && accountedElapsed > 0ull) {
                counters.execPrepTicks.fetch_add(accountedElapsed, std::memory_order_relaxed);
            }
            counters.execListsTicks.fetch_add(accountedElapsed, std::memory_order_relaxed);
            counters.execListsCount.fetch_add(1ull, std::memory_order_relaxed);
        }
    } execAccountant{phase, phaseProfileEnabled, execStart, trapTicks, subphasesAccounted, queryNowTicks};
    HRESULT result = E_INVALIDARG;
    if (lists && count && (flags == 0 || (flags == 3 && ScarlettGraphicsMockEnabled()))) {
        result = S_OK;
        try {
            struct ExecScratch {
                struct KeepAliveDedupSlot {
                    const IUnknown* ptr = nullptr;
                    uint32_t gen = 0u;
                };
                std::vector<ID3D12CommandList*> native;
                std::vector<ScarlettCommandList*> submittedLists;
                std::vector<ScarlettCommandList*> guardedLists;
                std::vector<std::unique_lock<std::mutex>> listLocks;
                std::vector<IUnknown*> keepAlive;
                std::vector<IUnknown*> tempAppend;
                std::vector<KeepAliveDedupSlot> keepAliveDedup;
                uint32_t keepAliveDedupGen = 0u;
                size_t keepAliveDedupUsed = 0u;
                bool keepAliveDedupActive = false;
                std::vector<pc_compat::ScarlettTimestampReadback*> timestamps;
                std::vector<pc_compat::DeferredCompletionWrite64> deferredCompletionWrites;
                std::vector<pc_compat::PlacedBufferReadback> placedBufferReadbacks;
                std::vector<ScarlettRecordedValueWrite> recordedValueWrites;
                std::vector<ScarlettRecordedValueWrite> deferredWrites32;
                void BeginKeepAliveDedup()
                {
                    keepAliveDedupActive = false;
                    keepAliveDedupUsed = 0u;
                }
                void ActivateKeepAliveDedupTable()
                {
                    if (keepAliveDedup.size() < 256u) {
                        keepAliveDedup.assign(256u, KeepAliveDedupSlot{});
                        keepAliveDedupGen = 1u;
                    } else if (++keepAliveDedupGen == 0u) {
                        for (auto& s : keepAliveDedup) {
                            s.gen = 0u;
                        }
                        keepAliveDedupGen = 1u;
                    }
                    keepAliveDedupUsed = 0u;
                    keepAliveDedupActive = true;
                    const size_t mask = keepAliveDedup.size() - 1u;
                    for (IUnknown* existing : keepAlive) {
                        if (!existing) {
                            continue;
                        }
                        uintptr_t v = reinterpret_cast<uintptr_t>(existing) >> 4u;
                        v = (v ^ (v >> 30u)) * uintptr_t{0xBF58476D1CE4E5B9ull};
                        v ^= v >> 27u;
                        size_t idx = static_cast<size_t>(v) & mask;
                        while (keepAliveDedup[idx].gen == keepAliveDedupGen) {
                            idx = (idx + 1u) & mask;
                        }
                        keepAliveDedup[idx] = KeepAliveDedupSlot{existing, keepAliveDedupGen};
                        ++keepAliveDedupUsed;
                    }
                }
                void PushUniqueKeepAlive(IUnknown* ptr)
                {
                    if (!ptr) {
                        return;
                    }
                    // Small-batch inline linear scan keeps hot ExecuteCommandListsX calls within
                    // 1-2 cache lines with zero hash computation and zero hash table touches.
                    if (!keepAliveDedupActive) {
                        for (IUnknown* existing : keepAlive) {
                            if (existing == ptr) {
                                return;
                            }
                        }
                        if (keepAlive.size() < 16u) {
                            keepAlive.push_back(ptr);
                            return;
                        }
                        ActivateKeepAliveDedupTable();
                    }
                    if ((keepAliveDedupUsed + 1u) * 2u > keepAliveDedup.size()) {
                        if (keepAliveDedup.size() < (size_t{1} << 20u)) {
                            std::vector<KeepAliveDedupSlot> grown(keepAliveDedup.size() * 2u);
                            const size_t newMask = grown.size() - 1u;
                            for (const auto& s : keepAliveDedup) {
                                if (s.gen == keepAliveDedupGen) {
                                    uintptr_t v = reinterpret_cast<uintptr_t>(s.ptr) >> 4u;
                                    v = (v ^ (v >> 30u)) * uintptr_t{0xBF58476D1CE4E5B9ull};
                                    v ^= v >> 27u;
                                    size_t idx = static_cast<size_t>(v) & newMask;
                                    while (grown[idx].gen == keepAliveDedupGen) {
                                        idx = (idx + 1u) & newMask;
                                    }
                                    grown[idx] = s;
                                }
                            }
                            keepAliveDedup.swap(grown);
                        } else if (keepAliveDedupUsed + 1u >= keepAliveDedup.size()) {
                            keepAlive.push_back(ptr);
                            return;
                        }
                    }
                    const size_t mask = keepAliveDedup.size() - 1u;
                    uintptr_t v = reinterpret_cast<uintptr_t>(ptr) >> 4u;
                    v = (v ^ (v >> 30u)) * uintptr_t{0xBF58476D1CE4E5B9ull};
                    v ^= v >> 27u;
                    size_t idx = static_cast<size_t>(v) & mask;
                    while (keepAliveDedup[idx].gen == keepAliveDedupGen) {
                        if (keepAliveDedup[idx].ptr == ptr) {
                            return;
                        }
                        idx = (idx + 1u) & mask;
                    }
                    keepAliveDedup[idx] = KeepAliveDedupSlot{ptr, keepAliveDedupGen};
                    ++keepAliveDedupUsed;
                    keepAlive.push_back(ptr);
                }
                void FlushTempAppend()
                {
                    for (IUnknown* p : tempAppend) {
                        PushUniqueKeepAlive(p);
                    }
                    tempAppend.clear();
                }
                void Reset() noexcept
                {
                    auto resetVec = [](auto& v, size_t maxCap) noexcept {
                        if (v.capacity() > maxCap) {
                            std::decay_t<decltype(v)>{}.swap(v);
                        } else {
                            v.clear();
                        }
                    };
                    resetVec(native, 256u);
                    resetVec(submittedLists, 256u);
                    resetVec(listLocks, 256u);
                    resetVec(guardedLists, 256u);
                    resetVec(keepAlive, 4096u);
                    resetVec(tempAppend, 2048u);
                    if (keepAliveDedup.capacity() > 16384u) {
                        std::vector<KeepAliveDedupSlot>{}.swap(keepAliveDedup);
                        keepAliveDedupGen = 0u;
                        keepAliveDedupUsed = 0u;
                    }
                    keepAliveDedupActive = false;
                    resetVec(timestamps, 256u);
                    resetVec(deferredCompletionWrites, 512u);
                    resetVec(placedBufferReadbacks, 64u);
                    resetVec(recordedValueWrites, 256u);
                    resetVec(deferredWrites32, 128u);
                }
            };
            static thread_local ExecScratch tlExecScratch;
            struct ExecScratchGuard {
                ExecScratch& s;
                ~ExecScratchGuard() noexcept { s.Reset(); }
            } scratchGuard{tlExecScratch};
            auto& native = tlExecScratch.native;
            auto& listsToClean = tlExecScratch.submittedLists;
            auto& keepAlive = tlExecScratch.keepAlive;
            auto& tempAppend = tlExecScratch.tempAppend;
            auto& timestamps = tlExecScratch.timestamps;
            auto& deferredCompletionWrites = tlExecScratch.deferredCompletionWrites;
            auto& placedBufferReadbacks = tlExecScratch.placedBufferReadbacks;
            auto& recordedValueWrites = tlExecScratch.recordedValueWrites;
            auto& deferredWrites32 = tlExecScratch.deferredWrites32;
            native.clear();
            tlExecScratch.BeginKeepAliveDedup();
            if (native.capacity() < count) native.reserve(count);
            if (keepAlive.capacity() < count) keepAlive.reserve(count);
            ID3D12Device* queueDesktopDevice = nullptr;
            D3D12_COMMAND_LIST_TYPE queueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
            bool allListDevicesValidated = false;
            bool anyTimestamps = false;
            pc_compat::ScarlettDescriptorBridge* execDescriptors = nullptr;
            pc_compat::ScarlettUmaUploader* execUploader = nullptr;
            if (self->desktop) {
                static thread_local ID3D12CommandQueue* tlCachedQueue = nullptr;
                static thread_local ID3D12Device* tlCachedQueueDevice = nullptr;
                static thread_local D3D12_COMMAND_LIST_TYPE tlCachedQueueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
                if (tlCachedQueue == self->desktop.Get() && tlCachedQueueDevice != nullptr) {
                    queueDesktopDevice = tlCachedQueueDevice;
                    queueType = tlCachedQueueType;
                } else {
                    ComPtr<ID3D12Device> dev;
                    if (SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
                        queueDesktopDevice = dev.Get();
                        queueType = self->desktop->GetDesc().Type;
                        tlCachedQueue = self->desktop.Get();
                        tlCachedQueueDevice = queueDesktopDevice;
                        tlCachedQueueType = queueType;
                    }
                }
                allListDevicesValidated = (queueDesktopDevice != nullptr);
            }
            const bool guardListReuse = TranslatedOnlyModeEnabled() && ScarlettGraphicsMockEnabled();
            ComPtr<ID3D12Fence> currentQueueFence;
            auto& guardedLists = tlExecScratch.guardedLists;
            if (guardListReuse) {
                guardedLists.reserve(count);
                for (UINT i = 0; i < count; ++i) {
                    const void* vtable = lists[i] ? *static_cast<const void* const*>(lists[i]) : nullptr;
                    if (!IsScarlettCommandListVTable(vtable)) {
                        result = E_NOINTERFACE;
                        break;
                    }
                    guardedLists.push_back(static_cast<ScarlettCommandList*>(lists[i]));
                }
                if (SUCCEEDED(result) && guardedLists.size() > 1u) {
                    // Stable order prevents deadlocks between overlapping concurrent batches.
                    std::sort(guardedLists.begin(), guardedLists.end(), std::less<>{});
                    if (std::adjacent_find(guardedLists.begin(), guardedLists.end()) != guardedLists.end()) {
                        result = E_INVALIDARG;
                    }
                }
                if (SUCCEEDED(result)) {
                    auto& locks = tlExecScratch.listLocks;
                    locks.reserve(guardedLists.size());
                    bool anyPriorFence = false;
                    for (auto* list : guardedLists) {
                        locks.emplace_back(list->translatedSubmitMutex);
                        if (list->translatedSubmitFence) {
                            anyPriorFence = true;
                        }
                    }
                    HRESULT observedRemoved = S_OK;
                    if (IsDeviceRemovedObserved(&observedRemoved)) {
                        result = observedRemoved;
                    } else if (anyPriorFence) {
                        // Wait with a bounded device-removed-aware loop for BOTH same-queue and
                        // cross-queue reuse fences so neither WaitForSubmittedList nor
                        // ScarlettCommandSubmission::Execute can hang indefinitely on a TDR'd GPU.
                        const UINT64 reuseWaitStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                        for (auto* list : guardedLists) {
                            if (list->translatedSubmitFence && list->translatedSubmitValue > 0ull) {
                                result = WaitFenceBoundedOrDeviceRemoved(
                                    list->translatedSubmitFence.Get(),
                                    list->translatedSubmitValue,
                                    queueDesktopDevice);
                                if (FAILED(result)) {
                                    break;
                                }
                            }
                        }
                        if (phaseProfileEnabled) {
                            const UINT64 reuseWaitEnd = queryNowTicks();
                            if (reuseWaitEnd > reuseWaitStart) {
                                g_execReuseWaitTicks.fetch_add(reuseWaitEnd - reuseWaitStart, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                if (FAILED(result) && IsDeviceRemovedHResult(result)) {
                    if (!g_firstExecDeviceRemovedTrapped.exchange(true, std::memory_order_acq_rel)) {
                        const UINT64 trapStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                        const HRESULT reason = queueDesktopDevice
                            ? queueDesktopDevice->GetDeviceRemovedReason()
                            : result;
                        LogFirstExecuteDeviceRemovedTrap(
                            self, queueDesktopDevice, result, reason, count, lists, frameToken);
                        if (phaseProfileEnabled) {
                            const UINT64 trapEnd = queryNowTicks();
                            if (trapEnd >= trapStart) {
                                trapTicks += (trapEnd - trapStart);
                            }
                        }
                    }
                    PostSubmitCleanupBatch cleanupBatch{};
                    for (auto* list : guardedLists) {
                        for (auto& lease : list->dynamicTableLeases) {
                            try {
                                cleanupBatch.leases.push_back(std::move(lease));
                            } catch (...) {
                            }
                        }
                        list->dynamicTableLeases.clear();
                        list->computeRecording.ReleaseSubmittedLeases();
                    }
                    tlExecScratch.listLocks.clear();
                    if (!cleanupBatch.Empty()) {
                        if (auto* asyncCleanup = AsyncPostSubmitCleanup::Instance()) {
                            asyncCleanup->Enqueue(std::move(cleanupBatch));
                        }
                    }
                }
            }
            const bool traceListIdentity = Enabled(L"PC_COMPAT_D3D12_TRACE_LIST_IDENTITY");
            const bool execOrderTraceEnabled =
                self->activePassShared &&
                self->activePassShared->scene3dExecTraceActive.load(std::memory_order_relaxed) &&
                self->activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed) < 3u;
            for (UINT i = 0; SUCCEEDED(result) && i < count; ++i) {
                const auto vtable = lists[i] ? *static_cast<const void* const*>(lists[i]) : nullptr;
                if (traceListIdentity) {
                    pc_compat::Trace("[pc_compat] Scarlett list identity execute list=%p vtable=%p token=%llu",
                                     lists[i], vtable, frameToken);
                }
                if (!IsScarlettCommandListVTable(vtable)) {
                    result = E_NOINTERFACE;
                    break;
                }
                const auto list = static_cast<ScarlettCommandList*>(lists[i]);
                if (!execDescriptors && list->descriptors) {
                    execDescriptors = list->descriptors.get();
                }
                if (!execUploader && list->umaUploader) {
                    execUploader = list->umaUploader.get();
                }
                std::span<const std::uint32_t> packets;
                const bool validStream = list->stream.Recorded(packets);
                const bool accepted = list->closed && SUCCEEDED(list->recordingStatus) &&
                    validStream && packets.empty();
                static std::atomic<uint64_t> s_queueListValidatedTrace{0};
                const bool forceQueueListLog = !accepted || traceListIdentity;
                if (forceQueueListLog ||
                    (list->recordedClearDraws && pc_compat::ShouldSampleHotTrace(s_queueListValidatedTrace))) {
                    pc_compat::Trace("[pc_compat] Scarlett queue list %s queue=%p token=%llu flags=%u index=%u "
                        "list=%p native=%p rec=%llu clearDraws=%u closed=%u status=0x%08lX packets=%zu",
                        accepted ? "validated" : "rejected", self->desktop.Get(), frameToken, flags, i,
                        list, list->desktop.Get(), list->recordingGeneration, list->recordedClearDraws,
                        list->closed ? 1u : 0u, static_cast<DWORD>(list->recordingStatus), packets.size());
                }
                if (!accepted) {
                    result = DXGI_ERROR_INVALID_CALL;
                    break;
                }
                if (queueDesktopDevice != nullptr &&
                    list->cachedDesktopDevice.Get() != nullptr &&
                    list->cachedDesktopDevice.Get() != queueDesktopDevice) {
                    result = E_INVALIDARG;
                    break;
                }
                if (list->cachedDesktopDevice.Get() != queueDesktopDevice) {
                    allListDevicesValidated = false;
                }
                if (!anyTimestamps && list->timestamps.HasTimestamps()) {
                    anyTimestamps = true;
                    // Preserve the native-list index for timestamps that first appear mid-batch.
                    timestamps.resize(native.size(), nullptr);
                }
                if (self->activePassShared && (list->execProbeFlags & (1u << 3u)) != 0u) {
                    self->activePassShared->MarkDeferredPassThisFrame();
                }
                if (execOrderTraceEnabled) {
                    const UINT ef = list->execProbeFlags |
                                    (list->recordedActiveBlitDraws ? (1u << 7u) : 0u) |
                                    (list->recordedActiveUiDraws ? (1u << 8u) : 0u) |
                                    (list->recordedClearDraws ? (1u << 9u) : 0u);
                    if (ef != 0u) {
                        pc_compat::Trace("[pc_compat][exec_order] tok=%llu idx=%u/%u list=%p flags=0x%X(%s%s%s%s%s%s%s%s%s%s) gb=%u dsvClr=%.2f clrDsv=%p clrRt=%p",
                                         static_cast<unsigned long long>(frameToken), i, count, list, ef,
                                         (ef & (1u << 0u)) ? "clrRtv," : "",
                                         (ef & (1u << 1u)) ? "clrDsv," : "",
                                         (ef & (1u << 2u)) ? "GB," : "",
                                         (ef & (1u << 3u)) ? "DEF," : "",
                                         (ef & (1u << 4u)) ? "SKY," : "",
                                         (ef & (1u << 5u)) ? "TM," : "",
                                         (ef & (1u << 6u)) ? "UP," : "",
                                         (ef & (1u << 7u)) ? "P5," : "",
                                         (ef & (1u << 8u)) ? "UI," : "",
                                         (ef & (1u << 9u)) ? "clrDraw," : "",
                                         list->recordedGBufferDraws, list->execProbeDsvClear,
                                         list->execProbeClearDsvRes, list->execProbeClearRtvRes);
                    }
                }
                native.push_back(list->desktop.Get());
                const auto& vertexStaging = list->vertexBufferStaging;
                if (list->poolView &&
                    (!list->transferResources.empty() || !list->indexBufferUploads.empty() ||
                     list->indexUploadCursor != 0u || list->indexUploadCapacity != 0u ||
                     !vertexStaging.uploads.empty() || !vertexStaging.regions.empty() ||
                     !vertexStaging.activeMappedChunks.empty() || vertexStaging.uploadCursor != 0u ||
                     vertexStaging.uploadCapacity != 0u || vertexStaging.pendingVbValidMask != 0u ||
                     vertexStaging.HasPendingIaChanges() || vertexStaging.hasPendingIb ||
                     !list->frameMarkerUploads.empty() || !list->clearResources.empty())) {
                    listsToClean.push_back(list);
                }
                if (anyTimestamps) {
                    timestamps.push_back(&list->timestamps);
                }
                tlExecScratch.PushUniqueKeepAlive(list->allocator.Get());
                if (list->hasFrameWrites) {
                    const auto shared = list->frameWrites.SubmissionObjects();
                    for (IUnknown* obj : shared) {
                        tlExecScratch.PushUniqueKeepAlive(obj);
                    }
                }
                for (const auto& upload : list->frameMarkerUploads) {
                    tlExecScratch.PushUniqueKeepAlive(upload.Get());
                }
                for (const auto& upload : list->indexBufferUploads) {
                    tlExecScratch.PushUniqueKeepAlive(upload.Get());
                }
                for (const auto& res : list->transferResources) {
                    tlExecScratch.PushUniqueKeepAlive(res.Get());
                }
                list->vertexBufferStaging.AppendSubmissionObjects(tempAppend);
                for (const auto& heap : list->boundDescriptorHeaps) {
                    if (heap) {
                        tlExecScratch.PushUniqueKeepAlive(heap.Get());
                    }
                }
                for (const auto& resource : list->clearResources) {
                    tlExecScratch.PushUniqueKeepAlive(resource.Get());
                }
                for (const auto& lease : list->dynamicTableLeases) {
                    if (lease) {
                        tlExecScratch.PushUniqueKeepAlive(lease.Get());
                    }
                }
                list->graphicsRecording.AppendSubmissionObjects(tempAppend);
                list->computeRecording.AppendSubmissionObjects(tempAppend);
                binding_detail::AppendFastComputeSubmissionObjects(list, tempAppend);
                if (!tempAppend.empty()) {
                    tlExecScratch.FlushTempAppend();
                }
                for (const auto& readback : RecordedPlacedBufferReadbacks(list)) {
                    placedBufferReadbacks.push_back(readback);
                    tlExecScratch.PushUniqueKeepAlive(readback.source.Get());
                    tlExecScratch.PushUniqueKeepAlive(readback.destination.Get());
                    tlExecScratch.PushUniqueKeepAlive(readback.readback.Get());
                    if (readback.scratch) {
                        tlExecScratch.PushUniqueKeepAlive(readback.scratch.Get());
                    }
                }
                if (!list->deferredCompletionWrites.empty()) {
                    deferredCompletionWrites.reserve(
                        deferredCompletionWrites.size() + list->deferredCompletionWrites.size());
                    for (const auto& [addr, val] : list->deferredCompletionWrites) {
                        deferredCompletionWrites.push_back(pc_compat::DeferredCompletionWrite64{addr, val});
                    }
                }
                if (TranslatedOnlyModeEnabled()) {
                    const size_t beforeWrites = recordedValueWrites.size();
                    CopyCmdListRecordedValueWrites(list, recordedValueWrites);
                    for (size_t wi = beforeWrites; wi < recordedValueWrites.size(); ++wi) {
                        if (recordedValueWrites[wi].needsDeferredPublish && !recordedValueWrites[wi].is64Bit) {
                            deferredWrites32.push_back(recordedValueWrites[wi]);
                        }
                    }
                }
            }
            if (SUCCEEDED(result)) {
                const double msPerTick = phaseProfileEnabled
                    ? (1000.0 / static_cast<double>(QueryPerfFreqCached()))
                    : 0.0;
                UINT64 mirrorSyncTicks = 0ull;
                UINT64 asyncWaitTicks = 0ull;
                double mirrorElapsedMs = 0.0;
                double asyncWaitElapsedMs = 0.0;
                UINT syncedBindlessSlots = 0u;
                UINT usedFallbackSlots = 0u;
                if (TranslatedOnlyModeEnabled() && execDescriptors && execDescriptors->CpuCopyMirrorEnabled()) {
                    const auto queryWwFn = &BindlessWriteWatchAdapter::QueryWriteWatchCallback;
                    const auto hasWwFn = &BindlessWriteWatchAdapter::HasWriteWatchCallback;
                    static std::atomic<UINT64> s_lastFallbackPresent{UINT64_MAX};
                    static std::atomic<UINT64> s_lastFallbackScanMs{0ull};
                    static std::atomic<UINT64> s_last3dActiveMs{0ull};
                    static std::atomic<uint32_t> s_emptyScanStreak{0u};
                    static std::atomic<uint32_t> s_deferredCooldownScans{0u};
                    static std::atomic<UINT64> s_slowScanExtraBackoffMs{0ull};
                    const UINT64 curPresent = self->activePassShared
                        ? static_cast<UINT64>(self->activePassShared->frameCounter.load(std::memory_order_relaxed))
                        : frameToken;
                    const UINT64 nowMs = ::GetTickCount64();
                    bool is3dNow = false;
                    if (const auto* shared = self->activePassShared.get()) {
                        is3dNow =
                            (shared->translatedMeshDrawsThisFrame.load(std::memory_order_relaxed) > 0ull) ||
                            (shared->translated3dDrawsThisFrame.load(std::memory_order_relaxed) >= 8ull) ||
                            (shared->gbufferGeometryDrawsThisFrame.load(std::memory_order_relaxed) > 0ull) ||
                            shared->deferredPassThisFrame.load(std::memory_order_relaxed);
                    }
                    if (is3dNow) {
                        s_last3dActiveMs.store(nowMs, std::memory_order_relaxed);
                    }
                    const UINT64 last3dMs = s_last3dActiveMs.load(std::memory_order_relaxed);
                    const bool is3dSessionActive =
                        is3dNow || (last3dMs != 0ull && nowMs >= last3dMs && (nowMs - last3dMs) <= 2000ull);

                    UINT fallbackSlots = 0u;
                    if (s_lastFallbackPresent.load(std::memory_order_relaxed) != curPresent) {
                        const uint32_t streak = s_emptyScanStreak.load(std::memory_order_relaxed);
                        const UINT64 slowBackoff = s_slowScanExtraBackoffMs.load(std::memory_order_relaxed);
                        UINT64 minIntervalMs = 64ull;
                        UINT candidateSlots = 65536u;
                        if (!is3dSessionActive) {
                            minIntervalMs = (streak == 0u) ? 200ull
                                          : ((streak == 1u) ? 400ull
                                          : ((streak == 2u) ? 750ull : 1000ull));
                            candidateSlots = 16384u;
                        } else {
                            minIntervalMs = (streak == 0u) ? 64ull
                                          : ((streak == 1u) ? 128ull
                                          : ((streak == 2u) ? 256ull : 512ull));
                            candidateSlots = (streak >= 2u) ? 16384u : 65536u;
                        }
                        if (slowBackoff > 0ull) {
                            minIntervalMs += slowBackoff;
                        }
                        UINT64 prevMs = s_lastFallbackScanMs.load(std::memory_order_relaxed);
                        if (prevMs == 0ull || (nowMs >= prevMs && (nowMs - prevMs) >= minIntervalMs)) {
                            if (s_lastFallbackScanMs.compare_exchange_strong(
                                    prevMs, nowMs,
                                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                                s_lastFallbackPresent.store(curPresent, std::memory_order_relaxed);
                                fallbackSlots = candidateSlots;
                            }
                        }
                    }
                    usedFallbackSlots = fallbackSlots;
                    const bool needBindlessSync =
                        (fallbackSlots > 0u) ||
                        (execDescriptors->GetCpuMirrorStats().writeWatchActive != 0ull);
                    if (needBindlessSync) {
                        bool allowDeferredUmaTex = is3dSessionActive;
                        if (fallbackSlots > 0u) {
                            if (allowDeferredUmaTex) {
                                uint32_t cooldown = s_deferredCooldownScans.load(std::memory_order_relaxed);
                                while (cooldown > 0u) {
                                    if (s_deferredCooldownScans.compare_exchange_weak(
                                            cooldown, cooldown - 1u,
                                            std::memory_order_acq_rel, std::memory_order_relaxed)) {
                                        allowDeferredUmaTex = false;
                                        break;
                                    }
                                }
                            }
                            if (allowDeferredUmaTex) {
                                std::shared_ptr<pc_compat::ScarlettVramBudget> budget = self->vramBudget.lock();
                                if (!budget) {
                                    budget = LookupVramBudgetForSharedState(self->activePassShared.get());
                                    if (!budget) {
                                        budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance();
                                    }
                                    if (budget) {
                                        self->vramBudget = budget;
                                    }
                                }
                                if (budget && budget->IsSrvCacheUnderPressure()) {
                                    allowDeferredUmaTex = false;
                                }
                            }
                        }
                        const UINT64 mirrorStart = phaseProfileEnabled ? queryNowTicks() : ::GetTickCount64();
                        syncedBindlessSlots = execDescriptors->SyncPlacedMirroredHeaps(
                            queryWwFn, hasWwFn, fallbackSlots, allowDeferredUmaTex);
                        const UINT64 mirrorEnd = phaseProfileEnabled ? queryNowTicks() : ::GetTickCount64();
                        if (mirrorEnd >= mirrorStart) {
                            if (phaseProfileEnabled) {
                                mirrorSyncTicks = mirrorEnd - mirrorStart;
                                mirrorElapsedMs = static_cast<double>(mirrorSyncTicks) * msPerTick;
                            } else {
                                mirrorElapsedMs = static_cast<double>(mirrorEnd - mirrorStart);
                            }
                        }
                        if (fallbackSlots > 0u) {
                            if (syncedBindlessSlots == 0u) {
                                uint32_t prevStreak = s_emptyScanStreak.load(std::memory_order_relaxed);
                                if (prevStreak < 8u) {
                                    s_emptyScanStreak.compare_exchange_weak(
                                        prevStreak, prevStreak + 1u,
                                        std::memory_order_relaxed, std::memory_order_relaxed);
                                }
                            } else if (syncedBindlessSlots >= 16u) {
                                s_emptyScanStreak.store(0u, std::memory_order_relaxed);
                            } else {
                                uint32_t prevStreak = s_emptyScanStreak.load(std::memory_order_relaxed);
                                if (prevStreak > 1u) {
                                    s_emptyScanStreak.compare_exchange_weak(
                                        prevStreak, prevStreak - 1u,
                                        std::memory_order_relaxed, std::memory_order_relaxed);
                                }
                            }
                            if (mirrorElapsedMs >= 3.0) {
                                UINT64 nextBackoff = (std::min)(
                                    UINT64{256ull},
                                    s_slowScanExtraBackoffMs.load(std::memory_order_relaxed) + 64ull);
                                s_slowScanExtraBackoffMs.store(nextBackoff, std::memory_order_relaxed);
                            } else if (mirrorElapsedMs < 1.5) {
                                UINT64 curBackoff = s_slowScanExtraBackoffMs.load(std::memory_order_relaxed);
                                if (curBackoff > 0ull) {
                                    s_slowScanExtraBackoffMs.store(
                                        curBackoff >= 32ull ? (curBackoff - 32ull) : 0ull,
                                        std::memory_order_relaxed);
                                }
                            }
                            if (allowDeferredUmaTex && mirrorElapsedMs >= 3.0) {
                                s_deferredCooldownScans.store(4u, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                const auto& asyncReg = pc_compat::uma_upload_detail::AsyncImmediateUploaderRegistry::Instance();
                const uint32_t asyncActiveCount = asyncReg.activeCount.load(std::memory_order_acquire);
                if (asyncActiveCount != 0u) {
                    bool needAsyncWait = true;
                    UINT64 curUploadTag = 0ull;
                    struct QueueUploadSyncSlot {
                        std::atomic<uintptr_t> queuePtr{0u};
                        std::atomic<UINT64> syncedTag{UINT64_MAX};
                    };
                    static std::array<QueueUploadSyncSlot, 8u> s_queueUploadSyncCache{};
                    QueueUploadSyncSlot* matchedSyncSlot = nullptr;
                    ID3D12CommandQueue* const rawQueue = self->desktop.Get();
                    if (asyncActiveCount == 1u && execUploader != nullptr && rawQueue != nullptr &&
                        asyncReg.fastSingleUploader.load(std::memory_order_acquire) == execUploader) {
                        const auto uStats = execUploader->SnapshotStats();
                        const UINT64 uploadEpoch = uStats.texturesUploaded + uStats.buffersUploaded +
                            pc_compat::uma_upload::GetGlobalAsyncCopyQueueSubmittedCount();
                        curUploadTag = uploadEpoch ^
                            (static_cast<UINT64>(reinterpret_cast<uintptr_t>(execUploader)) * 0x9E3779B185EBCA87ull);
                        if (curUploadTag == UINT64_MAX) {
                            curUploadTag = UINT64_MAX - 1ull;
                        }
                        const uintptr_t qKey = reinterpret_cast<uintptr_t>(rawQueue);
                        for (auto& slot : s_queueUploadSyncCache) {
                            uintptr_t existing = slot.queuePtr.load(std::memory_order_acquire);
                            if (existing == qKey) {
                                matchedSyncSlot = &slot;
                                break;
                            }
                            if (existing == 0u &&
                                slot.queuePtr.compare_exchange_strong(
                                    existing, qKey, std::memory_order_acq_rel, std::memory_order_acquire)) {
                                matchedSyncSlot = &slot;
                                break;
                            }
                        }
                        if (matchedSyncSlot != nullptr &&
                            matchedSyncSlot->syncedTag.load(std::memory_order_acquire) == curUploadTag) {
                            needAsyncWait = false;
                        }
                    }
                    if (needAsyncWait) {
                        const UINT64 waitStart = phaseProfileEnabled ? queryNowTicks() : ::GetTickCount64();
                        static_cast<void>(self->submission.WithActiveQueue(
                            [](ID3D12CommandQueue* q) noexcept -> HRESULT {
                                pc_compat::uma_upload::WaitPendingAsyncUploadsOnQueue(q);
                                return S_OK;
                            }));
                        if (matchedSyncSlot != nullptr) {
                            matchedSyncSlot->syncedTag.store(curUploadTag, std::memory_order_release);
                        }
                        const UINT64 waitEnd = phaseProfileEnabled ? queryNowTicks() : ::GetTickCount64();
                        if (waitEnd >= waitStart) {
                            if (phaseProfileEnabled) {
                                asyncWaitTicks = waitEnd - waitStart;
                                asyncWaitElapsedMs = static_cast<double>(asyncWaitTicks) * msPerTick;
                            } else {
                                asyncWaitElapsedMs = static_cast<double>(waitEnd - waitStart);
                            }
                        }
                    }
                }
                if (phaseProfileEnabled) {
                    if (mirrorSyncTicks != 0ull) {
                        g_execMirrorSyncTicks.fetch_add(mirrorSyncTicks, std::memory_order_relaxed);
                    }
                    if (asyncWaitTicks != 0ull) {
                        g_execUploadSyncTicks.fetch_add(asyncWaitTicks, std::memory_order_relaxed);
                    }
                }
                if (mirrorElapsedMs >= 50.0 || asyncWaitElapsedMs >= 50.0) {
                    static std::atomic<uint64_t> s_slowPrepTrace{0u};
                    if (pc_compat::ShouldSampleHotTrace(s_slowPrepTrace, true)) {
                        pc_compat::Trace(
                            "[pc_compat][exec_slow_prep] mirrorMs=%.2f asyncWaitMs=%.2f fallbackSlots=%u "
                            "synced=%u count=%u token=%llu",
                            mirrorElapsedMs,
                            asyncWaitElapsedMs,
                            usedFallbackSlots,
                            syncedBindlessSlots,
                            count,
                            static_cast<unsigned long long>(frameToken));
                    }
                }
                pc_compat::SubmissionTimings subTimings{};
                pc_compat::SubmissionTimings* const subTimingsPtr =
                    phaseProfileEnabled ? &subTimings : nullptr;
                const bool hasDeferredWrites = !deferredCompletionWrites.empty();
                const bool hasDeferredWrites32 = !deferredWrites32.empty();
                const bool hasPlacedReadbacks = !placedBufferReadbacks.empty();
                const bool hasAsyncCompletionWork = hasDeferredWrites || hasDeferredWrites32 || hasPlacedReadbacks;
                const UINT deferredWriteCount = static_cast<UINT>(deferredCompletionWrites.size());
                const UINT64 firstDeferredAddr = hasDeferredWrites ? deferredCompletionWrites.front().address : 0ull;
                const UINT64 firstDeferredVal = hasDeferredWrites ? deferredCompletionWrites.front().value : 0ull;
                pc_compat::DeferredCompletionOptions completionOpts{};
                if (hasAsyncCompletionWork) {
                    if (hasDeferredWrites) {
                        completionOpts.writes = deferredCompletionWrites;
                        completionOpts.publishWrite = &TryPublishDeferredCompletionQword;
                    }
                    if (hasPlacedReadbacks || hasDeferredWrites32) {
                        // Publish placed-buffer readback bytes on GPU completion BEFORE
                        // any deferred completion marker in the same batch and BEFORE
                        // keepAlive COM references are released.
                        std::vector<pc_compat::PlacedBufferReadback> readbacksToPublish;
                        readbacksToPublish.swap(placedBufferReadbacks);
                        std::vector<ScarlettRecordedValueWrite> writes32ToPublish;
                        writes32ToPublish.swap(deferredWrites32);
                        completionOpts.onGpuComplete = pc_compat::CompletionCallback::Create(
                            [readbacks = std::move(readbacksToPublish),
                             writes32 = std::move(writes32ToPublish)](HRESULT status) noexcept {
                                if (FAILED(status)) {
                                    return;
                                }
                                for (const auto& readback : readbacks) {
                                    const HRESULT publishHr = readback.Publish();
                                    static std::atomic<uint64_t> s_placedFootprintReadbackTrace{0};
                                    if (pc_compat::ShouldSampleHotTrace(s_placedFootprintReadbackTrace, FAILED(publishHr))) {
                                        pc_compat::Trace(
                                            "[pc_compat] Scarlett placed-buffer readback width=%u height=%u "
                                            "rowBytes=%u titlePitch=%u offset=0x%llX -> 0x%08lX",
                                            readback.hostFootprint.Footprint.Width, readback.hostFootprint.Footprint.Height,
                                            readback.rowBytes, readback.titlePitch,
                                            static_cast<unsigned long long>(readback.destinationOffset),
                                            static_cast<DWORD>(publishHr));
                                    }
                                }
                                for (const auto& w32 : writes32) {
                                    static_cast<void>(TryPublishDeferredCompletionDword(
                                        w32.resolvedAddress, static_cast<UINT32>(w32.value)));
                                }
                                MemoryBarrier();
                            });
                    }
                    completionOpts.waitForCpuVisibility =
                        Enabled(L"PC_COMPAT_D3D12_SYNC_DEFERRED_COMPLETION");
                }
                if (queueType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                    RecordQueueSubmissionImpl<
                        kDirectSubmitHistoryCapacity, kDirectSubmitHistoryMaxLists, kDirectSubmitHistoryMaxOps>(
                        self, queueType, count, lists, frameToken, flags);
                } else if (queueType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
                    RecordQueueSubmissionImpl<
                        kComputeSubmitHistoryCapacity, kComputeSubmitHistoryMaxLists, kComputeSubmitHistoryMaxOps>(
                        self, queueType, count, lists, frameToken, flags);
                }
                const UINT64 submitStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                const UINT64 preSubmitTicks =
                    (phaseProfileEnabled && submitStart >= execStart) ? (submitStart - execStart) : 0ull;
                const UINT64 subFenceWaitTicksBefore = phaseProfileEnabled
                    ? pc_compat::GetScarlettSubmissionWaitProfile().fenceWaitTicks.load(std::memory_order_relaxed)
                    : 0ull;
                UINT64 completionFence = 0;
                UINT64* const completionFenceOut =
                    (guardListReuse || hasAsyncCompletionWork || !recordedValueWrites.empty())
                        ? &completionFence
                        : nullptr;
                HRESULT preExecRemoved = S_OK;
                if (IsDeviceRemovedObserved(&preExecRemoved)) {
                    result = preExecRemoved;
                } else {
                    auto crossQueueGuard = CrossQueueWriteSerializer::Instance().BeginSubmit(
                        queueDesktopDevice, self, queueType);
                    if (!anyTimestamps) {
                    if (hasAsyncCompletionWork) {
                        result = self->submission.ExecuteWithCompletion(
                            static_cast<UINT>(native.size()),
                            native.data(),
                            std::move(completionOpts),
                            completionFenceOut,
                            keepAlive,
                            allListDevicesValidated,
                            /*keepAliveAlreadyDeduplicated=*/true,
                            subTimingsPtr);
                    } else {
                        result = self->submission.Execute(
                            static_cast<UINT>(native.size()),
                            native.data(),
                            completionFenceOut,
                            keepAlive,
                            allListDevicesValidated,
                            /*keepAliveAlreadyDeduplicated=*/true,
                            subTimingsPtr);
                    }
                } else {
                    result = pc_compat::ScarlettTimestampReadback::SubmitAndPublish(
                        self->submission,
                        native,
                        timestamps,
                        keepAlive,
                        ScarlettGraphicsMockEnabled(),
                        allListDevicesValidated,
                        /*keepAliveAlreadyDeduplicated=*/true,
                        subTimingsPtr,
                        completionFenceOut);
                    if (SUCCEEDED(result) && hasAsyncCompletionWork) {
                        result = self->submission.AttachDeferredCompletion(
                            completionFence,
                            std::move(completionOpts),
                            subTimingsPtr);
                    }
                }
                    crossQueueGuard.Finish(SUCCEEDED(result));
                }
                const UINT64 submitEnd = phaseProfileEnabled ? queryNowTicks() : 0ull;
                const UINT64 subFenceWaitTicksAfter = phaseProfileEnabled
                    ? pc_compat::GetScarlettSubmissionWaitProfile().fenceWaitTicks.load(std::memory_order_relaxed)
                    : 0ull;
                if (SUCCEEDED(result) && pc_compat::Scarlett3DFrameCapture::Instance().IsArmed()) {
                    for (UINT i = 0u; i < count; ++i) {
                        const auto* list = static_cast<const ScarlettCommandList*>(lists[i]);
                        pc_compat::Scarlett3DFrameCapture::Instance().OnSubmit(
                            self->desktop.Get(), list, list->recordingGeneration);
                    }
                }
                if (SUCCEEDED(result) && guardListReuse) {
                    if (!currentQueueFence) {
                        currentQueueFence = self->submission.ReferenceCompletionFence();
                    }
                    for (auto* list : guardedLists) {
                        if (list->translatedSubmitFence.Get() != currentQueueFence.Get()) {
                            list->translatedSubmitFence = currentQueueFence;
                        }
                        list->translatedSubmitValue = completionFence;
                        if (list->allocator && currentQueueFence && completionFence > 0ull) {
                            pc_compat::ScarlettCommandAllocator::TrackSubmissionFence(
                                list->allocator.Get(), currentQueueFence.Get(), completionFence);
                        }
                    }
                }
                if (SUCCEEDED(result) && !recordedValueWrites.empty() && completionFence > 0ull) {
                    if (!currentQueueFence) {
                        currentQueueFence = self->submission.ReferenceCompletionFence();
                    }
                    GpuValueSyncHub::Instance().RecordBatchWrites(
                        self, currentQueueFence.Get(), completionFence, recordedValueWrites);
                    if (HeldQueueHub::Instance().HasAnyHeld()) {
                        shouldReleaseHeldQueues = true;
                    }
                }
                static std::atomic<uint64_t> s_execRemovedCheckSeq{0ull};
                if (!g_firstExecDeviceRemovedTrapped.load(std::memory_order_relaxed)) {
                    const bool checkRemovedNow = FAILED(result) ||
                        ((s_execRemovedCheckSeq.fetch_add(1ull, std::memory_order_relaxed) & 31ull) == 0ull);
                    const HRESULT postSubmitRemoved = (checkRemovedNow && queueDesktopDevice)
                        ? queueDesktopDevice->GetDeviceRemovedReason()
                        : S_OK;
                    if (FAILED(result) || FAILED(postSubmitRemoved)) {
                        if (FAILED(postSubmitRemoved)) {
                            MarkDeviceRemovedObserved(postSubmitRemoved);
                        } else if (IsDeviceRemovedHResult(result)) {
                            MarkDeviceRemovedObserved(result);
                        }
                        if (!g_firstExecDeviceRemovedTrapped.exchange(true, std::memory_order_acq_rel)) {
                            const UINT64 trapStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                            LogFirstExecuteDeviceRemovedTrap(
                                self, queueDesktopDevice, result, postSubmitRemoved, count, lists, frameToken);
                            if (phaseProfileEnabled) {
                                const UINT64 trapEnd = queryNowTicks();
                                if (trapEnd >= trapStart) {
                                    trapTicks += (trapEnd - trapStart);
                                }
                            }
                        }
                    }
                }
                phase.execKeepAliveObjectsTotal.fetch_add(
                    static_cast<UINT64>(keepAlive.size()), std::memory_order_relaxed);
                if (SUCCEEDED(result) || IsDeviceRemovedObserved()) {
                    // SubmitAndPublish already transferred ownership of all keepAlive staging buffers
                    // into submission's fence-tracked batch. Detach transient COM vectors in O(1)
                    // while holding listLocks, unlock immediately, and offload final COM Release /
                    // DynamicTableLease teardown to the background post-submit cleanup worker so
                    // ExecuteCommandListsX never stalls on synchronous destructor storms.
                    PostSubmitCleanupBatch cleanupBatch{};
                    const auto moveResourcesOut = [&](std::vector<ComPtr<ID3D12Resource>>& vec) noexcept {
                        if (vec.empty()) {
                            return;
                        }
                        if (cleanupBatch.resources.empty()) {
                            cleanupBatch.resources.swap(vec);
                            return;
                        }
                        try {
                            cleanupBatch.resources.reserve(cleanupBatch.resources.size() + vec.size());
                            for (auto& item : vec) {
                                cleanupBatch.resources.push_back(std::move(item));
                            }
                        } catch (...) {
                        }
                        vec.clear();
                    };
                    const auto moveLeasesOut =
                        [&](std::vector<ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease>>& vec) noexcept {
                            if (vec.empty()) {
                                return;
                            }
                            if (cleanupBatch.leases.empty()) {
                                cleanupBatch.leases.swap(vec);
                                return;
                            }
                            try {
                                cleanupBatch.leases.reserve(cleanupBatch.leases.size() + vec.size());
                                for (auto& item : vec) {
                                    cleanupBatch.leases.push_back(std::move(item));
                                }
                            } catch (...) {
                            }
                            vec.clear();
                        };
                    for (ScarlettCommandList* submittedList : listsToClean) {
                        moveResourcesOut(submittedList->transferResources);
                        moveResourcesOut(submittedList->indexBufferUploads);
                        submittedList->indexUploadCursor = 0u;
                        submittedList->indexUploadCapacity = 0u;
                        moveResourcesOut(submittedList->vertexBufferStaging.uploads);
                        submittedList->vertexBufferStaging.Reset();
                        moveResourcesOut(submittedList->frameMarkerUploads);
                        moveResourcesOut(submittedList->clearResources);
                    }
                    // Transfer dynamic descriptor table lease ownership solely to the
                    // submission's GPU-fence keepAlive batch so slots return to dynamicPool_
                    // as soon as execution completes rather than staying pinned until Reset().
                    for (UINT i = 0u; i < count; ++i) {
                        auto* submittedList = static_cast<ScarlettCommandList*>(lists[i]);
                        moveLeasesOut(submittedList->dynamicTableLeases);
                        submittedList->computeRecording.ReleaseSubmittedLeases();
                    }
                    tlExecScratch.listLocks.clear();
                    if (!cleanupBatch.Empty()) {
                        if (auto* asyncCleanup = AsyncPostSubmitCleanup::Instance()) {
                            asyncCleanup->Enqueue(std::move(cleanupBatch));
                        }
                    }
                }
                if (SUCCEEDED(result) && hasDeferredWrites) {
                    static std::atomic<uint64_t> s_deferredCompExecTrace{0};
                    if (pc_compat::ShouldSampleHotTrace(s_deferredCompExecTrace, false)) {
                        pc_compat::Trace("[pc_compat] Scarlett ExecuteCommandListsX deferred completions scheduled "
                                         "count=%u fence=%llu firstAddr=0x%llX firstVal=%llu",
                                         deferredWriteCount,
                                         static_cast<unsigned long long>(completionFence),
                                         static_cast<unsigned long long>(firstDeferredAddr),
                                         static_cast<unsigned long long>(firstDeferredVal));
                    }
                }
                tlExecScratch.Reset();
                if (phaseProfileEnabled) {
                    const UINT64 postEnd = queryNowTicks();
                    const UINT64 submitWallTicks = (submitEnd >= submitStart) ? (submitEnd - submitStart) : 0ull;
                    const UINT64 recordedSubTicks =
                        subTimings.prepTicks +
                        subTimings.lockWaitTicks +
                        subTimings.activeStatusTicks +
                        subTimings.collectTicks +
                        subTimings.nativeExecTicks +
                        subTimings.retireHandoffTicks +
                        subTimings.signalTicks +
                        subTimings.timestampPublishTicks +
                        subTimings.deferredCompletionTicks;
                    const UINT64 submitResidualTicks =
                        (submitWallTicks > recordedSubTicks) ? (submitWallTicks - recordedSubTicks) : 0ull;
                    const UINT64 fenceWaitDelta = (subFenceWaitTicksAfter >= subFenceWaitTicksBefore)
                        ? (subFenceWaitTicksAfter - subFenceWaitTicksBefore)
                        : 0ull;
                    // Do not attribute internal GPU fence-wait stalls inside Execute() to execRetireDestroyTicks.
                    const UINT64 residualFenceWaitTicks = (std::min)(submitResidualTicks, fenceWaitDelta);
                    const UINT64 residualNonWaitTicks = submitResidualTicks - residualFenceWaitTicks;
                    const UINT64 rawPostTicks = (postEnd >= submitEnd) ? (postEnd - submitEnd) : 0ull;
                    const UINT64 postCleanupTicks =
                        (rawPostTicks >= trapTicks) ? (rawPostTicks - trapTicks) : 0ull;
                    phase.execPrepTicks.fetch_add(
                        preSubmitTicks + subTimings.prepTicks, std::memory_order_relaxed);
                    phase.execLockWaitTicks.fetch_add(
                        subTimings.lockWaitTicks, std::memory_order_relaxed);
                    phase.execActiveStatusTicks.fetch_add(
                        subTimings.activeStatusTicks, std::memory_order_relaxed);
                    phase.execCollectTicks.fetch_add(
                        subTimings.collectTicks, std::memory_order_relaxed);
                    phase.execNativeDriverTicks.fetch_add(
                        subTimings.nativeExecTicks + residualFenceWaitTicks +
                            (FAILED(result) ? residualNonWaitTicks : 0ull),
                        std::memory_order_relaxed);
                    phase.execRetireDestroyTicks.fetch_add(
                        subTimings.retireHandoffTicks + (SUCCEEDED(result) ? residualNonWaitTicks : 0ull) +
                            postCleanupTicks,
                        std::memory_order_relaxed);
                    phase.execSignalTicks.fetch_add(
                        subTimings.signalTicks, std::memory_order_relaxed);
                    phase.execTimestampPublishTicks.fetch_add(
                        subTimings.timestampPublishTicks, std::memory_order_relaxed);
                    phase.execDeferredCompletionTicks.fetch_add(
                        subTimings.deferredCompletionTicks, std::memory_order_relaxed);
                    subphasesAccounted = true;
                }
            }
        } catch (const std::bad_alloc&) {
            result = E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            result = E_OUTOFMEMORY;
        }
    }
    if (FAILED(result)) {
        phase.execListsFailedCount.fetch_add(1ull, std::memory_order_relaxed);
        const UINT64 trapStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
        LogDeviceRemovedOnce(self, "ExecuteCommandListsX", result, count, frameToken);
        if (phaseProfileEnabled) {
            const UINT64 trapEnd = queryNowTicks();
            if (trapEnd >= trapStart) {
                trapTicks += (trapEnd - trapStart);
            }
        }
    }
    static std::atomic<uint64_t> s_execTotal{0};
    static std::atomic<uint64_t> s_execTrace{0};
    const uint64_t execTotal = s_execTotal.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (pc_compat::ShouldSampleHotTrace(s_execTrace, FAILED(result))) {
        pc_compat::Trace("[pc_compat] Scarlett ExecuteCommandListsX count=%u token=%llu flags=%u total=%llu -> 0x%08lX",
                         count, frameToken, flags, static_cast<unsigned long long>(execTotal),
                         static_cast<DWORD>(result));
    }
    }
    if (shouldReleaseHeldQueues) {
        HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/false);
    }
}

bool IsWaitSatisfiedByLocalWrites(
    const ScarlettRecordedValueWait& wait,
    const std::vector<ScarlettRecordedValueWrite>& localWrites) noexcept
{
    for (size_t i = localWrites.size(); i > 0u; --i) {
        const auto& w = localWrites[i - 1u];
        if (w.resolvedAddress == wait.resolvedAddress) {
            return ValueWaitSatisfiedByValue(wait, w.value);
        }
    }
    return false;
}

void CollectExternalBatchWaits(
    UINT count,
    void* const* lists,
    std::vector<ScarlettRecordedValueWait>& outWaits) noexcept
{
    outWaits.clear();
    std::vector<ScarlettRecordedValueWrite> prefixWrites;
    std::vector<ScarlettRecordedValueWait> listWaits;
    for (UINT i = 0u; i < count; ++i) {
        const void* vtable = lists[i] ? *static_cast<const void* const*>(lists[i]) : nullptr;
        if (!IsScarlettCommandListVTable(vtable)) {
            continue;
        }
        const auto* list = static_cast<const ScarlettCommandList*>(lists[i]);
        listWaits.clear();
        CopyCmdListRecordedValueWaits(list, listWaits);
        for (const auto& w : listWaits) {
            if (!IsWaitSatisfiedByLocalWrites(w, prefixWrites)) {
                try {
                    outWaits.push_back(w);
                } catch (...) {
                }
            }
        }
        CopyCmdListRecordedValueWrites(list, prefixWrites);
    }
}

void ExecuteCommandListsSynchronousDispatch(ScarlettCommandQueue* self, UINT count,
                                            void* const* lists, UINT64 frameToken, UINT flags)
{
    if (!TranslatedOnlyModeEnabled() || !self || !lists || count == 0u ||
        !(flags == 0u || (flags == 3u && ScarlettGraphicsMockEnabled()))) {
        ExecuteCommandListsImmediate(self, count, lists, frameToken, flags);
        return;
    }
    bool anyWaits = false;
    for (UINT i = 0u; i < count; ++i) {
        const void* vtable = lists[i] ? *static_cast<const void* const*>(lists[i]) : nullptr;
        if (IsScarlettCommandListVTable(vtable) &&
            CmdListHasRecordedValueWaits(static_cast<const ScarlettCommandList*>(lists[i]))) {
            anyWaits = true;
            break;
        }
    }
    auto& hub = HeldQueueHub::Instance();
    if (!anyWaits && !hub.HasAnyHeld()) {
        ExecuteCommandListsImmediate(self, count, lists, frameToken, flags);
        return;
    }
    if (hub.HasAnyHeld()) {
        HeldQueueOp op{};
        op.kind = HeldQueueOp::Kind::Exec;
        op.frameToken = frameToken;
        op.flags = flags;
        if (anyWaits) {
            CollectExternalBatchWaits(count, lists, op.waits);
        }
        bool allValidLists = true;
        try {
            op.lists.reserve(count);
            for (UINT i = 0u; i < count; ++i) {
                const void* vtable = lists[i] ? *static_cast<const void* const*>(lists[i]) : nullptr;
                if (!IsScarlettCommandListVTable(vtable)) {
                    allValidLists = false;
                    break;
                }
                auto* list = static_cast<ScarlettCommandList*>(lists[i]);
                ScarlettCommandList::AddRef(list);
                op.lists.push_back(list);
            }
        } catch (...) {
            allValidLists = false;
        }
        if (allValidLists && hub.TryEnqueueIfQueueHeldOrDraining(self, std::move(op))) {
            return;
        }
    }
    if (!anyWaits) {
        ExecuteCommandListsImmediate(self, count, lists, frameToken, flags);
        return;
    }
    std::vector<ScarlettRecordedValueWrite> prefixWrites;
    std::vector<ScarlettRecordedValueWait> listWaits;
    std::vector<RequiredCrossQueueFenceWait> fenceWaits;
    UINT runStart = 0u;
    while (runStart < count) {
        prefixWrites.clear();
        fenceWaits.clear();
        UINT splitIdx = count;
        for (UINT i = runStart; i < count; ++i) {
            const void* vtable = lists[i] ? *static_cast<const void* const*>(lists[i]) : nullptr;
            if (!IsScarlettCommandListVTable(vtable)) {
                continue;
            }
            const auto* list = static_cast<const ScarlettCommandList*>(lists[i]);
            listWaits.clear();
            CopyCmdListRecordedValueWaits(list, listWaits);
            bool listUnmet = false;
            for (const auto& w : listWaits) {
                if (IsWaitSatisfiedByLocalWrites(w, prefixWrites)) {
                    continue;
                }
                if (!GpuValueSyncHub::Instance().TryResolveWait(self, w, fenceWaits)) {
                    listUnmet = true;
                    break;
                }
            }
            if (listUnmet) {
                splitIdx = i;
                break;
            }
            CopyCmdListRecordedValueWrites(list, prefixWrites);
        }
        if (splitIdx > runStart) {
            for (const auto& fw : fenceWaits) {
                if (fw.fence && fw.value > 0ull) {
                    static_cast<void>(self->submission.WaitExternalFence(fw.fence.Get(), fw.value));
                }
            }
            ExecuteCommandListsImmediate(self, splitIdx - runStart, lists + runStart, frameToken, flags);
            runStart = splitIdx;
            if (runStart < count) {
                // Re-check after executing prefix (which may have published writes or woken other queues).
                continue;
            }
            break;
        }
        // splitIdx == runStart: list at runStart has an unmet cross-queue wait.
        std::vector<ScarlettRecordedValueWait> suffixWaits;
        CollectExternalBatchWaits(count - runStart, lists + runStart, suffixWaits);
        hub.EnqueueHeldExec(self, count - runStart, lists + runStart, frameToken, flags, std::move(suffixWaits));
        return;
    }
}

} // namespace

namespace queue_state_detail {

OrderedAsyncSubmitTelemetry SnapshotOrderedAsyncSubmitTelemetry() noexcept
{
    if (const auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
        return asyncLane->SnapshotTelemetry();
    }
    return OrderedAsyncSubmitTelemetry{};
}

} // namespace queue_state_detail

void FlushHeldSubmissionsForCommandList(const ScarlettCommandList* list) noexcept
{
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            asyncLane->FlushForCommandList(list);
        }
    }
    HeldQueueHub::Instance().FlushForCommandList(list);
}

void STDMETHODCALLTYPE ScarlettCommandQueue::ExecuteCommandListsX(ScarlettCommandQueue* self, UINT count,
                                                                  void* const* lists, UINT64 frameToken, UINT flags)
{
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
            if (OrderedAsyncSubmitEnabled()) {
                if (asyncLane->TryEnqueueExec(self, count, lists, frameToken, flags)) {
                    return;
                }
                // Preserve strict global ordering when an ineligible/fallback batch runs inline.
                asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::Fallback);
            } else if (asyncLane->HasPendingOrInFlight()) {
                asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::Fallback);
            }
        }
    }
    ExecuteCommandListsSynchronousDispatch(self, count, lists, frameToken, flags);
}

void ScarlettCommandQueue::MaybeRunScene3DGpuProbe(ScarlettCommandQueue* self, ID3D12Resource* presentSrc) noexcept
{
    if (!self || !self->activePassShared || !self->desktop || IsDeviceRemovedObserved()) {
        return;
    }
    const uint32_t frameNum =
        self->activePassShared->scene3dFramesPresented.fetch_add(1u, std::memory_order_relaxed) + 1u;
    const bool captureSceneImages = frameNum == 45u || frameNum == 60u || frameNum == 90u;
    if (!captureSceneImages && frameNum != 1u && frameNum != 18u && frameNum != 25u &&
        frameNum != 30u && frameNum != 120u) {
        return;
    }
    auto appendProbeFile = [](const char* line) noexcept {
        if (!line || !*line) {
            return;
        }
        wchar_t telPath[1024]{};
        const DWORD tlen = GetEnvironmentVariableW(
            L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 24u));
        if (tlen == 0u || tlen >= std::size(telPath) - 24u) {
            return;
        }
        wchar_t probePath[1056]{};
        std::swprintf(probePath, std::size(probePath), L"%ls.gpu_probe.txt", telPath);
        HANDLE fh = CreateFileW(
            probePath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(fh, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
            CloseHandle(fh);
        }
    };
    ComPtr<ID3D12Device> device;
    if (FAILED(self->desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
        return;
    }
    ComPtr<ID3D12Resource> gb0, gb1, gb2, gbDsv;
    DXGI_FORMAT f0 = DXGI_FORMAT_UNKNOWN, f1 = DXGI_FORMAT_UNKNOWN, f2 = DXGI_FORMAT_UNKNOWN, fd = DXGI_FORMAT_UNKNOWN;
    self->activePassShared->SnapshotGBufferTargets(gb0, f0, gb1, f1, gb2, f2, gbDsv, fd);
    DXGI_FORMAT hdrFmt = DXGI_FORMAT_UNKNOWN, ldrFmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> hdr = self->activePassShared->SnapshotHdrSceneTarget(&hdrFmt);
    ComPtr<ID3D12Resource> ldr = self->activePassShared->SnapshotLdrTonemapTarget(&ldrFmt);
    ComPtr<ID3D12Resource> uiRt = self->activePassShared->SnapshotOffscreenTarget();
    ComPtr<ID3D12Resource> upscaleInput, upscaleOutput;
    self->activePassShared->SnapshotUpscaleProbeTargets(upscaleInput, upscaleOutput);

    auto probeOne = [&](const char* name, ID3D12Resource* res) noexcept {
        if (!res) {
            char line[160]{};
            std::snprintf(line, sizeof(line), "[pc_compat][gpu_probe] f=%u %s=null\r\n", frameNum, name);
            appendProbeFile(line);
            pc_compat::Trace("[pc_compat][gpu_probe] %s=null", name);
            return;
        }
        const D3D12_RESOURCE_DESC desc = res->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT numRows = 0u;
        UINT64 rowSize = 0u, totalBytes = 0u;
        device->GetCopyableFootprints(&desc, 0u, 1u, 0ull, &fp, &numRows, &rowSize, &totalBytes);
        if (totalBytes == 0u || numRows == 0u) {
            pc_compat::Trace("[pc_compat][gpu_probe] %s=%p (%llux%u fmt=%u) footprint_fail",
                             name, res, static_cast<unsigned long long>(desc.Width), desc.Height,
                             static_cast<UINT>(desc.Format));
            return;
        }
        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        rbHeap.CreationNodeMask = rbHeap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = totalBytes;
        rbDesc.Height = 1u;
        rbDesc.DepthOrArraySize = 1u;
        rbDesc.MipLevels = 1u;
        rbDesc.SampleDesc = {1u, 0u};
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> rb;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        ComPtr<ID3D12Fence> fence;
        if (FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rb.GetAddressOf()))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(cmd.GetAddressOf()))) ||
            FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
            pc_compat::Trace("[pc_compat][gpu_probe] %s=%p create_fail", name, res);
            return;
        }
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = rb.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = res;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = 0u;
        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition.pResource = res;
        toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmd->ResourceBarrier(1u, &toCopy);
        cmd->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        D3D12_RESOURCE_BARRIER toCommon = toCopy;
        toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        cmd->ResourceBarrier(1u, &toCommon);
        if (FAILED(cmd->Close())) {
            pc_compat::Trace("[pc_compat][gpu_probe] %s=%p close_fail", name, res);
            return;
        }
        const HRESULT execHr = self->submission.WithActiveQueue([&](ID3D12CommandQueue* q) -> HRESULT {
            pc_compat::uma_upload::WaitPendingAsyncUploadsOnQueue(q);
            ID3D12CommandList* lists[1] = {cmd.Get()};
            q->ExecuteCommandLists(1u, lists);
            HRESULT sh = q->Signal(fence.Get(), 1ull);
            if (FAILED(sh)) return sh;
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!ev) return E_OUTOFMEMORY;
            sh = fence->SetEventOnCompletion(1ull, ev);
            if (SUCCEEDED(sh)) {
                WaitForSingleObject(ev, 5000u);
            }
            CloseHandle(ev);
            return sh;
        });
        if (FAILED(execHr)) {
            pc_compat::Trace("[pc_compat][gpu_probe] %s=%p exec_fail=0x%08lX", name, res, static_cast<DWORD>(execHr));
            return;
        }
        void* mapped = nullptr;
        D3D12_RANGE rr{0u, static_cast<SIZE_T>(totalBytes)};
        if (FAILED(rb->Map(0u, &rr, &mapped)) || !mapped) {
            return;
        }
        const auto* base = static_cast<const uint8_t*>(mapped) + fp.Offset;
        const UINT w = fp.Footprint.Width;
        const UINT h = fp.Footprint.Height;
        const UINT pitch = fp.Footprint.RowPitch;
        const DXGI_FORMAT pf = fp.Footprint.Format;
        UINT64 nz = 0, nanCnt = 0, infCnt = 0, eq0 = 0, gt0 = 0, eq1 = 0, gt10 = 0, sampled = 0;
        float maxV = -1e30f, minV = 1e30f;
        double sumV = 0.0;
        float ctr[3]{}, top[3]{};
        const UINT stepY = (h >= 256u) ? 4u : 1u;
        const UINT stepX = (w >= 256u) ? 4u : 1u;
        auto readRgb = [&](UINT x, UINT y, float out[3], bool& isNan, bool& isInf) {
            isNan = false;
            isInf = false;
            const uint8_t* row = base + static_cast<SIZE_T>(y) * pitch;
            if (pf == DXGI_FORMAT_R16G16B16A16_FLOAT || pf == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
                const auto* p = reinterpret_cast<const uint16_t*>(row + static_cast<SIZE_T>(x) * 8u);
                out[0] = HalfBitsToFloat(p[0]);
                out[1] = HalfBitsToFloat(p[1]);
                out[2] = HalfBitsToFloat(p[2]);
                isNan = std::isnan(out[0]) || std::isnan(out[1]) || std::isnan(out[2]);
                isInf = std::isinf(out[0]) || std::isinf(out[1]) || std::isinf(out[2]);
            } else if (pf == DXGI_FORMAT_R10G10B10A2_UNORM || pf == DXGI_FORMAT_R10G10B10A2_TYPELESS) {
                const uint32_t v = *reinterpret_cast<const uint32_t*>(row + static_cast<SIZE_T>(x) * 4u);
                out[0] = static_cast<float>(v & 0x3FFu) / 1023.0f;
                out[1] = static_cast<float>((v >> 10u) & 0x3FFu) / 1023.0f;
                out[2] = static_cast<float>((v >> 20u) & 0x3FFu) / 1023.0f;
            } else if (pf == DXGI_FORMAT_R11G11B10_FLOAT) {
                const uint32_t v = *reinterpret_cast<const uint32_t*>(row + static_cast<SIZE_T>(x) * 4u);
                out[0] = HalfBitsToFloat(static_cast<uint16_t>((v & 0x7FFu) << 4u));
                out[1] = HalfBitsToFloat(static_cast<uint16_t>(((v >> 11u) & 0x7FFu) << 4u));
                out[2] = HalfBitsToFloat(static_cast<uint16_t>(((v >> 22u) & 0x3FFu) << 5u));
                isNan = std::isnan(out[0]) || std::isnan(out[1]) || std::isnan(out[2]);
                isInf = std::isinf(out[0]) || std::isinf(out[1]) || std::isinf(out[2]);
            } else if (pf == DXGI_FORMAT_R32_FLOAT || pf == DXGI_FORMAT_R32_TYPELESS ||
                       pf == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || pf == DXGI_FORMAT_D32_FLOAT ||
                       pf == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || pf == DXGI_FORMAT_R32G8X24_TYPELESS) {
                const float d = *reinterpret_cast<const float*>(row + static_cast<SIZE_T>(x) * 4u);
                out[0] = out[1] = out[2] = d;
                isNan = std::isnan(d);
                isInf = std::isinf(d);
            } else {
                const uint8_t* p = row + static_cast<SIZE_T>(x) * 4u;
                out[0] = static_cast<float>(p[0]) / 255.0f;
                out[1] = static_cast<float>(p[1]) / 255.0f;
                out[2] = static_cast<float>(p[2]) / 255.0f;
            }
        };
        for (UINT y = 0u; y < h; y += stepY) {
            for (UINT x = 0u; x < w; x += stepX) {
                float rgb[3]{};
                bool isNan = false, isInf = false;
                readRgb(x, y, rgb, isNan, isInf);
                ++sampled;
                if (isNan) { ++nanCnt; continue; }
                if (isInf) { ++infCnt; continue; }
                const float v = (std::max)({rgb[0], rgb[1], rgb[2]});
                sumV += static_cast<double>(v);
                if (v > 1e-6f) ++nz;
                if (v <= 1e-6f) ++eq0;
                if (v > 1e-6f) ++gt0;
                if (v >= 0.999f) ++eq1;
                if (v >= 10.0f) ++gt10;
                if (v > maxV) maxV = v;
                if (v < minV) minV = v;
            }
        }
        bool dummyNan = false, dummyInf = false;
        readRgb(w / 2u, h / 2u, ctr, dummyNan, dummyInf);
        readRgb(w / 2u, h / 10u, top, dummyNan, dummyInf);
        if (captureSceneImages &&
            (std::strcmp(name, "GB0") == 0 || std::strcmp(name, "GB1") == 0 ||
             std::strcmp(name, "DSV") == 0 || std::strcmp(name, "HDR") == 0 ||
             std::strcmp(name, "LDR") == 0 || std::strcmp(name, "PRES") == 0) &&
            w > 0u && h > 0u) {
            wchar_t telPath[1024]{};
            const DWORD tlen = GetEnvironmentVariableW(
                L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 64u));
            if (tlen > 0u && tlen < std::size(telPath) - 64u) {
                wchar_t ppmPath[1120]{};
                std::swprintf(ppmPath, std::size(ppmPath), L"%ls.probe_f%u_%hs.ppm", telPath, frameNum, name);
                const UINT outW = (w >= 640u) ? 640u : w;
                const UINT outH = (h >= 360u) ? 360u : h;
                const bool isDsv = (std::strcmp(name, "DSV") == 0);
                const bool isHdr = (std::strcmp(name, "HDR") == 0);
                char hdrBuf[64]{};
                const int hdrLen = std::snprintf(hdrBuf, sizeof(hdrBuf), "P6\n%u %u\n255\n", outW, outH);
                if (hdrLen > 0) {
                    std::vector<uint8_t> rgbBuf(static_cast<SIZE_T>(outW) * static_cast<SIZE_T>(outH) * 3u);
                    for (UINT oy = 0u; oy < outH; ++oy) {
                        const UINT sy = (oy * h) / outH;
                        for (UINT ox = 0u; ox < outW; ++ox) {
                            const UINT sx = (ox * w) / outW;
                            float rgb[3]{};
                            bool nFlag = false, iFlag = false;
                            readRgb(sx, sy, rgb, nFlag, iFlag);
                            uint8_t* dst = rgbBuf.data() + (static_cast<SIZE_T>(oy) * outW + ox) * 3u;
                            for (UINT c = 0u; c < 3u; ++c) {
                                float v = (nFlag || iFlag) ? 0.0f : rgb[c];
                                if (v < 0.0f) v = 0.0f;
                                if (isDsv) {
                                    v = v * 10.0f;
                                    if (v > 1.0f) v = 1.0f;
                                } else if (isHdr) {
                                    const float g = v * 4.0f;
                                    v = g / (1.0f + g);
                                    v = std::pow(v, 1.0f / 2.2f);
                                }
                                if (v > 1.0f) v = 1.0f;
                                dst[c] = static_cast<uint8_t>(v * 255.0f + 0.5f);
                            }
                        }
                    }
                    HANDLE fh = CreateFileW(
                        ppmPath, GENERIC_WRITE, FILE_SHARE_READ,
                        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (fh != INVALID_HANDLE_VALUE) {
                        DWORD written = 0u;
                        WriteFile(fh, hdrBuf, static_cast<DWORD>(hdrLen), &written, nullptr);
                        WriteFile(fh, rgbBuf.data(), static_cast<DWORD>(rgbBuf.size()), &written, nullptr);
                        CloseHandle(fh);
                    }
                }
            }
        }
        const D3D12_RANGE nw{0u, 0u};
        rb->Unmap(0u, &nw);
        const UINT64 finiteCnt = (sampled > nanCnt + infCnt) ? (sampled - nanCnt - infCnt) : 0ull;
        const double meanV = (finiteCnt > 0ull) ? (sumV / static_cast<double>(finiteCnt)) : 0.0;
        char line[512]{};
        std::snprintf(
            line, sizeof(line),
            "[pc_compat][gpu_probe] f=%u %s=%p (%ux%u descF=%u fpF=%u) samp=%llu nz=%llu nan=%llu inf=%llu eq0=%llu eq1=%llu gt10=%llu mean=%.5f min=%.5f max=%.5f ctr=(%.3f,%.3f,%.3f) top=(%.3f,%.3f,%.3f)\r\n",
            frameNum, name, res, w, h, static_cast<UINT>(desc.Format), static_cast<UINT>(pf),
            static_cast<unsigned long long>(sampled), static_cast<unsigned long long>(nz),
            static_cast<unsigned long long>(nanCnt), static_cast<unsigned long long>(infCnt),
            static_cast<unsigned long long>(eq0), static_cast<unsigned long long>(eq1),
            static_cast<unsigned long long>(gt10), meanV,
            minV, maxV, ctr[0], ctr[1], ctr[2], top[0], top[1], top[2]);
        appendProbeFile(line);
        pc_compat::Trace("%s", line);
    };
    probeOne("GB0", gb0.Get());
    probeOne("GB1", gb1.Get());
    probeOne("DSV", gbDsv.Get());
    probeOne("HDR", hdr.Get());
    probeOne("LDR", ldr.Get());
    probeOne("UPSCALE_IN", upscaleInput.Get());
    if (!upscaleOutput || (upscaleOutput != hdr && upscaleOutput != ldr)) {
        probeOne("UPSCALE_OUT", upscaleOutput.Get());
    } else {
        appendProbeFile(upscaleOutput == hdr ? "[pc_compat][gpu_probe] UPSCALE_OUT=HDR\r\n"
                                            : "[pc_compat][gpu_probe] UPSCALE_OUT=LDR\r\n");
    }
    probeOne("UI_RT", uiRt.Get());
    probeOne("PRES", presentSrc);
}

namespace {

HRESULT STDMETHODCALLTYPE ScarlettCommandQueueGetDevice(
    ScarlettCommandQueue* self, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    return self->desktop->GetDevice(iid, out);
}

void STDMETHODCALLTYPE ScarlettCommandQueueExecuteCommandLists(
    ScarlettCommandQueue* self, UINT count, void* const* lists)
{
    ScarlettCommandQueue::ExecuteCommandListsX(self, count, lists, 0ull, 0u);
}

void STDMETHODCALLTYPE ScarlettCommandQueueSetMarker(
    ScarlettCommandQueue*, UINT, const void*, UINT)
{
}

void STDMETHODCALLTYPE ScarlettCommandQueueBeginEvent(
    ScarlettCommandQueue*, UINT, const void*, UINT)
{
}

void STDMETHODCALLTYPE ScarlettCommandQueueEndEvent(ScarlettCommandQueue*)
{
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueueSignal2X(
    ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value, UINT64, UINT64)
{
    return ScarlettCommandQueue::Signal(self, fence, value);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueueSignalX(
    ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value, UINT)
{
    if (!self) {
        return E_POINTER;
    }
    return ScarlettCommandQueue::Signal(self, fence, value);
}

D3D12_COMMAND_QUEUE_DESC* STDMETHODCALLTYPE ScarlettCommandQueueGetDesc(
    ScarlettCommandQueue* self, D3D12_COMMAND_QUEUE_DESC* outDesc)
{
    if (!outDesc) {
        return nullptr;
    }
    *outDesc = {};
    if (self && self->desktop) {
        *outDesc = self->desktop->GetDesc();
    }
    return outDesc;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueueWaitX(
    ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value, const void*)
{
    if (!self) {
        return E_POINTER;
    }
    return ScarlettCommandQueue::Wait(self, fence, value);
}

const auto kScarlettCommandQueueVTable = [] {
    std::array<FARPROC, 0x180 / sizeof(FARPROC) + 1> table{};
    table[0] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::QueryInterface);
    table[1] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::AddRef);
    table[2] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::Release);
    table[0x18 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::GetPrivateData);
    table[0x20 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::SetPrivateData);
    table[0x28 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::SetPrivateDataInterface);
    table[0x30 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::SetName);
    table[0x38 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueGetDevice);
    table[0x50 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueExecuteCommandLists);
    table[0x58 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueSetMarker);
    table[0x60 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueBeginEvent);
    table[0x68 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueEndEvent);
    table[0x80 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::Signal);
    table[0x88 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::Wait);
    // The same slot is GetDesc on desktop and writes a 16-byte structure.
    table[0x90 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::GetTimestampFrequency);
    table[0xB8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::SuspendX);
    table[0xC0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::ResumeX);
    table[0xC8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueSignalX);
    table[0xE0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueGetDesc);
    table[0xF8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::FlushGpuPageTableX);
    table[0x100 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::PresentX);
    table[0x110 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueSignal2X);
    table[0x118 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueue::ExecuteCommandListsX);
    table[0x128 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandQueueWaitX);
    FillNullVtableSlots<ScarlettCommandQueue>(table);
    return table;
}();

} // namespace

const FARPROC* GetScarlettCommandQueueVTable() noexcept
{
    return kScarlettCommandQueueVTable.data();
}

void AppendExecSubphaseAndVramTelemetryLines(std::string& out, double msPerTick) noexcept
{
    try {
        const auto& phase = GetPhaseProfileCounters();
        const UINT64 execCount = phase.execListsCount.load(std::memory_order_relaxed);
        const UINT64 execFailedCount = phase.execListsFailedCount.load(std::memory_order_relaxed);
        const double prepMs = static_cast<double>(phase.execPrepTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double lockWaitMs = static_cast<double>(phase.execLockWaitTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double activeStatusMs = static_cast<double>(phase.execActiveStatusTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double collectMs = static_cast<double>(phase.execCollectTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double nativeDriverMs = static_cast<double>(phase.execNativeDriverTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double retireDestroyMs = static_cast<double>(phase.execRetireDestroyTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double signalMs = static_cast<double>(phase.execSignalTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double timestampPublishMs = static_cast<double>(phase.execTimestampPublishTicks.load(std::memory_order_relaxed)) * msPerTick;
        const double deferredCompletionMs = static_cast<double>(phase.execDeferredCompletionTicks.load(std::memory_order_relaxed)) * msPerTick;
        const UINT64 keepAliveTotal = phase.execKeepAliveObjectsTotal.load(std::memory_order_relaxed);
        const double avgKeepAlive = (execCount > 0ull)
            ? static_cast<double>(keepAliveTotal) / static_cast<double>(execCount)
            : 0.0;

        char line[768]{};
        auto appendFmt = [&](int n) {
            if (n > 0) {
                const size_t clamped = (std::min<size_t>)(static_cast<size_t>(n), sizeof(line) - 1u);
                out.append(line, clamped);
            }
        };

        appendFmt(std::snprintf(
            line, sizeof(line),
            "[pc_compat][phase_profile_exec] execLists=%llu failed=%llu prep=%.2fms lockWait=%.2fms "
            "reuseWait=%.2fms mirrorSync=%.2fms uploadSync=%.2fms "
            "activeStatus=%.2fms collect=%.2fms nativeDriver=%.2fms retireDestroy=%.2fms signal=%.2fms "
            "timestampPublish=%.2fms deferredCompletion=%.2fms keepAliveTotal=%llu avgKeepAlive=%.1f\n",
            static_cast<unsigned long long>(execCount),
            static_cast<unsigned long long>(execFailedCount),
            prepMs, lockWaitMs,
            static_cast<double>(g_execReuseWaitTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(g_execMirrorSyncTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(g_execUploadSyncTicks.load(std::memory_order_relaxed)) * msPerTick,
            activeStatusMs, collectMs, nativeDriverMs, retireDestroyMs, signalMs,
            timestampPublishMs, deferredCompletionMs,
            static_cast<unsigned long long>(keepAliveTotal),
            avgKeepAlive));

        const auto asyncTel = SnapshotOrderedAsyncSubmitTelemetry();
        if (OrderedAsyncSubmitEnabled() ||
            asyncTel.enqueuedExec != 0ull ||
            asyncTel.enqueuedSignal != 0ull ||
            asyncTel.enqueuedWait != 0ull ||
            asyncTel.syncFallback != 0ull) {
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][async_submit] enabled=%u maxDepth=%u enq(exec=%llu sig=%llu wait=%llu) "
                "syncFallback=%llu drains(present=%llu list=%llu page=%llu queue=%llu fallback=%llu) "
                "bpWaits=%llu peakDepth=%llu callerEnq=%.2fms callerWait=%.2fms workerBusy=%.2fms\n",
                OrderedAsyncSubmitEnabled() ? 1u : 0u,
                OrderedAsyncSubmitMaxDepth(),
                static_cast<unsigned long long>(asyncTel.enqueuedExec),
                static_cast<unsigned long long>(asyncTel.enqueuedSignal),
                static_cast<unsigned long long>(asyncTel.enqueuedWait),
                static_cast<unsigned long long>(asyncTel.syncFallback),
                static_cast<unsigned long long>(asyncTel.drainedByPresent),
                static_cast<unsigned long long>(asyncTel.drainedByListFlush),
                static_cast<unsigned long long>(asyncTel.drainedByPageFlush),
                static_cast<unsigned long long>(asyncTel.drainedByQueueFlush),
                static_cast<unsigned long long>(asyncTel.drainedByFallback),
                static_cast<unsigned long long>(asyncTel.backpressureWaits),
                static_cast<unsigned long long>(asyncTel.maxObservedDepth),
                static_cast<double>(asyncTel.callerEnqueueTicks) * msPerTick,
                static_cast<double>(asyncTel.callerWaitTicks) * msPerTick,
                static_cast<double>(asyncTel.workerBusyTicks) * msPerTick));
        }

        std::shared_ptr<pc_compat::ScarlettVramBudget> budget =
            pc_compat::ScarlettVramBudget::GetPrimaryInstance();
        if (!budget) {
            budget = LookupVramBudgetForSharedState(nullptr);
        }
        if (budget) {
            const auto vs = budget->GetSnapshot();
            constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
            const char* umaMode = vs.isUma ? (vs.isCacheCoherentUma ? "ccUMA" : "UMA") : "discrete";
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][vram_snapshot] mode=%s gpuUploadHeap=%u dxgiLocalUsageMB=%.1f dxgiLocalBudgetMB=%.1f "
                "dxgiNonLocalUsageMB=%.1f srvTexMB=%.1f umaL1MB=%.1f internalL1MB=%.1f "
                "stagingMB=%.1f gpuUploadPoolsMB=%.1f reclaims=%llu avgKeepAlivePerExec=%.1f\n",
                umaMode,
                CachedDeviceFeatures::LastQueriedGpuUploadHeapSupported() ? 1u : 0u,
                static_cast<double>(vs.dxgiLocalUsageBytes) * kInvMiB,
                static_cast<double>(vs.dxgiLocalBudgetBytes) * kInvMiB,
                static_cast<double>(vs.dxgiNonLocalUsageBytes) * kInvMiB,
                static_cast<double>(vs.liveSrvTexL1Bytes) * kInvMiB,
                static_cast<double>(vs.liveUmaL1Bytes) * kInvMiB,
                static_cast<double>(vs.liveInternalL1Bytes) * kInvMiB,
                static_cast<double>(vs.liveStagingL0Bytes) * kInvMiB,
                static_cast<double>(vs.livePooledGpuUploadBytes) * kInvMiB,
                static_cast<unsigned long long>(vs.reclaimTriggers),
                avgKeepAlive));
        } else {
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][vram_snapshot] mode=unavailable avgKeepAlivePerExec=%.1f\n",
                avgKeepAlive));
        }

        const auto& pt = pc_compat::GetScarlettPresentPlaneTelemetry();
        const uint64_t presCalls = pt.presentCalls.load(std::memory_order_relaxed);
        const uint64_t pres3dCalls = pt.present3dCalls.load(std::memory_order_relaxed);
        if (presCalls > 0ull) {
            const uint32_t latestMode = pt.latestComposeMode.load(std::memory_order_relaxed);
            const uint32_t last3dMode = pt.last3dComposeMode.load(std::memory_order_relaxed);
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][present_planes_telemetry] presents=%llu presents3d=%llu "
                "latest(planes=%u mode=%s compose=%u p0=%ux%u(fmt=%u,cs=%u,st=0x%X) p1Fmt=%u bb=%ux%u(fmt=%u,cs=%u,hdr=%u) sub=%u) "
                "last3d(planes=%u mode=%s compose=%u p0=%ux%u(fmt=%u,cs=%u,st=0x%X) p1Fmt=%u bbFmt=%u bbCs=%u sub=%u) "
                "modes(copy1=%llu blit1=%llu compose2=%llu clear=%llu twoPlane=%llu)\n",
                static_cast<unsigned long long>(presCalls),
                static_cast<unsigned long long>(pres3dCalls),
                pt.latestPlaneCount.load(std::memory_order_relaxed),
                pc_compat::ScarlettPresentPlaneTelemetry::ComposeModeName(latestMode),
                pt.latestUseCompose.load(std::memory_order_relaxed),
                pt.latestPlane0Width.load(std::memory_order_relaxed),
                pt.latestPlane0Height.load(std::memory_order_relaxed),
                pt.latestPlane0Format.load(std::memory_order_relaxed),
                pt.latestPlane0ColorSpace.load(std::memory_order_relaxed),
                pt.latestPlane0InitialState.load(std::memory_order_relaxed),
                pt.latestPlane1Format.load(std::memory_order_relaxed),
                pt.latestSwapchainWidth.load(std::memory_order_relaxed),
                pt.latestSwapchainHeight.load(std::memory_order_relaxed),
                pt.latestSwapchainFormat.load(std::memory_order_relaxed),
                pt.latestSwapchainColorSpace.load(std::memory_order_relaxed),
                pt.latestSwapchainHdrActive.load(std::memory_order_relaxed),
                pt.latestSubRectFlags.load(std::memory_order_relaxed),
                pt.last3dPlaneCount.load(std::memory_order_relaxed),
                pc_compat::ScarlettPresentPlaneTelemetry::ComposeModeName(last3dMode),
                pt.last3dUseCompose.load(std::memory_order_relaxed),
                pt.last3dPlane0Width.load(std::memory_order_relaxed),
                pt.last3dPlane0Height.load(std::memory_order_relaxed),
                pt.last3dPlane0Format.load(std::memory_order_relaxed),
                pt.last3dPlane0ColorSpace.load(std::memory_order_relaxed),
                pt.last3dPlane0InitialState.load(std::memory_order_relaxed),
                pt.last3dPlane1Format.load(std::memory_order_relaxed),
                pt.last3dSwapchainFormat.load(std::memory_order_relaxed),
                pt.last3dSwapchainColorSpace.load(std::memory_order_relaxed),
                pt.last3dSubRectFlags.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(pt.copy1Count.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.blit1Count.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.compose2Count.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.clearCount.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.twoPlaneCount.load(std::memory_order_relaxed))));

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][present_view_rect] nonNull=%llu valid=%llu rejected=%llu\n",
                static_cast<unsigned long long>(pt.dstViewRectNonNullCount.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.dstViewRectValidCount.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(pt.dstViewRectRejectedCount.load(std::memory_order_relaxed))));
        }
    } catch (...) {
    }
}

void ActivePassSharedState::InvalidateUmaTextureRange(UINT64 startVa, UINT64 endVa) noexcept
{
    if (startVa >= endVa) {
        return;
    }
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::PageTable);
        }
    }
    umaUnmapEpoch.fetch_add(1u, std::memory_order_release);
    const bool isFullFallback =
        (startVa == 0ull && endVa == (std::numeric_limits<UINT64>::max)());
    const UmaTextureRange titleRange{startVa, endVa};
    const auto cpuRange = TranslateUmaTextureRange(titleRange);
    if (!isFullFallback) {
        pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(startVa, endVa - startVa);
        InvalidateUmaBufferPoolRanges(&titleRange, 1u);
    } else {
        InvalidateUmaBufferPoolRanges(nullptr, 1u);
    }
    static_cast<void>(pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(startVa, endVa));
    if (cpuRange.first < cpuRange.second && (cpuRange.first != startVa || cpuRange.second != endVa)) {
        static_cast<void>(pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(
            cpuRange.first, cpuRange.second));
    }
    const auto cpuRanges = cpuRange.first < cpuRange.second
        ? std::span<const UmaTextureRange>(&cpuRange, 1u) : std::span<const UmaTextureRange>{};
    static_cast<void>(InvalidateUmaTextureRanges(
        *this, std::span<const UmaTextureRange>(&titleRange, 1u), cpuRanges, isFullFallback,
        /*isUnmapOrRecycle=*/true));
}

} // namespace pc_compat::d3d12_internal
