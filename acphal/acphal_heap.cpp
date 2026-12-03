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
    if (initialized_) {
        return APU_E_HEAP_ALREADY_ALLOCATED;
    }
    if (cachedSizeInBytes == 0u) {
        return E_INVALIDARG;
    }
    EnsureSystemGranularityLocked();

    const APU_ADDRESS savedNextApu = nextApuAddress_;
    const size_t savedSegCount = segments_.size();
    HRESULT hr = CreateSegmentLocked(PoolKind::Cached, cachedSizeInBytes);
    if (FAILED(hr)) {
        return hr;
    }
    hr = CreateSegmentLocked(PoolKind::NonCached,
                             nonCachedSizeInBytes == 0u ? kDefaultNonCachedHeapBytes : nonCachedSizeInBytes);
    if (FAILED(hr)) {
        RollbackSegmentsLocked(savedSegCount, savedNextApu);
        return hr;
    }
    initialized_ = true;
    return S_OK;
}

HRESULT ApuHeapManager::EnsureInitialized()
{
    if (initialized_.load(std::memory_order_acquire)) return S_OK;
    std::unique_lock lock(mutex_);
    if (initialized_) return S_OK;
    EnsureSystemGranularityLocked();
    return LazyInitLocked();
}

HRESULT ApuHeapManager::GetState(ApuHeapState* state, UINT32 flags) const noexcept
{
    if (!state || (flags != APU_ALLOC_CACHED && flags != APU_ALLOC_NONCACHED)) return E_INVALIDARG;
    const PoolKind pool = flags == APU_ALLOC_CACHED ? PoolKind::Cached : PoolKind::NonCached;
    ApuHeapState out{};
    std::shared_lock lock(mutex_);
    if (!initialized_) return APU_E_HEAP_NOT_ALLOCATED;
    for (const auto& seg : segments_) {
        if (seg.pool != pool) continue;
        size_t freeBytes = 0u;
        for (const auto& range : seg.freeList) {
            freeBytes += range.size;
            out.maximumBlockSizeAvailable = std::max(out.maximumBlockSizeAvailable, static_cast<UINT32>(range.size));
        }
        out.bytesFree += static_cast<UINT32>(freeBytes);
        out.bytesAllocated += static_cast<UINT32>(seg.capacity - freeBytes);
        out.allocationCount += static_cast<UINT32>(seg.allocationCount);
    }
    // Alignment padding stays on the free list, so no bytes are permanently lost.
    return SafeCopyBytes(state, &out, sizeof(out)) ? S_OK : E_INVALIDARG;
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
    if (!IsPowerOfTwo(alignmentInBytes) || (alignmentInBytes & 0x3u) != 0u ||
        alignmentInBytes > kMaxAlignmentBytes) {
        return E_INVALIDARG;
    }
    if (flags != APU_ALLOC_CACHED && flags != APU_ALLOC_NONCACHED) {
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

    // The process heap has a fixed budget; exhaustion must not silently grow it.
    return E_OUTOFMEMORY;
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

    auto& seg = segments_[rec.segmentIndex];
    ReturnRangeToSegmentLocked(seg, rec.offsetInSegment, rec.size);
    --seg.allocationCount;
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
    const size_t sysGranularity = (info.dwAllocationGranularity != 0u)
                                      ? static_cast<size_t>(info.dwAllocationGranularity)
                                      : (64u * 1024u);
    allocGranularity_ = (std::max)(sysGranularity, static_cast<size_t>(64u * 1024u));
    granularityQueried_ = true;
}

HRESULT ApuHeapManager::LazyInitLocked()
{
    const APU_ADDRESS savedNextApu = nextApuAddress_;
    const size_t savedSegCount = segments_.size();

    HRESULT hr = CreateSegmentLocked(PoolKind::Cached, kDefaultCachedHeapBytes);
    if (FAILED(hr)) {
        return hr;
    }

    hr = CreateSegmentLocked(PoolKind::NonCached, kDefaultNonCachedHeapBytes);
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

HRESULT ApuHeapManager::CreateSegmentLocked(PoolKind pool, size_t capacityBytes)
{
    size_t alignedCapacity = 0;
    if (!AlignUpSize(capacityBytes, allocGranularity_, &alignedCapacity) ||
        alignedCapacity == 0u ||
        alignedCapacity > static_cast<size_t>(APU_ADDRESS_MAX_LIMIT - APU_ADDRESS_BASE_DEFAULT)) {
        return E_OUTOFMEMORY;
    }

    void* reserved = VirtualAlloc(nullptr, alignedCapacity, MEM_RESERVE, PAGE_NOACCESS);
    if (!reserved) {
        return E_OUTOFMEMORY;
    }

    // Select the first non-overlapping synthetic address with the same low
    // bits as the host reservation for every supported power-of-two alignment.
    // Otherwise an aligned VA can never have an aligned APU alias.
    const uint64_t mask = static_cast<uint64_t>(kMaxAlignmentBytes) - 1u;
    const uint64_t next = nextApuAddress_;
    const uint64_t virt = reinterpret_cast<uintptr_t>(reserved);
    const uint64_t apuBase64 = next + ((virt - next) & mask);

    if (apuBase64 < static_cast<uint64_t>(APU_ADDRESS_BASE_DEFAULT) ||
        apuBase64 + static_cast<uint64_t>(alignedCapacity) >
            static_cast<uint64_t>(APU_ADDRESS_MAX_LIMIT)) {
        VirtualFree(reserved, 0, MEM_RELEASE);
        return E_OUTOFMEMORY;
    }

    // Xbox APU physical heaps are backed in 64 KiB granularity (matching
    // allocGranularity_), so expose the aligned reservation while keeping a
    // fixed budget without unbounded growth.
    HeapSegment seg{};
    seg.pool = pool;
    seg.virtBase = static_cast<uint8_t*>(reserved);
    seg.apuBase = static_cast<APU_ADDRESS>(apuBase64);
    seg.capacity = alignedCapacity;
    try {
        seg.freeList.push_back(FreeRange{0u, alignedCapacity});
        segments_.push_back(std::move(seg));
    } catch (const std::bad_alloc&) {
        VirtualFree(reserved, 0, MEM_RELEASE);
        return E_OUTOFMEMORY;
    }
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
            // Defensive check: every supported alignment must preserve alias congruence.
            continue;
        }

        const size_t commitStart = AlignDownSize(alignedVirt, pageSize_);
        size_t commitEnd = 0;
        if (!AlignUpSize(alignedVirt + sizeInBytes, pageSize_, &commitEnd)) {
            return E_OUTOFMEMORY;
        }

        // Reserve every fallible metadata allocation before publishing either
        // index. Free never allocates: a segment reserves room for its maximum
        // possible free-range count while accepting each allocation.
        const auto reserveFor = [](auto& values, size_t needed) {
            if (values.capacity() < needed) values.reserve(std::max(needed, values.capacity() * 2u));
        };
        try {
            reserveFor(virtSorted_, virtSorted_.size() + 1u);
            reserveFor(apuSorted_, apuSorted_.size() + 1u);
            reserveFor(seg.freeList, seg.allocationCount + 2u);
        } catch (const std::bad_alloc&) {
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
        const UINT32 regFlags = (seg.pool == PoolKind::NonCached) ? APU_ALLOC_NONCACHED : APU_ALLOC_CACHED;
        const HRESULT registered = AudioHostController::Instance().RegisterApuMapping(ptr, apuAddr, sizeInBytes, regFlags);
        if (FAILED(registered)) return registered;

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

        ++seg.allocationCount;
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
