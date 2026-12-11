#include "xmem_internal.h"
#include "../common/pc_compat_config.h"

#include <dxgi.h>
#include <emmintrin.h>

#include <bit>
#include <cstdlib>
#include <cwchar>
#include <mutex>
#include <new>

namespace pc_compat::xmem {

ActiveSplitWindow g_activeSplit{};
std::atomic<uint64_t> g_xmemMappingGen{1ull};
std::atomic<uint64_t> g_xmemMappingBatchSeq{0ull}; // Odd while mappingLock protects an active batch.
std::atomic<uint64_t> g_xmemPhysicalFreeSeq{0ull}; // Odd while PFNs are being withdrawn.

namespace {

constexpr uint32_t kSectionSlotBits = 10u;
constexpr uint32_t kMaxSectionEpochSlots = 1u << kSectionSlotBits;
constexpr uint32_t kSectionSlotMask = kMaxSectionEpochSlots - 1u;
constexpr size_t kSectionEpochChunkCount = 1024u; // 4 GiB before conservative same-section aliasing.
constexpr size_t kSectionEpochChunkMask = kSectionEpochChunkCount - 1u;
constexpr uint32_t kNoFreeSectionSlot = kMaxSectionEpochSlots;

struct SectionEpochSlot {
    std::atomic<uint32_t> id{0u};
    std::atomic<uint64_t> bulkEpoch{0ull};
    std::atomic<uint64_t> chunkEpochs[kSectionEpochChunkCount]{};
    uint32_t nextFree = 0u;
    uint32_t generation = 0u;
};

SectionEpochSlot g_sectionEpochSlots[kMaxSectionEpochSlots]{};
SrwLock g_sectionSlotPoolLock;
uint32_t g_freeSectionHead = kNoFreeSectionSlot;
uint32_t g_unusedSectionSlot = 0u;
std::atomic<uint64_t> g_sectionEpochReset{0u};
std::atomic<uint64_t> g_guardPageEpoch{1ull};

inline SectionEpochSlot& SlotForSectionEpochId(uint32_t sectionSlotId) noexcept {
    return g_sectionEpochSlots[sectionSlotId & kSectionSlotMask];
}

uint32_t AllocateSectionEpochSlotId() noexcept {
    SrwUniqueLock guard(g_sectionSlotPoolLock);
    uint32_t index = g_freeSectionHead;
    if (index != kNoFreeSectionSlot) {
        g_freeSectionHead = g_sectionEpochSlots[index].nextFree;
    } else {
        if (g_unusedSectionSlot == kMaxSectionEpochSlots) return 0u;
        index = g_unusedSectionSlot++;
    }
    auto& slot = g_sectionEpochSlots[index];
    const uint32_t id = (++slot.generation << kSectionSlotBits) | index;
    slot.id.store(id, std::memory_order_release);
    return id;
}

void ReleaseSectionEpochSlotId(uint32_t id) noexcept {
    if (id == 0u) return;
    SrwUniqueLock guard(g_sectionSlotPoolLock);
    auto& slot = SlotForSectionEpochId(id);
    slot.id.store(0u, std::memory_order_release);
    // Retire the slot before generation wrap so no stale ABI token can match it again.
    if (slot.generation < ((std::numeric_limits<uint32_t>::max)() >> kSectionSlotBits)) {
        slot.nextFree = g_freeSectionHead;
        g_freeSectionHead = id & kSectionSlotMask;
    }
}

} // namespace

void SectionBlock::BumpPageMapEpoch(UINT64 sectionOffset, SIZE_T byteCount) noexcept {
    if (byteCount == 0u || sectionOffset >= totalBytes) return;
    const auto firstByte = static_cast<size_t>(sectionOffset);
    const size_t lastByte = firstByte + (std::min)(byteCount, totalBytes - firstByte) - 1u;
    const size_t firstChunk = firstByte >> kSectionEpochChunkShift;
    const size_t lastChunk = lastByte >> kSectionEpochChunkShift;
    const size_t chunkCount = lastChunk - firstChunk + 1u;
    auto* const slot = sectionSlotId ? &SlotForSectionEpochId(sectionSlotId) : nullptr;
    auto* const guardChunks = guardEpochChunks.load(std::memory_order_acquire);
    if (chunkCount >= kSectionEpochChunkCount) {
        if (slot) slot->bulkEpoch.fetch_add(1ull, std::memory_order_acq_rel);
        if (guardChunks) guardBulkMapEpoch = g_guardPageEpoch.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    uint64_t guardEpoch = 0u;
    for (size_t chunk = firstChunk; chunk <= lastChunk; ++chunk) {
        if (slot) slot->chunkEpochs[chunk & kSectionEpochChunkMask].fetch_add(1ull, std::memory_order_acq_rel);
        auto* watched = guardChunks ? guardChunks[chunk].load(std::memory_order_acquire) : nullptr;
        if (!watched) continue;
        if (!guardEpoch) guardEpoch = g_guardPageEpoch.fetch_add(1u, std::memory_order_relaxed);
        const size_t chunkBase = chunk << kSectionEpochChunkShift;
        const size_t firstPage = ((std::max)(firstByte, chunkBase) - chunkBase) / kPage64KiB;
        const size_t lastPage = (std::min)((lastByte - chunkBase) / kPage64KiB, kGuardPagesPerChunk - 1u);
        std::fill(watched->pageEpochs.begin() + firstPage, watched->pageEpochs.begin() + lastPage + 1u, guardEpoch);
    }
}

uint64_t ReadSectionEpochRangeSum(
    uint32_t sectionSlotId, UINT32 firstChunk, UINT32 chunkCount) noexcept {
    if (sectionSlotId == 0u || chunkCount == 0u || chunkCount > kSectionEpochMaxQueryChunks) {
        return 0ull;
    }
    const auto& slot = SlotForSectionEpochId(sectionSlotId);
    if (slot.id.load(std::memory_order_acquire) != sectionSlotId) return 0ull;
    uint64_t sum = 1u + slot.bulkEpoch.load(std::memory_order_acquire) +
                   g_sectionEpochReset.load(std::memory_order_acquire);
    for (UINT32 i = 0u; i < chunkCount; ++i) {
        sum += slot.chunkEpochs[static_cast<size_t>((static_cast<uint64_t>(firstChunk) + i) & kSectionEpochChunkMask)]
                   .load(std::memory_order_acquire);
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    return slot.id.load(std::memory_order_acquire) == sectionSlotId ? sum : 0ull;
}

uint64_t SectionBlock::QueryPageMapEpoch(UINT64 sectionOffset) const noexcept {
    if (sectionOffset >= totalBytes) return 0u;
    // Both callers pin the view and PFNs with mappingLock and physicalLock.
    // CAS handles first observation by concurrent shared readers. Map,
    // unmap, and free serialize subsequent page updates under those locks.
    auto* chunks = guardEpochChunks.load(std::memory_order_acquire);
    if (!chunks) {
        auto created = std::unique_ptr<GuardEpochChunkSlot[]>(
            new (std::nothrow) GuardEpochChunkSlot[GuardEpochChunkCount()]{});
        if (!created) return 0u;
        if (guardEpochChunks.compare_exchange_strong(chunks, created.get(), std::memory_order_acq_rel)) {
            chunks = created.release();
        }
    }
    const size_t chunk = static_cast<size_t>(sectionOffset) >> kSectionEpochChunkShift;
    auto* watched = chunks[chunk].load(std::memory_order_acquire);
    if (!watched) {
        auto created = std::unique_ptr<GuardPageEpochChunk>(new (std::nothrow) GuardPageEpochChunk);
        if (!created) return 0u;
        created->pageEpochs.fill(g_guardPageEpoch.fetch_add(1u, std::memory_order_relaxed));
        if (chunks[chunk].compare_exchange_strong(watched, created.get(), std::memory_order_acq_rel)) {
            watched = created.release();
        }
    }
    const size_t page = (sectionOffset / kPage64KiB) % kGuardPagesPerChunk;
    return (std::max)(watched->pageEpochs[page], guardBulkMapEpoch);
}

namespace {

#pragma warning(push)
#pragma warning(disable : 4324)
struct alignas(64) FastPlaceholderPoolSlot {
    // Monotonic seqlock protecting metadata transitions:
    //   odd  = writer updating metadata
    //   even = stable (base == 0 means inactive, base != 0 means active)
    std::atomic<uint64_t> seq{0};
    std::atomic<uintptr_t> base{0};
    std::atomic<SIZE_T> size{0};
    std::atomic<size_t> wordCount{0};
    std::atomic<std::atomic<uint64_t>*> bits{nullptr};
    std::atomic<uint32_t> sameSizePeerMask{0u};
    std::atomic<uint64_t> poolMapGen{1ull};
};
#pragma warning(pop)

FastPlaceholderPoolSlot g_fastPools[kMaxFastPlaceholderPools]{};
std::unique_ptr<std::atomic<uint64_t>[]> g_fastPoolOwnedBuffers[kMaxFastPlaceholderPools]{};
std::vector<std::unique_ptr<std::atomic<uint64_t>[]>> g_retiredFastPoolBuffers;
std::atomic<size_t> g_nonFastPlaceholderPoolCount{0};
std::atomic<uint32_t> g_fastPoolActiveMask{0u};
std::atomic<uintptr_t> g_fastPoolMinBase{(std::numeric_limits<uintptr_t>::max)()};
std::atomic<uintptr_t> g_fastPoolMaxEnd{0u};
// Even = stable fast-pool topology; odd = writer updating pool registration/retirement.
std::atomic<uint64_t> g_fastPoolTopologyGen{2ull};
// Monotonic logical-pool peer-alias generation components.
std::atomic<uint64_t> g_placeholderPoolTopoGen{1ull};
std::atomic<uint64_t> g_nonFastPoolMapGen{1ull};
// Bumped only when a physical alias across pools, within the same pool, or via an
// external non-placeholder view is created, replaced, or removed.
std::atomic<uint64_t> g_aliasTopologyMutationGen{1ull};

struct FastUmaMruCache {
    uint64_t topoGen = 0ull;
    uintptr_t base = 0u;
    SIZE_T size = 0u;
    size_t wordCount = 0u;
    const std::atomic<uint64_t>* bits = nullptr;
    uint32_t peerCount = 0u;
    uintptr_t peerBase = 0u;
    size_t peerWordCount = 0u;
    const std::atomic<uint64_t>* peerBits = nullptr;
};

constexpr size_t kFastUmaMruEntries = 4u;
thread_local uint32_t t_lastFastPoolIdx = 0u;
thread_local FastUmaMruCache t_fastUmaMru[kFastUmaMruEntries]{};
thread_local size_t t_lastFastUmaMru = 0u;
thread_local size_t t_nextFastUmaMru = 0u;

void RecomputeFastPoolBoundsLocked() noexcept {
    uint32_t count = 0u;
    uint32_t activeMask = 0u;
    uintptr_t minBase = (std::numeric_limits<uintptr_t>::max)();
    uintptr_t maxEnd = 0u;
    SIZE_T sizes[kMaxFastPlaceholderPools]{};
    for (size_t i = 0u; i < kMaxFastPlaceholderPools; ++i) {
        const uintptr_t base = g_fastPools[i].base.load(std::memory_order_relaxed);
        const SIZE_T size = g_fastPools[i].size.load(std::memory_order_relaxed);
        if (base != 0u && size != 0u) {
            ++count;
            activeMask |= (uint32_t{1} << i);
            sizes[i] = size;
            if (base < minBase) {
                minBase = base;
            }
            const uintptr_t end = base + size;
            if (end > maxEnd) {
                maxEnd = end;
            }
        }
    }
    for (size_t i = 0u; i < kMaxFastPlaceholderPools; ++i) {
        uint32_t peerMask = 0u;
        if (sizes[i] != 0u) {
            for (size_t j = 0u; j < kMaxFastPlaceholderPools; ++j) {
                if (j != i && sizes[j] == sizes[i]) {
                    peerMask |= (uint32_t{1} << j);
                }
            }
        }
        g_fastPools[i].sameSizePeerMask.store(peerMask, std::memory_order_release);
    }
    if (count == 0u) {
        g_fastPoolActiveMask.store(0u, std::memory_order_release);
        g_fastPoolMinBase.store((std::numeric_limits<uintptr_t>::max)(), std::memory_order_release);
        g_fastPoolMaxEnd.store(0u, std::memory_order_release);
    } else {
        g_fastPoolMinBase.store(minBase, std::memory_order_release);
        g_fastPoolMaxEnd.store(maxEnd, std::memory_order_release);
        g_fastPoolActiveMask.store(activeMask, std::memory_order_release);
    }
}

void RetireFastPoolSlotLocked(size_t idx) noexcept {
    auto& slot = g_fastPools[idx];
    if (slot.base.load(std::memory_order_relaxed) == 0u) {
        return;
    }
    const uint64_t topo0 = g_fastPoolTopologyGen.load(std::memory_order_relaxed);
    g_fastPoolTopologyGen.store(topo0 + 1ull, std::memory_order_release);
    const uint64_t curSeq = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store(curSeq + 1ull, std::memory_order_release);
    slot.base.store(0u, std::memory_order_relaxed);
    slot.size.store(0u, std::memory_order_relaxed);
    slot.wordCount.store(0u, std::memory_order_relaxed);
    slot.bits.store(nullptr, std::memory_order_relaxed);
    if (g_fastPoolOwnedBuffers[idx]) {
        try {
            g_retiredFastPoolBuffers.push_back(std::move(g_fastPoolOwnedBuffers[idx]));
        } catch (...) {
            // Keep buffer alive by intentionally leaking only on catastrophic OOM during retire.
            (void)g_fastPoolOwnedBuffers[idx].release();
        }
    }
    slot.seq.store(curSeq + 2ull, std::memory_order_release);
    RecomputeFastPoolBoundsLocked();
    g_placeholderPoolTopoGen.fetch_add(1ull, std::memory_order_release);
    g_fastPoolTopologyGen.store(topo0 + 2ull, std::memory_order_release);
    BumpMappingGeneration();
}

// Both all-set and all-clear tests are needed: a mixed direct/alias
// range cannot be represented by one CPU VA.
bool AreAllBitmapBits(
    const std::atomic<uint64_t>* bits,
    size_t wordCount,
    size_t firstPage,
    size_t lastPage,
    bool expectedSet = true) noexcept {
    const size_t firstWord = firstPage >> 6u;
    const size_t lastWord = lastPage >> 6u;
    if (firstPage > lastPage || lastWord >= wordCount) return false;
    const auto matches = [&](size_t word, uint64_t mask) noexcept {
        return (bits[word].load(std::memory_order_acquire) & mask) ==
            (expectedSet ? mask : 0ull);
    };
    const uint64_t firstMask = ~uint64_t{0} << (firstPage & 63u);
    const uint64_t lastMask = ~uint64_t{0} >> (63u - (lastPage & 63u));
    if (firstWord == lastWord) return matches(firstWord, firstMask & lastMask);
    if (!matches(firstWord, firstMask)) return false;
    for (size_t w = firstWord + 1u; w < lastWord; ++w) {
        if (!matches(w, ~uint64_t{0})) return false;
    }
    return matches(lastWord, lastMask);
}

void UpdateFastPoolMappedBitsLocked(
    uintptr_t ownerRegionBase,
    uintptr_t viewAddr,
    SIZE_T viewSize,
    bool setBits,
    int8_t slotHint = -1) noexcept {
    if (ownerRegionBase == 0u || viewSize == 0u || viewAddr < ownerRegionBase) {
        return;
    }
    size_t targetIdx = kMaxFastPlaceholderPools;
    if (slotHint >= 0 && static_cast<size_t>(slotHint) < kMaxFastPlaceholderPools &&
        g_fastPools[static_cast<size_t>(slotHint)].base.load(std::memory_order_relaxed) == ownerRegionBase) {
        targetIdx = static_cast<size_t>(slotHint);
    } else {
        uint32_t mask = g_fastPoolActiveMask.load(std::memory_order_relaxed);
        while (mask != 0u) {
            const unsigned idx = static_cast<unsigned>(std::countr_zero(mask));
            mask &= (mask - 1u);
            if (g_fastPools[idx].base.load(std::memory_order_relaxed) == ownerRegionBase) {
                targetIdx = idx;
                break;
            }
        }
    }
    if (targetIdx >= kMaxFastPlaceholderPools) {
        return;
    }
    {
        auto& slot = g_fastPools[targetIdx];
        const uintptr_t base = slot.base.load(std::memory_order_relaxed);
        const SIZE_T poolSize = slot.size.load(std::memory_order_relaxed);
        const size_t wordCount = slot.wordCount.load(std::memory_order_relaxed);
        auto* bits = slot.bits.load(std::memory_order_relaxed);
        if (!bits || poolSize == 0u || wordCount == 0u) {
            return;
        }
        const SIZE_T offset = static_cast<SIZE_T>(viewAddr - base);
        if (offset >= poolSize || viewSize > poolSize - offset) {
            return;
        }
        if ((offset % kPage64KiB) != 0u || (viewSize % kPage64KiB) != 0u) {
            return;
        }
        const size_t firstPage = static_cast<size_t>(offset >> 16u);
        const size_t lastPage = static_cast<size_t>((offset + viewSize - 1u) >> 16u);
        const size_t firstWord = firstPage >> 6u;
        const size_t lastWord = lastPage >> 6u;
        if (lastWord >= wordCount) {
            return;
        }
        const unsigned firstBit = static_cast<unsigned>(firstPage & 63u);
        const unsigned lastBit = static_cast<unsigned>(lastPage & 63u);
        if (firstWord == lastWord) {
            const uint64_t mask = (lastBit - firstBit == 63u)
                ? ~uint64_t{0}
                : (((uint64_t{1} << (lastBit - firstBit + 1u)) - 1u) << firstBit);
            if (setBits) {
                bits[firstWord].fetch_or(mask, std::memory_order_release);
            } else {
                bits[firstWord].fetch_and(~mask, std::memory_order_release);
            }
            return;
        }
        const uint64_t firstMask = ~uint64_t{0} << firstBit;
        const uint64_t lastMask = (lastBit == 63u)
            ? ~uint64_t{0}
            : ((uint64_t{1} << (lastBit + 1u)) - 1u);
        if (setBits) {
            bits[firstWord].fetch_or(firstMask, std::memory_order_release);
            for (size_t w = firstWord + 1u; w < lastWord; ++w) {
                bits[w].store(~uint64_t{0}, std::memory_order_release);
            }
            bits[lastWord].fetch_or(lastMask, std::memory_order_release);
        } else {
            bits[firstWord].fetch_and(~firstMask, std::memory_order_release);
            for (size_t w = firstWord + 1u; w < lastWord; ++w) {
                bits[w].store(0ull, std::memory_order_release);
            }
            bits[lastWord].fetch_and(~lastMask, std::memory_order_release);
        }
        return;
    }
}

KernelMemoryApi LoadKernelMemoryApi() noexcept {
    KernelMemoryApi api{};

    SYSTEM_INFO sysInfo{};
    GetSystemInfo(&sysInfo);
    if (sysInfo.dwAllocationGranularity >= kPage4KiB) {
        api.allocationGranularity = sysInfo.dwAllocationGranularity;
    }

    HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
    if (!kernelBase) {
        kernelBase = LoadLibraryExW(L"kernelbase.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (kernelBase) {
        api.virtualAlloc2 = std::bit_cast<PfnVirtualAlloc2>(
            GetProcAddress(kernelBase, "VirtualAlloc2"));
        api.mapViewOfFile3 = std::bit_cast<PfnMapViewOfFile3>(
            GetProcAddress(kernelBase, "MapViewOfFile3"));
        api.unmapViewOfFile2 = std::bit_cast<PfnUnmapViewOfFile2>(
            GetProcAddress(kernelBase, "UnmapViewOfFile2"));
    }

    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (kernel32) {
        api.getProcessMemoryInfo = std::bit_cast<PfnK32GetProcessMemoryInfo>(
            GetProcAddress(kernel32, "K32GetProcessMemoryInfo"));
    }

    return api;
}

void* g_splitVehHandle = nullptr;

struct DemandCommitViewEntry {
    uintptr_t start = 0;
    uintptr_t end = 0;
    UINT64 sectionOffset = 0;
    DWORD viewProtect = PAGE_READWRITE;
    SectionBlock* section = nullptr;
};

SRWLOCK g_demandViewLock = SRWLOCK_INIT;
std::vector<DemandCommitViewEntry> g_demandViews;
std::atomic<size_t> g_demandViewCount{0u};
std::atomic<uintptr_t> g_demandViewMinBase{(std::numeric_limits<uintptr_t>::max)()};
std::atomic<uintptr_t> g_demandViewMaxEnd{0u};

void RecomputeDemandViewBoundsLocked() noexcept {
    if (g_demandViews.empty()) {
        g_demandViewCount.store(0u, std::memory_order_release);
        g_demandViewMinBase.store((std::numeric_limits<uintptr_t>::max)(), std::memory_order_release);
        g_demandViewMaxEnd.store(0u, std::memory_order_release);
    } else {
        g_demandViewMinBase.store(g_demandViews.front().start, std::memory_order_release);
        g_demandViewMaxEnd.store(g_demandViews.back().end, std::memory_order_release);
        g_demandViewCount.store(g_demandViews.size(), std::memory_order_release);
    }
}

bool IsAccessPermittedByProtect(DWORD protect, ULONG_PTR accessType) noexcept {
    const DWORD baseProt = protect & 0xFFu;
    if (baseProt == PAGE_NOACCESS || baseProt == 0u) {
        return false;
    }
    if (accessType == 1u) {
        return baseProt == PAGE_READWRITE || baseProt == PAGE_WRITECOPY ||
               baseProt == PAGE_EXECUTE_READWRITE || baseProt == PAGE_EXECUTE_WRITECOPY;
    }
    if (accessType == 8u) {
        return baseProt == PAGE_EXECUTE || baseProt == PAGE_EXECUTE_READ ||
               baseProt == PAGE_EXECUTE_READWRITE || baseProt == PAGE_EXECUTE_WRITECOPY;
    }
    return baseProt == PAGE_READONLY || baseProt == PAGE_READWRITE || baseProt == PAGE_WRITECOPY ||
           baseProt == PAGE_EXECUTE_READ || baseProt == PAGE_EXECUTE_READWRITE ||
           baseProt == PAGE_EXECUTE_WRITECOPY;
}

bool IsPageAccessibleNow(uintptr_t addr, ULONG_PTR accessType) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0 ||
        mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) != 0u) {
        return false;
    }
    return IsAccessPermittedByProtect(mbi.Protect, accessType);
}

bool TryHandleTransientSplitFault(uintptr_t faultAddr, ULONG_PTR accessType) noexcept {
    const bool isWrite = (accessType == 1u);
    const DWORD currentTid = GetCurrentThreadId();

    for (unsigned attempt = 0u; attempt < 16u; ++attempt) {
        const uint64_t seq1 = g_activeSplit.seq.load(std::memory_order_acquire);
        if (seq1 == 0ull) {
            return false;
        }
        if ((seq1 & 1ull) == 0ull) {
            const uintptr_t mapStart = g_activeSplit.lastMapStart;
            const uintptr_t cutStart = g_activeSplit.lastCutStart;
            const uintptr_t cutEnd = g_activeSplit.lastCutEnd;
            const uintptr_t mapEnd = g_activeSplit.lastMapEnd;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (g_activeSplit.seq.load(std::memory_order_acquire) != seq1) {
                continue;
            }
            const bool inSurviving =
                (faultAddr >= mapStart && faultAddr < cutStart) ||
                (faultAddr >= cutEnd && faultAddr < mapEnd);
            if (!inSurviving || !IsPageAccessibleNow(faultAddr, accessType)) {
                return false;
            }
            if (IsXMemTraceEnabled()) {
                static std::atomic<UINT64> s_lateSplitRetries{0};
                const UINT64 idx = s_lateSplitRetries.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (idx <= 16u || (idx & (idx - 1u)) == 0u) {
                    pc_compat::Trace("[pc_compat][xmem] TransientSplitLateRetry #%llu fault=0x%llX write=%u view=[0x%llX,0x%llX) cut=[0x%llX,0x%llX)",
                                     static_cast<unsigned long long>(idx),
                                     static_cast<unsigned long long>(faultAddr),
                                     isWrite ? 1u : 0u,
                                     static_cast<unsigned long long>(mapStart),
                                     static_cast<unsigned long long>(mapEnd),
                                     static_cast<unsigned long long>(cutStart),
                                     static_cast<unsigned long long>(cutEnd));
                }
            }
            return true;
        }

        if (g_activeSplit.ownerTid.load(std::memory_order_relaxed) == currentTid) {
            return false;
        }
        const uintptr_t mapStart = g_activeSplit.mapStart;
        const uintptr_t cutStart = g_activeSplit.cutStart;
        const uintptr_t cutEnd = g_activeSplit.cutEnd;
        const uintptr_t mapEnd = g_activeSplit.mapEnd;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_activeSplit.seq.load(std::memory_order_acquire) != seq1) {
            return IsPageAccessibleNow(faultAddr, accessType);
        }
        const bool inSurviving =
            (faultAddr >= mapStart && faultAddr < cutStart) ||
            (faultAddr >= cutEnd && faultAddr < mapEnd);
        if (!inSurviving) {
            return false;
        }
        const ULONGLONG deadline = GetTickCount64() + 500ull;
        unsigned spins = 0u;
        while (g_activeSplit.seq.load(std::memory_order_acquire) == seq1) {
            if (++spins < 256u) {
                _mm_pause();
            } else {
                SwitchToThread();
                if (GetTickCount64() >= deadline) {
                    return false;
                }
            }
        }
        if (!IsPageAccessibleNow(faultAddr, accessType)) {
            return false;
        }
        if (IsXMemTraceEnabled()) {
            static std::atomic<UINT64> s_splitRetries{0};
            const UINT64 idx = s_splitRetries.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (idx <= 16u || (idx & (idx - 1u)) == 0u) {
                pc_compat::Trace("[pc_compat][xmem] TransientSplitRetry #%llu fault=0x%llX write=%u view=[0x%llX,0x%llX) cut=[0x%llX,0x%llX)",
                                 static_cast<unsigned long long>(idx),
                                 static_cast<unsigned long long>(faultAddr),
                                 isWrite ? 1u : 0u,
                                 static_cast<unsigned long long>(mapStart),
                                 static_cast<unsigned long long>(mapEnd),
                                 static_cast<unsigned long long>(cutStart),
                                 static_cast<unsigned long long>(cutEnd));
            }
        }
        return true;
    }
    return false;
}

bool TryHandleDemandCommitFault(uintptr_t faultAddr, ULONG_PTR accessType) noexcept {
    if (g_demandViewCount.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    const uintptr_t minBase = g_demandViewMinBase.load(std::memory_order_acquire);
    const uintptr_t maxEnd = g_demandViewMaxEnd.load(std::memory_order_acquire);
    if (faultAddr < minBase || faultAddr >= maxEnd) {
        return false;
    }

    AcquireSRWLockShared(&g_demandViewLock);
    auto it = std::upper_bound(
        g_demandViews.begin(),
        g_demandViews.end(),
        faultAddr,
        [](uintptr_t addr, const DemandCommitViewEntry& e) noexcept { return addr < e.start; });
    if (it == g_demandViews.begin()) {
        ReleaseSRWLockShared(&g_demandViewLock);
        return false;
    }
    --it;
    if (faultAddr < it->start || faultAddr >= it->end || !it->section ||
        !IsAccessPermittedByProtect(it->viewProtect, accessType)) {
        ReleaseSRWLockShared(&g_demandViewLock);
        return false;
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(faultAddr), &mbi, sizeof(mbi)) == 0) {
        ReleaseSRWLockShared(&g_demandViewLock);
        return false;
    }
    if (mbi.State == MEM_COMMIT) {
        // Another thread may have committed this exact chunk right before we entered VEH.
        const bool accessibleNow =
            (mbi.Protect & PAGE_GUARD) == 0u && IsAccessPermittedByProtect(mbi.Protect, accessType);
        ReleaseSRWLockShared(&g_demandViewLock);
        return accessibleNow;
    }
    if (mbi.State != MEM_RESERVE || mbi.Type != MEM_MAPPED) {
        ReleaseSRWLockShared(&g_demandViewLock);
        return false;
    }

    const auto commitClamped = [&](SIZE_T grainBytes, uintptr_t& outStart, SIZE_T& outLen) noexcept -> bool {
        const uintptr_t mask = grainBytes - 1u;
        const uintptr_t aligned = faultAddr & ~mask;
        const uintptr_t start = (std::max)(it->start, aligned);
        const uintptr_t end = (aligned <= (std::numeric_limits<uintptr_t>::max)() - grainBytes)
            ? (std::min)(it->end, aligned + grainBytes)
            : it->end;
        if (end <= start) {
            return false;
        }
        const SIZE_T len = static_cast<SIZE_T>(end - start);
        if (!VirtualAlloc(reinterpret_cast<void*>(start), len, MEM_COMMIT, it->viewProtect)) {
            return false;
        }
        outStart = start;
        outLen = len;
        return true;
    };

    uintptr_t committedStart = 0;
    SIZE_T committedLen = 0;
    bool committed = commitClamped(kDemandCommitVehChunkBytes, committedStart, committedLen);
    if (!committed) {
        committed = commitClamped(kPage64KiB, committedStart, committedLen);
    }
    if (!committed) {
        committed = commitClamped(kPage4KiB, committedStart, committedLen);
    }

    const uintptr_t viewStart = it->start;
    const uintptr_t viewEnd = it->end;
    const DWORD prot = it->viewProtect;
    if (committed) {
        const UINT64 secOff = it->sectionOffset + static_cast<UINT64>(committedStart - viewStart);
        it->section->MarkSectionPagesCommitted(secOff, committedLen);
        const uint64_t totalCommittedPages =
            it->section->committedPageCount.load(std::memory_order_relaxed);
        ReleaseSRWLockShared(&g_demandViewLock);

        if (IsXMemTraceEnabled()) {
            static std::atomic<UINT64> s_vehCommits{0};
            const UINT64 idx = s_vehCommits.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (idx <= 16u || (idx & (idx - 1u)) == 0u) {
                pc_compat::Trace(
                    "[pc_compat][xmem] DemandCommitVeh #%llu fault=0x%llX access=%llu commit=[0x%llX,0x%llX) view=[0x%llX,0x%llX) prot=0x%lX secCommittedMiB=%llu",
                    static_cast<unsigned long long>(idx),
                    static_cast<unsigned long long>(faultAddr),
                    static_cast<unsigned long long>(accessType),
                    static_cast<unsigned long long>(committedStart),
                    static_cast<unsigned long long>(committedStart + committedLen),
                    static_cast<unsigned long long>(viewStart),
                    static_cast<unsigned long long>(viewEnd),
                    prot,
                    static_cast<unsigned long long>((totalCommittedPages * kPage4KiB) / (1024u * 1024u)));
            }
        }
        return true;
    }

    const DWORD err = GetLastError();
    ReleaseSRWLockShared(&g_demandViewLock);
    static std::atomic<unsigned> s_failBudget{16u};
    if (TakePhysicalTraceSlot(s_failBudget)) {
        pc_compat::Trace(
            "[pc_compat][xmem] DemandCommitVeh FAILED fault=0x%llX access=%llu view=[0x%llX,0x%llX) prot=0x%lX Win32=%lu",
            static_cast<unsigned long long>(faultAddr),
            static_cast<unsigned long long>(accessType),
            static_cast<unsigned long long>(viewStart),
            static_cast<unsigned long long>(viewEnd),
            prot,
            err);
    }
    return false;
}

LONG CALLBACK XMemTransientSplitVeh(EXCEPTION_POINTERS* info) noexcept {
    if (!info || !info->ExceptionRecord ||
        info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        info->ExceptionRecord->NumberParameters < 2u) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD savedLastError = GetLastError();
    const ULONG_PTR accessType = info->ExceptionRecord->ExceptionInformation[0];
    const uintptr_t faultAddr = static_cast<uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);

    if (TryHandleTransientSplitFault(faultAddr, accessType)) {
        SetLastError(savedLastError);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (TryHandleDemandCommitFault(faultAddr, accessType)) {
        SetLastError(savedLastError);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    SetLastError(savedLastError);
    return EXCEPTION_CONTINUE_SEARCH;
}

INIT_ONCE g_stateInitOnce = INIT_ONCE_STATIC_INIT;
XMemState* g_state = nullptr;

BOOL CALLBACK InitXMemStateCallback(PINIT_ONCE, PVOID, PVOID*) {
    g_state = new XMemState();
    g_state->InitWorkingSetQuotas();
    return TRUE;
}

} // namespace

namespace {
std::atomic<UINT64> g_sectionCount{0};
std::atomic<UINT64> g_sectionBytes{0};
std::atomic<UINT64> g_sectionCommittedBytes{0};
std::atomic<UINT64> g_demandSectionBytes{0};
std::atomic<UINT64> g_demandCommittedBytes{0};
}

void SnapshotSectionAccounting(XMEM_COMPAT_MEMORY_ACCOUNTING& out) noexcept {
    out.sectionCount = g_sectionCount.load(std::memory_order_relaxed);
    out.sectionBytes = g_sectionBytes.load(std::memory_order_relaxed);
    out.sectionCommittedBytes = g_sectionCommittedBytes.load(std::memory_order_relaxed);
    out.demandSectionBytes = g_demandSectionBytes.load(std::memory_order_relaxed);
    out.demandCommittedBytes = g_demandCommittedBytes.load(std::memory_order_relaxed);
}

SectionBlock::~SectionBlock() noexcept {
    ReleaseSectionEpochSlotId(sectionSlotId);
    if (auto* chunks = guardEpochChunks.load(std::memory_order_relaxed)) {
        for (size_t i = 0u; i < GuardEpochChunkCount(); ++i) delete chunks[i].load(std::memory_order_relaxed);
        delete[] chunks;
    }
    if (auto* view = persistentView.load(std::memory_order_relaxed)) {
        UnmapViewOfFile(view);
    }
    if (handle) CloseHandle(handle);
    const UINT64 committed = demandCommit
        ? committedPageCount.load(std::memory_order_relaxed) * kPage4KiB
        : totalBytes;
    g_sectionCommittedBytes.fetch_sub(committed, std::memory_order_relaxed);
    if (demandCommit) {
        g_demandSectionBytes.fetch_sub(totalBytes, std::memory_order_relaxed);
        g_demandCommittedBytes.fetch_sub(committed, std::memory_order_relaxed);
    }
    g_sectionBytes.fetch_sub(totalBytes, std::memory_order_relaxed);
    g_sectionCount.fetch_sub(1u, std::memory_order_relaxed);
}

SectionBlock::SectionBlock(HANDLE h, SIZE_T bytes, bool isDemandCommit) noexcept
    : handle(h), totalBytes(bytes), demandCommit(isDemandCommit),
      sectionSlotId(AllocateSectionEpochSlotId()) {
    g_sectionCount.fetch_add(1u, std::memory_order_relaxed);
    g_sectionBytes.fetch_add(bytes, std::memory_order_relaxed);
    if (!isDemandCommit) {
        g_sectionCommittedBytes.fetch_add(bytes, std::memory_order_relaxed);
    } else {
        g_demandSectionBytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    if (isDemandCommit && bytes > 0u) {
        // Windows commits 4 KiB pages, including the VEH fallback. Keep the
        // bitmap at host commitment granularity rather than Xbox page size.
        const size_t numPages = bytes / kPage4KiB + (bytes % kPage4KiB != 0);
        const size_t words = (numPages + 63u) >> 6u;
        try {
            auto buf = std::make_unique<std::atomic<uint64_t>[]>(words);
            for (size_t w = 0u; w < words; ++w) {
                buf[w].store(0ull, std::memory_order_relaxed);
            }
            committedPages = std::move(buf);
            commitBitmapWords = words;
        } catch (...) {
            commitBitmapWords = 0u;
        }
    }
}

bool SectionBlock::AreSectionPagesCommitted(UINT64 sectionOffset, SIZE_T byteCount) const noexcept {
    if (!demandCommit || byteCount == 0u) {
        return true;
    }
    if (!committedPages || commitBitmapWords == 0u ||
        sectionOffset >= static_cast<UINT64>(totalBytes) ||
        byteCount > totalBytes - static_cast<SIZE_T>(sectionOffset)) {
        return false;
    }
    const size_t firstPage = static_cast<size_t>(sectionOffset / kPage4KiB);
    const size_t lastPage = static_cast<size_t>((sectionOffset + static_cast<UINT64>(byteCount) - 1u) / kPage4KiB);
    return AreAllBitmapBits(committedPages.get(), commitBitmapWords, firstPage, lastPage);
}

void SectionBlock::MarkSectionPagesCommitted(UINT64 sectionOffset, SIZE_T byteCount) noexcept {
    if (!demandCommit || !committedPages || commitBitmapWords == 0u || byteCount == 0u ||
        sectionOffset >= static_cast<UINT64>(totalBytes)) {
        return;
    }
    const SIZE_T clamped = (std::min)(byteCount, totalBytes - static_cast<SIZE_T>(sectionOffset));
    // Successful VirtualAlloc commits all touched host pages. Its callers
    // supply the actual committed range, including 4 KiB fallback ranges.
    const size_t firstPage = static_cast<size_t>(sectionOffset / kPage4KiB);
    const size_t lastPage = static_cast<size_t>((sectionOffset + clamped - 1u) / kPage4KiB);
    const size_t firstWord = firstPage >> 6u;
    const size_t lastWord = lastPage >> 6u;
    if (lastWord >= commitBitmapWords) {
        return;
    }

    const auto setWordMask = [&](size_t w, uint64_t mask) noexcept -> uint64_t {
        const uint64_t prev = committedPages[w].fetch_or(mask, std::memory_order_release);
        return static_cast<uint64_t>(std::popcount(~prev & mask));
    };

    const unsigned firstBit = static_cast<unsigned>(firstPage & 63u);
    const unsigned lastBit = static_cast<unsigned>(lastPage & 63u);
    uint64_t newlyCommitted = 0ull;
    if (firstWord == lastWord) {
        const uint64_t mask = (lastBit - firstBit == 63u)
            ? ~uint64_t{0}
            : (((uint64_t{1} << (lastBit - firstBit + 1u)) - 1u) << firstBit);
        newlyCommitted += setWordMask(firstWord, mask);
    } else {
        const uint64_t firstMask = ~uint64_t{0} << firstBit;
        newlyCommitted += setWordMask(firstWord, firstMask);
        for (size_t w = firstWord + 1u; w < lastWord; ++w) {
            newlyCommitted += setWordMask(w, ~uint64_t{0});
        }
        const uint64_t lastMask = (lastBit == 63u)
            ? ~uint64_t{0}
            : ((uint64_t{1} << (lastBit + 1u)) - 1u);
        newlyCommitted += setWordMask(lastWord, lastMask);
    }
    if (newlyCommitted != 0ull) {
        committedPageCount.fetch_add(newlyCommitted, std::memory_order_relaxed);
        const UINT64 committedBytes = newlyCommitted * kPage4KiB;
        g_sectionCommittedBytes.fetch_add(committedBytes, std::memory_order_relaxed);
        g_demandCommittedBytes.fetch_add(committedBytes, std::memory_order_relaxed);
    }
}

bool SectionBlock::CommitViewRange(
    uintptr_t viewBase,
    SIZE_T viewSize,
    UINT64 viewSectionOffset,
    uintptr_t targetAddr,
    SIZE_T byteCount,
    DWORD commitProtect) noexcept {
    if (!demandCommit || byteCount == 0u) {
        return true;
    }
    if (viewBase == 0u || viewSize == 0u ||
        viewBase > (std::numeric_limits<uintptr_t>::max)() - viewSize ||
        targetAddr < viewBase) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    const uintptr_t viewEnd = viewBase + viewSize;
    if (targetAddr >= viewEnd) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    const SIZE_T clampedLen = (std::min)(byteCount, static_cast<SIZE_T>(viewEnd - targetAddr));
    const uintptr_t commitStart = (std::max)(viewBase, targetAddr & ~(kPage64KiB - 1u));
    const uintptr_t rawEnd = targetAddr + clampedLen;
    const uintptr_t alignedEnd = AlignUp(rawEnd, kPage64KiB);
    const uintptr_t commitEnd = (alignedEnd != 0u && alignedEnd <= viewEnd) ? alignedEnd : viewEnd;
    if (commitEnd <= commitStart) {
        return true;
    }
    const SIZE_T commitLen = static_cast<SIZE_T>(commitEnd - commitStart);
    const UINT64 commitSecOff = viewSectionOffset + static_cast<UINT64>(commitStart - viewBase);
    if (AreSectionPagesCommitted(commitSecOff, commitLen)) {
        return true;
    }
    const DWORD baseProt = commitProtect & 0xFFu;
    if (baseProt == 0u || baseProt == PAGE_NOACCESS) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    if (!VirtualAlloc(reinterpret_cast<void*>(commitStart), commitLen, MEM_COMMIT, baseProt)) {
        return false;
    }
    MarkSectionPagesCommitted(commitSecOff, commitLen);
    return true;
}

uint8_t* SectionBlock::EnsurePersistentView() noexcept {
    uint8_t* view = persistentView.load(std::memory_order_acquire);
    if (view) {
        return view;
    }
    std::lock_guard<std::mutex> guard(viewInitMutex);
    view = persistentView.load(std::memory_order_relaxed);
    if (view) {
        return view;
    }
    if (!handle || totalBytes == 0u) {
        return nullptr;
    }

    void* mapped = nullptr;
    const auto& api = Api();
    if (api.mapViewOfFile3) {
        // Keep internal CPU transfer views strictly above the 40-bit (< 1 TiB) VA ceiling
        // reserved for Xbox title allocations.
        MEM_ADDRESS_REQUIREMENTS addrReq{};
        addrReq.LowestStartingAddress = reinterpret_cast<PVOID>(kXbox40BitMaxEnd + 1ull);
        addrReq.HighestEndingAddress = nullptr;
        addrReq.Alignment = 0u;

        MEM_EXTENDED_PARAMETER extParam{};
        extParam.Type = MemExtendedParameterAddressRequirements;
        extParam.Pointer = &addrReq;

        mapped = api.mapViewOfFile3(
            handle,
            GetCurrentProcess(),
            nullptr,
            0ull,
            totalBytes,
            0u,
            PAGE_READWRITE,
            &extParam,
            1u);
    }
    if (!mapped) {
        mapped = MapViewOfFile(handle, FILE_MAP_READ | FILE_MAP_WRITE, 0u, 0u, totalBytes);
    }
    if (!mapped) {
        return nullptr;
    }

    view = static_cast<uint8_t*>(mapped);
    persistentView.store(view, std::memory_order_release);
    return view;
}

namespace {
thread_local ScopedMappingBatch* g_threadMappingBatch = nullptr;
}

ScopedMappingBatch::ScopedMappingBatch() noexcept {
    g_xmemMappingBatchSeq.fetch_add(1ull, std::memory_order_seq_cst);
    g_threadMappingBatch = this;
}

void ScopedMappingBatch::Finish() noexcept {
    if (g_threadMappingBatch != this) return;
    g_threadMappingBatch = nullptr;
    if (bumpCount_ != 0u) BumpMappingGeneration();
    g_xmemMappingBatchSeq.fetch_add(1ull, std::memory_order_release);
}

void BumpMappingGeneration() noexcept {
    if (g_threadMappingBatch) {
        ++g_threadMappingBatch->bumpCount_;
    } else {
        g_xmemMappingGen.fetch_add(1ull, std::memory_order_release);
    }
}

int8_t RegisterFastPlaceholderPoolLocked(
    XMemState& state,
    uintptr_t baseAddr,
    SIZE_T totalSize) noexcept {
    if (baseAddr == 0u || totalSize == 0u ||
        (baseAddr % kPage64KiB) != 0u || (totalSize % kPage64KiB) != 0u ||
        baseAddr > (std::numeric_limits<uintptr_t>::max)() - totalSize) {
        NoteNonFastPlaceholderPoolAddedLocked();
        return -1;
    }
    const uintptr_t newEnd = baseAddr + totalSize;

    // Retire any overlapping stale slot first.
    size_t freeIdx = kMaxFastPlaceholderPools;
    for (size_t i = 0u; i < kMaxFastPlaceholderPools; ++i) {
        const uintptr_t sBase = g_fastPools[i].base.load(std::memory_order_relaxed);
        if (sBase == 0u) {
            if (freeIdx == kMaxFastPlaceholderPools) {
                freeIdx = i;
            }
            continue;
        }
        const SIZE_T sSize = g_fastPools[i].size.load(std::memory_order_relaxed);
        if (sBase < newEnd && sBase + sSize > baseAddr) {
            RetireFastPoolSlotLocked(i);
            if (freeIdx == kMaxFastPlaceholderPools) {
                freeIdx = i;
            }
        }
    }

    // If table is full, reclaim any slot whose VA was externally VirtualFree'd.
    if (freeIdx == kMaxFastPlaceholderPools) {
        for (size_t i = 0u; i < kMaxFastPlaceholderPools; ++i) {
            const uintptr_t sBase = g_fastPools[i].base.load(std::memory_order_relaxed);
            if (sBase == 0u) {
                freeIdx = i;
                break;
            }
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(sBase), &mbi, sizeof(mbi)) == 0 ||
                mbi.State == MEM_FREE) {
                RetireFastPoolSlotLocked(i);
                state.placeholderRegions.erase(sBase);
                // This removal only retires a fast-pool slot. Virtual records
                // and the non-fast pool envelope are unchanged.
                if (freeIdx == kMaxFastPlaceholderPools) {
                    freeIdx = i;
                }
            }
        }
    }

    if (freeIdx == kMaxFastPlaceholderPools) {
        NoteNonFastPlaceholderPoolAddedLocked();
        return -1;
    }

    const size_t numPages = static_cast<size_t>(totalSize >> 16u);
    const size_t wordCount = (numPages + 63u) >> 6u;
    std::unique_ptr<std::atomic<uint64_t>[]> buf;
    try {
        buf = std::make_unique<std::atomic<uint64_t>[]>(wordCount);
    } catch (...) {
        NoteNonFastPlaceholderPoolAddedLocked();
        return -1;
    }
    for (size_t w = 0u; w < wordCount; ++w) {
        buf[w].store(0ull, std::memory_order_relaxed);
    }

    auto& slot = g_fastPools[freeIdx];
    const uint64_t topo0 = g_fastPoolTopologyGen.load(std::memory_order_relaxed);
    g_fastPoolTopologyGen.store(topo0 + 1ull, std::memory_order_release);
    const uint64_t curSeq = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store(curSeq + 1ull, std::memory_order_release);
    slot.base.store(baseAddr, std::memory_order_relaxed);
    slot.size.store(totalSize, std::memory_order_relaxed);
    slot.wordCount.store(wordCount, std::memory_order_relaxed);
    slot.bits.store(buf.get(), std::memory_order_relaxed);
    slot.poolMapGen.fetch_add(1ull, std::memory_order_relaxed);
    g_fastPoolOwnedBuffers[freeIdx] = std::move(buf);
    slot.seq.store(curSeq + 2ull, std::memory_order_release);
    RecomputeFastPoolBoundsLocked();
    g_placeholderPoolTopoGen.fetch_add(1ull, std::memory_order_release);
    g_fastPoolTopologyGen.store(topo0 + 2ull, std::memory_order_release);
    BumpMappingGeneration();
    return static_cast<int8_t>(freeIdx);
}

void UnregisterFastPlaceholderPoolLocked(uintptr_t baseAddr) noexcept {
    if (baseAddr == 0u) {
        return;
    }
    for (size_t i = 0u; i < kMaxFastPlaceholderPools; ++i) {
        if (g_fastPools[i].base.load(std::memory_order_relaxed) == baseAddr) {
            RetireFastPoolSlotLocked(i);
            return;
        }
    }
}

void NoteNonFastPlaceholderPoolAddedLocked() noexcept {
    const uint64_t topo0 = g_fastPoolTopologyGen.load(std::memory_order_relaxed);
    g_fastPoolTopologyGen.store(topo0 + 1ull, std::memory_order_release);
    g_nonFastPlaceholderPoolCount.fetch_add(1u, std::memory_order_release);
    g_placeholderPoolTopoGen.fetch_add(1ull, std::memory_order_release);
    g_fastPoolTopologyGen.store(topo0 + 2ull, std::memory_order_release);
    BumpMappingGeneration();
}

void NoteNonFastPlaceholderPoolRemovedLocked() noexcept {
    const uint64_t topo0 = g_fastPoolTopologyGen.load(std::memory_order_relaxed);
    g_fastPoolTopologyGen.store(topo0 + 1ull, std::memory_order_release);
    size_t cur = g_nonFastPlaceholderPoolCount.load(std::memory_order_relaxed);
    while (cur > 0u &&
           !g_nonFastPlaceholderPoolCount.compare_exchange_weak(
               cur, cur - 1u, std::memory_order_release, std::memory_order_relaxed)) {
    }
    g_placeholderPoolTopoGen.fetch_add(1ull, std::memory_order_release);
    g_fastPoolTopologyGen.store(topo0 + 2ull, std::memory_order_release);
    BumpMappingGeneration();
}

void NoteExternalActiveMappingInsertedLocked(
    XMemState& state, uintptr_t viewAddr, SIZE_T viewSize, bool incrementCount) noexcept {
    const uintptr_t viewEnd = (viewSize <= (std::numeric_limits<uintptr_t>::max)() - viewAddr)
        ? (viewAddr + viewSize)
        : (std::numeric_limits<uintptr_t>::max)();
    const uint64_t topo0 = g_fastPoolTopologyGen.load(std::memory_order_relaxed);
    g_fastPoolTopologyGen.store(topo0 + 1ull, std::memory_order_release);
    if (viewSize != 0u) {
        const uintptr_t curMin = state.externalActiveMinBase.load(std::memory_order_relaxed);
        const uintptr_t curMax = state.externalActiveMaxEnd.load(std::memory_order_relaxed);
        if (viewAddr < curMin) {
            state.externalActiveMinBase.store(viewAddr, std::memory_order_relaxed);
        }
        if (viewEnd > curMax) {
            state.externalActiveMaxEnd.store(viewEnd, std::memory_order_relaxed);
        }
    }
    if (incrementCount) {
        state.externalActiveMappingCount.fetch_add(1ull, std::memory_order_release);
    }
    g_fastPoolTopologyGen.store(topo0 + 2ull, std::memory_order_release);
}

void RecomputeExternalActiveMappingBoundsLocked(XMemState& state) noexcept {
    uint64_t count = 0ull;
    uintptr_t minBase = (std::numeric_limits<uintptr_t>::max)();
    uintptr_t maxEnd = 0u;
    for (const auto& [addr, mapping] : state.activeMappings) {
        if (mapping.ownerRegionBase != 0u) {
            continue;
        }
        ++count;
        if (mapping.viewSize != 0u) {
            const uintptr_t end = (mapping.viewSize <= (std::numeric_limits<uintptr_t>::max)() - addr)
                ? (addr + mapping.viewSize)
                : (std::numeric_limits<uintptr_t>::max)();
            if (addr < minBase) {
                minBase = addr;
            }
            if (end > maxEnd) {
                maxEnd = end;
            }
        }
    }
    const uint64_t topo0 = g_fastPoolTopologyGen.load(std::memory_order_relaxed);
    g_fastPoolTopologyGen.store(topo0 + 1ull, std::memory_order_release);
    state.externalActiveMinBase.store(minBase, std::memory_order_relaxed);
    state.externalActiveMaxEnd.store(maxEnd, std::memory_order_relaxed);
    state.externalActiveMappingCount.store(count, std::memory_order_release);
    g_fastPoolTopologyGen.store(topo0 + 2ull, std::memory_order_release);
}

bool IsRangeDisjointFromAllMappedAndPlaceholdersLockFree(
    const XMemState& state, uintptr_t start, uintptr_t end) noexcept {
    if (start == 0u || end <= start) {
        return false;
    }
    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        const uint64_t topo1 = g_fastPoolTopologyGen.load(std::memory_order_acquire);
        if ((topo1 & 1ull) != 0ull) {
            _mm_pause();
            continue;
        }
        if (g_nonFastPlaceholderPoolCount.load(std::memory_order_acquire) != 0u) {
            return false;
        }
        bool overlaps = false;
        if (state.externalActiveMappingCount.load(std::memory_order_acquire) != 0ull) {
            const uintptr_t extMin = state.externalActiveMinBase.load(std::memory_order_relaxed);
            const uintptr_t extMax = state.externalActiveMaxEnd.load(std::memory_order_relaxed);
            if (start < extMax && end > extMin) {
                overlaps = true;
            }
        }
        const uint32_t activeMask = g_fastPoolActiveMask.load(std::memory_order_acquire);
        if (!overlaps && activeMask != 0u) {
            const uintptr_t minB = g_fastPoolMinBase.load(std::memory_order_relaxed);
            const uintptr_t maxE = g_fastPoolMaxEnd.load(std::memory_order_relaxed);
            if (start < maxE && end > minB) {
                uint32_t m = activeMask;
                while (m != 0u) {
                    const unsigned idx = static_cast<unsigned>(std::countr_zero(m));
                    m &= (m - 1u);
                    const uintptr_t sBase = g_fastPools[idx].base.load(std::memory_order_relaxed);
                    const SIZE_T sSize = g_fastPools[idx].size.load(std::memory_order_relaxed);
                    if (sBase != 0u && sSize != 0u &&
                        start < sBase + sSize && end > sBase) {
                        overlaps = true;
                        break;
                    }
                }
            }
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_fastPoolTopologyGen.load(std::memory_order_acquire) != topo1) {
            continue;
        }
        if (overlaps) {
            return false;
        }
        return state.deferredUnmap.IsOutsidePendingBoundsLockFree(start, end);
    }
    return false;
}

void SetFastPoolMappedBitsLocked(
    uintptr_t ownerRegionBase,
    uintptr_t viewAddr,
    SIZE_T viewSize,
    int8_t slotHint) noexcept {
    UpdateFastPoolMappedBitsLocked(ownerRegionBase, viewAddr, viewSize, true, slotHint);
}

void ClearFastPoolMappedBitsLocked(
    uintptr_t ownerRegionBase,
    uintptr_t viewAddr,
    SIZE_T viewSize,
    int8_t slotHint) noexcept {
    UpdateFastPoolMappedBitsLocked(ownerRegionBase, viewAddr, viewSize, false, slotHint);
}

void ResetAllFastPlaceholderPoolsLocked() noexcept {
    for (size_t i = 0u; i < kMaxFastPlaceholderPools; ++i) {
        RetireFastPoolSlotLocked(i);
    }
    RecomputeFastPoolBoundsLocked();
    g_retiredFastPoolBuffers.clear();
    g_nonFastPlaceholderPoolCount.store(0u, std::memory_order_release);
    g_placeholderPoolTopoGen.fetch_add(1ull, std::memory_order_release);
    g_sectionEpochReset.fetch_add(1ull, std::memory_order_release);
    BumpMappingGeneration();
}

bool HasNonFastPlaceholderPools() noexcept {
    return g_nonFastPlaceholderPoolCount.load(std::memory_order_acquire) != 0u;
}

void NotePlaceholderPoolMappingMutated(uintptr_t ownerRegionBase, int8_t slotHint) noexcept {
    if (ownerRegionBase == 0u) {
        return;
    }
    if (slotHint >= 0 && static_cast<size_t>(slotHint) < kMaxFastPlaceholderPools) {
        auto& slot = g_fastPools[static_cast<size_t>(slotHint)];
        if (slot.base.load(std::memory_order_acquire) == ownerRegionBase) {
            slot.poolMapGen.fetch_add(1ull, std::memory_order_release);
            return;
        }
    }
    uint32_t mask = g_fastPoolActiveMask.load(std::memory_order_acquire);
    while (mask != 0u) {
        const unsigned idx = static_cast<unsigned>(std::countr_zero(mask));
        mask &= (mask - 1u);
        if (g_fastPools[idx].base.load(std::memory_order_acquire) == ownerRegionBase) {
            g_fastPools[idx].poolMapGen.fetch_add(1ull, std::memory_order_release);
            return;
        }
    }
    // Non-fast placeholder pool (or racing pool retirement): bump global fallback component.
    g_nonFastPoolMapGen.fetch_add(1ull, std::memory_order_release);
}

void NoteAliasTopologyMutated() noexcept {
    g_aliasTopologyMutationGen.fetch_add(1ull, std::memory_order_release);
}

UINT64 QueryLogicalPoolPeerGenerationLockFree(UINT64 address) noexcept {
    const uintptr_t addr = static_cast<uintptr_t>(address);
    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        const uint64_t topo1 = g_fastPoolTopologyGen.load(std::memory_order_acquire);
        if ((topo1 & 1ull) != 0ull) {
            _mm_pause();
            continue;
        }
        if (g_nonFastPlaceholderPoolCount.load(std::memory_order_acquire) != 0u) {
            return 0ull;
        }
        const uint64_t baseGen =
            g_placeholderPoolTopoGen.load(std::memory_order_acquire) +
            g_nonFastPoolMapGen.load(std::memory_order_acquire) +
            g_aliasTopologyMutationGen.load(std::memory_order_acquire);
        uint64_t peerSum = 0ull;
        const uint32_t activeMask = g_fastPoolActiveMask.load(std::memory_order_acquire);
        if (activeMask != 0u && addr != 0u) {
            const uintptr_t minB = g_fastPoolMinBase.load(std::memory_order_relaxed);
            const uintptr_t maxE = g_fastPoolMaxEnd.load(std::memory_order_relaxed);
            if (addr >= minB && addr < maxE) {
                uint32_t m = activeMask;
                while (m != 0u) {
                    const unsigned idx = static_cast<unsigned>(std::countr_zero(m));
                    m &= (m - 1u);
                    const uintptr_t sBase = g_fastPools[idx].base.load(std::memory_order_relaxed);
                    const SIZE_T sSize = g_fastPools[idx].size.load(std::memory_order_relaxed);
                    if (sBase != 0u && sSize != 0u && addr >= sBase && (addr - sBase) < sSize) {
                        uint32_t peers = g_fastPools[idx].sameSizePeerMask.load(std::memory_order_acquire);
                        while (peers != 0u) {
                            const unsigned peerIdx = static_cast<unsigned>(std::countr_zero(peers));
                            peers &= (peers - 1u);
                            peerSum += g_fastPools[peerIdx].poolMapGen.load(std::memory_order_acquire);
                        }
                        break;
                    }
                }
            }
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_fastPoolTopologyGen.load(std::memory_order_acquire) != topo1) {
            continue;
        }
        const uint64_t masked = (baseGen + peerSum) & 0x7FFFFFFFFFFFFFFFull;
        return masked ? masked : 1ull;
    }
    return 0ull;
}

void UpdateVirtualBoundsLocked(XMemState& state) noexcept {
    uintptr_t minBase = (std::numeric_limits<uintptr_t>::max)();
    uintptr_t maxEnd = 0u;
    if (!state.virtualRegions.empty()) {
        minBase = state.virtualRegions.begin()->first;
        const auto& last = *state.virtualRegions.rbegin();
        maxEnd = last.first + last.second.regionSize;
    }
    const uint64_t seq = state.virtualBoundsSeq.load(std::memory_order_relaxed);
    state.virtualBoundsSeq.store(seq + 1ull, std::memory_order_release);
    state.virtualBoundsMin.store(minBase, std::memory_order_relaxed);
    state.virtualBoundsMax.store(maxEnd, std::memory_order_relaxed);
    state.virtualBoundsSeq.store(seq + 2ull, std::memory_order_release);
}

void UpdateNonFastPlaceholderBoundsLocked(XMemState& state) noexcept {
    // Non-fast pools are rare (fast table overflow or no placeholder support).
    uintptr_t slowMin = (std::numeric_limits<uintptr_t>::max)();
    uintptr_t slowMax = 0u;
    SIZE_T slowMinSize = (std::numeric_limits<SIZE_T>::max)();
    SIZE_T slowMaxSize = 0u;
    for (const auto& [base, region] : state.placeholderRegions) {
        if (region.fastPoolRegistered) {
            continue;
        }
        slowMin = (std::min)(slowMin, base);
        slowMax = (std::max)(slowMax, base + region.totalSize);
        slowMinSize = (std::min)(slowMinSize, region.totalSize);
        slowMaxSize = (std::max)(slowMaxSize, region.totalSize);
    }
    const uint64_t seq = state.nonFastPlaceholderBoundsSeq.load(std::memory_order_relaxed);
    state.nonFastPlaceholderBoundsSeq.store(seq + 1ull, std::memory_order_release);
    state.nonFastPlaceholderMin.store(slowMin, std::memory_order_relaxed);
    state.nonFastPlaceholderMax.store(slowMax, std::memory_order_relaxed);
    state.nonFastPlaceholderMinSize.store(slowMinSize, std::memory_order_relaxed);
    state.nonFastPlaceholderMaxSize.store(slowMaxSize, std::memory_order_relaxed);
    state.nonFastPlaceholderBoundsSeq.store(seq + 2ull, std::memory_order_release);
}

bool NeedsSlowUmaQueryLockFree(
    const XMemState& state, uintptr_t addr, SIZE_T bytes, DWORD fastResult, SIZE_T fastPoolSize) noexcept {
    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        const uint64_t seq1 = state.nonFastPlaceholderBoundsSeq.load(std::memory_order_acquire);
        if ((seq1 & 1ull) != 0ull) {
            _mm_pause();
            continue;
        }
        const uintptr_t lo = state.nonFastPlaceholderMin.load(std::memory_order_relaxed);
        const uintptr_t hi = state.nonFastPlaceholderMax.load(std::memory_order_relaxed);
        const SIZE_T minSize = state.nonFastPlaceholderMinSize.load(std::memory_order_relaxed);
        const SIZE_T maxSize = state.nonFastPlaceholderMaxSize.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (state.nonFastPlaceholderBoundsSeq.load(std::memory_order_acquire) != seq1) {
            continue;
        }
        if (hi <= lo) {
            return false; // No non-fast pools published.
        }
        const bool overlapsSlowPool = addr < hi && addr + bytes > lo;
        if (overlapsSlowPool) {
            return true;
        }
        // Inside a fast pool but unmapped: a same-size non-fast pool may be its alias peer.
        return fastResult == MEM_RESERVE && fastPoolSize >= minSize && fastPoolSize <= maxSize;
    }
    return true;
}

bool IsOutsideVirtualBoundsLockFree(const XMemState& state, uintptr_t addr) noexcept {
    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        const uint64_t seq1 = state.virtualBoundsSeq.load(std::memory_order_acquire);
        if ((seq1 & 1ull) != 0ull) {
            _mm_pause();
            continue;
        }
        const uintptr_t minB = state.virtualBoundsMin.load(std::memory_order_relaxed);
        const uintptr_t maxE = state.virtualBoundsMax.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (state.virtualBoundsSeq.load(std::memory_order_acquire) != seq1) {
            continue;
        }
        return addr < minB || addr >= maxE;
    }
    return false;
}

void UpdateWriteWatchBoundsLocked(XMemState& state) noexcept {
    uintptr_t minBase = (std::numeric_limits<uintptr_t>::max)();
    uintptr_t maxEnd = 0u;
    const uint32_t count = static_cast<uint32_t>(
        (std::min<size_t>)(state.writeWatchRegions.size(), (std::numeric_limits<uint32_t>::max)()));
    if (!state.writeWatchRegions.empty()) {
        minBase = state.writeWatchRegions.begin()->first;
        const auto& last = *state.writeWatchRegions.rbegin();
        maxEnd = last.first + last.second.regionSize;
    }
    const uint64_t seq = state.writeWatchBoundsSeq.load(std::memory_order_relaxed);
    state.writeWatchBoundsSeq.store(seq + 1ull, std::memory_order_release);
    state.writeWatchRegionCount.store(count, std::memory_order_relaxed);
    state.writeWatchBoundsMin.store(minBase, std::memory_order_relaxed);
    state.writeWatchBoundsMax.store(maxEnd, std::memory_order_relaxed);
    state.writeWatchBoundsSeq.store(seq + 2ull, std::memory_order_release);
}

bool IsOutsideWriteWatchContainmentBoundsLockFree(
    const XMemState& state, uintptr_t startAddr, uintptr_t endAddr) noexcept {
    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        const uint64_t seq1 = state.writeWatchBoundsSeq.load(std::memory_order_acquire);
        if ((seq1 & 1ull) != 0ull) {
            _mm_pause();
            continue;
        }
        const uint32_t count = state.writeWatchRegionCount.load(std::memory_order_relaxed);
        const uintptr_t minB = state.writeWatchBoundsMin.load(std::memory_order_relaxed);
        const uintptr_t maxE = state.writeWatchBoundsMax.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (state.writeWatchBoundsSeq.load(std::memory_order_acquire) != seq1) {
            continue;
        }
        if (count == 0u) {
            return true;
        }
        return startAddr < minB || endAddr > maxE;
    }
    return false;
}

bool IsOutsideWriteWatchOverlapBoundsLockFree(
    const XMemState& state, uintptr_t startAddr, uintptr_t endAddr) noexcept {
    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        const uint64_t seq1 = state.writeWatchBoundsSeq.load(std::memory_order_acquire);
        if ((seq1 & 1ull) != 0ull) {
            _mm_pause();
            continue;
        }
        const uint32_t count = state.writeWatchRegionCount.load(std::memory_order_relaxed);
        const uintptr_t minB = state.writeWatchBoundsMin.load(std::memory_order_relaxed);
        const uintptr_t maxE = state.writeWatchBoundsMax.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (state.writeWatchBoundsSeq.load(std::memory_order_acquire) != seq1) {
            continue;
        }
        if (count == 0u) {
            return true;
        }
        return endAddr <= minB || startAddr >= maxE;
    }
    return false;
}

void RegisterWriteWatchRegion(
    XMemState& state, uintptr_t baseAddr, SIZE_T regionSize, bool fromVirtualAlloc) noexcept {
    if (baseAddr == 0u || regionSize == 0u ||
        baseAddr > (std::numeric_limits<uintptr_t>::max)() - regionSize) {
        return;
    }
    const uintptr_t end = baseAddr + regionSize;
    SrwUniqueLock guard(state.writeWatchLock);
    auto it = state.writeWatchRegions.upper_bound(baseAddr);
    if (it != state.writeWatchRegions.begin()) {
        --it;
    }
    while (it != state.writeWatchRegions.end() && it->first < end) {
        if (it->first + it->second.regionSize > baseAddr) {
            it = state.writeWatchRegions.erase(it);
        } else {
            ++it;
        }
    }
    try {
        state.writeWatchRegions[baseAddr] = WriteWatchRegion{
            baseAddr,
            regionSize,
            fromVirtualAlloc,
        };
    } catch (...) {
        // Non-fatal: region remains usable; callers simply fall back to content hashing.
    }
    UpdateWriteWatchBoundsLocked(state);
}

void UnregisterWriteWatchRegion(XMemState& state, uintptr_t baseAddr) noexcept {
    if (baseAddr == 0u || state.writeWatchRegionCount.load(std::memory_order_acquire) == 0u) {
        return;
    }
    SrwUniqueLock guard(state.writeWatchLock);
    const auto it = state.writeWatchRegions.find(baseAddr);
    if (it != state.writeWatchRegions.end()) {
        state.writeWatchRegions.erase(it);
        UpdateWriteWatchBoundsLocked(state);
    }
}

void UnregisterOverlappingWriteWatchRegions(XMemState& state, uintptr_t start, SIZE_T size) noexcept {
    if (size == 0u || start > (std::numeric_limits<uintptr_t>::max)() - size) {
        return;
    }
    const uintptr_t end = start + size;
    if (IsOutsideWriteWatchOverlapBoundsLockFree(state, start, end)) {
        return;
    }
    SrwUniqueLock guard(state.writeWatchLock);
    bool erasedAny = false;
    auto it = state.writeWatchRegions.upper_bound(start);
    if (it != state.writeWatchRegions.begin()) {
        --it;
    }
    while (it != state.writeWatchRegions.end() && it->first < end) {
        if (it->first + it->second.regionSize > start) {
            erasedAny = true;
            it = state.writeWatchRegions.erase(it);
        } else {
            ++it;
        }
    }
    if (erasedAny) {
        UpdateWriteWatchBoundsLocked(state);
    }
}

const WriteWatchRegion* FindWriteWatchRegionLocked(
    const XMemState& state, uintptr_t startAddr, uintptr_t endAddr) noexcept {
    if (startAddr >= endAddr) {
        return nullptr;
    }
    auto it = state.writeWatchRegions.upper_bound(startAddr);
    if (it == state.writeWatchRegions.begin()) {
        return nullptr;
    }
    --it;
    const WriteWatchRegion& rec = it->second;
    if (startAddr >= rec.baseAddr && endAddr <= rec.baseAddr + rec.regionSize) {
        return &rec;
    }
    return nullptr;
}

void PruneStaleWriteWatchRegionIfFreed(XMemState& state, uintptr_t baseAddr) noexcept {
    const DWORD savedError = GetLastError();
    {
        SrwUniqueLock guard(state.writeWatchLock);
        const auto it = state.writeWatchRegions.find(baseAddr);
        if (it != state.writeWatchRegions.end()) {
            bool stillValid = false;
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(baseAddr), &mbi, sizeof(mbi)) != 0u &&
                mbi.State != MEM_FREE &&
                mbi.Type == MEM_PRIVATE &&
                reinterpret_cast<uintptr_t>(mbi.AllocationBase) == baseAddr) {
                PVOID probePage = nullptr;
                ULONG_PTR probeCount = 1u;
                DWORD probeGran = 0u;
                if (GetWriteWatch(
                        0u,
                        reinterpret_cast<PVOID>(baseAddr),
                        kPage4KiB,
                        &probePage,
                        &probeCount,
                        &probeGran) == 0u) {
                    stillValid = true;
                }
            }
            if (!stillValid) {
                state.writeWatchRegions.erase(it);
                UpdateWriteWatchBoundsLocked(state);
            }
        }
    }
    SetLastError(savedError);
}

const PhysicalAllocChunk* FindPhysicalPageLocked(
    const XMemState& state,
    ULONG_PTR pfn,
    const PhysicalAllocChunk*& hint,
    ULONG_PTR& outIndex) noexcept {
    if (pfn == 0u) {
        return nullptr;
    }
    if (hint && hint->ContainsPfn(pfn)) {
        const ULONG_PTR idx = hint->IndexOf(pfn);
        return hint->IsLiveIndex(idx) ? (outIndex = idx, hint) : nullptr;
    }
    const auto& chunks = state.physicalChunks;
    if (chunks.empty()) {
        return nullptr;
    }
    auto it = std::upper_bound(
        chunks.begin(),
        chunks.end(),
        pfn,
        [](ULONG_PTR target, const PhysicalAllocChunk& c) noexcept { return target < c.firstPfn; });
    if (it == chunks.begin()) {
        return nullptr;
    }
    --it;
    if (!it->ContainsPfn(pfn)) {
        return nullptr;
    }
    const ULONG_PTR idx = it->IndexOf(pfn);
    if (!it->IsLiveIndex(idx)) {
        return nullptr;
    }
    hint = &(*it);
    outIndex = idx;
    return hint;
}

PhysicalAllocChunk* FindPhysicalPageMutLocked(
    XMemState& state,
    ULONG_PTR pfn,
    PhysicalAllocChunk*& hint,
    ULONG_PTR& outIndex) noexcept {
    if (pfn == 0u) {
        return nullptr;
    }
    if (hint && hint->ContainsPfn(pfn)) {
        const ULONG_PTR idx = hint->IndexOf(pfn);
        return hint->IsLiveIndex(idx) ? (outIndex = idx, hint) : nullptr;
    }
    auto& chunks = state.physicalChunks;
    if (chunks.empty()) {
        return nullptr;
    }
    auto it = std::upper_bound(
        chunks.begin(),
        chunks.end(),
        pfn,
        [](ULONG_PTR target, const PhysicalAllocChunk& c) noexcept { return target < c.firstPfn; });
    if (it == chunks.begin()) {
        return nullptr;
    }
    --it;
    if (!it->ContainsPfn(pfn)) {
        return nullptr;
    }
    const ULONG_PTR idx = it->IndexOf(pfn);
    if (!it->IsLiveIndex(idx)) {
        return nullptr;
    }
    hint = &(*it);
    outIndex = idx;
    return hint;
}

DWORD QueryFastUmaRangeLockFree(
    UINT64 titleVa,
    SIZE_T bytes,
    UINT64* outCpuVa,
    bool* outUsedAlias,
    SIZE_T* outPoolSize) noexcept {
    if (outUsedAlias) {
        *outUsedAlias = false;
    }
    if (outPoolSize) {
        *outPoolSize = 0u;
    }
    if (bytes == 0u || titleVa == 0ull ||
        titleVa > (std::numeric_limits<UINT64>::max)() - static_cast<UINT64>(bytes)) {
        return 0u;
    }
    const uintptr_t va = static_cast<uintptr_t>(titleVa);

    // Check the most recent pool first, while retaining metadata for other
    // pools so an A/B stream does not re-read both slot headers on each query.
    const uint64_t topoGen = g_fastPoolTopologyGen.load(std::memory_order_acquire);
    const FastUmaMruCache* cached = nullptr;
    if ((topoGen & 1ull) == 0ull) {
        for (size_t n = 0u; n < kFastUmaMruEntries; ++n) {
            const size_t idx = (t_lastFastUmaMru + n) % kFastUmaMruEntries;
            const auto& entry = t_fastUmaMru[idx];
            if (entry.topoGen == topoGen && va >= entry.base &&
                (va - entry.base) <= entry.size && bytes <= entry.size - (va - entry.base)) {
                t_lastFastUmaMru = idx;
                cached = &entry;
                break;
            }
        }
    }
    if (cached) {
        const auto& mru = *cached;
        const SIZE_T offset = static_cast<SIZE_T>(va - mru.base);
        const size_t firstPage = static_cast<size_t>(offset >> 16u);
        const size_t lastPage = static_cast<size_t>((offset + bytes - 1u) >> 16u);
        if (AreAllBitmapBits(mru.bits, mru.wordCount, firstPage, lastPage)) {
            std::atomic_thread_fence(std::memory_order_acquire);
            if (g_fastPoolTopologyGen.load(std::memory_order_acquire) == topoGen) {
                if (outCpuVa) {
                    *outCpuVa = titleVa;
                }
                if (outPoolSize) {
                    *outPoolSize = mru.size;
                }
                return MEM_COMMIT;
            }
        } else if (mru.peerCount == 1u) {
            const bool peerMapped = AreAllBitmapBits(mru.bits, mru.wordCount, firstPage, lastPage, false) &&
                AreAllBitmapBits(mru.peerBits, mru.peerWordCount, firstPage, lastPage);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (g_fastPoolTopologyGen.load(std::memory_order_acquire) == topoGen) {
                if (outPoolSize) {
                    *outPoolSize = mru.size;
                }
                if (peerMapped) {
                    if (outCpuVa) {
                        *outCpuVa = static_cast<UINT64>(mru.peerBase + offset);
                    }
                    if (outUsedAlias) {
                        *outUsedAlias = true;
                    }
                    return MEM_COMMIT;
                }
                return MEM_RESERVE;
            }
        } else if (mru.peerCount == 0u) {
            std::atomic_thread_fence(std::memory_order_acquire);
            if (g_fastPoolTopologyGen.load(std::memory_order_acquire) == topoGen) {
                if (outPoolSize) {
                    *outPoolSize = mru.size;
                }
                return MEM_RESERVE;
            }
        }
    }

    const uint32_t initialActiveMask = g_fastPoolActiveMask.load(std::memory_order_acquire);
    if (initialActiveMask == 0u) {
        return 0u;
    }
    const uintptr_t minBase = g_fastPoolMinBase.load(std::memory_order_acquire);
    const uintptr_t maxEnd = g_fastPoolMaxEnd.load(std::memory_order_acquire);
    if (va < minBase || va >= maxEnd || bytes > maxEnd - va) {
        return 0u;
    }

    struct PoolSnap {
        size_t idx = 0;
        uint64_t seq = 0;
        uintptr_t base = 0;
        SIZE_T size = 0;
        size_t wordCount = 0;
        const std::atomic<uint64_t>* bits = nullptr;
        uint32_t peerMask = 0u;
    };

    const auto readSlot = [](size_t idx, PoolSnap& snap) noexcept -> bool {
        const auto& slot = g_fastPools[idx];
        for (unsigned spin = 0u; spin < 64u; ++spin) {
            const uint64_t seq1 = slot.seq.load(std::memory_order_acquire);
            if ((seq1 & 1ull) != 0ull) {
                _mm_pause();
                continue;
            }
            if (seq1 == 0ull) {
                return false;
            }
            const uintptr_t base = slot.base.load(std::memory_order_relaxed);
            const SIZE_T size = slot.size.load(std::memory_order_relaxed);
            const size_t wordCount = slot.wordCount.load(std::memory_order_relaxed);
            const auto* bits = slot.bits.load(std::memory_order_relaxed);
            const uint32_t peerMask = slot.sameSizePeerMask.load(std::memory_order_acquire);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (slot.seq.load(std::memory_order_acquire) != seq1) {
                continue;
            }
            if (base == 0u || size == 0u || wordCount == 0u || bits == nullptr) {
                return false;
            }
            snap = PoolSnap{idx, seq1, base, size, wordCount, bits, peerMask};
            return true;
        }
        return false;
    };

    for (unsigned retry = 0u; retry < 8u; ++retry) {
        const uint64_t retryTopoGen = g_fastPoolTopologyGen.load(std::memory_order_acquire);
        PoolSnap self{};
        bool foundSelf = false;
        const uint32_t activeMask =
            (retry == 0u) ? initialActiveMask : g_fastPoolActiveMask.load(std::memory_order_acquire);
        const uint32_t hintIdx = t_lastFastPoolIdx;
        if (hintIdx < kMaxFastPlaceholderPools && (activeMask & (uint32_t{1} << hintIdx)) != 0u) {
            PoolSnap s{};
            if (readSlot(hintIdx, s) &&
                va >= s.base &&
                (va - s.base) <= s.size &&
                bytes <= s.size - (va - s.base)) {
                self = s;
                foundSelf = true;
            }
        }
        if (!foundSelf) {
            uint32_t scanMask = activeMask & ~(uint32_t{1} << hintIdx);
            while (scanMask != 0u) {
                const size_t i = static_cast<size_t>(std::countr_zero(scanMask));
                scanMask &= (scanMask - 1u);
                PoolSnap s{};
                if (!readSlot(i, s)) {
                    continue;
                }
                if (va >= s.base &&
                    (va - s.base) <= s.size &&
                    bytes <= s.size - (va - s.base)) {
                    self = s;
                    foundSelf = true;
                    t_lastFastPoolIdx = static_cast<uint32_t>(i);
                    break;
                }
            }
        }
        if (!foundSelf) {
            return 0u;
        }

        // Populate thread-local MRU cache if topology is stable.
        if ((retryTopoGen & 1ull) == 0ull && (!cached || cached->topoGen != retryTopoGen)) {
            FastUmaMruCache nextMru{};
            nextMru.topoGen = retryTopoGen;
            nextMru.base = self.base;
            nextMru.size = self.size;
            nextMru.wordCount = self.wordCount;
            nextMru.bits = self.bits;
            const uint32_t pCount = static_cast<uint32_t>(std::popcount(self.peerMask));
            nextMru.peerCount = pCount;
            bool mruOk = true;
            if (pCount == 1u) {
                const size_t pIdx = static_cast<size_t>(std::countr_zero(self.peerMask));
                PoolSnap pSnap{};
                if (readSlot(pIdx, pSnap) && pSnap.size == self.size) {
                    nextMru.peerBase = pSnap.base;
                    nextMru.peerWordCount = pSnap.wordCount;
                    nextMru.peerBits = pSnap.bits;
                } else {
                    mruOk = false;
                }
            }
            if (mruOk && g_fastPoolTopologyGen.load(std::memory_order_acquire) == retryTopoGen) {
                const size_t insertAt = t_nextFastUmaMru;
                t_fastUmaMru[insertAt] = nextMru;
                t_lastFastUmaMru = insertAt;
                t_nextFastUmaMru = (insertAt + 1u) % kFastUmaMruEntries;
            }
        }

        const SIZE_T offset = static_cast<SIZE_T>(va - self.base);
        const size_t firstPage = static_cast<size_t>(offset >> 16u);
        const size_t lastPage = static_cast<size_t>((offset + bytes - 1u) >> 16u);

        if (AreAllBitmapBits(self.bits, self.wordCount, firstPage, lastPage)) {
            std::atomic_thread_fence(std::memory_order_acquire);
            if (g_fastPools[self.idx].seq.load(std::memory_order_acquire) != self.seq) {
                continue;
            }
            if (outCpuVa) {
                *outCpuVa = titleVa;
            }
            if (outPoolSize) {
                *outPoolSize = self.size;
            }
            return MEM_COMMIT;
        }

        bool seqChanged = false;
        // A peer is usable only if every byte in the requested range lacks
        // a direct mapping. Direct mappings may name entirely different PFNs.
        uint32_t peerMask = AreAllBitmapBits(self.bits, self.wordCount, firstPage, lastPage, false)
            ? self.peerMask : 0u;
        while (peerMask != 0u) {
            const size_t j = static_cast<size_t>(std::countr_zero(peerMask));
            peerMask &= (peerMask - 1u);
            PoolSnap peer{};
            if (!readSlot(j, peer)) {
                continue;
            }
            if (peer.size != self.size) {
                continue;
            }
            if (AreAllBitmapBits(peer.bits, peer.wordCount, firstPage, lastPage)) {
                std::atomic_thread_fence(std::memory_order_acquire);
                if (g_fastPools[self.idx].seq.load(std::memory_order_acquire) != self.seq ||
                    g_fastPools[peer.idx].seq.load(std::memory_order_acquire) != peer.seq) {
                    seqChanged = true;
                    break;
                }
                if (outCpuVa) {
                    *outCpuVa = static_cast<UINT64>(peer.base + offset);
                }
                if (outUsedAlias) {
                    *outUsedAlias = true;
                }
                if (outPoolSize) {
                    *outPoolSize = self.size;
                }
                return MEM_COMMIT;
            }
        }
        if (seqChanged) {
            continue;
        }

        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_fastPools[self.idx].seq.load(std::memory_order_acquire) != self.seq) {
            continue;
        }
        if (outPoolSize) {
            *outPoolSize = self.size;
        }
        return MEM_RESERVE;
    }
    return 0u;
}

bool RegisterDemandCommitViewLocked(
    uintptr_t viewAddr,
    SIZE_T viewSize,
    UINT64 sectionOffset,
    DWORD viewProtect,
    SectionBlock* section) noexcept {
    if (viewAddr == 0u || viewSize == 0u || !section || !section->demandCommit ||
        viewAddr > (std::numeric_limits<uintptr_t>::max)() - viewSize) {
        return false;
    }
    const uintptr_t viewEnd = viewAddr + viewSize;
    bool ok = false;
    AcquireSRWLockExclusive(&g_demandViewLock);
    try {
        auto it = std::lower_bound(
            g_demandViews.begin(),
            g_demandViews.end(),
            viewAddr,
            [](const DemandCommitViewEntry& e, uintptr_t addr) noexcept { return e.start < addr; });
        if (it != g_demandViews.end() && it->start == viewAddr) {
            *it = DemandCommitViewEntry{viewAddr, viewEnd, sectionOffset, viewProtect, section};
        } else {
            g_demandViews.insert(it, DemandCommitViewEntry{viewAddr, viewEnd, sectionOffset, viewProtect, section});
        }
        RecomputeDemandViewBoundsLocked();
        ok = true;
    } catch (...) {
        ok = false;
    }
    ReleaseSRWLockExclusive(&g_demandViewLock);
    return ok;
}

void UnregisterDemandCommitViewLocked(uintptr_t viewAddr) noexcept {
    if (viewAddr == 0u) {
        return;
    }
    AcquireSRWLockExclusive(&g_demandViewLock);
    auto it = std::lower_bound(
        g_demandViews.begin(),
        g_demandViews.end(),
        viewAddr,
        [](const DemandCommitViewEntry& e, uintptr_t addr) noexcept { return e.start < addr; });
    if (it != g_demandViews.end() && it->start == viewAddr) {
        g_demandViews.erase(it);
        RecomputeDemandViewBoundsLocked();
    }
    ReleaseSRWLockExclusive(&g_demandViewLock);
}

void ResetAllDemandCommitViewsLocked() noexcept {
    AcquireSRWLockExclusive(&g_demandViewLock);
    g_demandViews.clear();
    RecomputeDemandViewBoundsLocked();
    ReleaseSRWLockExclusive(&g_demandViewLock);
}

bool IsCommitPressureError(DWORD win32Error) noexcept {
    return win32Error == ERROR_NO_SYSTEM_RESOURCES ||
           win32Error == ERROR_COMMITMENT_LIMIT ||
           win32Error == ERROR_NOT_ENOUGH_MEMORY ||
           win32Error == ERROR_OUTOFMEMORY;
}

const KernelMemoryApi& Api() noexcept {
    static const KernelMemoryApi api = LoadKernelMemoryApi();
    return api;
}

uintptr_t XboxAddressCeiling(ULONGLONG flags) noexcept {
    if ((flags & kXboxXMemGraphics32Bit) == kXboxXMemGraphics32Bit) {
        return 0xFFFFFFFFull;
    }
    const unsigned field = static_cast<unsigned>((flags >> 12u) & 7u);
    return field ? ((uintptr_t{1} << (47u - field)) - 1u) : kXbox40BitMaxEnd;
}

PVOID AllocVirtualInXboxRange(const KernelMemoryApi& api, SIZE_T size, ULONG allocType,
                             ULONG protect, SIZE_T alignment, ULONGLONG flags) noexcept {
    const uintptr_t maxCeiling = XboxAddressCeiling(flags);
    if (!size || size - 1u > maxCeiling) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    // Do not fall back to an unconstrained allocation: title GPU addresses may be packed.
    if (!api.virtualAlloc2) {
        SetLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    const auto tryAllocWithCeiling = [&](uintptr_t ceiling) noexcept -> void* {
        if (size - 1u > ceiling) {
            return nullptr;
        }
        MEM_ADDRESS_REQUIREMENTS req{};
        // Keep the scarce below-4-GiB VA range available for GRAPHICS_32BIT_ADDRESS.
        if (ceiling > 0xFFFFFFFFull && size <= ceiling - 0xFFFFFFFFull) {
            req.LowestStartingAddress = reinterpret_cast<PVOID>(0x100000000ull);
        }
        req.HighestEndingAddress = reinterpret_cast<PVOID>(ceiling);
        req.Alignment = alignment > api.allocationGranularity ? alignment : 0u;
        MEM_EXTENDED_PARAMETER param{};
        param.Type = MemExtendedParameterAddressRequirements;
        param.Pointer = &req;
        void* result = api.virtualAlloc2(GetCurrentProcess(), nullptr, size, allocType, protect, &param, 1);
        if (!result && (allocType & MEM_TOP_DOWN)) {
            result = api.virtualAlloc2(GetCurrentProcess(), nullptr, size, allocType & ~MEM_TOP_DOWN, protect, &param, 1);
        }
        return result;
    };
    // Prefer the 128 GiB [4 GiB, 2^37) window covered by the GPU page directory (2^21 x 64 KiB
    // pages), including for MEM_TOP_DOWN allocations that would otherwise start near 1 TiB and
    // clamp to the zero sentinel page in raw-address shaders.
    const uintptr_t preferredCeiling = (maxCeiling > kXboxGraphicsDirectoryMaxEnd)
        ? kXboxGraphicsDirectoryMaxEnd
        : maxCeiling;
    if (void* result = tryAllocWithCeiling(preferredCeiling)) {
        return result;
    }
    if (preferredCeiling < maxCeiling) {
        if (void* fallback = tryAllocWithCeiling(maxCeiling)) {
            static std::atomic<uint32_t> s_overflowWarnings{0u};
            const uint32_t count = s_overflowWarnings.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (count <= 8u || (count & (count - 1u)) == 0u) {
                pc_compat::Trace(
                    "[pc_compat][xmem] VA fallback above 128 GiB directory ceiling: "
                    "addr=0x%llX size=0x%llX allocType=0x%lX flags=0x%llX count=%u",
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fallback)),
                    static_cast<unsigned long long>(size),
                    static_cast<unsigned long>(allocType),
                    static_cast<unsigned long long>(flags),
                    count);
            }
            return fallback;
        }
    }
    return nullptr;
}

SIZE_T ResolvePhysicalPageSize(DWORD flFlags) noexcept {
    if ((flFlags & kXboxMem4MbPages) != 0u) {
        return kPage4MiB;
    }
    // Official GDKX: MEM_64K_PAGES (0x20400000) = MEM_2MB_PAGES (0x20000000) | MEM_PHYSICAL (0x00400000).
    // Test MEM_64K_PAGES before MEM_2MB_PAGES so 64 KiB requests are never misclassified as 2 MiB.
    if ((flFlags & kXboxMem64kPages) == kXboxMem64kPages) {
        return (std::max)(kPage64KiB, Api().allocationGranularity);
    }
    if ((flFlags & kXboxMem2MbPages) != 0u) {
        return kPage2MiB;
    }
    return (std::max)(kPage64KiB, Api().allocationGranularity);
}

DWORD SanitizeWin32Protect(DWORD flProtect, bool allowGuard, bool defaultReadWriteIfZero) noexcept {
    const DWORD baseCpu = flProtect & 0xFFu;
    DWORD clean = 0u;

    if (baseCpu != 0u) {
        switch (baseCpu) {
        case PAGE_NOACCESS:
        case PAGE_READONLY:
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:
        case PAGE_EXECUTE:
        case PAGE_EXECUTE_READ:
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY:
            clean = baseCpu;
            break;
        default:
            clean = PAGE_READWRITE;
            // A combined Xbox access field (e.g. 0x183 at boot) is not a Win32
            // page protection. Its overlapping modifier bit is not PAGE_GUARD.
            allowGuard = false;
            break;
        }
    } else if ((flProtect & kXboxPageGraphicsMask) != 0u) {
        if ((flProtect & kXboxPageGraphicsExecuteReadWrite) != 0u) {
            clean = PAGE_EXECUTE_READWRITE;
        } else if ((flProtect & kXboxPageGraphicsExecuteRead) != 0u) {
            clean = PAGE_EXECUTE_READ;
        } else if ((flProtect & kXboxPageGraphicsExecute) != 0u) {
            clean = PAGE_EXECUTE;
        } else if ((flProtect & (kXboxPageGraphicsReadWrite | kXboxPageGraphicsCoherent)) != 0u) {
            clean = PAGE_READWRITE;
        } else if ((flProtect & kXboxPageGraphicsReadOnly) != 0u) {
            clean = PAGE_READONLY;
        } else if ((flProtect & kXboxPageGraphicsNoAccess) != 0u) {
            clean = PAGE_NOACCESS;
        } else {
            clean = PAGE_READWRITE;
        }
    } else if (defaultReadWriteIfZero) {
        clean = PAGE_READWRITE;
    }

    if (allowGuard && (flProtect & PAGE_GUARD) != 0u && clean != 0u && clean != PAGE_NOACCESS) {
        clean |= PAGE_GUARD;
    }
    if (clean != 0u && (clean & 0xFFu) != PAGE_NOACCESS) {
        clean |= flProtect & (PAGE_NOCACHE | PAGE_WRITECOMBINE);
    }
    return clean;
}

DWORD FileMapAccessFromProtect(DWORD win32Protect) noexcept {
    switch (win32Protect) {
    case PAGE_READONLY:
        return FILE_MAP_READ;
    case PAGE_WRITECOPY:
        return FILE_MAP_COPY;
    case PAGE_EXECUTE_READ:
        return FILE_MAP_READ | FILE_MAP_EXECUTE;
    case PAGE_EXECUTE_READWRITE:
        return FILE_MAP_READ | FILE_MAP_WRITE | FILE_MAP_EXECUTE;
    case PAGE_EXECUTE_WRITECOPY:
        return FILE_MAP_COPY | FILE_MAP_EXECUTE;
    default:
        return FILE_MAP_READ | FILE_MAP_WRITE;
    }
}

void InstallTransientSplitVeh() noexcept {
    if (!g_splitVehHandle) {
        g_splitVehHandle = AddVectoredExceptionHandler(1u, &XMemTransientSplitVeh);
    }
}

void RemoveTransientSplitVeh() noexcept {
    if (g_splitVehHandle) {
        RemoveVectoredExceptionHandler(g_splitVehHandle);
        g_splitVehHandle = nullptr;
    }
}

namespace {

UINT64 ParseEnvBudgetMiB() noexcept {
    const DWORD savedErr = GetLastError();
    char buf[64]{};
    const DWORD len = GetEnvironmentVariableA(
        "PC_COMPAT_XMEM_BUDGET_MB", buf, static_cast<DWORD>(sizeof(buf)));
    SetLastError(savedErr);
    if (len == 0u || len >= sizeof(buf)) {
        return 0ull;
    }
    size_t start = 0u;
    size_t end = static_cast<size_t>(len);
    while (start < end && (buf[start] == ' ' || buf[start] == '\t' || buf[start] == '\r' || buf[start] == '\n')) {
        ++start;
    }
    while (end > start && (buf[end - 1u] == ' ' || buf[end - 1u] == '\t' || buf[end - 1u] == '\r' || buf[end - 1u] == '\n')) {
        --end;
    }
    if (start >= end) {
        return 0ull;
    }
    buf[end] = '\0';
    if (_stricmp(buf + start, "auto") == 0) {
        return 0ull;
    }
    UINT64 value = 0ull;
    for (size_t i = start; i < end; ++i) {
        const char ch = buf[i];
        if (ch < '0' || ch > '9') {
            return 0ull;
        }
        const UINT64 digit = static_cast<UINT64>(ch - '0');
        if (value > ((std::numeric_limits<UINT64>::max)() - digit) / 10ull) {
            return kXMemMaxGameBudgetMiB;
        }
        value = value * 10ull + digit;
    }
    return value;
}

UINT64 QueryMaxDiscreteVramBytes() noexcept {
    const DWORD savedErr = GetLastError();
    HMODULE hDxgi = GetModuleHandleW(L"dxgi.dll");
    bool loadedByUs = false;
    if (!hDxgi) {
        hDxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        loadedByUs = (hDxgi != nullptr);
    }
    UINT64 maxDedicatedBytes = 0ull;
    if (hDxgi) {
        using PfnCreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
        const auto createFactory = reinterpret_cast<PfnCreateDXGIFactory1>(
            GetProcAddress(hDxgi, "CreateDXGIFactory1"));
        if (createFactory) {
            IDXGIFactory1* factory = nullptr;
            if (SUCCEEDED(createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) &&
                factory != nullptr) {
                for (UINT idx = 0u; idx < 16u; ++idx) {
                    IDXGIAdapter1* adapter = nullptr;
                    const HRESULT hr = factory->EnumAdapters1(idx, &adapter);
                    if (FAILED(hr) || !adapter) {
                        break;
                    }
                    DXGI_ADAPTER_DESC1 desc{};
                    if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0u) {
                            const UINT64 dedicated = static_cast<UINT64>(desc.DedicatedVideoMemory);
                            if (dedicated > maxDedicatedBytes) {
                                maxDedicatedBytes = dedicated;
                            }
                        }
                    }
                    adapter->Release();
                }
                factory->Release();
            }
        }
        if (loadedByUs) {
            FreeLibrary(hDxgi);
        }
    }
    SetLastError(savedErr);
    return maxDedicatedBytes;
}

} // namespace

void XMemState::InitWorkingSetQuotas() noexcept {
    const DWORD savedErr = GetLastError();
    const auto specs = GetActiveConsoleHardwareSpecs();
    SetLastError(savedErr);

    const bool isXss = specs.profile == ConsoleProfile::XSS;
    const UINT64 profileGameLimit = specs.titleMemoryBytes;
    const UINT64 profileGpuOptLimit =
        (isXss ? kXMemXssGameLimitMiB : kXMemXsxGpuOptLimitMiB) * kMiB;

    const UINT64 envBudgetMiB = ParseEnvBudgetMiB();
    const char* budgetSource = "profile";
    UINT64 targetGameLimit = profileGameLimit;
    UINT64 targetGpuOptLimit = profileGpuOptLimit;
    detectedDiscreteVramBytes = 0ull;

    if (envBudgetMiB > 0ull) {
        const UINT64 clampedMiB =
            std::clamp<UINT64>(envBudgetMiB, kXMemMinGameBudgetMiB, kXMemMaxGameBudgetMiB);
        targetGameLimit = clampedMiB * kMiB;
        // Preserve XSX 10/13.5 (20/27) GPU-optimal ratio so 13824 MiB -> exact 10240 MiB.
        const UINT64 proportionalGpuOpt =
            AlignDown64((targetGameLimit * 20ull) / 27ull, kPage64KiB);
        const UINT64 minGpuOpt = (std::min)(targetGameLimit, 2048ull * kMiB);
        targetGpuOptLimit = std::clamp<UINT64>(proportionalGpuOpt, minGpuOpt, targetGameLimit);
        budgetSource = "env";
    } else {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        const UINT64 hostTotalPhysBytes =
            (GlobalMemoryStatusEx(&ms) != 0) ? static_cast<UINT64>(ms.ullTotalPhys) : 0ull;
        const UINT64 discreteVramBytes = QueryMaxDiscreteVramBytes();
        detectedDiscreteVramBytes = discreteVramBytes;

        if (discreteVramBytes >= 2ull * kGiB) {
            // Scale title/GPU-optimal budgets cleanly by discrete VRAM tier so 8 GB cards
            // encourage titles to trim far-LOD streams early instead of spilling GBs to PCIe,
            // while preserving the 8 GiB XSS retail floor so boot allocations never starve.
            if (discreteVramBytes <= 8704ull * kMiB) {
                targetGameLimit = (std::min)(profileGameLimit, kXMemXssGameLimitMiB * kMiB);
                const UINT64 scaledGpuOpt =
                    AlignDown64((discreteVramBytes * 70ull) / 100ull, kPage64KiB);
                const UINT64 minGpuOpt =
                    (std::min)(targetGameLimit, kXMemMinGpuOptBudgetMiB * kMiB);
                const UINT64 maxGpuOpt = (std::min)(profileGpuOptLimit, targetGameLimit);
                targetGpuOptLimit = std::clamp<UINT64>(scaledGpuOpt, minGpuOpt, maxGpuOpt);
                budgetSource = "auto-discrete-8gb";
            } else if (discreteVramBytes <= 12800ull * kMiB) {
                const UINT64 scaledGame =
                    AlignDown64((discreteVramBytes * 95ull) / 100ull, kPage64KiB);
                targetGameLimit = std::clamp<UINT64>(
                    scaledGame,
                    (std::min)(profileGameLimit, kXMemXssGameLimitMiB * kMiB),
                    profileGameLimit);
                const UINT64 scaledGpuOpt =
                    AlignDown64((discreteVramBytes * 75ull) / 100ull, kPage64KiB);
                const UINT64 minGpuOpt = (std::min)(targetGameLimit, 5632ull * kMiB);
                const UINT64 maxGpuOpt = (std::min)(profileGpuOptLimit, targetGameLimit);
                targetGpuOptLimit = std::clamp<UINT64>(scaledGpuOpt, minGpuOpt, maxGpuOpt);
                budgetSource = "auto-discrete-12gb";
            } else {
                targetGameLimit = profileGameLimit;
                targetGpuOptLimit = profileGpuOptLimit;
                budgetSource = "auto-discrete-high";
            }

            if (hostTotalPhysBytes > 0ull && hostTotalPhysBytes < 24ull * kGiB) {
                const UINT64 ramCap = (std::max)(
                    kXMemXssGameLimitMiB * kMiB,
                    AlignDown64((hostTotalPhysBytes * 70ull) / 100ull, kPage64KiB));
                targetGameLimit = (std::min)(targetGameLimit, ramCap);
                targetGpuOptLimit = (std::min)(targetGpuOptLimit, targetGameLimit);
            }
        } else {
            budgetSource = "auto-uma";
            if (hostTotalPhysBytes > 0ull) {
                const UINT64 ramScaled =
                    AlignDown64((hostTotalPhysBytes * 65ull) / 100ull, kPage64KiB);
                targetGameLimit = (std::min)(
                    profileGameLimit,
                    (std::max)(kXMemXssGameLimitMiB * kMiB, ramScaled));
                targetGpuOptLimit = isXss
                    ? (std::min)(profileGpuOptLimit, targetGameLimit)
                    : (std::min)(
                          profileGpuOptLimit,
                          AlignDown64((targetGameLimit * 20ull) / 27ull, kPage64KiB));
            }
        }
    }

    gameLimitBytes = AlignDown64(targetGameLimit, kPage64KiB);
    if (gameLimitBytes < kXMemMinGameBudgetMiB * kMiB) {
        gameLimitBytes = kXMemMinGameBudgetMiB * kMiB;
    }
    gpuOptimalBandwidthLimitBytes = (std::min)(
        gameLimitBytes,
        AlignDown64(targetGpuOptLimit, kPage64KiB));
    if (gpuOptimalBandwidthLimitBytes == 0ull) {
        gpuOptimalBandwidthLimitBytes = gameLimitBytes;
    }
    configuredGameLimitBytes.store(gameLimitBytes, std::memory_order_release);
    configuredGpuOptLimitBytes.store(gpuOptimalBandwidthLimitBytes, std::memory_order_release);
    budgetSoftExceedCount.store(0ull, std::memory_order_relaxed);

    toolsLimitBytes = 0ull;
    toolsGpuOptimalBandwidthLimitBytes = 0ull;
    kernelPoolLimitBytes = 64u * 1024u * 1024u;

    pc_compat::Trace(
        "[pc_compat] XMEM_BUDGET source=%s profile=%s discrete_vram_mb=%llu game_limit_mb=%llu gpu_opt_limit_mb=%llu",
        budgetSource,
        isXss ? "XSS" : "XSX",
        static_cast<unsigned long long>(detectedDiscreteVramBytes / kMiB),
        static_cast<unsigned long long>(gameLimitBytes / kMiB),
        static_cast<unsigned long long>(gpuOptimalBandwidthLimitBytes / kMiB));
}

void XMemState::Shutdown() {
    // Stop background deferred-unmap worker and drain remaining views BEFORE taking locks.
    deferredUnmap.Shutdown();
    SrwUniqueLock mapGuard(mappingLock);
    SrwUniqueLock virtualGuard(virtualRegionLock);
    SrwUniqueLock physGuard(physicalLock);
    const auto& api = Api();

    ResetAllFastPlaceholderPoolsLocked();
    ResetAllDemandCommitViewsLocked();

    for (auto& [addr, mapping] : activeMappings) {
        if (mapping.placeholderBacked && api.unmapViewOfFile2) {
            api.unmapViewOfFile2(
                GetCurrentProcess(),
                reinterpret_cast<void*>(addr),
                MEM_PRESERVE_PLACEHOLDER);
        } else {
            UnmapViewOfFile(reinterpret_cast<void*>(addr));
        }
    }
    activeMappings.clear();
    sectionViews.clear();
    activeMappedPages.store(0u, std::memory_order_relaxed);
    externalActiveMinBase.store((std::numeric_limits<uintptr_t>::max)(), std::memory_order_relaxed);
    externalActiveMaxEnd.store(0u, std::memory_order_relaxed);
    externalActiveMappingCount.store(0ull, std::memory_order_release);
    poolAPfnToVa.clear();
    physicalChunks.clear();
    physicalLivePageCount.store(0u, std::memory_order_relaxed);
    placeholderRegions.clear();
    UpdateNonFastPlaceholderBoundsLocked(*this);
    virtualRegions.clear();
    UpdateVirtualBoundsLocked(*this);
    {
        SrwUniqueLock wwGuard(writeWatchLock);
        writeWatchRegions.clear();
        UpdateWriteWatchBoundsLocked(*this);
    }

    for (size_t s = 0u; s < kHeapAllocShardCount; ++s) {
        SrwUniqueLock shardGuard(heapShards[s].lock);
        for (auto& [ptr, rec] : heapShards[s].allocs) {
            (void)ptr;
            if (rec.backend == AllocBackend::VirtualAllocPage) {
                VirtualFree(rec.rawBase, 0, MEM_RELEASE);
            } else {
                _aligned_free(rec.rawBase);
            }
        }
        heapShards[s].allocs.clear();
    }
    liveHeapAllocCount.store(0u, std::memory_order_relaxed);

    conventionalCurrentBytes.store(0u, std::memory_order_relaxed);
    physicalCurrentBytes.store(0u, std::memory_order_relaxed);
    virtualCurrentBytes.store(0u, std::memory_order_relaxed);
    gpuOptimalCurrentBytes.store(0u, std::memory_order_relaxed);
}

XMemState& State() {
    InitOnceExecuteOnce(&g_stateInitOnce, InitXMemStateCallback, nullptr, nullptr);
    return *g_state;
}

void ShutdownAndDestroyState() noexcept {
    if (g_state != nullptr) {
        g_state->Shutdown();
        delete g_state;
        g_state = nullptr;
    }
}

UINT64 PhysicalMappingTraceOffset() noexcept {
    static const UINT64 offset = [] {
        const DWORD error = GetLastError();
        wchar_t setting[24]{};
        const DWORD length = GetEnvironmentVariableW(L"PC_COMPAT_XMEM_TRACE_OFFSET", setting, 24);
        SetLastError(error);
        if (!length || length >= 24 || setting[0] < L'0' || setting[0] > L'9') return kNoMappingTrace;
        wchar_t* end = nullptr;
        const UINT64 value = std::wcstoull(setting, &end, 16);
        return end == setting + length ? value : kNoMappingTrace;
    }();
    return offset;
}

bool CoversMappingTraceOffset(const XMemState& state, const ActiveMappingRecord& mapping,
                              UINT64 offset) noexcept {
    auto region = state.placeholderRegions.upper_bound(mapping.viewAddr);
    if (region == state.placeholderRegions.begin()) return false;
    --region;
    const UINT64 viewOffset = mapping.viewAddr - region->first;
    return offset < region->second.totalSize && offset >= viewOffset && offset - viewOffset < mapping.viewSize;
}

bool TakePhysicalTraceSlot(std::atomic<unsigned>& budget) noexcept {
    if (!IsXMemTraceEnabled()) return false;
    auto remaining = budget.load(std::memory_order_relaxed);
    while (remaining) {
        if (budget.compare_exchange_weak(remaining, remaining - 1, std::memory_order_relaxed)) return true;
    }
    return false;
}

MemoryStatusSnapshot ReadMemoryStatusSnapshot() noexcept {
    const DWORD saved = GetLastError();
    MemoryStatusSnapshot snap{};

    PERFORMANCE_INFORMATION info{};
    if (K32GetPerformanceInfo(&info, sizeof(info))) {
        snap.perfKnown = TRUE;
        snap.commitTotalBytes = static_cast<UINT64>(info.CommitTotal) * info.PageSize;
        snap.commitLimitBytes = static_cast<UINT64>(info.CommitLimit) * info.PageSize;
        snap.kernelNonpagedBytes = static_cast<UINT64>(info.KernelNonpaged) * info.PageSize;
    }

    const auto& api = Api();
    if (api.getProcessMemoryInfo) {
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (api.getProcessMemoryInfo(
                GetCurrentProcess(),
                reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&pmc),
                sizeof(pmc))) {
            snap.procKnown = TRUE;
            snap.procPrivateBytes = static_cast<UINT64>(pmc.PrivateUsage);
            snap.procWorkingSetBytes = static_cast<UINT64>(pmc.WorkingSetSize);
        }
    }

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        snap.sysKnown = TRUE;
        snap.availPhysBytes = ms.ullAvailPhys;
        snap.totalPhysBytes = ms.ullTotalPhys;
        snap.availPageFileBytes = ms.ullAvailPageFile;
        snap.totalPageFileBytes = ms.ullTotalPageFile;
        snap.availVirtualBytes = ms.ullAvailVirtual;
    }

    SetLastError(saved);
    return snap;
}

void TracePhysicalAllocation(bool success, const char* operation, const void* caller, ULONGLONG flags,
                             ULONG_PTR count, SIZE_T pageSize, SIZE_T logicalBytes, SIZE_T sectionBytes,
                             DWORD viewProtect, DWORD sectionProtect, DWORD error) noexcept {
    static std::atomic<unsigned> failureBudget{16};
    static std::atomic<unsigned> largeSuccessBudget{8};
    if (success && logicalBytes < 256u * 1024 * 1024) return;
    if (!TakePhysicalTraceSlot(success ? largeSuccessBudget : failureBudget)) return;
    const auto mem = ReadMemoryStatusSnapshot();
    pc_compat::Trace("[pc_compat] XMEM_PHYSICAL alloc result=%s host=%s caller=%p count=0x%llX page_bytes=0x%zX section_bytes=0x%zX alloc_flags=0x%llX view_protect=0x%lX section_protect=0x%lX Win32=%lu commit_known=%d commit_bytes=0x%llX commit_limit_bytes=0x%llX",
                     success ? "ok" : "failed", operation, caller, static_cast<unsigned long long>(count), pageSize, sectionBytes, flags,
                     viewProtect, sectionProtect, error, mem.perfKnown,
                     static_cast<unsigned long long>(mem.commitTotalBytes),
                     static_cast<unsigned long long>(mem.commitLimitBytes));
    if (!success) {
        pc_compat::Trace("[pc_compat] XMEM_PHYSICAL alloc-mem Win32=%lu nonpaged=0x%llX proc_known=%d proc_priv=0x%llX proc_ws=0x%llX sys_known=%d avail_phys=0x%llX/0x%llX avail_pf=0x%llX/0x%llX avail_va=0x%llX",
                         error,
                         static_cast<unsigned long long>(mem.kernelNonpagedBytes),
                         mem.procKnown,
                         static_cast<unsigned long long>(mem.procPrivateBytes),
                         static_cast<unsigned long long>(mem.procWorkingSetBytes),
                         mem.sysKnown,
                         static_cast<unsigned long long>(mem.availPhysBytes),
                         static_cast<unsigned long long>(mem.totalPhysBytes),
                         static_cast<unsigned long long>(mem.availPageFileBytes),
                         static_cast<unsigned long long>(mem.totalPageFileBytes),
                         static_cast<unsigned long long>(mem.availVirtualBytes));
    }
}

void TracePhysicalMapFailure(const XMemState& state, const MapRequest& request, uintptr_t address,
                             const PhysicalPageRecord* page, const MapFailure& failure,
                             const MapFailure& earlier) noexcept {
    static std::atomic<unsigned> budget{16};
    if (!TakePhysicalTraceSlot(budget)) return;
    const auto mem = ReadMemoryStatusSnapshot();
    const SIZE_T sectionBytes = (page && page->section) ? page->section->totalBytes : 0;
    pc_compat::Trace("[pc_compat] XMEM_PHYSICAL map-failed api=%s caller=%p host=%s Win32=%lu prior_host=%s prior_Win32=%lu count=0x%llX index=0x%llX run_pages=0x%llX mapped_pages=0x%llX mapped_views=0x%llX active_views=%zu active_pages=0x%llX va=%p pfn=0x%llX offset=0x%llX page_bytes=0x%zX section_bytes=0x%zX alloc_flags=0x%llX view_protect=0x%lX alloc_caller=%p",
                     request.api, request.caller, failure.operation, failure.error, earlier.operation,
                     earlier.error, static_cast<unsigned long long>(request.count),
                     static_cast<unsigned long long>(request.index),
                     static_cast<unsigned long long>(request.runPages),
                     static_cast<unsigned long long>(request.mappedPages),
                     static_cast<unsigned long long>(request.mappedViews),
                     state.activeMappings.size(),
                     static_cast<unsigned long long>(state.activeMappedPages.load(std::memory_order_relaxed)),
                     reinterpret_cast<void*>(address),
                     static_cast<unsigned long long>(request.pfn),
                     static_cast<unsigned long long>(page ? page->sectionOffset : 0),
                     page ? page->pageSize : 0, sectionBytes,
                     page ? page->originalFlags : 0, page ? page->win32Protect : 0,
                     page ? page->allocationCaller : nullptr);
    pc_compat::Trace("[pc_compat] XMEM_PHYSICAL map-failed-mem Win32=%lu commit_known=%d commit=0x%llX/0x%llX nonpaged=0x%llX proc_known=%d proc_priv=0x%llX proc_ws=0x%llX sys_known=%d avail_phys=0x%llX/0x%llX avail_pf=0x%llX/0x%llX avail_va=0x%llX",
                     failure.error, mem.perfKnown,
                     static_cast<unsigned long long>(mem.commitTotalBytes),
                     static_cast<unsigned long long>(mem.commitLimitBytes),
                     static_cast<unsigned long long>(mem.kernelNonpagedBytes),
                     mem.procKnown,
                     static_cast<unsigned long long>(mem.procPrivateBytes),
                     static_cast<unsigned long long>(mem.procWorkingSetBytes),
                     mem.sysKnown,
                     static_cast<unsigned long long>(mem.availPhysBytes),
                     static_cast<unsigned long long>(mem.totalPhysBytes),
                     static_cast<unsigned long long>(mem.availPageFileBytes),
                     static_cast<unsigned long long>(mem.totalPageFileBytes),
                     static_cast<unsigned long long>(mem.availVirtualBytes));
}

void TracePhysicalMappingLocked(const XMemState& state, const char* event,
                                const ActiveMappingRecord& mapping, const MapRequest* request) noexcept {
    if (!IsXMemTraceEnabled()) return;
    const UINT64 offset = PhysicalMappingTraceOffset();
    if (offset == kNoMappingTrace) return;

    const bool focus = CoversMappingTraceOffset(state, mapping, offset);
    const auto aliases = [&](const ActiveMappingRecord& peer) {
        if (peer.viewAddr == mapping.viewAddr || peer.section != mapping.section) return false;
        const UINT64 mapEnd = mapping.sectionOffset + mapping.viewSize;
        const UINT64 peerEnd = peer.sectionOffset + peer.viewSize;
        return mapping.sectionOffset < peerEnd && peer.sectionOffset < mapEnd;
    };
    if (!focus) {
        const bool aliasesFocus = std::any_of(state.placeholderRegions.begin(), state.placeholderRegions.end(),
            [&](const auto& entry) {
                const auto& region = entry.second;
                if (offset >= region.totalSize) return false;
                const uintptr_t selected = region.baseAddr + static_cast<uintptr_t>(offset);
                const auto peer = FindMappingContainingLocked(state, selected);
                return peer != state.activeMappings.end() && aliases(peer->second);
            });
        if (!aliasesFocus) return;
    }

    pc_compat::Trace("[pc_compat] XMEM_PHYSICAL %s relation=%s va=%p bytes=0x%zX pfn=0x%llX section=%p offset=0x%llX",
                     event, focus ? "selected" : "alias", reinterpret_cast<void*>(mapping.viewAddr),
                     mapping.viewSize, static_cast<unsigned long long>(mapping.pfn), mapping.section->handle,
                     static_cast<unsigned long long>(mapping.sectionOffset));
    if (request) {
        pc_compat::Trace("[pc_compat] XMEM_PHYSICAL request va=%p api=%s caller=%p count=0x%llX pfns=%p index=0x%llX raw_pfn=0x%llX alloc_caller=%p alloc_flags=0x%llX view_protect=0x%lX",
                         reinterpret_cast<void*>(mapping.viewAddr), request->api, request->caller,
                         static_cast<unsigned long long>(request->count), request->pfns,
                         static_cast<unsigned long long>(request->index), static_cast<unsigned long long>(request->pfn),
                         mapping.allocationCaller, mapping.originalFlags, mapping.viewProtect);
    }
    if (focus) {
        for (const auto& [address, peer] : state.activeMappings) {
            if (aliases(peer)) {
                pc_compat::Trace("[pc_compat] XMEM_PHYSICAL alias-peer selected_va=%p va=%p pfn=0x%llX alloc_caller=%p alloc_flags=0x%llX",
                                 reinterpret_cast<void*>(mapping.viewAddr), reinterpret_cast<void*>(address),
                                 static_cast<unsigned long long>(peer.pfn), peer.allocationCaller, peer.originalFlags);
            }
        }
    }
}

} // namespace pc_compat::xmem
