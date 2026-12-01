#include "queue_state_internal.h"
#include "queue_submission_packet.h"
#include "queue_execution_metrics.h"
#include "queue_recorded_sync.h"
#include "queue_value_index.h"
#include "../../scarlett_sync_diagnostics.h"
#include "../../scarlett_command_allocator.h"
#include "../../scarlett_fence.h"
#include "../../memory/scarlett_texture_readback.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "../../memory/scarlett_translated_page_directory.h"
#include "../uma/uma_budget_trim.h"
#include "../uma/uma_buffer_refresh.h"
#include "../uma/uma_sync_shared.h"

#include <chrono>
#include <condition_variable>
#include <deque>

namespace pc_compat::d3d12_internal {

namespace {

void InvalidateRecordedValueProducers(UINT64 begin, UINT64 end) noexcept;

std::mutex g_presentDescBridgeMutex;
std::weak_ptr<pc_compat::ScarlettDescriptorBridge> g_presentDescBridge;
std::atomic<const pc_compat::ScarlettDescriptorBridge*> g_presentDescBridgeRaw{nullptr};

void RememberExecDescriptorBridge(const std::shared_ptr<pc_compat::ScarlettDescriptorBridge>& bridge) noexcept
{
    if (!bridge) {
        return;
    }
    const auto* raw = bridge.get();
    if (g_presentDescBridgeRaw.load(std::memory_order_acquire) == raw) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_presentDescBridgeMutex);
    g_presentDescBridge = bridge;
    g_presentDescBridgeRaw.store(raw, std::memory_order_release);
}

std::shared_ptr<pc_compat::ScarlettDescriptorBridge> LockExecDescriptorBridge() noexcept
{
    if (g_presentDescBridgeRaw.load(std::memory_order_acquire) == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_presentDescBridgeMutex);
    return g_presentDescBridge.lock();
}

// Dynamic descriptor-table pool slots only return when fence-tracked keepAlive
// batches retire. Register the queue-side drain once so a near-exhausted pool
// can harvest completed batches (and briefly wait on the oldest fence) instead
// of failing the resolve, which would bind an empty table and black out 3D.
void RegisterDescriptorPoolPressureDrainOnce() noexcept
{
    static std::once_flag s_once;
    std::call_once(s_once, []() noexcept {
        pc_compat::ScarlettDescriptorBridge::DynamicTablePool::s_pressureDrainCtx.store(
            nullptr, std::memory_order_release);
        pc_compat::ScarlettDescriptorBridge::DynamicTablePool::s_pressureDrainFn.store(
            [](void*, UINT /*requestedSlots*/) noexcept {
                static const UINT64 waitMs = []() noexcept -> UINT64 {
                    char raw[32]{};
                    const DWORD len = GetEnvironmentVariableA(
                        "PC_COMPAT_D3D12_POOL_DRAIN_WAIT_MS", raw, static_cast<DWORD>(sizeof(raw)));
                    if (len == 0u || len >= sizeof(raw)) {
                        return 250ull;
                    }
                    UINT64 parsed = 0ull;
                    for (const char* p = raw; *p >= '0' && *p <= '9'; ++p) {
                        parsed = parsed * 10ull + static_cast<UINT64>(*p - '0');
                        if (parsed > 5000ull) {
                            return 5000ull;
                        }
                    }
                    return parsed;
                }();
                pc_compat::ScarlettCommandSubmission::DrainAllForDescriptorPoolPressure(waitMs);
            },
            std::memory_order_release);
    });
}

} // namespace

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
    // Both map and unmap can replace the memory identity of a title address.
    for (const auto& range : mapTitleRanges) InvalidateRecordedValueProducers(range.first, range.second);
    for (const auto& range : mapCpuRanges) InvalidateRecordedValueProducers(range.first, range.second);
    for (const auto& range : unmapTitleRanges) InvalidateRecordedValueProducers(range.first, range.second);
    for (const auto& range : unmapCpuRanges) InvalidateRecordedValueProducers(range.first, range.second);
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
        sync_diag::Note(sync_diag::PublishWrite, resolvedAddress, value, 64, 0);
        return false;
    }
    __try {
        *reinterpret_cast<volatile UINT64*>(static_cast<UINT_PTR>(resolvedAddress)) = value;
        sync_diag::Note(sync_diag::PublishWrite, resolvedAddress, value, 64, 1);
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
        sync_diag::Note(sync_diag::PublishWrite, resolvedAddress, value, 32, 1);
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

// Only native device-removal evidence poisons the process-wide device state.
// An expired wait budget is a caller-local timeout.
HRESULT WaitFenceBoundedOrDeviceRemoved(
    ID3D12Fence* fence,
    UINT64 targetValue,
    ID3D12Device* dev,
    UINT32 hardTimeoutMs = 12000u,
    const std::atomic<HRESULT>* publicationStatus = nullptr) noexcept
{
    HRESULT observed = S_OK;
    if (IsDeviceRemovedObserved(&observed)) return observed;
    const HRESULT hr = pc_compat::WaitForFenceProgress(
        fence, targetValue, hardTimeoutMs, dev, publicationStatus);
    if (IsDeviceRemovedHResult(hr)) MarkDeviceRemovedObserved(hr);
    return hr;
}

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
    case 8u: return true;       // ALWAYS
    default: return false;      // Invalid comparison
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

// Preserve the first failed dependency across asynchronous dispatch. Never
// let a later title Signal advertise a skipped Execute as completed.
void RecordQueueDependencyFailure(ScarlettCommandQueue* queue, HRESULT hr) noexcept
{
    if (!queue || SUCCEEDED(hr)) return;
    HRESULT expected = S_OK;
    if (queue->dependencyFailure.compare_exchange_strong(expected, hr, std::memory_order_acq_rel)) {
        sync_diag::Note(sync_diag::DependencyFailure, sync_diag::Ptr(queue), static_cast<UINT32>(hr));
        pc_compat::Trace("[pc_compat] queue dependency failed queue=%p hr=0x%08lX",
                         static_cast<void*>(queue), static_cast<DWORD>(hr));
        LogDeviceRemovedOnce(queue, "QueueDependency", hr, 0u, 0ull);
    }
}

HRESULT EnqueueRequiredFenceWaits(ScarlettCommandQueue* queue,
    const std::vector<RequiredCrossQueueFenceWait>& waits)
{
    HRESULT hr = queue->dependencyFailure.load(std::memory_order_acquire);
    if (FAILED(hr)) return hr;
    for (const auto& fw : waits) {
        if (!fw.fence || fw.value == 0ull) continue;
        // Only native GPU timeline points reach this path. CPU publications
        // remain held until their memory write and fence are actually visible.
        hr = queue->submission.WaitExternalFence(fw.fence.Get(), fw.value);
        if (FAILED(hr)) {
            RecordQueueDependencyFailure(queue, hr);
            return hr;
        }
    }
    return S_OK;
}

class GpuValueSyncHub final {
public:
    struct Producer {
        ScarlettCommandQueue* queue = nullptr;
        ComPtr<ID3D12Fence> fence;
        UINT64 fenceValue = 0;
        std::shared_ptr<std::atomic<HRESULT>> publicationStatus;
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
        const pc_compat::DeferredPublicationPoint& publication,
        const std::vector<ScarlettRecordedValueWrite>& writes) noexcept
    {
        if (writes.empty() || !producerQueue) return;
        HRESULT hr = producerFence && producerFenceValue != 0 ? S_OK : E_FAIL;
        AcquireSRWLockExclusive(&lock_);
        if (FAILED(trackingFailure_)) {
            hr = trackingFailure_;
        } else if (SUCCEEDED(hr)) {
            try {
                for (const auto& w : writes) {
                    if (!w.resolvedAddress || (w.resolvedAddress & (w.is64Bit ? 7ull : 3ull))) {
                        hr = E_INVALIDARG;
                        break;
                    }
                    if (w.needsDeferredPublish && !publication) {
                        hr = E_FAIL;
                        break;
                    }
                    Producer producer{
                        producerQueue,
                        ComPtr<ID3D12Fence>(w.needsDeferredPublish ? publication.fence.Get() : producerFence),
                        w.needsDeferredPublish ? publication.value : producerFenceValue,
                        w.needsDeferredPublish ? publication.status : nullptr};
                    index_.Record(w.resolvedAddress, w.value, w.is64Bit, producer);
                    if (w.needsDeferredPublish) sync_diag::Note(sync_diag::Producer, sync_diag::Ptr(producerQueue), w.resolvedAddress, w.value,
                        sync_diag::Ptr(producer.fence.Get()), producer.fenceValue, w.is64Bit, w.needsDeferredPublish);
                }
            } catch (...) {
                hr = E_OUTOFMEMORY;
            }
        }
        // Native submission already happened. A partially updated index
        // cannot safely resolve any future dependency.
        if (FAILED(hr)) trackingFailure_ = hr;
        // Reclaim at least as many cells as this batch can introduce, plus
        // a small amortized scan of older entries. Never evict by age alone.
        index_.Sweep(writes.size() * 2u + 64u, IsRetired);
        ReleaseSRWLockExclusive(&lock_);
        if (FAILED(hr)) RecordQueueDependencyFailure(producerQueue, hr);
    }

    void ForgetQueue(ScarlettCommandQueue* deadQueue) noexcept
    {
        if (!deadQueue) return;
        AcquireSRWLockExclusive(&lock_);
        index_.EraseIf([deadQueue](Producer& producer) {
            if (producer.queue != deadQueue) return false;
            // The wrapper address can be reused before its native queue or
            // publication retires. Preserve the fence, not the dead identity.
            producer.queue = nullptr;
            return IsRetired(producer);
        });
        ReleaseSRWLockExclusive(&lock_);
    }

    void CollectCompleted() noexcept
    {
        AcquireSRWLockExclusive(&lock_);
        index_.Sweep(256u, IsRetired);
        ReleaseSRWLockExclusive(&lock_);
    }

    void Invalidate(UINT64 begin, UINT64 end) noexcept
    {
        AcquireSRWLockExclusive(&lock_);
        index_.Invalidate(begin, end);
        ReleaseSRWLockExclusive(&lock_);
    }

    bool TryResolveWait(
        ScarlettCommandQueue* consumerQueue,
        const ScarlettRecordedValueWait& wait,
        std::vector<RequiredCrossQueueFenceWait>& outFenceWaits) noexcept
    {
        const UINT64 waitInfo = wait.comparison | (wait.is64Bit ? 0x100u : 0u) |
            (static_cast<UINT64>(wait.engineFlags) << 16u);
        if (wait.comparison == D3D12_COMPARISON_FUNC_ALWAYS) return true;
        if (!wait.resolvedAddress || (wait.resolvedAddress & (wait.is64Bit ? 7ull : 3ull))) return false;

        // Copy at most two producers under the index lock. Native fence calls
        // and memory probes must not serialize unrelated index operations.
        std::array<QueueValueIndex<Producer>::Cell, 2> cells{};
        std::array<bool, 2> known{};
        const size_t count = wait.is64Bit ? 2u : 1u;
        AcquireSRWLockShared(&lock_);
        const HRESULT trackingHr = trackingFailure_;
        for (size_t i = 0; i < count; ++i) {
            if (const auto* cell = index_.Find(wait.resolvedAddress + i * 4u)) {
                cells[i] = *cell;
                known[i] = true;
            }
        }
        ReleaseSRWLockShared(&lock_);
        if (FAILED(trackingHr)) {
            RecordQueueDependencyFailure(consumerQueue, trackingHr);
            return false;
        }

        bool pending = false;
        std::array<bool, 2> pendingCell{};
        std::array<bool, 2> needsFence{};
        for (size_t i = 0; i < count; ++i) {
            if (known[i]) {
                const auto& cell = cells[i];
                const auto& producer = cell.producer;
                const HRESULT status = producer.publicationStatus
                    ? producer.publicationStatus->load(std::memory_order_acquire) : S_OK;
                if (FAILED(status)) {
                    RecordQueueDependencyFailure(consumerQueue, status);
                    return false;
                }
                const UINT64 completed = producer.fence->GetCompletedValue();
                if (completed == UINT64_MAX) {
                    MarkDeviceRemovedObserved(DXGI_ERROR_DEVICE_REMOVED);
                    return false;
                }
                if (completed < producer.fenceValue) {
                    // CPU publication is not guaranteed by native execution.
                    // Leave this consumer in the scheduler, never block the
                    // submitting thread or enqueue an unsignalable GPU wait.
                    if (producer.publicationStatus) return false;
                    pending = true;
                    pendingCell[i] = true;
                    needsFence[i] = producer.queue != consumerQueue;
                }
            }
        }
        // Sample memory after observing completion, never before a publication fence.
        UINT64 memory = 0;
        const bool readable = TryReadSyncMemoryValue(wait.resolvedAddress, wait.is64Bit, memory);
        UINT64 value = 0;
        for (size_t i = 0; i < count; ++i) {
            if (!pendingCell[i] && !readable) {
                sync_diag::Note(sync_diag::CheckWait, sync_diag::Ptr(consumerQueue), wait.resolvedAddress,
                    wait.referenceValue, memory, wait.maskValue, waitInfo, 0);
                return false;
            }
            const UINT32 word = pendingCell[i] ? cells[i].value : static_cast<UINT32>(memory >> (i * 32u));
            value |= static_cast<UINT64>(word) << (i * 32u);
        }
        // Do not predict a mixed QWORD from a pending half and untracked bytes.
        const bool matched = !(pending && wait.is64Bit && (!known[0] || !known[1])) &&
            ValueWaitSatisfiedByValue(wait, value);
        if (!matched && sync_diag::ActiveRing()) {
            struct ProbeSample { UINT64 queue=0, address=0, reference=0, value=0, tick=0; };
            static thread_local std::array<ProbeSample, 64> samples{};
            auto& sample = samples[((wait.resolvedAddress >> 3) ^ (sync_diag::Ptr(consumerQueue) >> 4)) % samples.size()];
            const UINT64 now = GetTickCount64();
            if (sample.queue != sync_diag::Ptr(consumerQueue) || sample.address != wait.resolvedAddress ||
                sample.reference != wait.referenceValue || sample.value != value || now - sample.tick >= 100) {
                sample = {sync_diag::Ptr(consumerQueue), wait.resolvedAddress, wait.referenceValue, value, now};
                sync_diag::Note(sync_diag::CheckWait, sync_diag::Ptr(consumerQueue), wait.resolvedAddress,
                    wait.referenceValue, value, wait.maskValue, waitInfo,
                    (pending ? 2u : 0u) | (readable ? 4u : 0u));
            }
        }
        if (!matched) return false;
        try {
            for (size_t i = 0; i < count; ++i) {
                if (!needsFence[i]) continue;
                const auto& producer = cells[i].producer;
                AddRequiredFenceWait(outFenceWaits, producer.fence.Get(), producer.fenceValue);
            }
        } catch (...) {
            RecordQueueDependencyFailure(consumerQueue, E_OUTOFMEMORY);
            return false;
        }
        return true;
    }

private:
    static bool IsRetired(const Producer& producer) noexcept
    {
        if (!producer.fence || !producer.fenceValue) return false;
        const UINT64 completed = producer.fence->GetCompletedValue();
        if (completed == UINT64_MAX || completed < producer.fenceValue) return false;
        // Failed CPU publications remain a dependency failure, not a value
        // that can be satisfied using stale memory after dropping the cell.
        return !producer.publicationStatus ||
            SUCCEEDED(producer.publicationStatus->load(std::memory_order_acquire));
    }

    SRWLOCK lock_ = SRWLOCK_INIT;
    QueueValueIndex<Producer> index_;
    HRESULT trackingFailure_ = S_OK;
};

void InvalidateRecordedValueProducers(UINT64 begin, UINT64 end) noexcept
{
    GpuValueSyncHub::Instance().Invalidate(begin, end);
}

HRESULT SignalImmediate(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
// Do not submit an unsatisfied title fence wait to a native queue: the
// shared write-ordering timeline must never depend on future title work.
HRESULT CheckTitleFenceWait(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value) noexcept;
void ExecuteCommandListsImmediate(
    ScarlettCommandQueue* self, UINT count, void* const* lists, UINT64 frameToken, UINT flags);
HRESULT SignalSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
HRESULT WaitSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
void ExecuteCommandListsSynchronousDispatch(
    ScarlettCommandQueue* self, UINT count, void* const* lists, UINT64 frameToken, UINT flags);

bool EnsureHeldQueuePolling() noexcept;
HRESULT CheckSignalPublication(ScarlettCommandQueue* queue) noexcept;

struct HeldQueueOp : QueueSubmissionPacket {
    std::vector<ScarlettRecordedValueWait> waits;
};

struct HeldQueueState {
    std::deque<HeldQueueOp> ops;
    // Borrowed only under mutex_; the drain owner keeps the packet alive.
    const QueueSubmissionPacket* inFlight = nullptr;
    bool holdsQueueRef = false;
    bool draining = false;
    UINT64 drainDeadline = 0; // only explicit lifetime/sync boundaries set a deadline
    UINT64 lastBlockedLog = 0;
    size_t lastBlockedDepth = 0;
    bool recheckNeeded = false;
};

class HeldQueueHub final {
public:
    static constexpr size_t kMaxHeldOpsPerQueue = 4096u;
    static constexpr UINT64 kMandatoryDrainMs = 5000u;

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
        HeldQueueOp&& op, bool requireHeld = true) noexcept
    {
        if (IsDeviceRemovedObserved()) {
            return false;
        }
        std::unique_lock lock(mutex_);
        auto it = queues_.find(queue);
        if (it == queues_.end() || !it->second || (it->second->ops.empty() && !it->second->draining)) {
            if (requireHeld) return false;
            try {
                if (it == queues_.end()) it = queues_.emplace(queue, std::make_unique<HeldQueueState>()).first;
                if (!it->second->holdsQueueRef) {
                    ScarlettCommandQueue::AddRef(queue);
                    it->second->holdsQueueRef = true;
                }
            } catch (...) {
                lock.unlock();
                RecordQueueDependencyFailure(queue, E_OUTOFMEMORY);
                return true;
            }
        }
        HeldQueueState& q = *it->second;
        if (q.ops.size() >= kMaxHeldOpsPerQueue) {
            lock.unlock();
            RecordQueueDependencyFailure(queue, E_OUTOFMEMORY);
            ReleaseReadyQueues(false);
            return true;
        }
        try {
            q.ops.push_back(std::move(op));
            totalHeldOps_.fetch_add(1ull, std::memory_order_release);
        } catch (...) {
            // Falling back inline would overtake earlier held operations.
            lock.unlock();
            RecordQueueDependencyFailure(queue, E_OUTOFMEMORY);
            return true;
        }
        const bool canDrainNow = !q.draining;
        if (canDrainNow) {
            q.draining = true;
        } else {
            q.recheckNeeded = true;
        }
        lock.unlock();
        if (!requireHeld && !EnsureHeldQueuePolling()) RecordQueueDependencyFailure(queue, E_FAIL);
        if (canDrainNow) {
            DrainQueueOwned(queue);
        }
        return true;
    }

    // Keep wait boundaries intact when a queue is held. A producer in an
    // earlier packet must be allowed to submit before its consumer is tested.
    bool TryEnqueueExecBatch(ScarlettCommandQueue* queue, UINT count,
        void* const* lists, UINT64 frameToken, UINT flags, bool requireHeld) noexcept
    {
        if (IsDeviceRemovedObserved()) return true;
        const auto isHeld = [this, queue]() {
            const auto it = queues_.find(queue);
            return it != queues_.end() && it->second &&
                (!it->second->ops.empty() || it->second->draining);
        };
        if (requireHeld) {
            std::lock_guard lock(mutex_);
            if (!isHeld()) return false;
        }

        std::vector<HeldQueueOp> prepared;
        HRESULT hr = S_OK;
        try {
            for (UINT start = 0; start < count;) {
                UINT end = start + 1;
                while (end < count) {
                    const void* vtable = lists[end] ? *static_cast<const void* const*>(lists[end]) : nullptr;
                    if (!IsScarlettCommandListVTable(vtable) ||
                        !RecordedCmdListValueWaits(static_cast<const ScarlettCommandList*>(lists[end])).empty() ||
                        static_cast<const ScarlettCommandList*>(lists[end])->recordingOwner ||
                        !static_cast<const ScarlettCommandList*>(lists[end])->recordingPrefixes.empty()) break;
                    ++end;
                }
                auto& op = prepared.emplace_back();
                op.frameToken = frameToken;
                op.flags = flags;
                hr = op.CaptureLists(end - start, lists + start);
                if (FAILED(hr)) break;
                const auto waits = RecordedCmdListValueWaits(static_cast<const ScarlettCommandList*>(lists[start]));
                op.waits.assign(waits.begin(), waits.end());
                for (const auto& wait : op.waits) sync_diag::Note(sync_diag::Hold,
                    sync_diag::Ptr(queue), sync_diag::Ptr(lists[start]), wait.resolvedAddress,
                    wait.referenceValue, frameToken,
                    wait.comparison | (wait.is64Bit ? 0x100u : 0u) |
                        (static_cast<UINT64>(wait.engineFlags) << 16u), 0);
                start = end;
            }
        } catch (...) {
            hr = E_OUTOFMEMORY;
        }
        if (FAILED(hr)) {
            RecordQueueDependencyFailure(queue, hr);
            return true;
        }

        pc_compat::ScarlettCommandAllocator::SetPreResetFlushCallback(&FlushOrderedAsyncSubmissionsForAllocator);
        bool shouldDrain = false;
        try {
            std::lock_guard lock(mutex_);
            if (requireHeld && !isHeld()) return false;
            auto it = queues_.find(queue);
            if (it == queues_.end()) {
                auto state = std::make_unique<HeldQueueState>();
                it = queues_.emplace(queue, std::move(state)).first;
                ScarlettCommandQueue::AddRef(queue);
                it->second->holdsQueueRef = true;
            }
            auto& state = *it->second;
            if (prepared.size() > kMaxHeldOpsPerQueue - state.ops.size()) {
                throw std::bad_alloc{};
            }
            for (auto& op : prepared) {
                state.ops.push_back(std::move(op));
                if (sync_diag::ActiveRing()) {
                    const auto& packet = state.ops.back();
                    for (const auto* raw : packet.lists) {
                        const auto* list = static_cast<const ScarlettCommandList*>(raw);
                        for (const auto& write : RecordedCmdListValueWrites(list)) {
                            if (!write.needsDeferredPublish) continue;
                            sync_diag::Note(sync_diag::HeldProducer, sync_diag::Ptr(queue), sync_diag::Ptr(list),
                                write.resolvedAddress, write.value, packet.frameToken, write.is64Bit,
                                write.needsDeferredPublish);
                        }
                    }
                }
                totalHeldOps_.fetch_add(1ull, std::memory_order_release);
            }
            if (!state.draining) {
                state.draining = true;
                shouldDrain = true;
            } else {
                state.recheckNeeded = true;
            }
        } catch (...) {
            RecordQueueDependencyFailure(queue, E_OUTOFMEMORY);
            FlushQueue(queue, /*eraseAfter=*/true);
            return true;
        }
        // Even synchronous submission needs a progress source: title memory
        // and deferred publications may change without another queue API call.
        if (!EnsureHeldQueuePolling()) RecordQueueDependencyFailure(queue, E_FAIL);
        if (shouldDrain) DrainQueueOwned(queue);
        return true;
    }

    // A normal API synchronization boundary must never discard the retained
    // recording just because its producer has not been submitted yet.
    HRESULT WaitForRetained(const ScarlettCommandQueue* queue = nullptr,
        const ScarlettCommandList* list = nullptr,
        const ID3D12CommandAllocator* allocator = nullptr) noexcept
    {
        const auto queueStatus = [queue]() noexcept {
            return queue ? queue->dependencyFailure.load(std::memory_order_acquire) : S_OK;
        };
        HRESULT removed = S_OK;
        if (IsDeviceRemovedObserved(&removed)) return removed;
        if (!HasAnyHeld()) return queueStatus();
        if (!EnsureHeldQueuePolling()) return E_FAIL;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        const auto references = [list, allocator](const QueueSubmissionPacket& packet) noexcept {
            return list ? packet.References(list) : allocator ? packet.References(allocator) : true;
        };
        std::unique_lock lock(mutex_);
        for (;;) {
            if (IsDeviceRemovedObserved(&removed)) return removed;
            if (IsProcessShuttingDownForQueueWorkers()) return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
            const HRESULT status = queueStatus();
            if (FAILED(status)) return status;
            bool pending = false;
            for (const auto& [candidate, state] : queues_) {
                if (!state || (queue && candidate != queue)) continue;
                const bool matches = (!list && !allocator)
                    ? (!state->ops.empty() || state->draining)
                    : ((state->inFlight && references(*state->inFlight)) ||
                        std::any_of(state->ops.begin(), state->ops.end(), references));
                if (!matches) continue;
                const HRESULT failure = candidate->dependencyFailure.load(std::memory_order_acquire);
                if (FAILED(failure)) return failure;
                pending = true;
            }
            if (!pending) return S_OK;
            if (std::chrono::steady_clock::now() >= deadline) {
                sync_diag::Note(sync_diag::RetainedTimeout, sync_diag::Ptr(queue),
                    sync_diag::Ptr(list), sync_diag::Ptr(allocator),
                    totalHeldOps_.load(std::memory_order_relaxed));
                return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            }
            cv_.wait_until(lock, deadline);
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
        if (forceAll) {
            const UINT64 deadline = GetTickCount64() + kMandatoryDrainMs;
            // Keep other queues runnable while waiting at a mandatory boundary.
            for (;;) {
                ReleaseReadyQueues(false);
                ScarlettCommandQueue* queue = nullptr;
                {
                    std::lock_guard lock(mutex_);
                    for (auto& [candidate, state] : queues_) {
                        if (state && (!state->ops.empty() || state->draining)) {
                            queue = candidate;
                            ScarlettCommandQueue::AddRef(queue);
                            break;
                        }
                    }
                }
                if (!queue) return;
                FlushQueue(queue, false, deadline);
                ScarlettCommandQueue::Release(queue);
                if (IsProcessShuttingDownForQueueWorkers() || IsDeviceRemovedObserved()) return;
            }
        }
        std::vector<ScarlettCommandQueue*> toDrain;
        {
            std::lock_guard lock(mutex_);
            for (auto& [queue, state] : queues_) {
                if (!state || state->ops.empty()) {
                    continue;
                }
                if (!state->draining) {
                    state->draining = true;
                    try {
                        toDrain.push_back(queue);
                        ScarlettCommandQueue::AddRef(queue);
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
            ScarlettCommandQueue::Release(q);
        }
    }

    void FlushQueue(ScarlettCommandQueue* queue, bool eraseAfter, UINT64 deadline = 0,
                    const ScarlettCommandList* list = nullptr,
                    const ID3D12CommandAllocator* allocator = nullptr) noexcept
    {
        if (!queue) {
            return;
        }
        if (IsDeviceRemovedObserved()) {
            std::deque<HeldQueueOp> dropped;
            ScarlettCommandQueue* queueToRelease = nullptr;
            {
                std::lock_guard lock(mutex_);
                auto it = queues_.find(queue);
                if (it != queues_.end() && it->second) {
                    const size_t n = it->second->ops.size();
                    dropped.swap(it->second->ops);
                    it->second->drainDeadline = 0;
                    if (n > 0u) {
                        totalHeldOps_.fetch_sub(static_cast<uint64_t>(n), std::memory_order_acq_rel);
                    }
                    if (eraseAfter && !it->second->draining) {
                        if (it->second->holdsQueueRef) {
                            queueToRelease = it->first;
                            it->second->holdsQueueRef = false;
                        }
                        queues_.erase(it);
                    }
                }
                cv_.notify_all();
            }
            if (queueToRelease) {
                ScarlettCommandQueue::Release(queueToRelease);
            }
            return;
        }
        if (!deadline) deadline = GetTickCount64() + kMandatoryDrainMs;
        const auto references = [list, allocator](const QueueSubmissionPacket& packet) noexcept {
            return list ? packet.References(list) : allocator ? packet.References(allocator) : true;
        };
        const auto needsDrain = [&](const HeldQueueState& state) noexcept {
            if (!list && !allocator) return !state.ops.empty() || state.draining;
            return (state.inFlight && references(*state.inFlight)) ||
                std::any_of(state.ops.begin(), state.ops.end(), references);
        };
        sync_diag::Note(sync_diag::DrainBegin, sync_diag::Ptr(queue), deadline, eraseAfter,
            sync_diag::Ptr(list), sync_diag::Ptr(allocator));
        for (;;) {
            {
                std::unique_lock lock(mutex_);
                auto it = queues_.find(queue);
                if (it == queues_.end() || !it->second || !needsDrain(*it->second)) break;
                auto& q = *it->second;
                // A targeted Reset must not impose a stale deadline on an
                // unrelated suffix after its recording has been submitted.
                if (GetTickCount64() >= deadline && !q.drainDeadline) q.drainDeadline = deadline;
            }
            // No scheduler lock is held while another queue submits or while
            // publication progresses. The producer may not yet be enqueued.
            ReleaseReadyQueues(false);
            std::unique_lock lock(mutex_);
            const auto it = queues_.find(queue);
            if (it == queues_.end() || !it->second || !needsDrain(*it->second)) break;
            if (IsProcessShuttingDownForQueueWorkers() || IsDeviceRemovedObserved()) break;
            // Ignore notifications from unsuccessful probes. Otherwise several
            // Reset callers can repeatedly wake one another without progress.
            cv_.wait_for(lock, std::chrono::milliseconds(1), [&] {
                const auto current = queues_.find(queue);
                return current == queues_.end() || !current->second || !needsDrain(*current->second);
            });
        }
        sync_diag::Note(sync_diag::DrainEnd, sync_diag::Ptr(queue),
            static_cast<UINT32>(queue->dependencyFailure.load(std::memory_order_acquire)));
        if (eraseAfter) {
            ScarlettCommandQueue* queueToRelease = nullptr;
            {
                std::lock_guard lock(mutex_);
                auto it = queues_.find(queue);
                if (it != queues_.end() && it->second && !it->second->draining && it->second->ops.empty()) {
                    if (it->second->holdsQueueRef) {
                        queueToRelease = it->first;
                        it->second->holdsQueueRef = false;
                    }
                    queues_.erase(it);
                }
            }
            if (queueToRelease) {
                ScarlettCommandQueue::Release(queueToRelease);
            }
        }
    }

    void FlushForCommandList(const ScarlettCommandList* list) noexcept
    {
        if (!list || !HasAnyHeld()) {
            return;
        }
        FlushReferencing(list);
    }

    void FlushForAllocator(const ID3D12CommandAllocator* allocator) noexcept
    {
        if (!allocator || !HasAnyHeld()) {
            return;
        }
        FlushReferencing(allocator);
    }

private:
    // Select one matching queue at a time: no temporary vector, no allocation
    // failure that can silently omit a queue, and a reference across unlock.
    template <typename Object>
    void FlushReferencing(const Object* object) noexcept
    {
        for (;;) {
            ScarlettCommandQueue* match = nullptr;
            {
                std::lock_guard lock(mutex_);
                for (const auto& [queue, state] : queues_) {
                    if (!state) continue;
                    const bool active = state->inFlight && state->inFlight->References(object);
                    const bool pending = std::any_of(state->ops.begin(), state->ops.end(),
                        [object](const auto& op) { return op.References(object); });
                    if (active || pending) {
                        match = queue;
                        ScarlettCommandQueue::AddRef(match);
                        break;
                    }
                }
            }
            if (!match) return;
            if constexpr (std::is_same_v<Object, ScarlettCommandList>)
                FlushQueue(match, false, 0, object, nullptr);
            else
                FlushQueue(match, false, 0, nullptr, object);
            ScarlettCommandQueue::Release(match);
            if (IsProcessShuttingDownForQueueWorkers() || IsDeviceRemovedObserved()) return;
        }
    }

    void DiscardAllHeldOnDeviceRemoved() noexcept
    {
        std::vector<HeldQueueOp> dropped;
        std::vector<ScarlettCommandQueue*> queuesToRelease;
        {
            std::lock_guard lock(mutex_);
            for (auto it = queues_.begin(); it != queues_.end();) {
                auto& state = it->second;
                if (state && !state->ops.empty()) {
                    const size_t n = state->ops.size();
                    while (!state->ops.empty()) {
                        try {
                            dropped.push_back(std::move(state->ops.front()));
                        } catch (...) {
                        }
                        state->ops.pop_front();
                    }
                    state->drainDeadline = 0;
                    if (n > 0u) {
                        totalHeldOps_.fetch_sub(static_cast<uint64_t>(n), std::memory_order_acq_rel);
                    }
                }
                if (!state || (!state->draining && state->ops.empty())) {
                    if (state && state->holdsQueueRef) {
                        state->holdsQueueRef = false;
                        queuesToRelease.push_back(it->first);
                    }
                    it = queues_.erase(it);
                } else {
                    ++it;
                }
            }
            cv_.notify_all();
        }
        for (ScarlettCommandQueue* q : queuesToRelease) {
            ScarlettCommandQueue::Release(q);
        }
    }

    void DrainQueueOwned(ScarlettCommandQueue* queue) noexcept
    {
        std::vector<RequiredCrossQueueFenceWait> fenceWaits;
        for (;;) {
            if (IsDeviceRemovedObserved()) {
                std::deque<HeldQueueOp> dropped;
                ScarlettCommandQueue* queueToRelease = nullptr;
                {
                    std::lock_guard lock(mutex_);
                    const auto it = queues_.find(queue);
                    if (it != queues_.end() && it->second) {
                        const size_t n = it->second->ops.size();
                        dropped.swap(it->second->ops);
                        it->second->draining = false;
                        it->second->drainDeadline = 0;
                        it->second->inFlight = nullptr;
                        if (n > 0u) {
                            totalHeldOps_.fetch_sub(static_cast<uint64_t>(n), std::memory_order_acq_rel);
                        }
                        if (it->second->holdsQueueRef) {
                            queueToRelease = it->first;
                            it->second->holdsQueueRef = false;
                        }
                        queues_.erase(it);
                    }
                    cv_.notify_all();
                }
                if (queueToRelease) {
                    ScarlettCommandQueue::Release(queueToRelease);
                }
                return;
            }
            HeldQueueOp op{};
            bool hasOp = false;
            bool unresolvedForcedWait = false;
            ScarlettCommandQueue* queueToRelease = nullptr;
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
                    q.drainDeadline = 0;
                    if (q.holdsQueueRef) {
                        queueToRelease = it->first;
                        q.holdsQueueRef = false;
                    }
                    queues_.erase(it);
                    cv_.notify_all();
                } else {
                    HeldQueueOp& front = q.ops.front();
                    const bool failed = FAILED(queue->dependencyFailure.load(std::memory_order_acquire));
                    bool ready = failed;
                    if (!failed && front.kind == HeldQueueOp::Kind::Wait) {
                        const HRESULT status = CheckTitleFenceWait(queue, front.fence.Get(), front.fenceValue);
                        if (FAILED(status)) RecordQueueDependencyFailure(queue, status);
                        ready = status != S_FALSE;
                    } else if (!failed && front.kind == HeldQueueOp::Kind::Signal) {
                        ready = CheckSignalPublication(queue) != S_FALSE;
                    }
                    if (!ready && front.kind == HeldQueueOp::Kind::Exec) {
                        ready = true;
                        for (const auto& w : front.waits) {
                            if (!GpuValueSyncHub::Instance().TryResolveWait(queue, w, fenceWaits)) {
                                ready = false;
                                break;
                            }
                        }
                    }
                    const bool expired = q.drainDeadline && GetTickCount64() >= q.drainDeadline;
                    if (!ready && !expired) {
                        const UINT64 now = GetTickCount64();
                        if (q.lastBlockedLog == 0 || now - q.lastBlockedLog >= 100 || q.lastBlockedDepth != q.ops.size()) {
                            q.lastBlockedLog = now;
                            q.lastBlockedDepth = q.ops.size();
                            sync_diag::Note(sync_diag::HeldBlocked, sync_diag::Ptr(queue), q.ops.size(),
                                front.waits.size(), front.frameToken, totalHeldOps_.load(std::memory_order_relaxed));
                            sync_diag::Note(sync_diag::HeldFront, sync_diag::Ptr(queue),
                                static_cast<UINT64>(front.kind), sync_diag::Ptr(front.fence.Get()),
                                front.fenceValue, front.lists.empty() ? 0 : sync_diag::Ptr(front.lists.front()));
                        }
                        if (q.recheckNeeded) continue;
                        q.draining = false;
                        cv_.notify_all();
                        return;
                    }
                    // Only an actual expired mandatory drain can reject an
                    // unresolved wait. Never run the consumer speculatively.
                    unresolvedForcedWait = !ready;
                    sync_diag::Note(sync_diag::HeldReady, sync_diag::Ptr(queue), q.ops.size(),
                        front.waits.size(), front.frameToken, ready, static_cast<UINT64>(front.kind));
                    op = std::move(front);
                    q.ops.pop_front();
                    activeDrainingCount_.fetch_add(1ull, std::memory_order_acq_rel);
                    totalHeldOps_.fetch_sub(1ull, std::memory_order_acq_rel);
                    if (q.ops.empty()) {
                        q.drainDeadline = 0;
                    }
                    q.inFlight = &op;
                    hasOp = true;
                }
            }
            if (queueToRelease) {
                ScarlettCommandQueue::Release(queueToRelease);
                return;
            }
            if (!hasOp) {
                return;
            }
            bool retrySignal = false;
            if (unresolvedForcedWait) {
                RecordQueueDependencyFailure(queue, HRESULT_FROM_WIN32(ERROR_TIMEOUT));
            } else if (op.kind == HeldQueueOp::Kind::Signal) {
                const HRESULT hr = SignalImmediate(queue, op.fence.Get(), op.fenceValue);
                retrySignal = hr == S_FALSE;
                if (!retrySignal) RecordQueueDependencyFailure(queue, hr);
            } else if (op.kind == HeldQueueOp::Kind::Wait) {
                // Readiness was established before removing this packet.
                // No native wait remains that could obstruct other queues.
                // Fence completion is the real synchronization, not a fake signal.
                sync_diag::Note(sync_diag::TitleFenceWait, sync_diag::Ptr(queue),
                    sync_diag::Ptr(op.fence.Get()), op.fenceValue, 1);
            } else if (SUCCEEDED(EnqueueRequiredFenceWaits(queue, fenceWaits))) {
                if (!op.lists.empty()) {
                    ExecuteCommandListsImmediate(
                        queue, static_cast<UINT>(op.lists.size()), op.lists.data(), op.frameToken, op.flags);
                }
            }
            {
                std::lock_guard lock(mutex_);
                const auto it = queues_.find(queue);
                if (it != queues_.end() && it->second) {
                    it->second->inFlight = nullptr;
                    if (retrySignal) {
                        // Publication changed between the readiness check and
                        // native submission. Preserve FIFO and retry later.
                        try {
                            it->second->ops.push_front(std::move(op));
                            totalHeldOps_.fetch_add(1ull, std::memory_order_release);
                            it->second->draining = false;
                        } catch (...) {
                            retrySignal = false;
                            RecordQueueDependencyFailure(queue, E_OUTOFMEMORY);
                        }
                    }
                }
                activeDrainingCount_.fetch_sub(1ull, std::memory_order_acq_rel);
                cv_.notify_all();
            }
            if (retrySignal) return;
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
struct OrderedAsyncOp : QueueSubmissionPacket {
    uint64_t seq = 0ull;
    ScarlettCommandQueue* queue = nullptr;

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
        ReleaseReferences();
        if (queue) {
            ScarlettCommandQueue::Release(queue);
        }
    }

private:
    void Swap(OrderedAsyncOp& other) noexcept
    {
        using std::swap;
        QueueSubmissionPacket::Swap(other);
        swap(seq, other.seq);
        swap(queue, other.queue);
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

    bool EnsureHeldPolling() noexcept
    {
        bool justStarted = false;
        {
            std::lock_guard lock(mutex_);
            if (!EnsureWorkerStartedLocked(justStarted)) return false;
        }
        workerCv_.notify_one();
        return true;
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
        if (!self || !self->desktop || !lists || count == 0u ||
            !(flags == 0u || flags == 3u) ||
            IsProcessShuttingDownForQueueWorkers() ||
            IsDeviceRemovedObserved()) {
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
        if (FAILED(op.CaptureLists(count, lists))) {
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
            // If any list in this batch is already pending or in-flight in the async lane,
            // fall back to ordered synchronous submission. Preparation still uses
            // mutable per-list state and must not overlap another execution of it.
            if (HasAnyListActiveLocked(op.lists)) {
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
                    suspendedQueues_.find(self) != suspendedQueues_.end() ||
                    HasAnyListActiveLocked(op.lists)) {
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
            // For Signal, only queue when this queue has prior queued/in-flight ops so an idle
            // queue signals immediately. For Wait, queue whenever ANY queue has pending/in-flight
            // ops to preserve strict global FIFO order across cross-queue Signal -> Wait pairs.
            const bool mustOrder = (kind == OrderedAsyncOp::Kind::Wait)
                ? (!ops_.empty() || inFlightSeq_ != 0ull)
                : HasQueueOpsLocked(self);
            if (!mustOrder) {
                return false;
            }
            if (suspendedQueues_.find(self) != suspendedQueues_.end() ||
                !EnsureWorkerStartedLocked(logWorkerStarted) ||
                ops_.size() >= static_cast<size_t>(OrderedAsyncSubmitMaxDepth())) {
                // Fence operations share the same bound as command packets.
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
            // Wait may depend on a different queue's earlier Signal. A
            // per-queue drain alone does not preserve the global lane order.
            if (kind == OrderedAsyncOp::Kind::Wait) DrainAll(DrainReason::Fallback);
            else FlushQueue(self, /*eraseAfter=*/false);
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

    HRESULT FlushQueue(const ScarlettCommandQueue* queue, bool eraseAfter, DWORD timeoutMs = INFINITE) noexcept
    {
        if (!queue) {
            return E_INVALIDARG;
        }
        if (IsOnWorkerThread()) {
            if (eraseAfter) {
                std::lock_guard<std::mutex> lock(mutex_);
                suspendedQueues_.erase(queue);
            }
            return S_OK;
        }
        if (!eraseAfter && !HasPendingOrInFlight()) {
            return S_OK;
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
            const HRESULT hr = WaitForSeqLocked(lock, targetSeq, phaseProfile, timeoutMs);
            if (FAILED(hr) && !eraseAfter) return hr;
        }
        if (eraseAfter) {
            suspendedQueues_.erase(queue);
        }
        return S_OK;
    }

    HRESULT FlushForCommandList(const ScarlettCommandList* list) noexcept
    {
        if (!list || IsOnWorkerThread() || !HasPendingOrInFlight()) return S_OK;
        return FlushReferencing(list);
    }

    HRESULT FlushForAllocator(const ID3D12CommandAllocator* allocator) noexcept
    {
        if (!allocator || IsOnWorkerThread() || !HasPendingOrInFlight()) return S_OK;
        return FlushReferencing(allocator);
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

    template <typename Object>
    HRESULT FlushReferencing(const Object* object) noexcept
    {
        const bool phaseProfile = Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
        std::unique_lock<std::mutex> lock(mutex_);
        uint64_t targetSeq = inFlightPacket_ && inFlightPacket_->References(object) ? inFlightSeq_ : 0ull;
        for (const auto& op : ops_) {
            if (op.References(object)) targetSeq = op.seq;
        }
        if (targetSeq == 0ull) return S_OK;
        drainedByListFlush_.fetch_add(1ull, std::memory_order_relaxed);
        return WaitForSeqLocked(lock, targetSeq, phaseProfile, 5000u);
    }

    bool HasAnyListActiveLocked(const std::vector<void*>& candidateLists) const noexcept
    {
        for (void* raw : candidateLists) {
            const auto* list = static_cast<const ScarlettCommandList*>(raw);
            if (inFlightPacket_ && inFlightPacket_->References(list)) return true;
            for (const auto& op : ops_) {
                if (op.References(list)) return true;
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
        pc_compat::ScarlettCommandAllocator::SetPreResetFlushCallback(&FlushOrderedAsyncSubmissionsForAllocator);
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

    HRESULT WaitForSeqLocked(
        std::unique_lock<std::mutex>& lock,
        uint64_t targetSeq,
        bool phaseProfile,
        DWORD timeoutMs = INFINITE) noexcept
    {
        if (completedSeq_ >= targetSeq) return S_OK;
        const uint64_t waitStart = phaseProfile ? QueryTicks() : 0ull;
        const UINT64 start = GetTickCount64();
        HRESULT result = S_OK;
        while (completedSeq_ < targetSeq) {
            if (workerFailed_ || IsProcessShuttingDownForQueueWorkers()) {
                result = HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
                break;
            }
            DWORD slice = 250u;
            if (timeoutMs != INFINITE) {
                const UINT64 elapsed = GetTickCount64() - start;
                if (elapsed >= timeoutMs) {
                    result = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                    break;
                }
                slice = (std::min)(slice, static_cast<DWORD>(timeoutMs - elapsed));
            }
            doneCv_.wait_for(lock, std::chrono::milliseconds(slice));
        }
        if (phaseProfile) {
            const uint64_t waitEnd = QueryTicks();
            if (waitEnd > waitStart) {
                callerWaitTicks_.fetch_add(waitEnd - waitStart, std::memory_order_relaxed);
            }
        }
        return result;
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
    // The worker owns the immutable packet while it is visible under mutex_.
    const QueueSubmissionPacket* inFlightPacket_ = nullptr;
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

bool EnsureHeldQueuePolling() noexcept
{
    auto* lane = OrderedAsyncSubmitLane::Instance();
    return lane && lane->EnsureHeldPolling();
}

void OrderedAsyncSubmitLane::WorkerLoop() noexcept
{
    OnWorkerFlag() = true;
    for (;;) {
        if (IsProcessShuttingDownForQueueWorkers()) {
            std::lock_guard<std::mutex> lock(mutex_);
            workerFailed_ = true;
            spaceCv_.notify_all();
            doneCv_.notify_all();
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
                        return !ops_.empty() || HeldQueueHub::Instance().HasAnyHeld() ||
                            IsProcessShuttingDownForQueueWorkers();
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
                    inFlightPacket_ = &op;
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
                    RecordQueueDependencyFailure(op.queue, SignalSynchronousDispatch(
                        op.queue, op.fence.Get(), op.fenceValue));
                }
                break;
            case OrderedAsyncOp::Kind::Wait:
                if (op.fence) {
                    RecordQueueDependencyFailure(op.queue, WaitSynchronousDispatch(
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

        // Native submission and its fence tracking have finished. Stop exposing
        // the packet before releasing references, which may reenter the scheduler.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            inFlightPacket_ = nullptr;
        }
        op = OrderedAsyncOp{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            completedSeq_ = finishedSeq;
            inFlightSeq_ = 0ull;
            inFlightQueue_ = nullptr;
            pendingOrInFlight_.fetch_sub(1ull, std::memory_order_acq_rel);
            doneCv_.notify_all();
        }
    }
}

// Strict Direct <-> Compute cross-queue GPU fence serializer.
// Eliminates D3D12 ERROR #1047 concurrent write hazards when Xbox titles rely on
// implicit/in-memory synchronization between ScarlettQueue_Direct and ScarlettQueue_Compute.
class CrossQueueWriteSerializer final {
public:
    static CrossQueueWriteSerializer& Instance() noexcept
    {
        static CrossQueueWriteSerializer* s_inst = new CrossQueueWriteSerializer();
        return *s_inst;
    }

    struct ScopedSubmit {
        CrossQueueWriteSerializer* owner = nullptr;
        ScarlettCommandQueue* queue = nullptr;
        std::unique_lock<std::mutex> lock;
        HRESULT status = S_OK;

        ScopedSubmit() = default;
        ScopedSubmit(ScopedSubmit&&) noexcept = default;

        HRESULT Finish(bool submitted, const ComPtr<ID3D12Fence>& fence, UINT64 value) noexcept
        {
            if (!lock.owns_lock()) {
                return status;
            }
            ComPtr<ID3D12Fence> oldFence;
            if (submitted) {
                if (fence && value) {
                    // The queue's retirement marker already covers the same GPU
                    // writes. CPU writeback publication has its own timeline.
                    if (owner->fence_.Get() != fence.Get()) {
                        oldFence = std::move(owner->fence_);
                        owner->fence_ = fence;
                    }
                    owner->lastSignaledValue_ = value;
                    owner->lastWriterQueue_ = queue->desktop.Get();
                } else {
                    status = E_FAIL;
                    owner->orderingFailure_ = status;
                }
            }
            lock.unlock();
            return status;
        }

        ~ScopedSubmit() noexcept
        {
            Finish(false, {}, 0);
        }
    };

    ScopedSubmit BeginSubmit(
        ID3D12Device* device,
        ScarlettCommandQueue* queue,
        D3D12_COMMAND_LIST_TYPE queueType) noexcept
    {
        ScopedSubmit guard{};
        if (!device || !queue || !queue->desktop) {
            return guard;
        }
        if (queueType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
            queueType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            return guard;
        }
        std::unique_lock lock(mutex_);
        if (device_ != device) {
            fence_.Reset();
            device_ = device;
            lastWriterQueue_ = nullptr;
            lastSignaledValue_ = 0ull;
            orderingFailure_ = S_OK;
        }
        if (FAILED(orderingFailure_)) {
            guard.status = orderingFailure_;
            return guard;
        }
        if (lastWriterQueue_ != queue->desktop.Get() &&
            lastSignaledValue_ > 0ull) {
            guard.status = queue->submission.WaitExternalFence(fence_.Get(), lastSignaledValue_);
            if (FAILED(guard.status)) {
                return guard;
            }
        }
        guard.owner = this;
        guard.queue = queue;
        guard.lock = std::move(lock);
        return guard;
    }

    // Called after the queue submission destructor drains its native markers.
    // A completed last writer needs no global fence or device-lifetime hold.
    void ForgetQueue(ID3D12CommandQueue* queue) noexcept
    {
        ComPtr<ID3D12Fence> retired;
        {
            std::lock_guard lock(mutex_);
            if (!queue || lastWriterQueue_ != queue) return;
            // Do not confuse a later queue allocated at the same address with
            // the old writer, even on an unsuccessful teardown.
            lastWriterQueue_ = nullptr;
            if (!fence_ || FAILED(orderingFailure_)) return;
            const UINT64 completed = fence_->GetCompletedValue();
            if (completed == UINT64_MAX || completed < lastSignaledValue_) return;
            retired = std::move(fence_);
            device_ = nullptr;
            lastSignaledValue_ = 0;
        }
        // Release the COM fence outside the ordering lock.
    }

private:
    CrossQueueWriteSerializer() noexcept = default;

    std::mutex mutex_;
    ID3D12Device* device_ = nullptr;
    ComPtr<ID3D12Fence> fence_;
    ID3D12CommandQueue* lastWriterQueue_ = nullptr;
    UINT64 lastSignaledValue_ = 0ull;
    HRESULT orderingFailure_ = S_OK;
};

// A GPU marker only makes readback bytes available to the retirement worker.
// The title fence must also cover that worker's publication to title memory.
class QueueWritebackTimeline final {
public:
    using Point = pc_compat::DeferredPublicationPoint;

    static QueueWritebackTimeline& Instance()
    {
        static auto* instance = new QueueWritebackTimeline();
        return *instance;
    }

    // Order CPU publications across retire workers and arena upload prologues.
    struct PendingReadbacks {
        ComPtr<ID3D12Device> device;
        Point point;
        std::vector<pc_compat::ReadbackPublicationRange> ranges;
        HRESULT error = S_OK;
    };
    struct ReadbackOrderGuard {
        QueueWritebackTimeline* owner = nullptr;
        std::unique_lock<std::mutex> lock;
        bool nativeExecuted = false;

        HRESULT Prepare(QueueWritebackTimeline& timeline, ID3D12Device* device,
            const Point& point, std::span<const pc_compat::PlacedBufferReadback> readbacks,
            bool consumesArenaUploads)
        {
            if (!device || (!readbacks.empty() && !point.fence)) return E_INVALIDARG;
            PendingReadbacks next{};
            next.point = point;
            next.device = device;
            HRESULT hr = S_OK;
            for (const auto& rb : readbacks) {
                rb.AppendPublicationRanges(next.ranges);
            }
            if (!readbacks.empty() && next.ranges.empty()) return E_INVALIDARG;
            std::sort(next.ranges.begin(), next.ranges.end(), [](const auto& a, const auto& b) {
                return a.begin < b.begin;
            });
            size_t used = 0;
            for (const auto range : next.ranges) {
                if (used && range.begin <= next.ranges[used - 1].end)
                    next.ranges[used - 1].end = (std::max)(next.ranges[used - 1].end, range.end);
                else next.ranges[used++] = range;
            }
            next.ranges.resize(used);
            lock = std::unique_lock<std::mutex>(timeline.readbackOrderMutex_);
            auto& pending = timeline.pendingReadbacks_;
            const UINT64 deadline = GetTickCount64() + 5000u;
            for (;;) {
                std::erase_if(pending, [](const auto& item) {
                    return SUCCEEDED(item.error) && pc_compat::CheckFenceProgress(
                        item.point.fence.Get(), item.point.value, item.device.Get(), item.point.status.get()) == S_OK;
                });
                // Arena upload currently covers any dirty page. Other
                // readbacks need only wait for overlapping physical ranges.
                Point waitPoint;
                for (const auto& item : pending) {
                    if (item.device.Get() != next.device.Get()) continue;
                    bool overlaps = consumesArenaUploads;
                    size_t a = 0, b = 0;
                    while (!overlaps && a < item.ranges.size() && b < next.ranges.size()) {
                        const auto& old = item.ranges[a];
                        const auto& now = next.ranges[b];
                        if (old.Overlaps(now)) overlaps = true;
                        else if (old.end <= now.begin) ++a;
                        else ++b;
                    }
                    if (!overlaps) continue;
                    if (FAILED(item.error)) return item.error;
                    hr = pc_compat::CheckFenceProgress(item.point.fence.Get(), item.point.value,
                        next.device.Get(), item.point.status.get());
                    if (IsDeviceRemovedHResult(hr)) MarkDeviceRemovedObserved(hr);
                    if (FAILED(hr)) return hr;
                    if (hr == S_FALSE) {
                        waitPoint = item.point;
                        break;
                    }
                }
                if (!waitPoint) break;

                // Retain the point, not a reference into the mutable ledger.
                // Other queues can submit and retire while we await publication.
                lock.unlock();
                const UINT64 now = GetTickCount64();
                if (now >= deadline) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                hr = WaitFenceBoundedOrDeviceRemoved(waitPoint.fence.Get(), waitPoint.value,
                    next.device.Get(), static_cast<DWORD>(deadline - now), waitPoint.status.get());
                if (FAILED(hr)) return hr;
                lock.lock();
                // Re-scan for conflicting publications inserted during the wait.
            }
            // A read-only consumer holds the ordering lock through submission
            // but has no publication point of its own to insert in the ledger.
            if (!readbacks.empty()) {
                pending.push_back(std::move(next));
                owner = &timeline;
            }
            return S_OK;
        }
        void Finish(bool attached, HRESULT status) noexcept
        {
            if (owner) {
                if (!attached) {
                    if (nativeExecuted) owner->pendingReadbacks_.back().error = FAILED(status) ? status : E_FAIL;
                    else owner->pendingReadbacks_.pop_back();
                }
                owner = nullptr;
            }
            if (lock.owns_lock()) lock.unlock();
        }
        ~ReadbackOrderGuard() { Finish(false, E_FAIL); }
    };

    // Serialize native Execute/attach and title Signal on the same queue. The
    // retirement worker never takes this lock, so it can finish publication independently.
    std::unique_lock<std::mutex> LockSubmission(const ScarlettCommandQueue* queue)
    {
        return std::unique_lock<std::mutex>(queue->publicationSubmitMutex);
    }

    HRESULT Reserve(ScarlettCommandQueue* queue, ID3D12Device* device, Point& point)
    {
        ComPtr<ID3D12Device> deviceRef;
        if (!device) {
            const HRESULT hr = queue->desktop->GetDevice(IID_PPV_ARGS(deviceRef.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            device = deviceRef.Get();
        }
        std::lock_guard lock(mutex_);
        auto& entry = entries_[queue];
        if (!entry.submitted.status) entry.submitted.status = std::make_shared<std::atomic<HRESULT>>(S_OK);
        const HRESULT publicationHr = entry.submitted.status->load(std::memory_order_acquire);
        if (FAILED(publicationHr)) return publicationHr;
        if (!entry.submitted.fence) {
            const HRESULT hr = device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE,
                IID_PPV_ARGS(entry.submitted.fence.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
        }
        if (entry.nextValue == (std::numeric_limits<UINT64>::max)() - 1ull) {
            return E_BOUNDS;
        }
        point = {entry.submitted.fence, ++entry.nextValue, entry.submitted.status};
        return S_OK;
    }

    void Commit(ScarlettCommandQueue* queue, const Point& point, HRESULT status,
                ID3D12Fence* gpuFence = nullptr, UINT64 gpuValue = 0)
    {
        std::lock_guard lock(mutex_);
        auto& entry = entries_.at(queue);
        if (SUCCEEDED(status)) {
            entry.submitted.value = point.value;
            if (sync_diag::ActiveRing()) {
                entry.diagnosticGpuFence = gpuFence;
                entry.diagnosticGpuValue = gpuValue;
                entry.lastPendingLog = 0;
                sync_diag::Note(sync_diag::PublicationCommit, sync_diag::Ptr(queue),
                    sync_diag::Ptr(point.fence.Get()), point.value,
                    sync_diag::Ptr(gpuFence), gpuValue);
            }
        } else {
            HRESULT expected = S_OK;
            entry.submitted.status->compare_exchange_strong(expected, status, std::memory_order_acq_rel);
        }
    }

    // S_FALSE means publication is pending, not a submission failure.
    HRESULT CheckSignalPublication(ScarlettCommandQueue* queue) noexcept
    {
        Point pending;
        ComPtr<ID3D12Fence> gpuFence;
        UINT64 gpuValue = 0;
        bool sample = false;
        {
            std::lock_guard lock(mutex_);
            const auto it = entries_.find(queue);
            if (it == entries_.end()) {
                return S_OK;
            }
            auto& entry = it->second;
            if (entry.submitted.status) {
                const HRESULT hr = entry.submitted.status->load(std::memory_order_acquire);
                if (FAILED(hr)) return hr;
            }
            if (!entry.submitted.value) {
                return S_OK;
            }
            pending = entry.submitted;
            if (sync_diag::ActiveRing()) {
                const UINT64 now = GetTickCount64();
                if (!entry.lastPendingLog || now - entry.lastPendingLog >= 100) {
                    entry.lastPendingLog = now;
                    gpuFence = entry.diagnosticGpuFence;
                    gpuValue = entry.diagnosticGpuValue;
                    sample = true;
                }
            }
        }
        const HRESULT hr = pc_compat::CheckFenceProgress(
            pending.fence.Get(), pending.value, nullptr, pending.status.get());
        if (IsDeviceRemovedHResult(hr)) MarkDeviceRemovedObserved(hr);
        if (hr == S_FALSE && sample) {
            sync_diag::Note(sync_diag::PublicationPending,
                sync_diag::Ptr(queue), sync_diag::Ptr(pending.fence.Get()), pending.value,
                pending.fence->GetCompletedValue(), sync_diag::Ptr(gpuFence.Get()), gpuValue,
                gpuFence ? gpuFence->GetCompletedValue() : 0);
            queue->submission.SampleDiagnosticProgress();
        }
        return hr;
    }

    void ForgetQueue(ScarlettCommandQueue* queue)
    {
        std::lock_guard lock(mutex_);
        entries_.erase(queue);
    }

    // Present and page-table flush retain their short best-effort budget. They
    // wait on actual CPU publication and never hold registry or submission locks.
    void EnsureLanded(DWORD budgetMs)
    {
        if (IsProcessShuttingDownForQueueWorkers() || IsDeviceRemovedObserved()) {
            return;
        }
        std::vector<Point> pending;
        {
            std::lock_guard lock(mutex_);
            for (const auto& [queue, entry] : entries_) {
                (void)queue;
                if (!entry.submitted.value) continue;
                const HRESULT hr = pc_compat::CheckFenceProgress(entry.submitted.fence.Get(),
                    entry.submitted.value, nullptr, entry.submitted.status.get());
                if (IsDeviceRemovedHResult(hr)) {
                    MarkDeviceRemovedObserved(hr);
                    return;
                }
                if (hr == S_FALSE) pending.push_back(entry.submitted);
            }
        }
        const UINT64 deadline = GetTickCount64() + budgetMs;
        for (const auto& point : pending) {
            const UINT64 now = GetTickCount64();
            if (now >= deadline) return;
            const HRESULT hr = WaitFenceBoundedOrDeviceRemoved(point.fence.Get(), point.value, nullptr,
                static_cast<DWORD>(deadline - now), point.status.get());
            if (FAILED(hr)) return;
        }
    }

private:
    struct Entry {
        Point submitted;
        UINT64 nextValue = 0ull;
        ComPtr<ID3D12Fence> diagnosticGpuFence;
        UINT64 diagnosticGpuValue = 0;
        UINT64 lastPendingLog = 0;
    };

    std::mutex readbackOrderMutex_;
    std::vector<PendingReadbacks> pendingReadbacks_;
    std::mutex mutex_;
    std::unordered_map<ScarlettCommandQueue*, Entry> entries_;
};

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
        GpuValueSyncHub::Instance().ForgetQueue(self);
        QueueWritebackTimeline::Instance().ForgetQueue(self);
        // Keep the queue identity stable until native retirement is finished.
        const auto retiringQueue = self->desktop;
        delete self;
        CrossQueueWriteSerializer::Instance().ForgetQueue(retiringQueue.Get());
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

HRESULT CheckSignalPublication(ScarlettCommandQueue* queue) noexcept
{
    return QueueWritebackTimeline::Instance().CheckSignalPublication(queue);
}

HRESULT SignalImmediate(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    if (!fence) {
        return E_POINTER;
    }
    HRESULT observedRemoved = S_OK;
    if (IsDeviceRemovedObserved(&observedRemoved)) {
        return observedRemoved;
    }
    auto& writebacks = QueueWritebackTimeline::Instance();
    const auto order = writebacks.LockSubmission(self);
    const HRESULT dependencyHr = self->dependencyFailure.load(std::memory_order_acquire);
    if (FAILED(dependencyHr)) return dependencyHr;
    const auto native = pc_compat::ScarlettFence::NativeReference(fence);
    HRESULT hr = writebacks.CheckSignalPublication(self);
    if (hr == S_FALSE) return hr;
    if (SUCCEEDED(hr)) {
        hr = native.Get() != fence ? self->submission.SignalExternalFence(native.Get(), value)
            : self->submission.WithActiveQueue([fence, value](ID3D12CommandQueue* queue) {
                return queue->Signal(fence, value);
            });
    }
    // Avoid flooding the ring with tens of thousands of ordinary frame
    // signals. The held-front trace records the actual blocked signal.
    if (FAILED(hr)) sync_diag::Note(sync_diag::TitleFenceSignal, sync_diag::Ptr(self),
        sync_diag::Ptr(fence), value, static_cast<UINT32>(hr));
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

HRESULT CheckTitleFenceWait(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value) noexcept
{
    HRESULT observedRemoved = S_OK;
    if (IsDeviceRemovedObserved(&observedRemoved)) return observedRemoved;
    const HRESULT dependencyHr = self->dependencyFailure.load(std::memory_order_acquire);
    if (FAILED(dependencyHr)) return dependencyHr;
    const auto native = pc_compat::ScarlettFence::NativeReference(fence);
    const HRESULT hr = pc_compat::CheckFenceProgress(native.Get(), value);
    if (IsDeviceRemovedHResult(hr)) MarkDeviceRemovedObserved(hr);
    return hr;
}

// Signal and Wait have distinct native semantics but the same held-queue
// ordering contract. Keep admission and deferred ownership in one place.
HRESULT DispatchSynchronousFenceOp(ScarlettCommandQueue* self, ID3D12Fence* fence,
                                  UINT64 value, HeldQueueOp::Kind kind)
{
    if (!self || !fence) return E_POINTER;
    auto makeOp = [&] {
        HeldQueueOp op{};
        op.kind = kind;
        op.fence = fence;
        op.fenceValue = value;
        return op;
    };
    auto& held = HeldQueueHub::Instance();
    if (held.HasAnyHeld() && held.TryEnqueueIfQueueHeldOrDraining(self, makeOp())) {
        return S_OK;
    }
    const bool signal = kind == HeldQueueOp::Kind::Signal;
    const HRESULT hr = signal ? SignalImmediate(self, fence, value)
                              : CheckTitleFenceWait(self, fence, value);
    if (!signal) {
        sync_diag::Note(sync_diag::TitleFenceWait, sync_diag::Ptr(self),
            sync_diag::Ptr(fence), value, hr == S_OK, static_cast<UINT32>(hr));
    }
    if (hr != S_FALSE) return hr;
    if (!held.TryEnqueueIfQueueHeldOrDraining(self, makeOp(), false)) {
        HRESULT removed = DXGI_ERROR_DEVICE_REMOVED;
        IsDeviceRemovedObserved(&removed);
        return removed;
    }
    return self->dependencyFailure.load(std::memory_order_acquire);
}

HRESULT SignalSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    return DispatchSynchronousFenceOp(self, fence, value, HeldQueueOp::Kind::Signal);
}

HRESULT WaitSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    return DispatchSynchronousFenceOp(self, fence, value, HeldQueueOp::Kind::Wait);
}

HRESULT DispatchTitleFenceOp(ScarlettCommandQueue* self, ID3D12Fence* fence,
                             UINT64 value, bool signal)
{
    if (!self || !fence) return E_POINTER;
    const HRESULT dependencyHr = self->dependencyFailure.load(std::memory_order_acquire);
    if (FAILED(dependencyHr)) return dependencyHr;
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            HRESULT observedRemoved = S_OK;
            if (IsDeviceRemovedObserved(&observedRemoved)) return observedRemoved;
            if (asyncLane->TryEnqueueFenceOpIfQueueActive(
                    signal ? OrderedAsyncOp::Kind::Signal : OrderedAsyncOp::Kind::Wait,
                    self, fence, value)) {
                return S_OK;
            }
        }
    }
    return signal ? SignalSynchronousDispatch(self, fence, value)
                  : WaitSynchronousDispatch(self, fence, value);
}

HRESULT FlushTitleQueueAsyncLane(ScarlettCommandQueue* self)
{
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            return asyncLane->FlushQueue(self, /*eraseAfter=*/false, 5000u);
        }
    }
    return S_OK;
}

} // namespace

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::Signal(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    return DispatchTitleFenceOp(self, fence, value, true);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::Wait(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value)
{
    return DispatchTitleFenceOp(self, fence, value, false);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::PresentX(ScarlettCommandQueue* self, UINT count,
                                                         const pc_compat::ScarlettPresentPlane* planes, const void*)
{
    const HRESULT asyncHr = FlushTitleQueueAsyncLane(self);
    if (FAILED(asyncHr)) return asyncHr;
    HRESULT observedRemoved = S_OK;
    if (IsDeviceRemovedObserved(&observedRemoved)) {
        if (HeldQueueHub::Instance().HasAnyHeld()) {
            HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/true);
        }
        LogDeviceRemovedOnce(self, "PresentX", observedRemoved, count, 0ull);
        return observedRemoved;
    }
    if (HeldQueueHub::Instance().HasAnyHeld()) {
        // Present orders only its own queue and leaves a timed-out recording
        // retained for the producer to release later.
        const HRESULT flushHr = HeldQueueHub::Instance().WaitForRetained(self);
        if (FAILED(flushHr)) return flushHr;
    }
    const HRESULT dependencyHr = self->dependencyFailure.load(std::memory_order_acquire);
    if (FAILED(dependencyHr)) return dependencyHr;
    QueueWritebackTimeline::Instance().EnsureLanded(10u);
    GpuValueSyncHub::Instance().CollectCompleted();
    if (IsDeviceRemovedObserved(&observedRemoved)) return observedRemoved;
    EnsureDirectStorageWriteNotifyHooked();
    if (self->activePassShared) {
        self->activePassShared->frameCounter.fetch_add(1u, std::memory_order_relaxed);
    }
    static std::atomic<uint64_t> s_presentTrace{0};
    const bool logPresent = pc_compat::ShouldSampleHotTrace(s_presentTrace);
    if (logPresent) {
        pc_compat::Trace("[pc_compat] Scarlett PresentX planes=%u resources=%u",
                         count, count && planes ? planes->resourceCount : 0u);
        if (count == 1u && planes &&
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
            (void)gbCnt;
            const uint64_t hudGbCnt = trMesh;
            const uint64_t hudUiCnt = (trDraws >= tr3d) ? (trDraws - tr3d) : uiCnt;
            const uint64_t hudTotCnt = trDraws;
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
        // Scarlett present planes transition to COMMON (desktop PRESENT) before PresentX.
        const HRESULT status = self->presenter.Present(
            queue, count, planes, self->cachedDxgiFactory.Get(),
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        pc_compat::translated_gfx::LazyGraphicsPsoMaterializer::ResetFramePsoWaitBudget();
        if (SUCCEEDED(status)) {
            if (auto descBridge = LockExecDescriptorBridge()) {
                descBridge->RetireCompletedDirectCbvBounds(/*allowFlip=*/true);
            }
        }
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
        const UINT64 curMaintFrame = self->activePassShared
            ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
            : pc_compat::srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
        auto srvBackingHold = self->srvBacking.lock();
        auto descriptorsHold = self->descriptors.lock();
        cmdlist3d::uma_internal::MaybeRunPresentSmoothVramMaintenance(
            self->activePassShared,
            srvBackingHold.get(),
            descriptorsHold.get(),
            budget.get(),
            curMaintFrame);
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
        const uint64_t effectiveGbDraws = trMesh;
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
        const UINT64 telemetry3dDraws =
            (trMeshForTelemetry > 0u) ? trMeshForTelemetry : tr3dForTelemetry;
        if (had3dActivityThisFrame) {
            self->activePassShared->scene3dFramesPresented.fetch_add(1u, std::memory_order_relaxed);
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
    const HRESULT asyncHr = FlushTitleQueueAsyncLane(self);
    if (FAILED(asyncHr)) return asyncHr;
    const HRESULT heldHr = HeldQueueHub::Instance().WaitForRetained(self);
    if (FAILED(heldHr)) return heldHr;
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

// Flushes Scarlett GPU page-table mappings after XMemMapPhysicalPagesScatter.
HRESULT STDMETHODCALLTYPE ScarlettCommandQueue::FlushGpuPageTableX(
    ScarlettCommandQueue* self, UINT count, const void* ranges, UINT64 gpuBase, UINT pageCount, UINT flags) try
{
    (void)flags;
    if (count > 0u && ranges != nullptr && gpuBase != 0ull && pageCount > 0u) {
        if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
            if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
                asyncLane && asyncLane->HasPendingOrInFlight()) {
                asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::PageTable);
            }
        }
        QueueWritebackTimeline::Instance().EnsureLanded(25u);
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
    return S_OK;
}
catch (const std::bad_alloc&) {
    // The mappings are already applied. Drop cached UMA contents if the batch could not be built.
    InvalidateRecordedValueProducers(0ull, UINT64_MAX);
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
    HRESULT result = self ? self->dependencyFailure.load(std::memory_order_acquire) : E_POINTER;
    if (SUCCEEDED(result)) result = E_INVALIDARG;
    if (self && SUCCEEDED(self->dependencyFailure.load(std::memory_order_acquire)) &&
        lists && count && (flags == 0 || flags == 3)) {
        result = S_OK;
        try {
            struct ExecScratch {
                struct KeepAliveDedupSlot {
                    const IUnknown* ptr = nullptr;
                    uint32_t gen = 0u;
                };
                std::vector<ID3D12CommandList*> native;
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
                void RetainRecordingObjects(ScarlettCommandList& list)
                {
                    if (list.recordingOwner) {
                        // Sealed segments own immutable GPU references.
                        PushUniqueKeepAlive(reinterpret_cast<IUnknown*>(&list));
                        return;
                    }
                    PushUniqueKeepAlive(list.allocator.Get());
                    if (list.hasFrameWrites) {
                        for (auto* object : list.frameWrites.SubmissionObjects()) PushUniqueKeepAlive(object);
                    }
                    for (const auto& block : list.scratchArenaBlocks) PushUniqueKeepAlive(block.lifetime.Get());
                    const auto retain = [&](const auto& objects) {
                        for (const auto& object : objects) PushUniqueKeepAlive(object.Get());
                    };
                    retain(list.frameMarkerUploads);
                    retain(list.indexBufferUploads);
                    retain(list.transferResources);
                    retain(list.boundDescriptorHeaps);
                    retain(list.clearResources);
                    retain(list.dynamicTableLeases);
                    PushUniqueKeepAlive(list.slotMemoryReferences.Get());
                    list.vertexBufferStaging.AppendSubmissionObjects(tempAppend);
                    list.graphicsRecording.AppendSubmissionObjects(tempAppend);
                    list.computeRecording.AppendSubmissionObjects(tempAppend);
                    AppendRecordedSideSubmissionObjects(&list, tempAppend);
                    FlushTempAppend();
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
                bool active = true;
                ~ExecScratchGuard() noexcept { if (active) s.Reset(); }
                void Finish() noexcept { s.Reset(); active = false; }
            } scratchGuard{tlExecScratch};
            auto& native = tlExecScratch.native;
            auto& keepAlive = tlExecScratch.keepAlive;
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
                static thread_local const ScarlettCommandQueue* tlCachedQueueWrapper = nullptr;
                static thread_local ID3D12Device* tlCachedQueueDevice = nullptr;
                static thread_local D3D12_COMMAND_LIST_TYPE tlCachedQueueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
                if (tlCachedQueue == self->desktop.Get() &&
                    tlCachedQueueWrapper == self &&
                    tlCachedQueueDevice != nullptr) {
                    queueDesktopDevice = tlCachedQueueDevice;
                    queueType = tlCachedQueueType;
                } else {
                    ComPtr<ID3D12Device> dev;
                    if (SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
                        queueDesktopDevice = dev.Get();
                        queueType = self->desktop->GetDesc().Type;
                        tlCachedQueue = self->desktop.Get();
                        tlCachedQueueWrapper = self;
                        tlCachedQueueDevice = queueDesktopDevice;
                        tlCachedQueueType = queueType;
                    }
                }
                allListDevicesValidated = (queueDesktopDevice != nullptr);
            }
            ComPtr<ID3D12Fence> currentQueueFence;
            auto& guardedLists = tlExecScratch.guardedLists;
            {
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
                    for (auto* list : guardedLists) {
                        locks.emplace_back(list->translatedSubmitMutex);
                    }
                    HRESULT observedRemoved = S_OK;
                    if (IsDeviceRemovedObserved(&observedRemoved)) {
                        result = observedRemoved;
                    } else {
                        // Replaying the same native object still requires GPU
                        // completion. A distinct recording may use same-queue FIFO;
                        // preserve the older generation's cross-queue dependency.
                        UINT64 reuseWaitStart = 0ull;
                        constexpr UINT64 kRemovedValue = (std::numeric_limits<UINT64>::max)();
                        for (const auto* list : guardedLists) {
                            // Replaying a list can overwrite its staging bytes before the
                            // prior CPU completion callback has consumed them.
                            const auto& spare = list->nativeSpare;
                            ID3D12Fence* olderQueueFence = nullptr;
                            if (spare.fence && spare.value != 0ull) {
                                const UINT64 olderCompleted = spare.fence->GetCompletedValue();
                                if (olderCompleted == kRemovedValue || olderCompleted < spare.value) {
                                    if (!currentQueueFence) {
                                        currentQueueFence = self->submission.ReferenceCompletionFence();
                                    }
                                    if (spare.fence.Get() != currentQueueFence.Get()) {
                                        olderQueueFence = spare.fence.Get();
                                    }
                                }
                            }
                            const std::pair<ID3D12Fence*, UINT64> points[] = {
                                {olderQueueFence, spare.value},
                                {list->translatedSubmitFence.Get(), list->translatedSubmitValue},
                                {list->translatedReadbackFence.Get(), list->translatedReadbackValue},
                            };
                            for (const auto& [fence, target] : points) {
                                if (!fence || target == 0ull) continue;
                                const UINT64 completed = fence->GetCompletedValue();
                                if (completed != kRemovedValue && completed >= target) continue;
                                if (phaseProfileEnabled && reuseWaitStart == 0ull) {
                                    reuseWaitStart = queryNowTicks();
                                }
                                result = WaitFenceBoundedOrDeviceRemoved(fence, target, queueDesktopDevice);
                                if (FAILED(result)) break;
                            }
                            if (FAILED(result)) break;
                        }
                        if (reuseWaitStart != 0ull) {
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
                }
            }
            for (UINT i = 0; SUCCEEDED(result) && i < count; ++i) {
                const auto vtable = lists[i] ? *static_cast<const void* const*>(lists[i]) : nullptr;
                if (!IsScarlettCommandListVTable(vtable)) {
                    result = E_NOINTERFACE;
                    break;
                }
                const auto list = static_cast<ScarlettCommandList*>(lists[i]);
                if (!execDescriptors && list->descriptors) {
                    execDescriptors = list->descriptors.get();
                    RememberExecDescriptorBridge(list->descriptors);
                }
                if (!execUploader && list->umaUploader) {
                    execUploader = list->umaUploader.get();
                }
                std::span<const std::uint32_t> packets;
                const bool validStream = list->stream.Recorded(packets);
                const bool accepted = list->closed && SUCCEEDED(list->recordingStatus) &&
                    validStream && packets.empty();
                if (!accepted) {
                    pc_compat::Trace("[pc_compat] Scarlett queue list rejected queue=%p token=%llu flags=%u index=%u "
                        "list=%p native=%p rec=%llu closed=%u status=0x%08lX packets=%zu",
                        self->desktop.Get(), frameToken, flags, i,
                        list, list->desktop.Get(), list->recordingGeneration,
                        list->closed ? 1u : 0u, static_cast<DWORD>(list->recordingStatus), packets.size());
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
                native.push_back(list->desktop.Get());
                if (anyTimestamps) {
                    timestamps.push_back(&list->timestamps);
                }
                tlExecScratch.RetainRecordingObjects(*list);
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
                {
                    const size_t beforeWrites = recordedValueWrites.size();
                    const auto writes = RecordedCmdListValueWrites(list);
                    recordedValueWrites.insert(recordedValueWrites.end(), writes.begin(), writes.end());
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
                if (execDescriptors && execDescriptors->CpuCopyMirrorEnabled()) {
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
                    bool deferredTexDue = false;
                    if (fallbackSlots == 0u && execDescriptors->HasAnyShaderVisibleDeferredTexPending()) {
                        static std::atomic<ULONGLONG> s_lastDeferredTexSyncMs{0ull};
                        const ULONGLONG nowDefMs = ::GetTickCount64();
                        ULONGLONG prevDefMs = s_lastDeferredTexSyncMs.load(std::memory_order_relaxed);
                        if (nowDefMs >= prevDefMs + 16ull &&
                            s_lastDeferredTexSyncMs.compare_exchange_strong(
                                prevDefMs, nowDefMs,
                                std::memory_order_acq_rel, std::memory_order_relaxed)) {
                            deferredTexDue = true;
                        }
                    }
                    const bool needBindlessSync =
                        (fallbackSlots > 0u) ||
                        deferredTexDue ||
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
                // Resolve raw output candidates at submission, not at recording:
                // each replay needs fresh GPU snapshots and current VA identities.
                std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory> slotMemoryOwner;
                pc_compat::ScarlettTranslatedPageDirectory* slotMemory = nullptr;
                std::unordered_set<uint64_t> referencedArenaPages;
                std::unordered_set<uint64_t> rawWritePages;
                for (auto* list : guardedLists) {
                    if (!list->slotMemoryUsedInList || !list->translatedPageDirectory) continue;
                    auto* dir = list->translatedPageDirectory.get();
                    if (slotMemory && slotMemory != dir) {
                        result = E_INVALIDARG;
                        break;
                    }
                    slotMemoryOwner = list->translatedPageDirectory;
                    slotMemory = dir;
                    if (list->slotMemoryReferences) {
                        for (const auto& [page, lease] : list->slotMemoryReferences->pages)
                            referencedArenaPages.insert(page);
                    }
                    rawWritePages.insert(list->slotMemoryRawWritePages.begin(), list->slotMemoryRawWritePages.end());
                }
                pc_compat::ScarlettTranslatedPageDirectory::ArenaReadbackBatch rawArenaReadbacks;
                if (SUCCEEDED(result) && slotMemory && !rawWritePages.empty() && !IsDeviceRemovedObserved()) {
                    const HRESULT rawHr = slotMemory->PrepareArenaReadback(queueType, rawWritePages, rawArenaReadbacks);
                    if (FAILED(rawHr)) result = rawHr;
                    else if (rawHr == S_OK) {
                        for (auto& rb : rawArenaReadbacks.records) {
                            placedBufferReadbacks.push_back(std::move(rb));
                            pc_compat::NotePlacedBufferReadbackQueued();
                        }
                        rawArenaReadbacks.records.clear();
                    }
                }
                const bool hasRawArenaReadbacks = static_cast<bool>(rawArenaReadbacks.after.list);
                const bool hasDeferredWrites = !deferredCompletionWrites.empty();
                const bool hasDeferredWrites32 = !deferredWrites32.empty();
                const bool hasPlacedReadbacks = !placedBufferReadbacks.empty();
                const bool hasAsyncCompletionWork = hasDeferredWrites || hasDeferredWrites32 || hasPlacedReadbacks;
                const UINT deferredWriteCount = static_cast<UINT>(deferredCompletionWrites.size());
                const UINT64 firstDeferredAddr = hasDeferredWrites ? deferredCompletionWrites.front().address : 0ull;
                const UINT64 firstDeferredVal = hasDeferredWrites ? deferredCompletionWrites.front().value : 0ull;
                auto& writebackTimeline = QueueWritebackTimeline::Instance();
                std::unique_lock<std::mutex> writebackSubmitLock;
                QueueWritebackTimeline::Point writebackPoint{};
                bool writebackReserved = false;
                QueueWritebackTimeline::ReadbackOrderGuard readbackOrder;
                if (hasAsyncCompletionWork && !IsDeviceRemovedObserved()) {
                    writebackSubmitLock = writebackTimeline.LockSubmission(self);
                    const HRESULT reserveHr = writebackTimeline.Reserve(self, queueDesktopDevice, writebackPoint);
                    if (SUCCEEDED(reserveHr) && writebackPoint.fence) {
                        writebackReserved = true;
                    } else {
                        result = FAILED(reserveHr) ? reserveHr : E_FAIL;
                    }
                }
                if (SUCCEEDED(result) && (hasPlacedReadbacks || slotMemory) && !IsDeviceRemovedObserved()) {
                    result = readbackOrder.Prepare(writebackTimeline, queueDesktopDevice,
                        writebackPoint, placedBufferReadbacks, slotMemory != nullptr);
                }
                pc_compat::DeferredCompletionOptions completionOpts{};
                if (hasAsyncCompletionWork && SUCCEEDED(result)) {
                    completionOpts.publication = writebackPoint;
                    if (!deferredCompletionWrites.empty()) {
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
                             writes32 = std::move(writes32ToPublish),
                             arenaDirectory = std::move(slotMemoryOwner)](HRESULT status) noexcept -> HRESULT {
                                if (FAILED(status)) return status;
                                for (const auto& readback : readbacks) {
                                    const HRESULT publishHr = readback.rawArenaLease
                                        ? (arenaDirectory ? arenaDirectory->PublishArenaReadback(readback) : E_UNEXPECTED)
                                        : readback.Publish();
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
                                    if (FAILED(publishHr) && SUCCEEDED(status)) status = publishHr;
                                }
                                if (FAILED(status)) return status;
                                for (const auto& w32 : writes32) {
                                    if (!TryPublishDeferredCompletionDword(
                                        w32.resolvedAddress, static_cast<UINT32>(w32.value))) {
                                        status = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
                                    }
                                }
                                MemoryBarrier();
                                return status;
                            });
                    }
                }
                if (hasAsyncCompletionWork)
                    sync_diag::Note(sync_diag::SubmitBegin, sync_diag::Ptr(self), count, frameToken,
                        static_cast<UINT64>(queueType), deferredWriteCount, hasAsyncCompletionWork,
                        writebackPoint.value);
                RecordQueueSubmission(self, queueType, count, lists, frameToken, flags);
                const UINT64 submitStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
                const UINT64 preSubmitTicks =
                    (phaseProfileEnabled && submitStart >= execStart) ? (submitStart - execStart) : 0ull;
                UINT64 completionFence = 0;
                UINT64* const completionFenceOut = &completionFence;
                HRESULT preExecRemoved = S_OK;
                bool completionAttached = false;
                if (IsDeviceRemovedObserved(&preExecRemoved)) {
                    result = preExecRemoved;
                } else if (SUCCEEDED(result)) {
                    auto crossQueueGuard = CrossQueueWriteSerializer::Instance().BeginSubmit(
                        queueDesktopDevice, self, queueType);
                    // Consume pending changes in queue order. The upload and
                    // pre-snapshot both finish with their buffers in COMMON.
                    pc_compat::ScarlettTranslatedPageDirectory::SubmissionUpload upload;
                    std::array<ID3D12CommandList*, 2> prologues{};
                    UINT prologueCount = 0;
                    if (FAILED(crossQueueGuard.status)) result = crossQueueGuard.status;
                    if (SUCCEEDED(result) && slotMemory) {
                        if (!crossQueueGuard.lock.owns_lock()) {
                            result = E_FAIL;
                        } else {
                            result = slotMemory->PrepareSubmissionUpload(queueType, upload, &referencedArenaPages);
                            if (result == S_OK) prologues[prologueCount++] = upload.list.Get();
                        }
                    }
                    if (SUCCEEDED(result) && hasRawArenaReadbacks) {
                        prologues[prologueCount++] = rawArenaReadbacks.before.list.Get();
                    }
                    const bool submitSnapshotAfterTimestamp = hasRawArenaReadbacks && anyTimestamps;
                    const bool appendSnapshot = hasRawArenaReadbacks && !anyTimestamps;
                    if (SUCCEEDED(result) && native.size() > UINT_MAX - prologueCount - static_cast<UINT>(appendSnapshot)) {
                        result = E_OUTOFMEMORY;
                    }
                    if (SUCCEEDED(result) && prologueCount) {
                        try {
                            const auto retain = [&](std::span<IUnknown* const> objects) {
                                for (auto* object : objects) tlExecScratch.PushUniqueKeepAlive(object);
                            };
                            retain(upload.keepAlive);
                            retain(rawArenaReadbacks.before.keepAlive);
                            native.insert(native.begin(), prologues.begin(), prologues.begin() + prologueCount);
                            if (anyTimestamps) timestamps.insert(timestamps.begin(), prologueCount, nullptr);
                            if (appendSnapshot) {
                                // Submit the post-snapshot after buffer decay, but
                                // use one retirement marker for the entire batch.
                                native.push_back(rawArenaReadbacks.after.list.Get());
                                retain(rawArenaReadbacks.after.keepAlive);
                            }
                        } catch (const std::bad_alloc&) {
                            result = E_OUTOFMEMORY;
                        } catch (const std::length_error&) {
                            result = E_OUTOFMEMORY;
                        }
                    }
                    if (SUCCEEDED(result) && !anyTimestamps) {
                        result = self->submission.ExecuteWithCompletion(
                            static_cast<UINT>(native.size()), native.data(), std::move(completionOpts),
                            completionFenceOut, keepAlive, allListDevicesValidated,
                            /*keepAliveAlreadyDeduplicated=*/true, subTimingsPtr,
                            &readbackOrder.nativeExecuted, prologueCount);
                        completionAttached = hasAsyncCompletionWork && SUCCEEDED(result) && completionFence != 0ull;
                    } else if (SUCCEEDED(result)) {
                        result = pc_compat::ScarlettTimestampReadback::SubmitAndPublish(
                            self->submission, native, timestamps, keepAlive, true, allListDevicesValidated,
                            /*keepAliveAlreadyDeduplicated=*/true, subTimingsPtr,
                            completionFenceOut, &readbackOrder.nativeExecuted, prologueCount);
                        if (submitSnapshotAfterTimestamp && SUCCEEDED(result)) {
                            ID3D12CommandList* after = rawArenaReadbacks.after.list.Get();
                            UINT64 afterFence = 0;
                            bool afterExecuted = false;
                            result = self->submission.ExecuteWithCompletion(1u, &after,
                                std::move(completionOpts), &afterFence, rawArenaReadbacks.after.keepAlive,
                                false, false, subTimingsPtr, &afterExecuted);
                            if (afterExecuted) completionFence = afterFence;
                            completionAttached = SUCCEEDED(result) && afterFence != 0ull;
                        } else if (!submitSnapshotAfterTimestamp && completionFence != 0ull && hasAsyncCompletionWork) {
                            const HRESULT completionResult = self->submission.AttachDeferredCompletion(
                                completionFence,
                                std::move(completionOpts),
                                subTimingsPtr);
                            completionAttached = SUCCEEDED(completionResult);
                            if (SUCCEEDED(result)) {
                                result = completionResult;
                            }
                        }
                    }
                    if (readbackOrder.nativeExecuted && completionFence != 0ull && !currentQueueFence) {
                        currentQueueFence = self->submission.ReferenceCompletionFence();
                    }
                    const HRESULT orderHr = crossQueueGuard.Finish(
                        readbackOrder.nativeExecuted, currentQueueFence, completionFence);
                    if (FAILED(orderHr)) {
                        if (SUCCEEDED(result)) result = orderHr;
                    }
                    if (FAILED(result) && slotMemory && (upload.list || hasRawArenaReadbacks || FAILED(orderHr))) {
                        slotMemory->InvalidateSubmissionSync();
                    }
                }
                const bool submitted = readbackOrder.nativeExecuted;
                if (writebackReserved) {
                    if (submitted && completionAttached) {
                        writebackTimeline.Commit(self, writebackPoint, S_OK,
                            currentQueueFence.Get(), completionFence);
                        if (sync_diag::ActiveRing()) {
                            // guardedLists is sorted for locking, not execution.
                            // Join the diagnostic GPU marker to the actual native
                            // recording identity, never to the sorted index.
                            for (UINT i = 0; i < count; ++i) {
                                const auto* list = static_cast<const ScarlettCommandList*>(lists[i]);
                                sync_diag::Note(sync_diag::NativeListIdentity,
                                    sync_diag::Ptr(currentQueueFence.Get()), completionFence,
                                    sync_diag::Ptr(list->desktop.Get()), sync_diag::Ptr(list),
                                    list->recordingGeneration, i, list->recentOpTotal);
                                const UINT32 retained = (std::min)(list->recentOpTotal,
                                    static_cast<UINT32>(ScarlettCommandList::kRecentOpTraceCapacity));
                                for (UINT32 n = 0; n < retained; ++n) {
                                    const UINT32 seq = list->recentOpTotal - retained + n;
                                    const auto& op = list->recentOps[seq %
                                        ScarlettCommandList::kRecentOpTraceCapacity];
                                    UINT64 sha = 0;
                                    std::memcpy(&sha, op.shaPrefix.data(), sizeof(sha));
                                    sync_diag::Note(sync_diag::NativeListRecentOp,
                                        sync_diag::Ptr(list->desktop.Get()), list->recordingGeneration,
                                        seq, sha, UINT64(op.x) | (UINT64(op.y) << 32),
                                        UINT64(op.z) | (UINT64(op.kind) << 32) |
                                            (UINT64(op.flags) << 40), op.detail);
                                }
                                UINT64 sha = 0, dimensions = 0, tail = 0;
                                if (list->recentOpTotal) {
                                    const auto& op = list->recentOps[(list->recentOpTotal - 1) %
                                        ScarlettCommandList::kRecentOpTraceCapacity];
                                    std::memcpy(&sha, op.shaPrefix.data(), sizeof(sha));
                                    dimensions = UINT64(op.x) | (UINT64(op.y) << 32);
                                    tail = UINT64(op.z) | (UINT64(op.kind) << 32) |
                                        (UINT64(op.flags) << 40);
                                }
                                sync_diag::Note(sync_diag::NativePublicationList,
                                    sync_diag::Ptr(currentQueueFence.Get()), completionFence,
                                    sync_diag::Ptr(list), list->recordingGeneration,
                                    sha, dimensions, tail);
                            }
                        }
                        if (hasPlacedReadbacks) {
                            for (auto* list : guardedLists) {
                                if (!RecordedPlacedBufferReadbacks(list).empty()) {
                                    list->translatedReadbackFence = writebackPoint.fence;
                                    list->translatedReadbackValue = writebackPoint.value;
                                }
                            }
                        }
                    } else if (readbackOrder.nativeExecuted) {
                        // ExecuteCommandLists may have run even if Signal or
                        // completion attachment failed. Do not advertise a
                        // successful title fence for unpublished results.
                        writebackTimeline.Commit(self, writebackPoint, FAILED(result) ? result : E_FAIL);
                    }
                    writebackReserved = false;
                }
                readbackOrder.Finish(completionAttached, result);
                if (writebackSubmitLock.owns_lock()) {
                    writebackSubmitLock.unlock();
                }
                const UINT64 submitEnd = phaseProfileEnabled ? queryNowTicks() : 0ull;

                if (submitted) {
                    if (!currentQueueFence) {
                        currentQueueFence = self->submission.ReferenceCompletionFence();
                    }
                    for (auto* list : guardedLists) {
                        UINT64 retirementValue = completionFence;
                        if (retirementValue) {
                            if (list->translatedSubmitFence.Get() != currentQueueFence.Get()) {
                                list->translatedSubmitFence = currentQueueFence;
                            }
                        } else {
                            // Signal can fail after native execution. The reserved
                            // marker still protects this list and its allocator.
                            list->translatedSubmitFence = self->submission.ReferencePendingListRetirement(
                                list->desktop.Get(), retirementValue);
                        }
                        list->translatedSubmitValue = retirementValue;
                        list->submittedRecordingGeneration = list->recordingGeneration;
                        TrackRecordedSideSubmission(list, list->translatedSubmitFence.Get(), retirementValue);
                        if (list->allocator && list->translatedSubmitFence && retirementValue > 0ull) {
                            pc_compat::ScarlettCommandAllocator::TrackSubmissionFence(
                                list->allocator.Get(), list->translatedSubmitFence.Get(), retirementValue);
                        }
                    }
                }
                const UINT64 trackingEnd = phaseProfileEnabled ? queryNowTicks() : 0ull;
                if (submitted && !recordedValueWrites.empty()) {
                    if (!currentQueueFence) {
                        currentQueueFence = self->submission.ReferenceCompletionFence();
                    }
                    GpuValueSyncHub::Instance().RecordBatchWrites(
                        self, currentQueueFence.Get(), completionFence,
                        completionAttached ? writebackPoint : pc_compat::DeferredPublicationPoint{},
                        recordedValueWrites);
                    if (HeldQueueHub::Instance().HasAnyHeld()) {
                        shouldReleaseHeldQueues = true;
                    }
                }
                const UINT64 valueEnd = phaseProfileEnabled ? queryNowTicks() : 0ull;
                if (submitted && execDescriptors && completionFence > 0ull) {
                    if (!currentQueueFence) {
                        currentQueueFence = self->submission.ReferenceCompletionFence();
                    }
                    if (currentQueueFence) {
                        execDescriptors->TrackDirectCbvSubmittedFence(currentQueueFence.Get(), completionFence);
                    }
                    execDescriptors->RetireCompletedDirectCbvBounds(/*allowFlip=*/false);
                }
                const UINT64 descriptorEnd = phaseProfileEnabled ? queryNowTicks() : 0ull;
                static std::atomic<uint64_t> s_execRemovedCheckSeq{0ull};
                if (!g_firstExecDeviceRemovedTrapped.load(std::memory_order_relaxed)) {
                    const bool checkRemovedNow = FAILED(result) ||
                        ((s_execRemovedCheckSeq.fetch_add(1ull, std::memory_order_relaxed) & 31ull) == 0ull);
                    const HRESULT postSubmitRemoved = (checkRemovedNow && queueDesktopDevice)
                        ? queueDesktopDevice->GetDeviceRemovedReason()
                        : S_OK;
                    if (IsDeviceRemovedHResult(result) || FAILED(postSubmitRemoved)) {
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
                // A closed recording remains replayable after the GPU fence retires.
                // Keep its uploads and descriptor leases until Reset/Release; the
                // submission batch separately retains them for each in-flight execution.
                tlExecScratch.listLocks.clear();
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
                scratchGuard.Finish();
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
                        subTimings.inlineRetireTicks +
                        subTimings.reuseFenceWaitTicks +
                        subTimings.signalTicks +
                        subTimings.timestampPublishTicks +
                        subTimings.deferredCompletionTicks;
                    const UINT64 submitResidualTicks =
                        (submitWallTicks > recordedSubTicks) ? (submitWallTicks - recordedSubTicks) : 0ull;
                    // Unknown submission costs (including cross-queue coordination)
                    // remain residual; never infer per-call waits from process-wide counters.
                    const UINT64 rawPostTicks = (postEnd >= descriptorEnd) ? (postEnd - descriptorEnd) : 0ull;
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
                    phase.execNativeDriverTicks.fetch_add(subTimings.nativeExecTicks, std::memory_order_relaxed);
                    phase.execRetireDestroyTicks.fetch_add(subTimings.inlineRetireTicks, std::memory_order_relaxed);
                    phase.execRetireHandoffTicks.fetch_add(subTimings.retireHandoffTicks, std::memory_order_relaxed);
                    phase.execSubmitResidualTicks.fetch_add(submitResidualTicks, std::memory_order_relaxed);
                    phase.execSubmitFenceWaitTicks.fetch_add(subTimings.reuseFenceWaitTicks, std::memory_order_relaxed);
                    phase.execNativeCalls.fetch_add(subTimings.nativeCalls, std::memory_order_relaxed);
                    queue_state_detail::RecordQueueExecution(queueType, subTimings);
                    phase.execPostTrackingTicks.fetch_add(trackingEnd - submitEnd, std::memory_order_relaxed);
                    phase.execPostValueTicks.fetch_add(valueEnd - trackingEnd, std::memory_order_relaxed);
                    phase.execPostDescriptorTicks.fetch_add(descriptorEnd - valueEnd, std::memory_order_relaxed);
                    phase.execPostCleanupTicks.fetch_add(postCleanupTicks, std::memory_order_relaxed);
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
        RecordQueueDependencyFailure(self, result);
        const UINT64 trapStart = phaseProfileEnabled ? queryNowTicks() : 0ull;
        LogDeviceRemovedOnce(self, "ExecuteCommandListsX", result, count, frameToken);
        if (phaseProfileEnabled) {
            const UINT64 trapEnd = queryNowTicks();
            if (trapEnd >= trapStart) {
                trapTicks += (trapEnd - trapStart);
            }
        }
    }
    if (FAILED(result)) sync_diag::Note(sync_diag::SubmitEnd, sync_diag::Ptr(self), count, frameToken, static_cast<UINT32>(result));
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

enum class LocalWaitResolution { NoProducer, Ready, SubmitPrefix };

LocalWaitResolution ResolveLocalWait(
    const ScarlettRecordedValueWait& wait,
    const std::vector<ScarlettRecordedValueWrite>& localWrites) noexcept
{
    UINT64 value = 0;
    size_t found = 0;
    const size_t count = wait.is64Bit ? 2u : 1u;
    for (size_t i = 0; i < count; ++i) {
        const UINT64 address = wait.resolvedAddress + i * 4u;
        for (auto it = localWrites.rbegin(); it != localWrites.rend(); ++it) {
            if (it->resolvedAddress != address &&
                !(it->is64Bit && it->resolvedAddress + 4u == address)) continue;
            if (it->needsDeferredPublish) return LocalWaitResolution::SubmitPrefix;
            const UINT32 word = static_cast<UINT32>(it->value >>
                (it->resolvedAddress == address ? 0u : 32u));
            value |= static_cast<UINT64>(word) << (i * 32u);
            ++found;
            break;
        }
    }
    if (!found) return LocalWaitResolution::NoProducer;
    if (found != count || !ValueWaitSatisfiedByValue(wait, value))
        return LocalWaitResolution::SubmitPrefix;
    return LocalWaitResolution::Ready;
}

void ExecuteCommandListsSynchronousDispatch(ScarlettCommandQueue* self, UINT count,
                                            void* const* lists, UINT64 frameToken, UINT flags)
{
    if (!self || !lists || count == 0u || !(flags == 0u || flags == 3u)) {
        ExecuteCommandListsImmediate(self, count, lists, frameToken, flags);
        return;
    }
    if (FAILED(self->dependencyFailure.load(std::memory_order_acquire)) || IsDeviceRemovedObserved()) return;
    bool anyWaits = false;
    for (UINT i = 0u; i < count; ++i) {
        const void* vtable = lists[i] ? *static_cast<const void* const*>(lists[i]) : nullptr;
        if (IsScarlettCommandListVTable(vtable) &&
            !RecordedCmdListValueWaits(static_cast<const ScarlettCommandList*>(lists[i])).empty()) {
            anyWaits = true;
            break;
        }
    }
    auto& hub = HeldQueueHub::Instance();
    if (!anyWaits && !hub.HasAnyHeld()) {
        ExecuteCommandListsImmediate(self, count, lists, frameToken, flags);
        return;
    }
    if (hub.HasAnyHeld() && hub.TryEnqueueExecBatch(self, count, lists, frameToken, flags,
        /*requireHeld=*/true)) return;
    if (!anyWaits) {
        ExecuteCommandListsImmediate(self, count, lists, frameToken, flags);
        return;
    }
    std::vector<ScarlettRecordedValueWrite> prefixWrites;
    std::vector<RequiredCrossQueueFenceWait> fenceWaits;
    std::vector<RequiredCrossQueueFenceWait> listFenceWaits;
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
            const auto listWaits = RecordedCmdListValueWaits(list);
            // Native segments have independent submission/publication boundaries.
            if (i > runStart && (list->recordingOwner || !list->recordingPrefixes.empty())) {
                splitIdx = i;
                break;
            }
            // A blocked suffix must not add dependencies to the runnable prefix.
            listFenceWaits.clear();
            bool listUnmet = false;
            for (const auto& w : listWaits) {
                const auto local = ResolveLocalWait(w, prefixWrites);
                if (local == LocalWaitResolution::Ready) continue;
                if (local == LocalWaitResolution::SubmitPrefix ||
                    !GpuValueSyncHub::Instance().TryResolveWait(self, w, listFenceWaits)) {
                    listUnmet = true;
                    break;
                }
            }
            if (listUnmet) {
                splitIdx = i;
                break;
            }
            try {
                for (const auto& fw : listFenceWaits) {
                    AddRequiredFenceWait(fenceWaits, fw.fence.Get(), fw.value);
                }
                const auto writes = RecordedCmdListValueWrites(list);
                prefixWrites.insert(prefixWrites.end(), writes.begin(), writes.end());
            } catch (...) {
                RecordQueueDependencyFailure(self, E_OUTOFMEMORY);
                return;
            }
        }
        if (FAILED(self->dependencyFailure.load(std::memory_order_acquire)) || IsDeviceRemovedObserved()) return;
        if (splitIdx > runStart) {
            if (FAILED(EnqueueRequiredFenceWaits(self, fenceWaits))) return;
            ExecuteCommandListsImmediate(self, splitIdx - runStart, lists + runStart, frameToken, flags);
            runStart = splitIdx;
            if (runStart < count) {
                // Re-check after executing prefix (which may have published writes or woken other queues).
                continue;
            }
            break;
        }
        // Keep later waits separate so a producer in the suffix can run first.
        hub.TryEnqueueExecBatch(self, count - runStart, lists + runStart,
            frameToken, flags, /*requireHeld=*/false);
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

HRESULT FlushHeldSubmissionsForCommandList(const ScarlettCommandList* list) noexcept
{
    if (!list) return E_INVALIDARG;
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            const HRESULT hr = asyncLane->FlushForCommandList(list);
            if (FAILED(hr)) return hr;
        }
    }
    return HeldQueueHub::Instance().WaitForRetained(nullptr, list);
}

HRESULT FlushOrderedAsyncSubmissionsForAllocator(const ID3D12CommandAllocator* allocator) noexcept
{
    if (!allocator) return E_INVALIDARG;
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            const HRESULT hr = asyncLane->FlushForAllocator(allocator);
            if (FAILED(hr)) return hr;
        }
    }
    return HeldQueueHub::Instance().WaitForRetained(nullptr, nullptr, allocator);
}

void DrainOrderedAsyncSubmitLaneForGlobalSync() noexcept
{
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::Fallback);
        }
    }
    if (HeldQueueHub::Instance().HasAnyHeld()) {
        HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/true);
    }
}

void STDMETHODCALLTYPE ScarlettCommandQueue::ExecuteCommandListsX(ScarlettCommandQueue* self, UINT count,
                                                                  void* const* lists, UINT64 frameToken, UINT flags)
{
    RegisterDescriptorPoolPressureDrainOnce();
    // Flatten only at the title boundary, before any asynchronous capture.
    // Every prefix remains owned by its logical recording.
    std::vector<void*> expanded;
    if (lists && count) {
        bool segmented = false;
        for (UINT i = 0; i < count; ++i) {
            if (lists[i] && IsScarlettCommandListVTable(*static_cast<const void* const*>(lists[i])) &&
                !static_cast<ScarlettCommandList*>(lists[i])->recordingPrefixes.empty()) {
                segmented = true;
                break;
            }
        }
        if (segmented) {
            try {
                for (UINT i = 0; i < count; ++i) {
                    if (lists[i] && IsScarlettCommandListVTable(*static_cast<const void* const*>(lists[i]))) {
                        const auto* list = static_cast<const ScarlettCommandList*>(lists[i]);
                        if (!list->closed || FAILED(list->recordingStatus)) {
                            RecordQueueDependencyFailure(self, DXGI_ERROR_INVALID_CALL);
                            return;
                        }
                        for (const auto& prefix : list->recordingPrefixes)
                            expanded.push_back(prefix.Get());
                    }
                    expanded.push_back(lists[i]);
                }
                if (expanded.size() > UINT_MAX) {
                    RecordQueueDependencyFailure(self, E_OUTOFMEMORY);
                    return;
                }
                lists = expanded.data();
                count = static_cast<UINT>(expanded.size());
            } catch (...) {
                RecordQueueDependencyFailure(self, E_OUTOFMEMORY);
                return;
            }
        }
    }
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance()) {
            const bool enabled = OrderedAsyncSubmitEnabled();
            if (enabled && asyncLane->TryEnqueueExec(self, count, lists, frameToken, flags)) {
                return;
            }
            // Inline fallback must preserve global order, including pending work
            // left behind if asynchronous submission was disabled.
            if (enabled || asyncLane->HasPendingOrInFlight()) {
                asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::Fallback);
            }
        }
    }
    ExecuteCommandListsSynchronousDispatch(self, count, lists, frameToken, flags);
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

        appendFmt(std::snprintf(line, sizeof(line),
            "[pc_compat][phase_profile_exec_detail] nativeCalls=%llu handoff=%.2fms inlineRetire=%.2fms "
            "submitFenceWait=%.2fms submitResidual=%.2fms postTrack=%.2fms postValue=%.2fms "
            "postDescriptor=%.2fms postCleanup=%.2fms\n",
            static_cast<unsigned long long>(phase.execNativeCalls.load(std::memory_order_relaxed)),
            static_cast<double>(phase.execRetireHandoffTicks.load(std::memory_order_relaxed)) * msPerTick,
            retireDestroyMs,
            static_cast<double>(phase.execSubmitFenceWaitTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execSubmitResidualTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execPostTrackingTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execPostValueTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execPostDescriptorTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(phase.execPostCleanupTicks.load(std::memory_order_relaxed)) * msPerTick));

        appendFmt(std::snprintf(line, sizeof(line),
            "[pc_compat][phase_profile_recording] nativeCreated=%llu nativeReused=%llu busyFallback=%llu\n",
            static_cast<unsigned long long>(phase.nativeRecordingCreated.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(phase.nativeRecordingReused.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(phase.nativeRecordingFallback.load(std::memory_order_relaxed))));

        const auto& retire = pc_compat::GetScarlettSubmissionWaitProfile();
        appendFmt(std::snprintf(line, sizeof(line),
            "[pc_compat][phase_profile_retire] workerBatches=%llu workerObjects=%llu peakChunks=%llu "
            "inlineBatches=%llu completion=%.2fms comRelease=%.2fms recycle=%.2fms\n",
            static_cast<unsigned long long>(retire.workerRetiredBatches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(retire.workerRetiredObjects.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(retire.workerRetirePeakChunks.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(retire.inlineRetiredBatches.load(std::memory_order_relaxed)),
            static_cast<double>(retire.workerCompletionTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(retire.workerReleaseTicks.load(std::memory_order_relaxed)) * msPerTick,
            static_cast<double>(retire.workerRecycleTicks.load(std::memory_order_relaxed)) * msPerTick));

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
    InvalidateRecordedValueProducers(startVa, endVa);
    static_cast<void>(pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(startVa, endVa));
    if (cpuRange.first < cpuRange.second && (cpuRange.first != startVa || cpuRange.second != endVa)) {
        InvalidateRecordedValueProducers(cpuRange.first, cpuRange.second);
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
