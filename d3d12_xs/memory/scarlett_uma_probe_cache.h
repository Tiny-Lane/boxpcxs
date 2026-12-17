#pragma once

#include "scarlett_mapped_identity.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace pc_compat::uma_upload_detail {

struct UmaVirtualRegion {
    uintptr_t begin = 0u;
    uintptr_t end = 0u;
    DWORD state = 0u;
    bool readable = false;
};

inline bool QueryUmaVirtualRegion(uintptr_t cursor, UmaVirtualRegion& out) noexcept
{
    out = {};
    MEMORY_BASIC_INFORMATION mbi{};
    if (!::VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi))) return false;
    out.state = mbi.State;
    out.begin = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    if (!mbi.RegionSize || mbi.RegionSize > (std::numeric_limits<uintptr_t>::max)() - out.begin)
        return false;
    out.end = out.begin + mbi.RegionSize;
    if (cursor < out.begin || cursor >= out.end) return false;
    out.readable = mbi.State == MEM_COMMIT && mapped_identity::IsProtectionReadable(mbi.Protect);
    return true;
}

inline LONG FilterUmaAccessException(DWORD code) noexcept
{
    return code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR ||
           code == EXCEPTION_GUARD_PAGE
        ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

// Used by callers that publish readability. Guarded-copy callers verify the
// same PTEs in the actual read, so their lookups do not repeat this walk.
inline __declspec(noinline) bool ProbeReadablePages4kNonXmemGuarded(
    UINT64 startVa, UINT64 endExclusive) noexcept
{
    if (startVa < 0x10000ull || startVa >= endExclusive) return false;
    const UINT64 firstPage = startVa & ~0xFFFull;
    const UINT64 lastPage = (endExclusive - 1ull) & ~0xFFFull;
    __try {
        for (UINT64 page = firstPage; ; page += 0x1000ull) {
            const volatile unsigned char sink =
                *reinterpret_cast<const volatile unsigned char*>(static_cast<uintptr_t>(page));
            (void)sink;
            if (page == lastPage) break;
        }
        return true;
    } __except (FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

struct UmaProbeGeneration {
    uint64_t value = 0ull;
    bool valid = false;
};

inline UmaProbeGeneration ObserveUmaProbeGeneration(const mapped_identity::Api& api) noexcept
{
    // A module without XMem has no alias metadata. An active XMem batch may
    // leave the legacy generation unchanged, so never reuse cache hits then.
    // Without segment metadata the generation can never advance, so report
    // it invalid: callers then probe fresh instead of reusing stale hits.
    if (!api.queryUmaRange) return {0ull, false};
    UINT64 generation = 0ull;
    const bool stable = mapped_identity::TryGetStableMappingGeneration(generation);
    return {generation, stable};
}

inline bool IsUmaProbeGenerationCurrent(const mapped_identity::Api& api, UmaProbeGeneration before) noexcept
{
    if (!before.valid) return false;
    const auto after = ObserveUmaProbeGeneration(api);
    return after.valid && before.value == after.value;
}

struct PageQueryResult {
    DWORD state = 0u;
    INT64 cpuDelta = 0ll;
    bool coversFull64k = false;
};

struct UmaProbeCache {
    struct PageEntry {
        UINT64 page = 0ull;
        uint64_t generation = 0ull;
        INT64 cpuDelta = 0ll;
        DWORD state = 0u;
    };
    struct RegionEntry {
        UINT64 begin = 0ull;
        UINT64 end = 0ull;
        uint64_t generation = 0ull;
        uint32_t hitsRemaining = 0u;
    };

    std::array<PageEntry, 1024u> pages64k{};
    std::array<PageEntry, 512u> pages4k{};
    std::array<RegionEntry, 1024u> regions{};
    // Recent indices allow a whole VirtualQuery region to cover another
    // 64 KiB index without duplicating the range or its invalidation state.
    std::array<uint16_t, 32u> recentRegions{};
    size_t recentCount = 0u;
};

static_assert(sizeof(UmaProbeCache) <= 96u * 1024u);

inline UmaProbeCache& ThreadUmaProbeCache() noexcept
{
    static thread_local UmaProbeCache cache{};
    return cache;
}

inline size_t UmaPageSlotIndex64k(UINT64 va, size_t slots) noexcept
{
    return static_cast<size_t>((va >> 16u) ^ (va >> 25u)) & (slots - 1u);
}

inline bool LookupUmaPage64kTlsOnly(UINT64 page, uint64_t generation, PageQueryResult& out) noexcept
{
    const auto& slots = ThreadUmaProbeCache().pages64k;
    const auto& slot = slots[UmaPageSlotIndex64k(page, slots.size())];
    if (slot.generation != generation || slot.page != page) return false;
    out = {slot.state, slot.cpuDelta, true};
    return true;
}

inline void StoreUmaPage64kTls(UINT64 page, uint64_t generation, INT64 delta, DWORD state) noexcept
{
    auto& slots = ThreadUmaProbeCache().pages64k;
    slots[UmaPageSlotIndex64k(page, slots.size())] = {page, generation, delta, state};
}

inline bool QueryUmaPageCached(
    UINT64 va, bool allow4kLookup, PageQueryResult& out,
    const mapped_identity::Api& api, UmaProbeGeneration generation) noexcept
{
    out = {};
    if (va < 0x10000ull || !api.queryUmaRange || !generation.valid) return false;

    const UINT64 page64k = va & ~0xFFFFull;
    if (LookupUmaPage64kTlsOnly(page64k, generation.value, out)) return true;

    auto& slots4k = ThreadUmaProbeCache().pages4k;
    const UINT64 page4k = va & ~0xFFFull;
    auto& entry4k = slots4k[static_cast<size_t>((page4k >> 12u) ^ (page4k >> 20u)) & (slots4k.size() - 1u)];
    if (allow4kLookup && entry4k.generation == generation.value && entry4k.page == page4k) {
        out = {entry4k.state, entry4k.cpuDelta, false};
        return true;
    }

    UINT64 cpuVa = page64k;
    const DWORD state64k = api.queryUmaRange(page64k, 0x10000u, &cpuVa);
    if (state64k == MEM_COMMIT || state64k == 0u) {
        const INT64 delta = (state64k == MEM_COMMIT && cpuVa)
            ? static_cast<INT64>(cpuVa) - static_cast<INT64>(page64k) : 0ll;
        if (!IsUmaProbeGenerationCurrent(api, generation)) return false;
        StoreUmaPage64kTls(page64k, generation.value, delta, state64k);
        out = {state64k, delta, true};
        return true;
    }
    // A 64 KiB reserve result can mean a partial or mixed mapping. Only an
    // exact 4 KiB query may prove an individual page in that window.
    if (!allow4kLookup || state64k != MEM_RESERVE) return false;
    cpuVa = page4k;
    const DWORD state4k = api.queryUmaRange(page4k, 0x1000u, &cpuVa);
    if (state4k != MEM_COMMIT && state4k != MEM_RESERVE) return false;
    if (!IsUmaProbeGenerationCurrent(api, generation)) return false;
    const INT64 delta = (state4k == MEM_COMMIT && cpuVa)
        ? static_cast<INT64>(cpuVa) - static_cast<INT64>(page4k) : 0ll;
    entry4k = {page4k, generation.value, delta, state4k};
    out = {state4k, delta, false};
    return true;
}

inline bool QueryUmaPageCached(UINT64 va, bool allow4kLookup, PageQueryResult& out) noexcept
{
    const auto api = mapped_identity::Resolve();
    return QueryUmaPageCached(va, allow4kLookup, out, api, ObserveUmaProbeGeneration(api));
}

inline void PromoteUmaRegion(UmaProbeCache& cache, size_t index) noexcept
{
    auto& recent = cache.recentRegions;
    size_t i = 0u;
    for (; i < cache.recentCount && recent[i] != index; ++i) {}
    if (i == cache.recentCount) {
        if (i == recent.size()) --i;
        else ++cache.recentCount;
    }
    for (; i != 0u; --i) recent[i] = recent[i - 1u];
    recent[0] = static_cast<uint16_t>(index);
}

inline void InvalidateUmaIntervalCacheSlot(uint64_t va) noexcept
{
    auto& cache = ThreadUmaProbeCache();
    cache.regions[UmaPageSlotIndex64k(va, cache.regions.size())] = {};
    for (size_t i = 0u; i < cache.recentCount; ++i) {
        auto& entry = cache.regions[cache.recentRegions[i]];
        if (va >= entry.begin && va < entry.end) entry = {};
    }
}

inline bool QueryNonXmemCommittedRangeCached(
    UINT64 begin, UINT64 end, const mapped_identity::Api& api, UmaProbeGeneration generation,
    bool verifyPages) noexcept
{
    if (!generation.valid) return false;
    auto& cache = ThreadUmaProbeCache();
    const size_t directIndex = UmaPageSlotIndex64k(begin, cache.regions.size());
    const auto tryEntry = [&](size_t index) noexcept {
        auto& entry = cache.regions[index];
        if (entry.hitsRemaining == 0u || begin < entry.begin || end > entry.end) return false;
        if (entry.generation != generation.value) {
            // Guarded bulk reads use the exact XMem query on a miss. The
            // probe-only path can recheck a prior native interval in place.
            if (!verifyPages || !api.queryUmaRange ||
                api.queryUmaRange(begin, static_cast<SIZE_T>(end - begin), nullptr) != 0u ||
                !IsUmaProbeGenerationCurrent(api, generation)) return false;
        }
        if (verifyPages && !ProbeReadablePages4kNonXmemGuarded(begin, end)) {
            entry = {};
            return false;
        }
        --entry.hitsRemaining;
        return true;
    };

    if (tryEntry(directIndex)) return true;
    const size_t recentCount = verifyPages ? cache.recentCount : (cache.recentCount != 0u ? 1u : 0u);
    for (size_t i = 0u; i < recentCount; ++i) {
        const size_t index = cache.recentRegions[i];
        if (index != directIndex && tryEntry(index)) {
            if (i != 0u) PromoteUmaRegion(cache, index);
            return true;
        }
    }
    return false;
}

inline DWORD QueryNonXmemCommittedRange(
    UINT64 begin, UINT64 end, const mapped_identity::Api& api, UmaProbeGeneration generation,
    bool& outReadable) noexcept
{
    DWORD firstState = 0u;
    UINT64 firstBegin = 0ull;
    UINT64 lastEnd = 0ull;
    size_t readableRegions = 0u;
    for (UINT64 cursor = begin; cursor < end;) {
        UmaVirtualRegion region{};
        const bool valid = QueryUmaVirtualRegion(static_cast<uintptr_t>(cursor), region);
        if (cursor == begin) firstState = region.state;
        if (!valid || !region.readable) break;
        if (readableRegions++ == 0u) firstBegin = region.begin;
        lastEnd = region.end;
        cursor = lastEnd;
    }
    outReadable = lastEnd >= end;
    if (readableRegions != 0u && IsUmaProbeGenerationCurrent(api, generation)) {
        auto& cache = ThreadUmaProbeCache();
        const size_t index = UmaPageSlotIndex64k(begin, cache.regions.size());
        // Recheck multi-region intervals sooner. Win32 protects each VAD
        // separately, and raw protection changes do not advance XMem's epoch.
        const uint32_t hits = readableRegions == 1u ? 65536u : 4096u;
        cache.regions[index] = {firstBegin, lastEnd, generation.value, hits};
        PromoteUmaRegion(cache, index);
    }
    return firstState;
}

} // namespace pc_compat::uma_upload_detail
