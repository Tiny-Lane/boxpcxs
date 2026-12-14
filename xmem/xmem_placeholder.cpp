#include "xmem_internal.h"

#include <cstring>
#include <iterator>

namespace pc_compat::xmem {

ActiveMappingTable::const_iterator FindMappingContainingLocked(
    const XMemState& state, uintptr_t addr, uintptr_t* unmappedEnd) noexcept {
    const auto next = state.activeMappings.upper_bound(addr);
    if (next != state.activeMappings.begin()) {
        const auto prior = std::prev(next);
        if (addr - prior->first < prior->second.viewSize) return prior;
    }
    if (unmappedEnd) {
        *unmappedEnd = next != state.activeMappings.end()
            ? next->first : (std::numeric_limits<uintptr_t>::max)();
    }
    return state.activeMappings.end();
}

const PlaceholderRegion* FindPlaceholderRegionContainingLocked(
    const XMemState& state, uintptr_t addr) noexcept {
    auto it = state.placeholderRegions.upper_bound(addr);
    if (it == state.placeholderRegions.begin()) return nullptr;
    const auto& pool = std::prev(it)->second;
    return addr - pool.baseAddr < pool.totalSize ? &pool : nullptr;
}

ActiveMappingTable::const_iterator FindPoolMappingContainingLocked(
    const XMemState& state, uintptr_t addr, const PlaceholderRegion* pool,
    uintptr_t& unmappedEnd) noexcept {
    if (pool) {
        const size_t page = (addr - pool->baseAddr) / kPage64KiB;
        if (page < pool->mappedPageSlots.size()) {
            const auto view = pool->mappedPageSlots[page].view;
            if (view != state.activeMappings.end()) return view;

            const uintptr_t pageBase = pool->baseAddr + page * kPage64KiB;
            const uintptr_t pageEnd = pageBase + kPage64KiB;
            // Managed sub-page views and external OS views can populate an
            // otherwise empty slot. Reuse the existing external VA envelope.
            if (pool->unindexedViewCount == 0u &&
                (pageBase >= state.externalActiveMaxEnd.load(std::memory_order_relaxed) ||
                 pageEnd <= state.externalActiveMinBase.load(std::memory_order_relaxed))) {
                unmappedEnd = pageEnd;
                return state.activeMappings.end();
            }
        }
    }
    return FindMappingContainingLocked(state, addr, &unmappedEnd);
}

ActiveMappingTable::const_iterator FindPoolMappingContainingLocked(
    const XMemState& state, uintptr_t addr) noexcept {
    uintptr_t ignored = 0u;
    return FindPoolMappingContainingLocked(
        state, addr, FindPlaceholderRegionContainingLocked(state, addr), ignored);
}

namespace {

void UpdatePoolPageSlotsLocked(XMemState& state, uintptr_t ownerRegionBase,
                            uintptr_t viewAddr, SIZE_T viewSize,
                            ActiveMappingTable::const_iterator view) noexcept {
    auto region = state.placeholderRegions.find(ownerRegionBase);
    if (region == state.placeholderRegions.end()) return;
    auto& pool = region->second;
    auto& pages = pool.mappedPageSlots;
    if (pages.empty()) return;
    const bool remove = view == state.activeMappings.end();
    if ((viewSize | viewAddr) % kPage64KiB != 0u) {
        if (!remove) {
            ++pool.unindexedViewCount;
        } else if (pool.unindexedViewCount != 0u) {
            --pool.unindexedViewCount;
        }
        return;
    }
    const size_t first = (viewAddr - ownerRegionBase) / kPage64KiB;
    const size_t count = viewSize / kPage64KiB;
    if (first > pages.size() || count > pages.size() - first) return;
    std::fill_n(pages.begin() + first, count, PoolPageSlot{view});
}

enum class SectionViewTier : uint8_t {
    Small = 0u,
    Medium = 1u,
    Large = 2u,
};

struct SectionViewPlacement {
    SectionViewTier tier = SectionViewTier::Large;
    UINT64 sectionEnd = 0;
    size_t firstBucket = 0;
    size_t lastBucket = 0;
};

SectionViewPlacement ClassifySectionView(UINT64 sectionOffset, SIZE_T viewSize) noexcept {
    SectionViewPlacement out{};
    const UINT64 sz = static_cast<UINT64>(viewSize);
    out.sectionEnd = (sz <= (std::numeric_limits<UINT64>::max)() - sectionOffset)
        ? (sectionOffset + sz)
        : (std::numeric_limits<UINT64>::max)();
    const UINT64 lastByte = (out.sectionEnd > sectionOffset) ? (out.sectionEnd - 1ull) : sectionOffset;
    if (viewSize <= SectionViewIndex::kSmallViewMaxBytes) {
        const UINT64 lastB = lastByte >> SectionViewIndex::kSmallBucketShift;
        if (lastB < static_cast<UINT64>(SectionViewIndex::kMaxSmallBuckets)) {
            out.tier = SectionViewTier::Small;
            out.firstBucket = static_cast<size_t>(sectionOffset >> SectionViewIndex::kSmallBucketShift);
            out.lastBucket = static_cast<size_t>(lastB);
            return out;
        }
    }
    if (viewSize <= SectionViewIndex::kMediumViewMaxBytes) {
        const UINT64 lastB = lastByte >> SectionViewIndex::kMediumBucketShift;
        if (lastB < static_cast<UINT64>(SectionViewIndex::kMaxMediumBuckets)) {
            out.tier = SectionViewTier::Medium;
            out.firstBucket = static_cast<size_t>(sectionOffset >> SectionViewIndex::kMediumBucketShift);
            out.lastBucket = static_cast<size_t>(lastB);
            return out;
        }
    }
    out.tier = SectionViewTier::Large;
    return out;
}

bool EraseOneFromVector(
    std::vector<SectionViewEntry>& vec,
    UINT64 sectionOffset,
    uintptr_t viewAddr,
    SIZE_T viewSize) noexcept {
    for (size_t i = 0u; i < vec.size(); ++i) {
        const auto& e = vec[i];
        if (e.sectionStart == sectionOffset && e.viewAddr == viewAddr && e.viewSize == viewSize) {
            vec[i] = vec.back();
            vec.pop_back();
            return true;
        }
    }
    return false;
}

void InsertSectionViewIntoIndexLocked(
    SectionViewIndex& idx,
    UINT64 sectionOffset,
    uintptr_t viewAddr,
    SIZE_T viewSize) {
    const SectionViewPlacement p = ClassifySectionView(sectionOffset, viewSize);
    const SectionViewEntry entry{sectionOffset, p.sectionEnd, viewAddr, viewSize};
    auto insertBucketed = [&](std::vector<std::vector<SectionViewEntry>>& buckets, size_t maxBuckets) {
        if (p.lastBucket >= buckets.size()) {
            size_t nextSize = buckets.empty() ? size_t{16u} : buckets.size();
            while (nextSize <= p.lastBucket && nextSize < maxBuckets) {
                nextSize = (nextSize <= (maxBuckets >> 1u)) ? (nextSize << 1u) : maxBuckets;
            }
            if (nextSize <= p.lastBucket) {
                nextSize = p.lastBucket + 1u;
            }
            buckets.resize(nextSize);
        }
        size_t insertedTo = p.firstBucket;
        try {
            for (size_t b = p.firstBucket; b <= p.lastBucket; ++b) {
                buckets[b].push_back(entry);
                insertedTo = b + 1u;
            }
        } catch (...) {
            for (size_t b = p.firstBucket; b < insertedTo; ++b) {
                (void)EraseOneFromVector(buckets[b], sectionOffset, viewAddr, viewSize);
            }
            throw;
        }
    };

    if (p.tier == SectionViewTier::Small) {
        insertBucketed(idx.smallBuckets, SectionViewIndex::kMaxSmallBuckets);
    } else if (p.tier == SectionViewTier::Medium) {
        insertBucketed(idx.mediumBuckets, SectionViewIndex::kMaxMediumBuckets);
    } else {
        idx.largeViews.push_back(entry);
    }
    ++idx.totalViews;
}

void EraseSectionViewLocked(
    XMemState& state,
    const SectionBlock* section,
    UINT64 sectionOffset,
    uintptr_t viewAddr,
    SIZE_T viewSize) noexcept {
    const auto index = state.sectionViews.find(section);
    if (index == state.sectionViews.end() || viewSize == 0u) {
        return;
    }
    auto& secIdx = index->second;
    const SectionViewPlacement p = ClassifySectionView(sectionOffset, viewSize);
    bool erasedAny = false;
    auto eraseBucketed = [&](std::vector<std::vector<SectionViewEntry>>& buckets) noexcept {
        if (p.firstBucket >= buckets.size()) {
            return;
        }
        const size_t lastB = (std::min)(p.lastBucket, buckets.size() - 1u);
        for (size_t b = p.firstBucket; b <= lastB; ++b) {
            if (EraseOneFromVector(buckets[b], sectionOffset, viewAddr, viewSize)) {
                erasedAny = true;
            }
        }
    };
    if (p.tier == SectionViewTier::Small) {
        eraseBucketed(secIdx.smallBuckets);
    } else if (p.tier == SectionViewTier::Medium) {
        eraseBucketed(secIdx.mediumBuckets);
    } else {
        erasedAny = EraseOneFromVector(secIdx.largeViews, sectionOffset, viewAddr, viewSize);
    }
    if (erasedAny && secIdx.totalViews > 0u) {
        --secIdx.totalViews;
    }
    if (secIdx.totalViews == 0u) {
        state.sectionViews.erase(index);
    }
}

bool HasOtherOverlappingSectionViewLocked(
    const XMemState& state,
    const SectionBlock* section,
    UINT64 sectionOffset,
    SIZE_T viewSize,
    uintptr_t selfViewAddr) noexcept {
    if (!section || viewSize == 0u) {
        return false;
    }
    const auto idxIt = state.sectionViews.find(section);
    if (idxIt == state.sectionViews.end() || idxIt->second.totalViews <= 1u) {
        return false;
    }
    bool foundOther = false;
    ForEachSectionViewLocked(
        state, section, sectionOffset, static_cast<UINT64>(viewSize),
        [selfViewAddr, &foundOther](UINT64 /*otherStart*/, SectionViewRef ref) noexcept {
            if (ref.viewAddr != selfViewAddr) {
                foundOther = true;
            }
        });
    return foundOther;
}

} // namespace

ActiveMappingRecord& RecordActiveMappingLocked(XMemState& state, ActiveMappingRecord record) {
    const uintptr_t key = record.viewAddr;
    record.viewSerial = ++state.nextViewSerial;
    auto mappingIt = state.activeMappings.find(key);
    const bool replacing = mappingIt != state.activeMappings.end();
    const bool oldWasExternal = replacing && (mappingIt->second.ownerRegionBase == 0u);
    const uintptr_t oldOwnerRegionBase = replacing ? mappingIt->second.ownerRegionBase : 0u;
    const int8_t oldFastPoolSlot = replacing ? mappingIt->second.fastPoolSlot : -1;
    const bool newIsExternal = (record.ownerRegionBase == 0u);
    const SectionBlock* const oldSection = replacing ? mappingIt->second.section.get() : nullptr;
    const UINT64 oldSectionOffset = replacing ? mappingIt->second.sectionOffset : 0u;
    const SIZE_T oldViewSize = replacing ? mappingIt->second.viewSize : 0u;

    const SectionBlock* const newSection = record.section.get();
    const UINT64 newSectionOffset = record.sectionOffset;
    const SIZE_T newViewSize = record.viewSize;
    bool insertedView = false;
    if (newSection && newViewSize != 0u) {
        auto [newSectionIndex, createdSectionIndex] = state.sectionViews.try_emplace(newSection);
        try {
            InsertSectionViewIntoIndexLocked(
                newSectionIndex->second, newSectionOffset, key, newViewSize);
            insertedView = true;
        } catch (...) {
            if (createdSectionIndex && newSectionIndex->second.totalViews == 0u) {
                state.sectionViews.erase(newSectionIndex);
            }
            throw;
        }
    }

    const bool addedExternal = newIsExternal && !oldWasExternal;
    if (newIsExternal) {
        NoteExternalActiveMappingInsertedLocked(state, key, newViewSize, addedExternal);
    }

    try {
        if (replacing) {
            mappingIt->second = std::move(record);
        } else {
            mappingIt = state.activeMappings.emplace(key, std::move(record)).first;
        }
    } catch (...) {
        if (newIsExternal) {
            RecomputeExternalActiveMappingBoundsLocked(state);
        }
        if (insertedView) {
            EraseSectionViewLocked(state, newSection, newSectionOffset, key, newViewSize);
        }
        throw;
    }

    if ((oldWasExternal && !newIsExternal) ||
        (oldWasExternal && newIsExternal && newViewSize < oldViewSize)) {
        RecomputeExternalActiveMappingBoundsLocked(state);
    }

    ActiveMappingRecord& mapping = mappingIt->second;
    if (oldFastPoolSlot >= 0) {
        UpdatePoolPageSlotsLocked(state, oldOwnerRegionBase, key, oldViewSize, state.activeMappings.end());
    }
    if (mapping.fastPoolSlot >= 0) {
        UpdatePoolPageSlotsLocked(state, mapping.ownerRegionBase, key, newViewSize, mappingIt);
    }
    bool aliasTopologyMutated = newIsExternal || oldWasExternal;
    if (!aliasTopologyMutated && newSection) {
        aliasTopologyMutated = HasOtherOverlappingSectionViewLocked(
            state, newSection, newSectionOffset, newViewSize, key);
    }
    if (!aliasTopologyMutated && oldSection) {
        aliasTopologyMutated = HasOtherOverlappingSectionViewLocked(
            state, oldSection, oldSectionOffset, oldViewSize, key);
    }
    if (mapping.ownerRegionBase != 0u) {
        NotePlaceholderPoolMappingMutated(mapping.ownerRegionBase, mapping.fastPoolSlot);
    }
    if (oldOwnerRegionBase != 0u && oldOwnerRegionBase != mapping.ownerRegionBase) {
        NotePlaceholderPoolMappingMutated(oldOwnerRegionBase, oldFastPoolSlot);
    }
    if (oldSection) {
        EraseSectionViewLocked(state, oldSection, oldSectionOffset, key, oldViewSize);
    }
    if (aliasTopologyMutated) {
        NoteAliasTopologyMutated();
    }
    return mapping;
}

void EraseActiveMappingLocked(
    XMemState& state, std::map<uintptr_t, ActiveMappingRecord>::iterator it) noexcept {
    const ActiveMappingRecord& mapping = it->second;
    const uintptr_t ownerRegionBase = mapping.ownerRegionBase;
    const int8_t fastPoolSlot = mapping.fastPoolSlot;
    const bool wasExternal = (ownerRegionBase == 0u);
    const bool aliasTopologyMutated =
        wasExternal ||
        HasOtherOverlappingSectionViewLocked(
            state, mapping.section.get(), mapping.sectionOffset, mapping.viewSize, mapping.viewAddr);
    if (mapping.section) {
        EraseSectionViewLocked(
            state, mapping.section.get(), mapping.sectionOffset, mapping.viewAddr, mapping.viewSize);
    }
    if (fastPoolSlot >= 0) {
        UpdatePoolPageSlotsLocked(state, ownerRegionBase, mapping.viewAddr, mapping.viewSize,
                                  state.activeMappings.end());
    }
    state.activeMappings.erase(it);
    if (ownerRegionBase != 0u) {
        NotePlaceholderPoolMappingMutated(ownerRegionBase, fastPoolSlot);
    }
    if (wasExternal) {
        RecomputeExternalActiveMappingBoundsLocked(state);
    }
    if (aliasTopologyMutated) {
        NoteAliasTopologyMutated();
    }
}

PlaceholderRegion* FindEnclosingPlaceholderRegionLocked(
    XMemState& state, uintptr_t addr, SIZE_T size) noexcept {
    if (size == 0 || addr > (std::numeric_limits<uintptr_t>::max)() - size) {
        return nullptr;
    }
    const uintptr_t end = addr + size;
    auto it = state.placeholderRegions.upper_bound(addr);
    if (it == state.placeholderRegions.begin()) {
        return nullptr;
    }
    --it;
    auto& region = it->second;
    if (addr >= region.baseAddr && end <= region.baseAddr + region.totalSize) {
        // Regions with live mapped views cannot be externally VirtualFree(MEM_RELEASE)'d
        // on Windows, so skip the per-page VirtualQuery syscall whenever views are active.
        if (region.mappedSegmentCount == 0u && region.pendingUnmapSegmentCount == 0u) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(region.baseAddr), &mbi, sizeof(mbi)) == 0 ||
                mbi.State == MEM_FREE) {
                const bool wasFast = region.fastPoolRegistered;
                if (wasFast) {
                    UnregisterFastPlaceholderPoolLocked(region.baseAddr);
                } else {
                    NoteNonFastPlaceholderPoolRemovedLocked();
                }
                state.placeholderRegions.erase(it);
                if (!wasFast) {
                    UpdateNonFastPlaceholderBoundsLocked(state);
                }
                return nullptr;
            }
        }
        return &region;
    }
    return nullptr;
}

void CoalesceAdjacentFreeSegmentsLocked(
    PlaceholderRegion& region,
    std::map<uintptr_t, PlaceholderSegment>::iterator it) noexcept {
    if (!region.usesPlaceholders || it == region.segments.end() ||
        it->second.isMapped || it->second.isPendingUnmap) {
        return;
    }

    auto first = it;
    while (first != region.segments.begin()) {
        auto prev = std::prev(first);
        if (prev->second.isMapped || prev->second.isPendingUnmap ||
            prev->first + prev->second.size != first->first) {
            break;
        }
        first = prev;
    }

    auto last = std::next(it);
    uintptr_t mergedEnd = it->first + it->second.size;
    while (last != region.segments.end()) {
        if (last->second.isMapped || last->second.isPendingUnmap || last->first != mergedEnd) {
            break;
        }
        mergedEnd = last->first + last->second.size;
        ++last;
    }

    const uintptr_t mergedStart = first->first;
    const SIZE_T mergedSize = mergedEnd - mergedStart;
    if (std::distance(first, last) <= 1) {
        return;
    }

    if (VirtualFree(reinterpret_cast<void*>(mergedStart),
                    mergedSize,
                    MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) {
        region.segments.erase(first, last);
        region.segments.emplace(mergedStart, PlaceholderSegment{mergedSize, false, 0});
    }
}

void CoalesceUnmappedSegmentLocked(
    PlaceholderRegion& region,
    std::map<uintptr_t, PlaceholderSegment>::iterator it) noexcept {
    // A live 64 KiB pool reuses isolated slots. Preparing a larger view
    // still merges them on demand, and the last unmap restores native
    // VirtualFree(MEM_RELEASE) of the whole reservation.
    if (region.fastPoolRegistered && region.defaultPageSize == kPage64KiB &&
        region.mappedSegmentCount != 0u && it->second.size == kPage64KiB) {
        return;
    }
    CoalesceAdjacentFreeSegmentsLocked(region, it);
}

bool UnmapFullViewByIterLocked(
    XMemState& state,
    std::map<uintptr_t, ActiveMappingRecord>::iterator mapIt,
    bool coalesceFreed,
    bool allowDefer) noexcept {
    if (mapIt == state.activeMappings.end()) {
        return true; // Already unmapped
    }

    const ActiveMappingRecord mapping = mapIt->second;
    const auto& api = Api();

    // Clear lock-free mapped-page bits BEFORE unmapping the view so concurrent UMA readers
    // never observe MEM_COMMIT for a page that is about to be unmapped.
    if (mapping.ownerRegionBase != 0u) {
        ClearFastPoolMappedBitsLocked(
            mapping.ownerRegionBase, mapping.viewAddr, mapping.viewSize, mapping.fastPoolSlot);
    }
    if (mapping.demandViewRegistered) {
        UnregisterDemandCommitViewLocked(mapping.viewAddr);
    }
    if (mapping.section) {
        mapping.section->BumpPageMapEpoch(mapping.sectionOffset, mapping.viewSize);
    }
    BumpMappingGeneration();

    // Fast path: offload managed placeholder OS UnmapViewOfFile2 (and cross-core TLB shootdown)
    // onto the background FIFO worker when allowed and under the pending backpressure cap.
    if (allowDefer && IsXMemDeferUnmapEnabled() &&
        mapping.placeholderBacked && api.unmapViewOfFile2 &&
        mapping.ownerRegionBase != 0u) {
        const ULONG_PTR pfnStride =
            (mapping.pageSize >= kPage4KiB) ? static_cast<ULONG_PTR>(mapping.pageSize / kPage4KiB) : 1u;
        const ULONG_PTR pfnEnd = mapping.pfn + mapping.pageCount * pfnStride;
        if (state.deferredUnmap.TryEnqueue(
                mapping.viewAddr,
                mapping.viewSize,
                mapping.ownerRegionBase,
                mapping.pfn,
                pfnEnd,
                mapping.placeholderBacked,
                mapping.section)) {
            if (IsXMemTraceEnabled()) {
                TracePhysicalMappingLocked(state, "unmap-defer", mapping);
            }
            if (IsXMemAuditEnabled()) {
                RecordXMemAudit(
                    pc_compat::kXMemOpUnmap,
                    static_cast<uint64_t>(mapping.viewAddr),
                    static_cast<uint64_t>(mapping.pfn),
                    0ull,
                    static_cast<uint32_t>(mapping.pageCount),
                    static_cast<uint32_t>(mapping.viewSize));
                if (mapping.pageCount == 1 && IsInPoolA(mapping.viewAddr)) {
                    auto pIt = state.poolAPfnToVa.find(mapping.pfn);
                    if (pIt != state.poolAPfnToVa.end() && pIt->second == mapping.viewAddr) {
                        state.poolAPfnToVa.erase(pIt);
                    }
                }
            }
            const UINT64 curMapped = state.activeMappedPages.load(std::memory_order_relaxed);
            state.activeMappedPages.store(
                (curMapped >= mapping.pageCount) ? (curMapped - mapping.pageCount) : 0u,
                std::memory_order_relaxed);
            EraseActiveMappingLocked(state, mapIt);

            auto regIt = state.placeholderRegions.find(mapping.ownerRegionBase);
            if (regIt != state.placeholderRegions.end()) {
                auto& region = regIt->second;
                auto segIt = region.segments.find(mapping.viewAddr);
                if (segIt != region.segments.end()) {
                    if (segIt->second.isMapped) {
                        segIt->second.isMapped = false;
                        if (region.mappedSegmentCount > 0u) {
                            --region.mappedSegmentCount;
                        }
                    }
                    if (!segIt->second.isPendingUnmap) {
                        segIt->second.isPendingUnmap = true;
                        ++region.pendingUnmapSegmentCount;
                    }
                    segIt->second.pfn = 0;
                }
            }
            return true;
        }
    }

    BOOL ok = FALSE;
    if (mapping.placeholderBacked && api.unmapViewOfFile2) {
        ok = api.unmapViewOfFile2(
            GetCurrentProcess(),
            reinterpret_cast<void*>(mapping.viewAddr),
            MEM_PRESERVE_PLACEHOLDER);
    } else {
        ok = UnmapViewOfFile(reinterpret_cast<void*>(mapping.viewAddr));
    }
    if (!ok) {
        if (mapping.demandViewRegistered && mapping.section && mapping.section->demandCommit) {
            RegisterDemandCommitViewLocked(
                mapping.viewAddr,
                mapping.viewSize,
                mapping.sectionOffset,
                mapping.viewProtect,
                mapping.section.get());
        }
        if (mapping.ownerRegionBase != 0u && IsCpuReadableProtect(mapping.viewProtect)) {
            SetFastPoolMappedBitsLocked(
                mapping.ownerRegionBase, mapping.viewAddr, mapping.viewSize, mapping.fastPoolSlot);
        }
        BumpMappingGeneration();
        return false;
    }

    if (IsXMemTraceEnabled()) {
        TracePhysicalMappingLocked(state, "unmap", mapping);
    }
    if (IsXMemAuditEnabled()) {
        RecordXMemAudit(
            pc_compat::kXMemOpUnmap,
            static_cast<uint64_t>(mapping.viewAddr),
            static_cast<uint64_t>(mapping.pfn),
            0ull,
            static_cast<uint32_t>(mapping.pageCount),
            static_cast<uint32_t>(mapping.viewSize));
        if (mapping.pageCount == 1 && IsInPoolA(mapping.viewAddr)) {
            auto pIt = state.poolAPfnToVa.find(mapping.pfn);
            if (pIt != state.poolAPfnToVa.end() && pIt->second == mapping.viewAddr) {
                state.poolAPfnToVa.erase(pIt);
            }
        }
    }
    const UINT64 curMapped = state.activeMappedPages.load(std::memory_order_relaxed);
    state.activeMappedPages.store(
        (curMapped >= mapping.pageCount) ? (curMapped - mapping.pageCount) : 0u,
        std::memory_order_relaxed);
    EraseActiveMappingLocked(state, mapIt);

    if (mapping.ownerRegionBase != 0) {
        auto regIt = state.placeholderRegions.find(mapping.ownerRegionBase);
        if (regIt != state.placeholderRegions.end()) {
            auto& region = regIt->second;
            auto segIt = region.segments.find(mapping.viewAddr);
            if (segIt != region.segments.end()) {
                if (segIt->second.isMapped) {
                    segIt->second.isMapped = false;
                    if (region.mappedSegmentCount > 0u) {
                        --region.mappedSegmentCount;
                    }
                }
                segIt->second.pfn = 0;
                if (coalesceFreed) {
                    CoalesceUnmappedSegmentLocked(region, segIt);
                }
            }
        }
    }
    return true;
}

bool UnmapFullViewLocked(
    XMemState& state,
    uintptr_t targetAddr,
    bool coalesceFreed,
    bool allowDefer) noexcept {
    const auto mapIt = state.activeMappings.find(targetAddr);
    return UnmapFullViewByIterLocked(state, mapIt, coalesceFreed, allowDefer);
}

bool PreparePlaceholderSlotInRegionLocked(
    XMemState& state,
    PlaceholderRegion& region,
    uintptr_t targetAddr,
    SIZE_T slotSize,
    MapFailure& failure,
    std::map<uintptr_t, PlaceholderSegment>::iterator* outSegIt) noexcept {
    const uintptr_t targetEnd = targetAddr + slotSize;

    // Drain any pending deferred unmaps overlapping [targetAddr, targetEnd) and reap
    // completed background unmaps so placeholder segments reflect the true OS state.
    DrainDeferredUnmapsRangeLocked(state, targetAddr, targetEnd);

    // Unmap any active views overlapping [targetAddr, targetEnd), safely splitting
    // any coalesced view that extends outside [targetAddr, targetEnd).
    if (!UnmapRangeLocked(state, targetAddr, targetEnd, failure, /*coalesceFreed=*/false, /*allowDefer=*/false)) {
        return false;
    }

    // Locate the single free placeholder segment now covering [targetAddr, targetEnd).
    auto segIt = region.segments.upper_bound(targetAddr);
    if (segIt == region.segments.begin()) {
        failure = {"validate-managed", ERROR_INVALID_ADDRESS};
        return false;
    }
    --segIt;

    if (!segIt->second.isMapped && segIt->first + segIt->second.size < targetEnd) {
        CoalesceAdjacentFreeSegmentsLocked(region, segIt);
        segIt = region.segments.upper_bound(targetAddr);
        if (segIt == region.segments.begin()) {
            failure = {"validate-managed", ERROR_INVALID_ADDRESS};
            return false;
        }
        --segIt;
    }

    const uintptr_t segStart = segIt->first;
    const SIZE_T segSize = segIt->second.size;
    const uintptr_t segEnd = segStart + segSize;
    if (segIt->second.isMapped || segIt->second.isPendingUnmap || targetAddr < segStart || targetEnd > segEnd) {
        failure = {"validate-managed", ERROR_INVALID_ADDRESS};
        return false;
    }

    if (segStart == targetAddr && segEnd == targetEnd) {
        if (outSegIt) {
            *outSegIt = segIt;
        }
        return true; // Exact placeholder already isolated.
    }

    // Always split from the start of an existing placeholder into two placeholders.
    if (segStart < targetAddr) {
        const SIZE_T prefixSize = targetAddr - segStart;
        if (!VirtualFree(reinterpret_cast<void*>(segStart),
                         prefixSize,
                         MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            failure = {"VirtualFree.split-managed-prefix", GetLastError()};
            return false;
        }
        segIt->second.size = prefixSize;
        segIt = region.segments.emplace(
            targetAddr, PlaceholderSegment{segEnd - targetAddr, false, 0}).first;
    }

    // Now segIt starts exactly at targetAddr.
    const SIZE_T remaining = segEnd - targetAddr;
    if (slotSize < remaining) {
        if (!VirtualFree(reinterpret_cast<void*>(targetAddr),
                         slotSize,
                         MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            failure = {"VirtualFree.split-managed-suffix", GetLastError()};
            CoalesceAdjacentFreeSegmentsLocked(region, segIt);
            return false;
        }
        segIt->second.size = slotSize;
        region.segments.emplace(
            targetEnd, PlaceholderSegment{remaining - slotSize, false, 0});
    }

    if (outSegIt) {
        *outSegIt = segIt;
    }
    return true;
}

ExternalPrepResult PrepareExternalPlaceholderSlotLocked(
    XMemState& state,
    uintptr_t targetAddr,
    SIZE_T slotSize,
    ExternalPlaceholderSplitInfo& splitInfo,
    MapFailure& failure) noexcept {
    const uintptr_t targetEnd = targetAddr + slotSize;
    DrainDeferredUnmapsRangeLocked(state, targetAddr, targetEnd);
    if (!UnmapRangeLocked(state, targetAddr, targetEnd, failure, /*coalesceFreed=*/true, /*allowDefer=*/false)) {
        return ExternalPrepResult::Failed;
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(targetAddr), &mbi, sizeof(mbi)) == 0) {
        failure = {"VirtualQuery.external", GetLastError()};
        return ExternalPrepResult::Failed;
    }
    if (mbi.State == MEM_FREE) {
        return ExternalPrepResult::FallbackToMapViewEx;
    }
    if (mbi.State != MEM_RESERVE) {
        failure = {"validate-external", ERROR_INVALID_ADDRESS};
        return ExternalPrepResult::Failed;
    }

    const uintptr_t segStart = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t segEnd = segStart + mbi.RegionSize;
    if (targetAddr < segStart || targetEnd > segEnd) {
        failure = {"validate-external", ERROR_INVALID_ADDRESS};
        return ExternalPrepResult::Failed;
    }

    splitInfo = {segStart, mbi.RegionSize, false};
    if (segStart < targetAddr) {
        if (!VirtualFree(reinterpret_cast<void*>(segStart),
                         targetAddr - segStart,
                         MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            failure = {"VirtualFree.split-external-prefix", GetLastError()};
            return ExternalPrepResult::Failed;
        }
        splitInfo.splitPerformed = true;
    }
    if (targetEnd < segEnd) {
        if (!VirtualFree(reinterpret_cast<void*>(targetAddr),
                         slotSize,
                         MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            failure = {"VirtualFree.split-external-suffix", GetLastError()};
            if (splitInfo.splitPerformed) {
                VirtualFree(reinterpret_cast<void*>(splitInfo.origStart),
                            splitInfo.origSize,
                            MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
            }
            return ExternalPrepResult::Failed;
        }
        splitInfo.splitPerformed = true;
    }
    return ExternalPrepResult::Ready;
}

bool UnmapRangeLocked(
    XMemState& state,
    uintptr_t rangeStart,
    uintptr_t rangeEnd,
    MapFailure& failure,
    bool coalesceFreed,
    bool allowDefer,
    std::vector<LostRange>* outLostRanges) noexcept {
    if (rangeStart >= rangeEnd) {
        return true;
    }
    if (!allowDefer) {
        DrainDeferredUnmapsRangeLocked(state, rangeStart, rangeEnd);
    }
    if (state.activeMappings.empty()) {
        return true;
    }

    auto it = state.activeMappings.upper_bound(rangeStart);
    if (it != state.activeMappings.begin()) {
        --it;
    }
    while (it != state.activeMappings.end() && it->first < rangeEnd &&
           it->first + it->second.viewSize <= rangeStart) {
        ++it;
    }
    if (it == state.activeMappings.end() || it->first >= rangeEnd) {
        return true;
    }

    // Fast path: single exact-match full unmap avoids all heap allocations and re-lookups.
    auto nextIt = std::next(it);
    if (nextIt == state.activeMappings.end() || nextIt->first >= rangeEnd) {
        const uintptr_t mapStart = it->first;
        const uintptr_t mapEnd = mapStart + it->second.viewSize;
        if (rangeStart <= mapStart && rangeEnd >= mapEnd) {
            if (!UnmapFullViewByIterLocked(state, it, coalesceFreed, allowDefer)) {
                failure = {"UnmapViewOfFile", GetLastError()};
                return false;
            }
            if (outLostRanges) {
                outLostRanges->push_back(LostRange{mapStart, mapEnd});
            }
            return true;
        }
    }

    constexpr size_t kSmallOverlapCap = 16u;
    uintptr_t smallKeys[kSmallOverlapCap]{};
    size_t smallCount = 0u;
    std::vector<uintptr_t> overflowKeys;
    for (; it != state.activeMappings.end() && it->first < rangeEnd; ++it) {
        if (it->first + it->second.viewSize > rangeStart) {
            if (overflowKeys.empty() && smallCount < kSmallOverlapCap) {
                smallKeys[smallCount++] = it->first;
            } else {
                if (overflowKeys.empty()) {
                    overflowKeys.assign(smallKeys, smallKeys + smallCount);
                }
                overflowKeys.push_back(it->first);
            }
        }
    }
    const uintptr_t* keysPtr = overflowKeys.empty() ? smallKeys : overflowKeys.data();
    const size_t keysCount = overflowKeys.empty() ? smallCount : overflowKeys.size();

    for (size_t ki = 0u; ki < keysCount; ++ki) {
        const auto mapIt = state.activeMappings.find(keysPtr[ki]);
        if (mapIt == state.activeMappings.end()) {
            continue;
        }
        const ActiveMappingRecord mapping = mapIt->second;
        const uintptr_t mapStart = mapping.viewAddr;
        const uintptr_t mapEnd = mapStart + mapping.viewSize;
        const uintptr_t cutStart = (std::max)(mapStart, rangeStart);
        const uintptr_t cutEnd = (std::min)(mapEnd, rangeEnd);

        if (cutStart == mapStart && cutEnd == mapEnd) {
            if (!UnmapFullViewByIterLocked(state, mapIt, coalesceFreed, allowDefer)) {
                failure = {"UnmapViewOfFile", GetLastError()};
                return false;
            }
            if (outLostRanges) {
                outLostRanges->push_back(LostRange{mapStart, mapEnd});
            }
            continue;
        }

        if (mapping.pageSize == 0 ||
            ((cutStart - mapStart) % mapping.pageSize) != 0 ||
            ((cutEnd - mapStart) % mapping.pageSize) != 0) {
            failure = {"validate-partial-unmap-align", ERROR_INVALID_ADDRESS};
            return false;
        }

        // Expose surviving prefix/suffix bounds while splitting a coalesced view so any
        // concurrent thread accessing an untouched neighboring page retries transparently.
        struct SplitWindowScope {
            SplitWindowScope(uintptr_t mStart, uintptr_t cStart, uintptr_t cEnd, uintptr_t mEnd) noexcept {
                g_activeSplit.mapStart = mStart;
                g_activeSplit.cutStart = cStart;
                g_activeSplit.cutEnd = cEnd;
                g_activeSplit.mapEnd = mEnd;
                g_activeSplit.ownerTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
                g_activeSplit.seq.fetch_add(1u, std::memory_order_release);
            }
            ~SplitWindowScope() noexcept {
                g_activeSplit.lastMapStart = g_activeSplit.mapStart;
                g_activeSplit.lastCutStart = g_activeSplit.cutStart;
                g_activeSplit.lastCutEnd = g_activeSplit.cutEnd;
                g_activeSplit.lastMapEnd = g_activeSplit.mapEnd;
                g_activeSplit.seq.fetch_add(1u, std::memory_order_release);
                g_activeSplit.ownerTid.store(0u, std::memory_order_relaxed);
            }
        } splitScope(mapStart, cutStart, cutEnd, mapEnd);

        if (!UnmapFullViewLocked(state, mapStart, /*coalesceFreed=*/false, /*allowDefer=*/false)) {
            failure = {"UnmapViewOfFile.split", GetLastError()};
            return false;
        }

        if (cutStart > mapStart) {
            const ULONG_PTR prefixPages = static_cast<ULONG_PTR>((cutStart - mapStart) / mapping.pageSize);
            const PhysicalPageRecord prefixFirst{
                mapping.pfn,
                mapping.section,
                mapping.sectionOffset,
                mapping.pageSize,
                mapping.viewProtect,
                mapping.originalFlags,
                mapping.allocationCaller,
            };
            MapFailure remapFailure{};
            if (!MapContiguousRunLocked(
                    state, mapStart, prefixFirst, prefixPages, nullptr, remapFailure, /*commitOnMap=*/false)) {
                pc_compat::Trace("[pc_compat] XMEM_PHYSICAL remap-split-prefix inner_host=%s inner_Win32=%lu va=%p pages=0x%llX offset=0x%llX",
                                 remapFailure.operation, remapFailure.error, reinterpret_cast<void*>(mapStart),
                                 static_cast<unsigned long long>(prefixPages),
                                 static_cast<unsigned long long>(prefixFirst.sectionOffset));
                // The whole view was already revoked above and the suffix is
                // not rebuilt after a prefix failure, so every page of the
                // original view is lost, including the requested cut.
                if (outLostRanges) {
                    outLostRanges->push_back(LostRange{mapStart, mapEnd});
                }
                failure = {"remap-split-prefix", remapFailure.error};
                return false;
            }
        }

        if (cutEnd < mapEnd) {
            const ULONG_PTR suffixPageOffset = static_cast<ULONG_PTR>((cutEnd - mapStart) / mapping.pageSize);
            const ULONG_PTR suffixPages = static_cast<ULONG_PTR>((mapEnd - cutEnd) / mapping.pageSize);
            const ULONG_PTR pfnStride = static_cast<ULONG_PTR>(mapping.pageSize / kPage4KiB);
            const PhysicalPageRecord suffixFirst{
                mapping.pfn + suffixPageOffset * pfnStride,
                mapping.section,
                mapping.sectionOffset + static_cast<UINT64>(suffixPageOffset) * mapping.pageSize,
                mapping.pageSize,
                mapping.viewProtect,
                mapping.originalFlags,
                mapping.allocationCaller,
            };
            MapFailure remapFailure{};
            if (!MapContiguousRunLocked(
                    state, cutEnd, suffixFirst, suffixPages, nullptr, remapFailure, /*commitOnMap=*/false)) {
                pc_compat::Trace("[pc_compat] XMEM_PHYSICAL remap-split-suffix inner_host=%s inner_Win32=%lu va=%p pages=0x%llX offset=0x%llX",
                                 remapFailure.operation, remapFailure.error, reinterpret_cast<void*>(cutEnd),
                                 static_cast<unsigned long long>(suffixPages),
                                 static_cast<unsigned long long>(suffixFirst.sectionOffset));
                // The prefix (if any) was rebuilt above and survives; the
                // requested cut and the unrebuilt suffix are lost.
                if (outLostRanges) {
                    outLostRanges->push_back(LostRange{cutStart, mapEnd});
                }
                failure = {"remap-split-suffix", remapFailure.error};
                return false;
            }
        }

        // Both neighbors (if any) were rebuilt above; only the cut is lost.
        if (outLostRanges) {
            outLostRanges->push_back(LostRange{cutStart, cutEnd});
        }

        if (coalesceFreed && mapping.ownerRegionBase != 0 &&
            (cutStart == mapStart || cutEnd == mapEnd)) {
            auto regIt = state.placeholderRegions.find(mapping.ownerRegionBase);
            if (regIt != state.placeholderRegions.end()) {
                auto segIt = regIt->second.segments.find(cutStart);
                if (segIt != regIt->second.segments.end() && !segIt->second.isMapped) {
                    CoalesceUnmappedSegmentLocked(regIt->second, segIt);
                }
            }
        }
    }
    return true;
}

bool CanCoalesceResolvedIntoRun(
    const ResolvedPhysPage& runStart,
    const ResolvedPhysPage& candidate,
    ULONG_PTR offsetPages) noexcept {
    if (candidate.section != runStart.section ||
        candidate.pageSize != runStart.pageSize ||
        candidate.win32Protect != runStart.win32Protect ||
        candidate.originalFlags != runStart.originalFlags ||
        candidate.allocationCaller != runStart.allocationCaller) {
        return false;
    }
    const UINT64 expectedOffset =
        runStart.sectionOffset + static_cast<UINT64>(offsetPages) * static_cast<UINT64>(runStart.pageSize);
    const ULONG_PTR pfnStride = static_cast<ULONG_PTR>(runStart.pageSize / kPage4KiB);
    return candidate.sectionOffset == expectedOffset &&
           candidate.pfn == runStart.pfn + offsetPages * pfnStride;
}

ULONG_PTR ClampCoalescedRunLengthLocked(
    XMemState& state,
    uintptr_t targetAddr,
    SIZE_T pageSize,
    ULONG_PTR maxPages) noexcept {
    if (maxPages <= 1 || pageSize == 0) {
        return maxPages;
    }
    const SIZE_T maxChunkBytes = (std::max)(pageSize, kMaxCoalescedViewBytes);
    ULONG_PTR limitPages = (std::min)(maxPages, static_cast<ULONG_PTR>(maxChunkBytes / pageSize));
    if (limitPages <= 1) {
        return 1;
    }

    if (PlaceholderRegion* region = FindEnclosingPlaceholderRegionLocked(state, targetAddr, pageSize)) {
        const uintptr_t regionEnd = region->baseAddr + region->totalSize;
        const ULONG_PTR fitPages = static_cast<ULONG_PTR>((regionEnd - targetAddr) / pageSize);
        return (std::max)(ULONG_PTR{1}, (std::min)(limitPages, fitPages));
    }

    // For external placeholders or MEM_FREE targets, do not coalesce past the current
    // Win32 VirtualQuery region (e.g. caller-split placeholders).
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(targetAddr), &mbi, sizeof(mbi)) != 0 &&
        (mbi.State == MEM_RESERVE || mbi.State == MEM_FREE)) {
        const uintptr_t segEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (segEnd > targetAddr) {
            const ULONG_PTR fitPages = static_cast<ULONG_PTR>((segEnd - targetAddr) / pageSize);
            return (std::max)(ULONG_PTR{1}, (std::min)(limitPages, fitPages));
        }
    }
    return 1;
}

SIZE_T ResolveUnmapPageSizeLocked(
    XMemState& state,
    uintptr_t addr,
    SIZE_T hintPageSize) noexcept {
    const auto mapIt = FindMappingContainingLocked(state, addr);
    if (mapIt != state.activeMappings.end() && mapIt->second.pageSize != 0) {
        return mapIt->second.pageSize;
    }
    if (PlaceholderRegion* region = FindEnclosingPlaceholderRegionLocked(state, addr, kPage64KiB)) {
        if (region->defaultPageSize != 0 &&
            addr >= region->baseAddr &&
            region->totalSize >= (addr - region->baseAddr) &&
            region->totalSize - (addr - region->baseAddr) >= region->defaultPageSize) {
            return region->defaultPageSize;
        }
    }
    if (hintPageSize != 0) {
        return hintPageSize;
    }
    return (std::max)(kPage64KiB, Api().allocationGranularity);
}

bool UnmapContiguousPagesLocked(
    XMemState& state,
    uintptr_t& curAddr,
    ULONG_PTR pageCount,
    SIZE_T hintPageSize,
    const char* apiName,
    const void* caller,
    const ULONG_PTR* pageArray,
    ULONG_PTR totalCount,
    ULONG_PTR startIndex,
    ULONG_PTR mappedPages,
    ULONG_PTR mappedViews,
    MapFailure& outFailure) noexcept {
    ULONG_PTR remaining = pageCount;
    ULONG_PTR index = startIndex;
    while (remaining > 0) {
        const auto mapIt = FindMappingContainingLocked(state, curAddr);
        if (mapIt != state.activeMappings.end()) {
            const SIZE_T pgSize = mapIt->second.pageSize;
            if (hintPageSize == 0 && pgSize != 0) {
                hintPageSize = pgSize;
            }
            const uintptr_t mapEnd = mapIt->first + mapIt->second.viewSize;
            const ULONG_PTR availPages =
                (pgSize > 0 && mapEnd > curAddr)
                    ? static_cast<ULONG_PTR>((mapEnd - curAddr) / pgSize)
                    : ULONG_PTR{1};
            const ULONG_PTR takePages =
                (std::min)(remaining, (std::max)(ULONG_PTR{1}, availPages));
            if (pgSize == 0 ||
                takePages > (std::numeric_limits<SIZE_T>::max)() / pgSize) {
                outFailure = {"validate-unmap-size", ERROR_INVALID_ADDRESS};
                const MapRequest request{apiName, caller, pageArray, totalCount, index, 0,
                                         takePages, mappedPages, mappedViews};
                TracePhysicalMapFailure(state, request, curAddr, nullptr, outFailure);
                return false;
            }
            const SIZE_T unmapBytes = static_cast<SIZE_T>(takePages) * pgSize;
            if (curAddr > (std::numeric_limits<uintptr_t>::max)() - unmapBytes) {
                outFailure = {"validate-unmap-range", ERROR_INVALID_ADDRESS};
                const MapRequest request{apiName, caller, pageArray, totalCount, index, 0,
                                         takePages, mappedPages, mappedViews};
                TracePhysicalMapFailure(state, request, curAddr, nullptr, outFailure);
                return false;
            }
            MapFailure failure{};
            if (!UnmapRangeLocked(state, curAddr, curAddr + unmapBytes, failure, /*coalesceFreed=*/true, /*allowDefer=*/true)) {
                outFailure = failure;
                const MapRequest request{apiName, caller, pageArray, totalCount, index, 0,
                                         takePages, mappedPages, mappedViews};
                TracePhysicalMapFailure(state, request, curAddr, nullptr, failure);
                return false;
            }
            curAddr += unmapBytes;
            remaining -= takePages;
            index += takePages;
        } else {
            const SIZE_T step = ResolveUnmapPageSizeLocked(state, curAddr, hintPageSize);
            if (curAddr > (std::numeric_limits<uintptr_t>::max)() - step) {
                outFailure = {"validate-unmap-range", ERROR_INVALID_ADDRESS};
                const MapRequest request{apiName, caller, pageArray, totalCount, index, 0,
                                         1, mappedPages, mappedViews};
                TracePhysicalMapFailure(state, request, curAddr, nullptr, outFailure);
                return false;
            }
            MapFailure failure{};
            if (!UnmapRangeLocked(state, curAddr, curAddr + step, failure, /*coalesceFreed=*/true, /*allowDefer=*/true)) {
                outFailure = failure;
                const MapRequest request{apiName, caller, pageArray, totalCount, index, 0,
                                         1, mappedPages, mappedViews};
                TracePhysicalMapFailure(state, request, curAddr, nullptr, failure);
                return false;
            }
            curAddr += step;
            --remaining;
            ++index;
        }
    }
    return true;
}

ULONG_PTR UnmapScatterZeroRunLocked(
    XMemState& state,
    PVOID* VirtualAddresses,
    ULONG_PTR NumberOfPages,
    ULONG_PTR startIndex,
    const ULONG_PTR* pageArray,
    const ResolvedPhysPage* pages,
    SIZE_T hintPageSize,
    const char* apiName,
    const void* caller,
    ULONG_PTR mappedPages,
    ULONG_PTR mappedViews,
    MapFailure& outFailure) noexcept {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(VirtualAddresses[startIndex]);
    const SIZE_T pgSize = ResolveUnmapPageSizeLocked(state, addr, hintPageSize);
    if (pgSize == 0 || addr > (std::numeric_limits<uintptr_t>::max)() - pgSize) {
        outFailure = {"validate-unmap-range", ERROR_INVALID_ADDRESS};
        const MapRequest request{apiName, caller, pageArray, NumberOfPages,
                                 startIndex, 0, 1, mappedPages, mappedViews};
        TracePhysicalMapFailure(state, request, addr, nullptr, outFailure);
        return 0;
    }

    const ULONG_PTR maxPossiblePages = (std::min)(
        NumberOfPages - startIndex,
        static_cast<ULONG_PTR>(((std::numeric_limits<uintptr_t>::max)() - addr) / pgSize));
    ULONG_PTR runPages = 1;
    while (runPages < maxPossiblePages) {
        const ULONG_PTR nextIdx = startIndex + runPages;
        if (pages && pages[static_cast<size_t>(nextIdx)].section != nullptr) {
            break;
        }
        const uintptr_t nextAddr = addr + static_cast<SIZE_T>(runPages) * pgSize;
        if (reinterpret_cast<uintptr_t>(VirtualAddresses[nextIdx]) != nextAddr) {
            break;
        }
        if (ResolveUnmapPageSizeLocked(state, nextAddr, hintPageSize) != pgSize) {
            break;
        }
        ++runPages;
    }

    const SIZE_T unmapBytes = static_cast<SIZE_T>(runPages) * pgSize;
    MapFailure failure{};
    if (!UnmapRangeLocked(state, addr, addr + unmapBytes, failure, /*coalesceFreed=*/true, /*allowDefer=*/true)) {
        outFailure = failure;
        const MapRequest request{apiName, caller, pageArray, NumberOfPages,
                                 startIndex, 0, runPages, mappedPages, mappedViews};
        TracePhysicalMapFailure(state, request, addr, nullptr, failure);
        return 0;
    }
    return runPages;
}

} // namespace pc_compat::xmem
