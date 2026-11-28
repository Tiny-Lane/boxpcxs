#include "acphal_internal.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <limits>
#include <utility>

namespace pc_compat::acphal_internal {

ApuHeapManager& ApuHeapManager::Instance() noexcept
{
    static ApuHeapManager manager;
    return manager;
}

HRESULT ApuHeapManager::CreateHeap(UINT32 cachedSizeInBytes, UINT32 nonCachedSizeInBytes)
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    EnsureSystemGranularityLocked();

    if (!initialized_) {
        size_t cachedTarget = 0;
        if (cachedSizeInBytes == 0u) {
            cachedTarget = kDefaultCachedHeapBytes;
        } else if (!AlignUpSize(cachedSizeInBytes, allocGranularity_, &cachedTarget)) {
            return E_OUTOFMEMORY;
        }

        size_t nonCachedTarget = 0;
        if (nonCachedSizeInBytes == 0u) {
            nonCachedTarget = kDefaultNonCachedHeapBytes;
        } else if (!AlignUpSize(nonCachedSizeInBytes, allocGranularity_, &nonCachedTarget)) {
            return E_OUTOFMEMORY;
        }

        const APU_ADDRESS savedNextApu = nextApuAddress_;
        const size_t savedSegCount = segments_.size();

        HRESULT hr = CreateSegmentLocked(PoolKind::Cached, cachedTarget,
                                         static_cast<uint32_t>(allocGranularity_));
        if (FAILED(hr)) {
            return hr;
        }

        hr = CreateSegmentLocked(PoolKind::NonCached, nonCachedTarget,
                                 static_cast<uint32_t>(allocGranularity_));
        if (FAILED(hr)) {
            RollbackSegmentsLocked(savedSegCount, savedNextApu);
            return hr;
        }

        initialized_ = true;
        return S_OK;
    }

    size_t currentCached = 0;
    size_t currentNonCached = 0;
    for (const HeapSegment& seg : segments_) {
        if (seg.pool == PoolKind::Cached) {
            currentCached += seg.capacity;
        } else {
            currentNonCached += seg.capacity;
        }
    }

    const APU_ADDRESS savedNextApu = nextApuAddress_;
    const size_t savedSegCount = segments_.size();

    if (cachedSizeInBytes > currentCached) {
        size_t delta = 0;
        if (!AlignUpSize(static_cast<size_t>(cachedSizeInBytes) - currentCached,
                         allocGranularity_, &delta)) {
            return E_OUTOFMEMORY;
        }
        const HRESULT hr = CreateSegmentLocked(PoolKind::Cached, delta,
                                               static_cast<uint32_t>(allocGranularity_));
        if (FAILED(hr)) {
            return hr;
        }
    }

    if (nonCachedSizeInBytes > currentNonCached) {
        size_t delta = 0;
        if (!AlignUpSize(static_cast<size_t>(nonCachedSizeInBytes) - currentNonCached,
                         allocGranularity_, &delta)) {
            RollbackSegmentsLocked(savedSegCount, savedNextApu);
            return E_OUTOFMEMORY;
        }
        const HRESULT hr = CreateSegmentLocked(PoolKind::NonCached, delta,
                                               static_cast<uint32_t>(allocGranularity_));
        if (FAILED(hr)) {
            RollbackSegmentsLocked(savedSegCount, savedNextApu);
            return hr;
        }
    }

    return S_OK;
}

HRESULT ApuHeapManager::Alloc(void** virtualAddress,
                              APU_ADDRESS* apuAddress,
                              UINT32 sizeInBytes,
                              UINT32 alignmentInBytes,
                              UINT32 flags,
                              bool shapeContext)
{
    if (virtualAddress) {
        *virtualAddress = nullptr;
    }
    if (apuAddress) {
        *apuAddress = APU_INVALID_ADDRESS;
    }
    if (!virtualAddress || sizeInBytes == 0u || sizeInBytes > kMaxSingleAllocBytes) {
        return E_INVALIDARG;
    }
    if (alignmentInBytes != 0u &&
        (!IsPowerOfTwo(alignmentInBytes) || (alignmentInBytes & 0x3u) != 0u ||
         alignmentInBytes > kMaxAlignmentBytes)) {
        return E_INVALIDARG;
    }
    if (flags != 0u && flags != APU_ALLOC_CACHED && flags != APU_ALLOC_NONCACHED) {
        return E_INVALIDARG;
    }

    const uint32_t effectiveAlign =
        (alignmentInBytes < APU_MINIMUM_ALIGNMENT) ? APU_MINIMUM_ALIGNMENT : alignmentInBytes;
    const PoolKind pool =
        (flags == APU_ALLOC_NONCACHED) ? PoolKind::NonCached : PoolKind::Cached;

    std::unique_lock<std::shared_mutex> lock(mutex_);
    EnsureSystemGranularityLocked();

    if (!initialized_) {
        const HRESULT initHr = LazyInitLocked();
        if (FAILED(initHr)) {
            return initHr;
        }
    }

    for (size_t i = 0; i < segments_.size(); ++i) {
        if (segments_[i].pool != pool) {
            continue;
        }
        const HRESULT hr = TryAllocFromSegmentLocked(i, sizeInBytes, effectiveAlign,
                                                     virtualAddress, apuAddress, shapeContext);
        if (hr == S_OK) {
            return S_OK;
        }
        if (hr != E_PENDING) {
            return hr;
        }
    }

    size_t growBytes = (std::max)(kGrowthSegmentBytes, static_cast<size_t>(sizeInBytes));
    if (effectiveAlign > allocGranularity_) {
        if (growBytes > (std::numeric_limits<size_t>::max)() - effectiveAlign) {
            return E_OUTOFMEMORY;
        }
        growBytes += effectiveAlign;
    }
    size_t alignedGrowBytes = 0;
    if (!AlignUpSize(growBytes, allocGranularity_, &alignedGrowBytes)) {
        return E_OUTOFMEMORY;
    }

    const HRESULT segHr = CreateSegmentLocked(pool, alignedGrowBytes, effectiveAlign);
    if (FAILED(segHr)) {
        return segHr;
    }

    const size_t newIdx = segments_.size() - 1u;
    const HRESULT allocHr = TryAllocFromSegmentLocked(newIdx, sizeInBytes, effectiveAlign,
                                                      virtualAddress, apuAddress, shapeContext);
    return (allocHr == S_OK) ? S_OK : E_OUTOFMEMORY;
}

HRESULT ApuHeapManager::Free(void* virtualAddress, bool shapeContext)
{
    if (!virtualAddress) {
        return E_INVALIDARG;
    }

    const uintptr_t key = reinterpret_cast<uintptr_t>(virtualAddress);
    std::unique_lock<std::shared_mutex> lock(mutex_);

    const auto vIt = std::lower_bound(
        virtSorted_.begin(), virtSorted_.end(), key,
        [](const AllocRecord& r, uintptr_t target) noexcept { return r.virtStart < target; });
    if (vIt == virtSorted_.end() || vIt->virtStart != key || vIt->shapeContext != shapeContext) {
        return E_INVALIDARG;
    }

    const AllocRecord rec = *vIt;
    virtSorted_.erase(vIt);
    const auto aIt = std::lower_bound(
        apuSorted_.begin(), apuSorted_.end(), rec.apuStart,
        [](const AllocRecord& r, APU_ADDRESS target) noexcept { return r.apuStart < target; });
    if (aIt != apuSorted_.end() && aIt->apuStart == rec.apuStart) {
        apuSorted_.erase(aIt);
    }
    AudioHostController::Instance().UnregisterApuMapping(virtualAddress);

    ReturnRangeToSegmentLocked(segments_[rec.segmentIndex], rec.offsetInSegment, rec.size);
    return S_OK;
}

APU_ADDRESS ApuHeapManager::MapVirtual(const void* virtualAddress) const noexcept
{
    if (!virtualAddress) {
        return APU_INVALID_ADDRESS;
    }

    const uintptr_t addr = reinterpret_cast<uintptr_t>(virtualAddress);
    std::shared_lock<std::shared_mutex> lock(mutex_);

    if (virtSorted_.empty()) {
        return APU_INVALID_ADDRESS;
    }
    const AllocRecord* found = nullptr;
    if (virtSorted_.size() <= 16u) {
        for (const AllocRecord& rec : virtSorted_) {
            if (addr < rec.virtStart) {
                break;
            }
            if ((addr - rec.virtStart) < rec.size) {
                found = &rec;
                break;
            }
        }
    } else {
        auto it = std::upper_bound(
            virtSorted_.begin(), virtSorted_.end(), addr,
            [](uintptr_t target, const AllocRecord& r) noexcept { return target < r.virtStart; });
        if (it != virtSorted_.begin()) {
            const AllocRecord& rec = *(--it);
            if ((addr - rec.virtStart) < rec.size) {
                found = &rec;
            }
        }
    }
    if (!found) {
        return APU_INVALID_ADDRESS;
    }
    return found->apuStart + static_cast<APU_ADDRESS>(addr - found->virtStart);
}

void* ApuHeapManager::MapApu(APU_ADDRESS apuAddress) const noexcept
{
    if (apuAddress == APU_INVALID_ADDRESS) {
        return nullptr;
    }

    std::shared_lock<std::shared_mutex> lock(mutex_);

    const AllocRecord* rec = FindApuRangeLocked(apuAddress, 1u);
    if (!rec) {
        return nullptr;
    }
    const uint32_t offset = apuAddress - rec->apuStart;
    return reinterpret_cast<void*>(rec->virtStart + static_cast<uintptr_t>(offset));
}

bool ApuHeapManager::IsVirtualValid(const void* virtualAddress,
                                    UINT32 physicalAlignmentInBytes) const noexcept
{
    if (!virtualAddress || !IsPowerOfTwo(physicalAlignmentInBytes)) {
        return false;
    }
    const APU_ADDRESS apuAddr = MapVirtual(virtualAddress);
    if (apuAddr == APU_INVALID_ADDRESS) {
        return false;
    }
    return (apuAddr & (physicalAlignmentInBytes - 1u)) == 0u;
}

bool ApuHeapManager::IsApuRangeValid(APU_ADDRESS apuAddress, size_t sizeInBytes) const noexcept
{
    if (apuAddress == APU_INVALID_ADDRESS || sizeInBytes == 0u) {
        return false;
    }

    std::shared_lock<std::shared_mutex> lock(mutex_);
    void* dummy = nullptr;
    return ResolveApuRangeLocked(apuAddress, sizeInBytes, &dummy);
}

HRESULT ApuHeapManager::CopyApuMemory(APU_ADDRESS srcApu, APU_ADDRESS dstApu, size_t sizeInBytes) const noexcept
{
    if (srcApu == APU_INVALID_ADDRESS || dstApu == APU_INVALID_ADDRESS || sizeInBytes == 0u) {
        return E_INVALIDARG;
    }

    std::shared_lock<std::shared_mutex> lock(mutex_);
    void* srcVirt = nullptr;
    void* dstVirt = nullptr;
    if (!ResolveApuRangeLocked(srcApu, sizeInBytes, &srcVirt) ||
        !ResolveApuRangeLocked(dstApu, sizeInBytes, &dstVirt)) {
        return E_INVALIDARG;
    }

    std::memmove(dstVirt, srcVirt, sizeInBytes);
    return S_OK;
}

ApuHeapManager::PinnedRanges::PinnedRanges(ApuHeapManager& heap)
    : heap_(heap), lock_(heap.mutex_)
{
}

const AllocRecord* ApuHeapManager::PinnedRanges::Find(APU_ADDRESS address, UINT32 size) const noexcept
{
    return heap_.FindApuRangeLocked(address, size);
}

void ApuHeapManager::Shutdown() noexcept
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto& hostCtrl = AudioHostController::Instance();
    for (const AllocRecord& rec : virtSorted_) {
        hostCtrl.UnregisterApuMapping(reinterpret_cast<void*>(rec.virtStart));
    }
    virtSorted_.clear();
    apuSorted_.clear();
    for (HeapSegment& seg : segments_) {
        if (seg.virtBase) {
            VirtualFree(seg.virtBase, 0, MEM_RELEASE);
            seg.virtBase = nullptr;
        }
    }
    segments_.clear();
    nextApuAddress_ = APU_ADDRESS_BASE_DEFAULT;
    initialized_ = false;
}

void ApuHeapManager::EnsureSystemGranularityLocked() noexcept
{
    if (granularityQueried_) {
        return;
    }
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    pageSize_ = (info.dwPageSize != 0u) ? static_cast<size_t>(info.dwPageSize) : APU_PAGE_SIZE;
    allocGranularity_ = (info.dwAllocationGranularity != 0u)
                            ? static_cast<size_t>(info.dwAllocationGranularity)
                            : (64u * 1024u);
    granularityQueried_ = true;
}

HRESULT ApuHeapManager::LazyInitLocked()
{
    const APU_ADDRESS savedNextApu = nextApuAddress_;
    const size_t savedSegCount = segments_.size();

    HRESULT hr = CreateSegmentLocked(PoolKind::Cached, kDefaultCachedHeapBytes,
                                     static_cast<uint32_t>(allocGranularity_));
    if (FAILED(hr)) {
        return hr;
    }

    hr = CreateSegmentLocked(PoolKind::NonCached, kDefaultNonCachedHeapBytes,
                             static_cast<uint32_t>(allocGranularity_));
    if (FAILED(hr)) {
        RollbackSegmentsLocked(savedSegCount, savedNextApu);
        return hr;
    }

    initialized_ = true;
    return S_OK;
}

void ApuHeapManager::RollbackSegmentsLocked(size_t savedSegCount, APU_ADDRESS savedNextApu) noexcept
{
    while (segments_.size() > savedSegCount) {
        if (segments_.back().virtBase) {
            VirtualFree(segments_.back().virtBase, 0, MEM_RELEASE);
        }
        segments_.pop_back();
    }
    nextApuAddress_ = savedNextApu;
}

HRESULT ApuHeapManager::CreateSegmentLocked(PoolKind pool, size_t capacityBytes, uint32_t requiredAlignment)
{
    size_t alignedCapacity = 0;
    if (!AlignUpSize(capacityBytes, allocGranularity_, &alignedCapacity) ||
        alignedCapacity == 0u ||
        alignedCapacity > static_cast<size_t>(APU_ADDRESS_MAX_LIMIT - APU_ADDRESS_BASE_DEFAULT)) {
        return E_OUTOFMEMORY;
    }

    const uint64_t alignStep =
        (requiredAlignment > allocGranularity_) ? static_cast<uint64_t>(requiredAlignment)
                                                : static_cast<uint64_t>(allocGranularity_);
    uint64_t worstCaseBase = 0;
    if (!AlignUpU64(static_cast<uint64_t>(nextApuAddress_), alignStep, &worstCaseBase)) {
        return E_OUTOFMEMORY;
    }
    if (worstCaseBase + static_cast<uint64_t>(alignedCapacity) >
        static_cast<uint64_t>(APU_ADDRESS_MAX_LIMIT)) {
        return E_OUTOFMEMORY;
    }

    void* reserved = VirtualAlloc(nullptr, alignedCapacity, MEM_RESERVE, PAGE_NOACCESS);
    if (!reserved) {
        return E_OUTOFMEMORY;
    }

    uint64_t apuBase64 = 0;
    if (requiredAlignment <= allocGranularity_) {
        if (!AlignUpU64(static_cast<uint64_t>(nextApuAddress_),
                        static_cast<uint64_t>(allocGranularity_), &apuBase64)) {
            VirtualFree(reserved, 0, MEM_RELEASE);
            return E_OUTOFMEMORY;
        }
    } else {
        // Match virtual base low bits modulo requiredAlignment so aligning virtAddr also aligns apuAddr.
        const uint64_t virtMod =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(reserved) &
                                  (static_cast<uintptr_t>(requiredAlignment) - 1u));
        uint64_t alignedApu = 0;
        if (!AlignUpU64(static_cast<uint64_t>(nextApuAddress_),
                        static_cast<uint64_t>(requiredAlignment), &alignedApu)) {
            VirtualFree(reserved, 0, MEM_RELEASE);
            return E_OUTOFMEMORY;
        }
        apuBase64 = alignedApu + virtMod;
    }

    if (apuBase64 < static_cast<uint64_t>(APU_ADDRESS_BASE_DEFAULT) ||
        apuBase64 + static_cast<uint64_t>(alignedCapacity) >
            static_cast<uint64_t>(APU_ADDRESS_MAX_LIMIT)) {
        VirtualFree(reserved, 0, MEM_RELEASE);
        return E_OUTOFMEMORY;
    }

    HeapSegment seg{};
    seg.pool = pool;
    seg.virtBase = static_cast<uint8_t*>(reserved);
    seg.apuBase = static_cast<APU_ADDRESS>(apuBase64);
    seg.capacity = alignedCapacity;
    seg.freeList.push_back(FreeRange{0u, alignedCapacity});

    segments_.push_back(std::move(seg));
    nextApuAddress_ = static_cast<APU_ADDRESS>(apuBase64 + alignedCapacity);
    return S_OK;
}

// Returns S_OK on success, E_PENDING if segment cannot satisfy request, or E_OUTOFMEMORY on commit failure.
HRESULT ApuHeapManager::TryAllocFromSegmentLocked(size_t segIndex,
                                                  uint32_t sizeInBytes,
                                                  uint32_t effectiveAlign,
                                                  void** outVirt,
                                                  APU_ADDRESS* outApu,
                                                  bool shapeContext)
{
    HeapSegment& seg = segments_[segIndex];
    const uintptr_t segVirtBase = reinterpret_cast<uintptr_t>(seg.virtBase);

    for (size_t idx = 0; idx < seg.freeList.size(); ++idx) {
        const FreeRange range = seg.freeList[idx];
        if (range.size < sizeInBytes) {
            continue;
        }

        const uintptr_t rawVirt = segVirtBase + range.offset;
        size_t alignedVirtSizeT = 0;
        if (!AlignUpSize(rawVirt, effectiveAlign, &alignedVirtSizeT)) {
            continue;
        }
        const uintptr_t alignedVirt = alignedVirtSizeT;
        const size_t pad = alignedVirt - rawVirt;
        if (pad > range.size || (range.size - pad) < sizeInBytes) {
            continue;
        }

        const size_t allocOffset = range.offset + pad;
        const APU_ADDRESS apuAddr = seg.apuBase + static_cast<APU_ADDRESS>(allocOffset);
        if ((apuAddr & (effectiveAlign - 1u)) != 0u) {
            // Segment virtual/APU congruence cannot simultaneously satisfy alignments > 64 KiB.
            continue;
        }

        const size_t commitStart = AlignDownSize(alignedVirt, pageSize_);
        size_t commitEnd = 0;
        if (!AlignUpSize(alignedVirt + sizeInBytes, pageSize_, &commitEnd)) {
            return E_OUTOFMEMORY;
        }

        if (!VirtualAlloc(reinterpret_cast<void*>(commitStart),
                          commitEnd - commitStart,
                          MEM_COMMIT,
                          PAGE_READWRITE)) {
            return E_OUTOFMEMORY;
        }

        void* const ptr = reinterpret_cast<void*>(alignedVirt);
        std::memset(ptr, 0, sizeInBytes);

        const size_t tailOffset = allocOffset + sizeInBytes;
        const size_t tailSize = (range.offset + range.size) - tailOffset;

        if (pad > 0u && tailSize > 0u) {
            seg.freeList[idx] = FreeRange{range.offset, pad};
            seg.freeList.insert(seg.freeList.begin() + static_cast<ptrdiff_t>(idx + 1u),
                                FreeRange{tailOffset, tailSize});
        } else if (pad > 0u) {
            seg.freeList[idx] = FreeRange{range.offset, pad};
        } else if (tailSize > 0u) {
            seg.freeList[idx] = FreeRange{tailOffset, tailSize};
        } else {
            seg.freeList.erase(seg.freeList.begin() + static_cast<ptrdiff_t>(idx));
        }

        AllocRecord rec{};
        rec.virtStart = alignedVirt;
        rec.apuStart = apuAddr;
        rec.size = sizeInBytes;
        rec.segmentIndex = segIndex;
        rec.offsetInSegment = allocOffset;
        rec.pool = seg.pool;
        rec.shapeContext = shapeContext;

        const auto vPos = std::lower_bound(
            virtSorted_.begin(), virtSorted_.end(), rec.virtStart,
            [](const AllocRecord& r, uintptr_t target) noexcept { return r.virtStart < target; });
        virtSorted_.insert(vPos, rec);
        const auto aPos = std::lower_bound(
            apuSorted_.begin(), apuSorted_.end(), rec.apuStart,
            [](const AllocRecord& r, APU_ADDRESS target) noexcept { return r.apuStart < target; });
        apuSorted_.insert(aPos, rec);

        const UINT32 regFlags = (seg.pool == PoolKind::NonCached) ? APU_ALLOC_NONCACHED : APU_ALLOC_CACHED;
        AudioHostController::Instance().RegisterApuMapping(ptr, apuAddr, sizeInBytes, regFlags);

        *outVirt = ptr;
        if (outApu) {
            *outApu = apuAddr;
        }
        return S_OK;
    }

    return E_PENDING;
}

void ApuHeapManager::ReturnRangeToSegmentLocked(HeapSegment& seg, size_t offset, size_t size)
{
    auto& fl = seg.freeList;
    auto pos = std::lower_bound(
        fl.begin(), fl.end(), offset,
        [](const FreeRange& r, size_t targetOffset) { return r.offset < targetOffset; });

    if (pos != fl.begin()) {
        auto prev = std::prev(pos);
        if (prev->offset + prev->size == offset) {
            prev->size += size;
            if (pos != fl.end() && prev->offset + prev->size == pos->offset) {
                prev->size += pos->size;
                fl.erase(pos);
            }
            return;
        }
    }

    if (pos != fl.end() && offset + size == pos->offset) {
        pos->offset = offset;
        pos->size += size;
        return;
    }

    fl.insert(pos, FreeRange{offset, size});
}

const AllocRecord* ApuHeapManager::FindApuRangeLocked(APU_ADDRESS apuAddress, size_t sizeInBytes) const noexcept
{
    if (sizeInBytes == 0u || apuSorted_.empty()) {
        return nullptr;
    }
    if (apuSorted_.size() <= 16u) {
        for (const AllocRecord& rec : apuSorted_) {
            if (apuAddress < rec.apuStart) {
                break;
            }
            const size_t offset = static_cast<size_t>(apuAddress - rec.apuStart);
            if (offset < rec.size && sizeInBytes <= (rec.size - offset)) {
                return &rec;
            }
        }
        return nullptr;
    }
    auto it = std::upper_bound(
        apuSorted_.begin(), apuSorted_.end(), apuAddress,
        [](APU_ADDRESS target, const AllocRecord& r) noexcept { return target < r.apuStart; });
    if (it == apuSorted_.begin()) {
        return nullptr;
    }
    --it;
    const AllocRecord& rec = *it;
    const size_t offset = static_cast<size_t>(apuAddress - rec.apuStart);
    if (offset >= rec.size || sizeInBytes > (rec.size - offset)) {
        return nullptr;
    }
    return &rec;
}

bool ApuHeapManager::ResolveApuRangeLocked(APU_ADDRESS apuAddress, size_t sizeInBytes, void** outVirt) const noexcept
{
    const AllocRecord* rec = FindApuRangeLocked(apuAddress, sizeInBytes);
    if (!rec) {
        return false;
    }
    *outVirt = reinterpret_cast<void*>(rec->virtStart + (apuAddress - rec->apuStart));
    return true;
}

} // namespace pc_compat::acphal_internal
