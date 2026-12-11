#include "xmem_internal.h"

#include <mutex>

namespace pc_compat::xmem {

namespace {

// Count actual committed subregions of a reservation. Repeated MEM_COMMIT is
// idempotent, and callers may also decommit through native VirtualFree.
SIZE_T QueryCommittedBytes(const VirtualRegionRecord& region) noexcept {
    if (region.isPlaceholder || region.fromXMemAlloc || region.regionSize == 0u ||
        region.baseAddr > (std::numeric_limits<uintptr_t>::max)() - region.regionSize) {
        return 0u;
    }
    const uintptr_t end = region.baseAddr + region.regionSize;
    SIZE_T committed = 0u;
    for (uintptr_t cursor = region.baseAddr; cursor < end;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi))) {
            break;
        }
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (base > (std::numeric_limits<uintptr_t>::max)() - mbi.RegionSize) {
            break;
        }
        const uintptr_t next = (std::min)(end, base + mbi.RegionSize);
        if (next <= cursor) {
            break;
        }
        if (mbi.State == MEM_COMMIT &&
            reinterpret_cast<uintptr_t>(mbi.AllocationBase) == region.baseAddr) {
            committed += next - cursor;
        }
        cursor = next;
    }
    return committed;
}

} // namespace

void ReconcileVirtualRegionsLocked(XMemState& state) noexcept {
    UINT64 recomputedCommitted = 0;
    bool erasedAny = false;
    bool erasedSlowPool = false;
    for (auto it = state.virtualRegions.begin(); it != state.virtualRegions.end();) {
        MEMORY_BASIC_INFORMATION mbi{};
        const bool queried = VirtualQuery(reinterpret_cast<LPCVOID>(it->first), &mbi, sizeof(mbi)) != 0;
        const bool stale = !queried || mbi.State == MEM_FREE ||
            (!it->second.isPlaceholder &&
             !IsPrivateVirtualRecordLive(
                 it->first, it->second.originalProtect, it->second.fromXMemAlloc, mbi));
        if (stale) {
            erasedAny = true;
            if (it->second.isPlaceholder) {
                const auto phIt = state.placeholderRegions.find(it->first);
                if (phIt != state.placeholderRegions.end()) {
                    if (phIt->second.fastPoolRegistered) {
                        UnregisterFastPlaceholderPoolLocked(phIt->first);
                    } else {
                        NoteNonFastPlaceholderPoolRemovedLocked();
                        erasedSlowPool = true;
                    }
                    state.placeholderRegions.erase(phIt);
                }
            }
            if (it->second.hasWriteWatch) {
                UnregisterWriteWatchRegion(state, it->first);
            }
            it = state.virtualRegions.erase(it);
        } else {
            if (!it->second.isPlaceholder && !it->second.fromXMemAlloc) {
                it->second.committedBytes = QueryCommittedBytes(it->second);
            }
            recomputedCommitted += it->second.committedBytes;
            ++it;
        }
    }
    state.virtualCurrentBytes.store(recomputedCommitted, std::memory_order_relaxed);
    if (erasedAny) {
        UpdateVirtualBoundsLocked(state);
    }
    if (erasedSlowPool) {
        UpdateNonFastPlaceholderBoundsLocked(state);
    }
}

void EraseOverlappingRegionsLocked(XMemState& state, uintptr_t start, SIZE_T size) noexcept {
    if (size == 0 || start > (std::numeric_limits<uintptr_t>::max)() - size) {
        return;
    }
    const uintptr_t end = start + size;
    DrainDeferredUnmapsRangeLocked(state, start, end);
    bool erasedAny = false;
    bool erasedSlowPool = false;

    auto phIt = state.placeholderRegions.upper_bound(start);
    if (phIt != state.placeholderRegions.begin()) {
        --phIt;
    }
    while (phIt != state.placeholderRegions.end() && phIt->first < end) {
        if (phIt->first + phIt->second.totalSize > start) {
            if (phIt->second.fastPoolRegistered) {
                UnregisterFastPlaceholderPoolLocked(phIt->first);
            } else {
                NoteNonFastPlaceholderPoolRemovedLocked();
                erasedSlowPool = true;
            }
            phIt = state.placeholderRegions.erase(phIt);
        } else {
            ++phIt;
        }
    }

    auto vrIt = state.virtualRegions.upper_bound(start);
    if (vrIt != state.virtualRegions.begin()) {
        --vrIt;
    }
    while (vrIt != state.virtualRegions.end() && vrIt->first < end) {
        if (vrIt->first + vrIt->second.regionSize > start) {
            erasedAny = true;
            state.SubVirtualBytes(vrIt->second.committedBytes);
            vrIt = state.virtualRegions.erase(vrIt);
        } else {
            ++vrIt;
        }
    }
    if (erasedAny) {
        UpdateVirtualBoundsLocked(state);
    }
    if (erasedSlowPool) {
        UpdateNonFastPlaceholderBoundsLocked(state);
    }
    UnregisterOverlappingWriteWatchRegions(state, start, size);
}

} // namespace pc_compat::xmem

using namespace pc_compat::xmem;

namespace {

constexpr bool IsEligibleAutoWriteWatchProtect(DWORD desktopProtect) noexcept {
    if ((desktopProtect & PAGE_GUARD) != 0u) {
        return false;
    }
    // Win32 MEM_WRITE_WATCH supports PAGE_WRITECOMBINE / PAGE_NOCACHE and
    // execute-capable RW/RO protections on MEM_PRIVATE reservations. Any
    // rejected combination falls back cleanly to allocation without watch.
    const DWORD base = desktopProtect & 0xFFu;
    return base == PAGE_READWRITE ||
           base == PAGE_READONLY ||
           base == PAGE_NOACCESS ||
           base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_EXECUTE_READ;
}

PVOID VirtualAllocImpl(
    PVOID lpAddress,
    SIZE_T dwSize,
    DWORD flAllocationType,
    ULONGLONG xmemFlags,
    DWORD flProtect) {
    if (dwSize == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    const uintptr_t ceiling = XboxAddressCeiling(xmemFlags);
    const uintptr_t requested = reinterpret_cast<uintptr_t>(lpAddress);
    if (dwSize - 1u > ceiling || (lpAddress && (requested > ceiling || dwSize - 1u > ceiling - requested))) {
        SetLastError(ERROR_INVALID_ADDRESS);
        return nullptr;
    }

    if (lpAddress && State().deferredUnmap.HasPendingCount()) {
        const uintptr_t reqAddr = reinterpret_cast<uintptr_t>(lpAddress);
        const uintptr_t reqEnd = (reqAddr <= (std::numeric_limits<uintptr_t>::max)() - dwSize)
            ? (reqAddr + dwSize)
            : (std::numeric_limits<uintptr_t>::max)();
        State().deferredUnmap.DrainRange(reqAddr, reqEnd);
    }

    const bool hasXboxMappableFlag =
        (xmemFlags & kXboxXMemMappable) != 0;
    const bool hasXbox2MbAlignFlag =
        (xmemFlags & kXboxXMem2MbAlign) != 0;

    // MEM_64K_PAGES (0x20400000) includes MEM_PHYSICAL in the Xbox flags. A caller that
    // explicitly commits pages needs usable backing, not a reserve-only view.
    // On GDKX, 2 MiB mappable placeholders use MEM_RESERVE | MEM_2MB_PAGES with XMEM_MAPPABLE.
    const bool wantsPhysicalPlaceholder =
        (flAllocationType & MEM_RESERVE) != 0u &&
        (flAllocationType & MEM_COMMIT) == 0u &&
        ((flAllocationType & MEM_PHYSICAL) != 0u ||
         ((flAllocationType & kXboxMem2MbPages) != 0u && hasXboxMappableFlag));

    SIZE_T requestedAlignment = kPage64KiB;
    if ((flAllocationType & kXboxMem4MbPages) != 0u) {
        requestedAlignment = kPage4MiB;
    } else if ((flAllocationType & kXboxMem64kPages) == kXboxMem64kPages) {
        // MEM_64K_PAGES (0x20400000) sets MEM_2MB_PAGES (0x20000000); check 64K before 2MB.
        requestedAlignment = hasXbox2MbAlignFlag ? kPage2MiB : kPage64KiB;
    } else if ((flAllocationType & kXboxMem2MbPages) != 0u) {
        requestedAlignment = kPage2MiB;
    } else if (hasXbox2MbAlignFlag) {
        requestedAlignment = kPage2MiB;
    } else if ((flAllocationType & MEM_PHYSICAL) != 0u) {
        requestedAlignment = kPage64KiB;
    }

    const auto& api = Api();

    // Explicit placeholders are split by callers through Win32 VirtualFree.
    // Leave those segments under Windows ownership and replace them in place.
    const bool reservePlaceholder = (flAllocationType & MEM_RESERVE_PLACEHOLDER) != 0u &&
        (flAllocationType & (MEM_RESERVE | MEM_COMMIT)) == MEM_RESERVE;
    constexpr DWORD kXboxReplacePlaceholder = 0x00400000u;
    const bool replacePlaceholder = lpAddress &&
        (flAllocationType & (MEM_RESERVE | MEM_REPLACE_PLACEHOLDER)) ==
            (MEM_RESERVE | MEM_REPLACE_PLACEHOLDER);
    if (replacePlaceholder && (flAllocationType & kXboxReplacePlaceholder)) {
        // Xbox associates physical pages in a later XMemMapPhysicalPages call.
        // Keep the address range reserved so the page views can replace it.
        // The request may cover any subrange of an external placeholder;
        // split the surrounding placeholder segments off first (managed
        // pool regions keep the exact-whole-region requirement).
        const auto base = reinterpret_cast<uintptr_t>(lpAddress);
        const uintptr_t reqEnd = base + dwSize;
        MEMORY_BASIC_INFORMATION region{};
        bool valid = dwSize != 0u && reqEnd >= base &&
            VirtualQuery(lpAddress, &region, sizeof(region)) && region.State == MEM_RESERVE;
        uintptr_t segStart = 0;
        uintptr_t segEnd = 0;
        SIZE_T alignedSize = 0;
        auto& state = State();
        if (valid) {
            segStart = reinterpret_cast<uintptr_t>(region.BaseAddress);
            segEnd = segStart + region.RegionSize;
            alignedSize = AlignUp(dwSize, kPage4KiB);
            valid = base >= segStart && reqEnd <= segEnd &&
                (reqEnd == segEnd || base + alignedSize <= segEnd);
        }
        bool managed = false;
        if (valid) {
            SrwUniqueLock guard(state.mappingLock);
            for (const auto& [regionBase, placeholder] : state.placeholderRegions) {
                if (base >= regionBase && base < regionBase + placeholder.totalSize) {
                    managed = true;
                    break;
                }
            }
        }
        if (valid && managed) {
            valid = base == segStart && reqEnd == segEnd;
        }
        if (valid) {
            bool splitPerformed = false;
            if (segStart < base) {
                if (!VirtualFree(reinterpret_cast<void*>(segStart), base - segStart,
                                 MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
                    valid = false;
                } else {
                    splitPerformed = true;
                }
            }
            if (valid && reqEnd < segEnd) {
                if (!VirtualFree(lpAddress, alignedSize, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
                    if (splitPerformed) {
                        VirtualFree(reinterpret_cast<void*>(segStart), segEnd - segStart,
                                    MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
                    }
                    valid = false;
                }
            }
        }
        if (valid) {
            SrwUniqueLock guard(state.mappingLock);
            SrwUniqueLock virtualGuard(state.virtualRegionLock);
            EraseOverlappingRegionsLocked(state, base, dwSize);
            // External split placeholders are owned by Win32, not the managed page pool.
            state.virtualRegions[base] = VirtualRegionRecord{
                base, dwSize, 0, flAllocationType, flProtect, true, false, xmemFlags};
            UpdateVirtualBoundsLocked(state);
            return lpAddress;
        }
        SetLastError(ERROR_INVALID_ADDRESS);
        return nullptr;
    }
    if (reservePlaceholder || replacePlaceholder) {
        if (!api.virtualAlloc2) {
            SetLastError(ERROR_NOT_SUPPORTED);
            return nullptr;
        }
        const DWORD protect = reservePlaceholder
            ? PAGE_NOACCESS
            : SanitizeWin32Protect(flProtect, (flAllocationType & MEM_COMMIT) != 0u, false);
        void* reserved = nullptr;
        bool replacedWithWriteWatch = false;
        if (reservePlaceholder && lpAddress == nullptr) {
            reserved = AllocVirtualInXboxRange(
                api,
                dwSize,
                MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                protect,
                requestedAlignment, xmemFlags);
        } else if (reservePlaceholder) {
            reserved = api.virtualAlloc2(GetCurrentProcess(), lpAddress, dwSize,
                MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                protect, nullptr, 0);
        } else {
            // Non-physical MEM_REPLACE_PLACEHOLDER produces private Win32 pages
            // that support MEM_WRITE_WATCH and still allow MEM_PRESERVE_PLACEHOLDER
            // release + coalesce. Retry without MEM_WRITE_WATCH if rejected.
            const DWORD baseReplaceFlags =
                MEM_RESERVE | MEM_REPLACE_PLACEHOLDER | (flAllocationType & MEM_COMMIT);
            const bool explicitWw = (flAllocationType & MEM_WRITE_WATCH) != 0u;
            const bool autoWw =
                !explicitWw &&
                IsXMemWriteWatchEnabled() &&
                IsEligibleAutoWriteWatchProtect(protect);
            if (explicitWw || autoWw) {
                reserved = api.virtualAlloc2(
                    GetCurrentProcess(), lpAddress, dwSize,
                    baseReplaceFlags | MEM_WRITE_WATCH,
                    protect, nullptr, 0);
                if (reserved) {
                    replacedWithWriteWatch = true;
                }
            }
            if (!reserved) {
                reserved = api.virtualAlloc2(
                    GetCurrentProcess(), lpAddress, dwSize,
                    baseReplaceFlags,
                    protect, nullptr, 0);
            }
        }
        if (reserved && reservePlaceholder) {
            auto& state = State();
            SrwUniqueLock guard(state.mappingLock);
            SrwUniqueLock virtualGuard(state.virtualRegionLock);
            EraseOverlappingRegionsLocked(state, reinterpret_cast<uintptr_t>(reserved), dwSize);
        } else if (reserved) {
            const uintptr_t resAddr = reinterpret_cast<uintptr_t>(reserved);
            const SIZE_T alignedSize = AlignUp(dwSize, kPage4KiB);
            const SIZE_T trackedSize = (alignedSize != 0u) ? alignedSize : dwSize;
            const SIZE_T committed =
                ((flAllocationType & MEM_COMMIT) != 0u) ? trackedSize : 0u;
            auto& state = State();
            SrwUniqueLock guard(state.mappingLock);
            SrwUniqueLock virtualGuard(state.virtualRegionLock);
            EraseOverlappingRegionsLocked(state, resAddr, trackedSize);
            state.virtualRegions[resAddr] = VirtualRegionRecord{
                resAddr,
                trackedSize,
                committed,
                flAllocationType,
                flProtect,
                false,
                replacedWithWriteWatch,
                xmemFlags,
            };
            UpdateVirtualBoundsLocked(state);
            if (replacedWithWriteWatch) {
                RegisterWriteWatchRegion(state, resAddr, trackedSize, true);
            }
            if (committed != 0u) {
                state.AddVirtualBytes(committed);
            }
        }
        return reserved;
    }

    if (wantsPhysicalPlaceholder) {
        const SIZE_T pageUnit = (std::max)(ResolvePhysicalPageSize(flAllocationType), api.allocationGranularity);
        const SIZE_T alignedSize = AlignUp(dwSize, pageUnit);
        if (alignedSize == 0) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }

        void* base = nullptr;
        bool usesPlaceholders = false;
        if (api.HasPlaceholderSupport()) {
            if (lpAddress == nullptr) {
                base = AllocVirtualInXboxRange(
                    api,
                    alignedSize,
                    MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                    PAGE_NOACCESS,
                    requestedAlignment, xmemFlags);
            } else {
                base = api.virtualAlloc2(
                    GetCurrentProcess(),
                    lpAddress,
                    alignedSize,
                    MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                    PAGE_NOACCESS,
                    nullptr,
                    0u);
            }
            if (base) {
                usesPlaceholders = true;
            }
        }

        if (!base) {
            if (lpAddress == nullptr) {
                base = AllocVirtualInXboxRange(
                    api,
                    alignedSize,
                    MEM_RESERVE,
                    PAGE_NOACCESS,
                    requestedAlignment, xmemFlags);
            }
            if (!base && lpAddress) {
                base = VirtualAlloc(lpAddress, alignedSize, MEM_RESERVE, PAGE_NOACCESS);
            }
        }
        if (!base) {
            return nullptr;
        }

        const uintptr_t baseKey = reinterpret_cast<uintptr_t>(base);
        auto& state = State();
        {
            SrwUniqueLock guard(state.mappingLock);
            SrwUniqueLock virtualGuard(state.virtualRegionLock);
            // The new pool can resolve aliases before its first mapped page.
            // Publish its generation together with the complete pool bounds.
            ScopedMappingBatch publishMapping;
            EraseOverlappingRegionsLocked(state, baseKey, alignedSize);
            PlaceholderRegion region{};
            region.baseAddr = baseKey;
            region.totalSize = alignedSize;
            region.defaultPageSize = pageUnit;
            region.usesPlaceholders = usesPlaceholders;
            if (usesPlaceholders) {
                region.fastPoolSlot = RegisterFastPlaceholderPoolLocked(state, baseKey, alignedSize);
                region.fastPoolRegistered = (region.fastPoolSlot >= 0);
                if (region.fastPoolRegistered) {
                    try {
                        region.mappedPageSlots.assign(
                            alignedSize / kPage64KiB, PoolPageSlot{state.activeMappings.end()});
                    } catch (const std::bad_alloc&) {
                        // The ordered table is sufficient when the optional index cannot be allocated.
                    }
                }
            } else {
                NoteNonFastPlaceholderPoolAddedLocked();
            }
            region.segments.emplace(baseKey, PlaceholderSegment{alignedSize, false, 0});
            const bool isSlowPool = !region.fastPoolRegistered;
            state.placeholderRegions[baseKey] = std::move(region);
            if (isSlowPool) {
                UpdateNonFastPlaceholderBoundsLocked(state);
            }
            if (alignedSize >= 0x100000000ull) {
                if (g_xmemPageAuditRing.poolABase == 0ull) {
                    g_xmemPageAuditRing.poolABase = static_cast<uint64_t>(baseKey);
                    g_xmemPageAuditRing.poolASize = static_cast<uint64_t>(alignedSize);
                } else if (g_xmemPageAuditRing.poolBBase == 0ull) {
                    g_xmemPageAuditRing.poolBBase = static_cast<uint64_t>(baseKey);
                    g_xmemPageAuditRing.poolBSize = static_cast<uint64_t>(alignedSize);
                }
            }

            state.virtualRegions[baseKey] = VirtualRegionRecord{
                baseKey,
                alignedSize,
                0,
                flAllocationType,
                flProtect,
                true,
                false,
                xmemFlags,
            };
            UpdateVirtualBoundsLocked(state);
        }
        return base;
    }

    // Sanitize Xbox-only allocation flags to valid Desktop Win32 VirtualAlloc flags.
    constexpr DWORD kDesktopAllocMask =
        MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_RESET_UNDO | MEM_TOP_DOWN | MEM_WRITE_WATCH;
    const DWORD desktopAllocType = flAllocationType & kDesktopAllocMask;
    const DWORD baseAllocType = desktopAllocType & ~MEM_WRITE_WATCH;
    if (baseAllocType == 0u) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    const bool isCommitOnly =
        (baseAllocType & MEM_COMMIT) != 0u && (baseAllocType & MEM_RESERVE) == 0u;
    const DWORD desktopProtect = SanitizeWin32Protect(
        flProtect,
        (baseAllocType & MEM_COMMIT) != 0u,
        false);
    if (desktopProtect == 0u) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    const SIZE_T allocSize = AlignUp(dwSize, kPage4KiB);
    if (allocSize == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    // All physical placeholder and explicit placeholder requests have already
    // been handled above, and kDesktopAllocMask strips Xbox physical/page-size
    // flags. Every remaining MEM_RESERVE request allocates private Win32 pages
    // eligible for MEM_WRITE_WATCH (with automatic fallback if rejected).
    const bool explicitWriteWatch = (desktopAllocType & MEM_WRITE_WATCH) != 0u;
    const bool isPrivateReserve =
        (baseAllocType & MEM_RESERVE) != 0u &&
        (baseAllocType & (MEM_RESET | MEM_RESET_UNDO)) == 0u;
    const bool autoWriteWatch =
        !explicitWriteWatch &&
        isPrivateReserve &&
        IsXMemWriteWatchEnabled() &&
        IsEligibleAutoWriteWatchProtect(desktopProtect);
    const bool wantsWriteWatch =
        isPrivateReserve && (explicitWriteWatch || autoWriteWatch);

    auto tryAllocVirtual = [&](DWORD allocFlags) noexcept -> void* {
        void* ptr = nullptr;
        if (!lpAddress && (allocFlags & MEM_RESERVE) != 0u) {
            ptr = AllocVirtualInXboxRange(
                api,
                allocSize,
                allocFlags,
                desktopProtect,
                requestedAlignment, xmemFlags);
        }
        if (!ptr && (lpAddress || (allocFlags & MEM_RESERVE) == 0u)) {
            ptr = VirtualAlloc(lpAddress, allocSize, allocFlags, desktopProtect);
        }
        return ptr;
    };

    void* result = nullptr;
    bool actualWriteWatch = false;
    if (wantsWriteWatch) {
        result = tryAllocVirtual(baseAllocType | MEM_WRITE_WATCH);
        if (result) {
            actualWriteWatch = true;
        }
    }
    if (!result) {
        result = tryAllocVirtual(baseAllocType);
    }
    if (!result) {
        return nullptr;
    }

    const uintptr_t resAddr = reinterpret_cast<uintptr_t>(result);
    auto& state = State();
    {
        // Commit-only calls update the accounting record and never change
        // the managed physical mapping table.
        SrwUniqueLock mapping(state.mappingLock, std::defer_lock);
        if ((baseAllocType & MEM_RESERVE) != 0u) mapping.lock();
        SrwUniqueLock virtualGuard(state.virtualRegionLock);
        if ((baseAllocType & MEM_RESERVE) != 0u) {
            const SIZE_T committed =
                ((baseAllocType & MEM_COMMIT) != 0u) ? allocSize : 0u;
            EraseOverlappingRegionsLocked(state, resAddr, allocSize);
            state.virtualRegions[resAddr] = VirtualRegionRecord{
                resAddr,
                allocSize,
                committed,
                flAllocationType,
                flProtect,
                false,
                actualWriteWatch,
                xmemFlags,
            };
            UpdateVirtualBoundsLocked(state);
            if (actualWriteWatch) {
                RegisterWriteWatchRegion(state, resAddr, allocSize, true);
            }
            if (committed != 0u) {
                state.AddVirtualBytes(committed);
            }
        } else if (isCommitOnly) {
            auto it = state.virtualRegions.upper_bound(resAddr);
            if (it != state.virtualRegions.begin()) {
                --it;
                if (resAddr >= it->first && resAddr < it->first + it->second.regionSize) {
                    if (!it->second.isPlaceholder && !it->second.fromXMemAlloc) {
                        const SIZE_T previous = it->second.committedBytes;
                        const SIZE_T current = QueryCommittedBytes(it->second);
                        it->second.committedBytes = current;
                        if (current > previous) {
                            state.AddVirtualBytes(current - previous);
                        } else if (current < previous) {
                            state.SubVirtualBytes(previous - current);
                        }
                    }
                }
            }
        }
    }

    return result;
}

} // namespace

extern "C" {

PVOID WINAPI XMemVirtualAlloc(PVOID lpAddress, SIZE_T dwSize, DWORD flAllocationType,
                            ULONGLONG xmemFlags, DWORD flProtect) {
    EnsureTitleHooksLoadedOutsideDllMain();
    const auto result = VirtualAllocImpl(lpAddress, dwSize, flAllocationType, xmemFlags, flProtect);
    if (IsXMemTraceEnabled()) {
        const DWORD error = result ? ERROR_SUCCESS : GetLastError();
        pc_compat::Trace("[pc_compat] XMemVirtualAlloc address=%p bytes=0x%zX type=0x%08lX flags=0x%llX protect=0x%08lX -> %p Win32=%lu",
                         lpAddress, dwSize, flAllocationType, xmemFlags, flProtect, result, error);
    }
    return result;
}

static SIZE_T QueryLocalMemory(
    LPCVOID lpAddress,
    PMEMORY_BASIC_INFORMATION lpBuffer,
    SIZE_T dwLength) {
    auto& state = State();
    if (lpAddress && state.deferredUnmap.HasPendingCount()) {
        const uintptr_t qAddr = reinterpret_cast<uintptr_t>(lpAddress);
        const uintptr_t pageStart = qAddr & ~(kPage64KiB - 1u);
        const uintptr_t pageEnd = (pageStart <= (std::numeric_limits<uintptr_t>::max)() - kPage64KiB)
            ? (pageStart + kPage64KiB)
            : (std::numeric_limits<uintptr_t>::max)();
        if (state.deferredUnmap.HasOverlappingPending(pageStart, pageEnd)) {
            // Drain blocking UnmapViewOfFile2 work outside mappingLock so concurrent
            // UMA/mapping readers are not stalled behind OS unmap completion.
            state.deferredUnmap.DrainRange(pageStart, pageEnd);
            SrwUniqueLock drainGuard(state.mappingLock);
            DrainDeferredUnmapsRangeLocked(state, pageStart, pageEnd);
            if (PlaceholderRegion* region = FindEnclosingPlaceholderRegionLocked(state, pageStart, kPage64KiB)) {
                auto segIt = region->segments.upper_bound(pageStart);
                if (segIt != region->segments.begin()) {
                    --segIt;
                    if (!segIt->second.isMapped && !segIt->second.isPendingUnmap) {
                        CoalesceUnmappedSegmentLocked(*region, segIt);
                    }
                }
            }
        }
    }
    const SIZE_T queried = VirtualQuery(lpAddress, lpBuffer, dwLength);
    if (queried == 0 || !lpBuffer || dwLength < sizeof(MEMORY_BASIC_INFORMATION)) {
        return queried;
    }

    const uintptr_t queryAddr = reinterpret_cast<uintptr_t>(lpAddress);

    if (lpBuffer->State == MEM_FREE) {
        // Lock-free fast reject for addresses outside any tracked virtual region.
        if (IsOutsideVirtualBoundsLockFree(state, queryAddr)) {
            return queried;
        }
        // Verify under shared lock first before escalating to exclusive prune.
        bool needsPrune = false;
        {
            SrwSharedLock sguard(state.virtualRegionLock);
            auto it = state.virtualRegions.upper_bound(queryAddr);
            if (it != state.virtualRegions.begin()) {
                --it;
                if (queryAddr >= it->first && queryAddr < it->first + it->second.regionSize) {
                    needsPrune = true;
                }
            }
        }
        if (!needsPrune) {
            return queried;
        }
        // Prune any stale record if caller freed the region via Win32 VirtualFree.
        SrwUniqueLock guard(state.mappingLock);
        SrwUniqueLock virtualGuard(state.virtualRegionLock);
        auto it = state.virtualRegions.upper_bound(queryAddr);
        if (it != state.virtualRegions.begin()) {
            --it;
            if (queryAddr >= it->first && queryAddr < it->first + it->second.regionSize) {
                // An allocation can replace the region between the first
                // Win32 query and acquisition of the exclusive locks.
                MEMORY_BASIC_INFORMATION current{};
                if (!VirtualQuery(lpAddress, &current, sizeof(current)) || current.State != MEM_FREE) {
                    return queried;
                }
                state.SubVirtualBytes(it->second.committedBytes);
                if (it->second.isPlaceholder) {
                    const auto phIt = state.placeholderRegions.find(it->first);
                    if (phIt != state.placeholderRegions.end()) {
                        const bool wasFast = phIt->second.fastPoolRegistered;
                        if (wasFast) {
                            UnregisterFastPlaceholderPoolLocked(phIt->first);
                        } else {
                            NoteNonFastPlaceholderPoolRemovedLocked();
                        }
                        state.placeholderRegions.erase(phIt);
                        if (!wasFast) {
                            UpdateNonFastPlaceholderBoundsLocked(state);
                        }
                    }
                }
                if (it->second.hasWriteWatch) {
                    UnregisterWriteWatchRegion(state, it->first);
                }
                state.virtualRegions.erase(it);
                UpdateVirtualBoundsLocked(state);
            }
        }
        return queried;
    }

    return queried;
}

BOOL WINAPI XMemVirtualQuery(HANDLE process, PVOID address, XMemBasicInformation* buffer) {
    if (!buffer || !process) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    const bool local = GetProcessId(process) == GetCurrentProcessId();
    if (local ? !QueryLocalMemory(address, &mbi, sizeof(mbi))
              : !VirtualQueryEx(process, address, &mbi, sizeof(mbi))) {
        return FALSE;
    }
    XMemBasicInformation result{};
    result.BaseAddress = mbi.BaseAddress;
    result.AllocationBase = mbi.AllocationBase;
    result.AllocationProtect = mbi.AllocationProtect;
    result.RegionSize = mbi.RegionSize;
    result.State = mbi.State;
    result.Protect = mbi.Protect;
    result.Type = mbi.Type;
    const auto va = reinterpret_cast<uintptr_t>(address);
    if (local && mbi.State != MEM_FREE && !IsOutsideVirtualBoundsLockFree(State(), va)) {
        auto& state = State();
        SrwSharedLock guard(state.virtualRegionLock);
        auto it = state.virtualRegions.upper_bound(va);
        if (it != state.virtualRegions.begin()) {
            --it;
            if (va - it->first < it->second.regionSize) {
                const bool recordMatches = it->second.isPlaceholder ||
                    IsPrivateVirtualRecordLive(
                        it->first, it->second.originalProtect, it->second.fromXMemAlloc, mbi);
                if (recordMatches) {
                    result.XMemFlags = it->second.xmemFlags;
                    result.AllocationProtect = it->second.originalProtect;
                    if (mbi.State == MEM_COMMIT) {
                        result.Protect = (mbi.Protect & ~kXboxPageGraphicsMask) |
                            (it->second.originalProtect & kXboxPageGraphicsMask);
                    }
                }
            }
        }
    }
    *buffer = result;
    return TRUE;
}

} // extern "C"
