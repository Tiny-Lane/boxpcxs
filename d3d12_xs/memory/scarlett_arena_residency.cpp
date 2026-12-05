#include "scarlett_page_directory_internal.h"
#include "../scarlett_vram_budget.h"
#include "scarlett_backing_budget.h"

namespace pc_compat {

using namespace page_dir_detail;

namespace {

std::atomic<ScarlettTranslatedPageDirectory::SubmissionDrainFn> g_submissionDrain{nullptr};
std::atomic<void*> g_submissionDrainContext{nullptr};

[[nodiscard]] uint64_t ComputeWindowEndPage(
    uint64_t address,
    uint64_t windowBytes,
    bool clampToRegisteredRange,
    const ScarlettAddressRangeTable* addressRanges) noexcept
{
    constexpr uint64_t kSentinel = ScarlettTranslatedPageDirectory::kClampSentinelPage;
    constexpr uint32_t kShift = ScarlettTranslatedPageDirectory::kPageShift;
    constexpr uint64_t kPage = ScarlettTranslatedPageDirectory::kPageBytes;
    const uint64_t safeWindow = (windowBytes > 0ull) ? windowBytes : kPage;
    uint64_t endAddr = (safeWindow > UINT64_MAX - address) ? UINT64_MAX : (address + safeWindow);
    if (clampToRegisteredRange && addressRanges) {
        uint64_t rangeEnd = 0ull;
        if (addressRanges->QueryContainingRangeEnd(address, rangeEnd) &&
            rangeEnd > address && rangeEnd < endAddr) {
            // Clamp speculative builder window to the containing registered
            // range when that range ends before the heuristic window.
            endAddr = rangeEnd;
        }
    }
    const uint64_t lastByte = (endAddr > address) ? (endAddr - 1ull) : address;
    return (std::min)(kSentinel, (lastByte >> kShift) + 1ull);
}

[[nodiscard]] uint64_t ResolveOrdinaryWrittenWindowBytes(
    const ScarlettTranslatedPageDirectory::Config& config,
    const ScarlettTranslatedPageDirectory::DispatchPrepareRequest& req,
    size_t index) noexcept
{
    constexpr uint64_t kMinWindow = ScarlettTranslatedPageDirectory::kPageBytes;
    constexpr uint64_t kMaxWindow = ScarlettTranslatedPageDirectory::kMaxOrdinaryUavWindowBytes;
    if (req.writtenAddressWindowBytes && req.writtenAddressWindowBytes[index] > 0ull) {
        // Page rounding belongs at the address boundary. Rounding the byte
        // count up here would extend a small unaligned view into the next page.
        return (std::min)(req.writtenAddressWindowBytes[index], kMaxWindow);
    }
    return (std::clamp)(config.ordinaryUavWindowBytes, kMinWindow, kMaxWindow);
}

template <typename MapT>
[[nodiscard]] const typename MapT::value_type* FindCoveringWindowEntry(
    const MapT& windows,
    uint64_t firstPage,
    uint64_t endPage,
    bool requireWritable) noexcept
{
    if (windows.empty()) {
        return nullptr;
    }
    auto it = windows.upper_bound(firstPage);
    for (size_t steps = 0u; steps < 8u && it != windows.begin(); ++steps) {
        --it;
        if (it->first > firstPage) {
            continue;
        }
        const auto& w = it->second;
        if (w.endPage >= endPage &&
            (!requireWritable || w.writableOpened) &&
            (it->first == firstPage || !w.hasRefusedHole)) {
            return &(*it);
        }
    }
    return nullptr;
}

void ComputeFrameWindowRoRanges(
    uint64_t firstPage,
    uint64_t endPage,
    uint64_t& outCanonFirst,
    uint64_t& outCanonLast,
    uint64_t& outAltFirst,
    uint64_t& outAltLast) noexcept
{
    constexpr uint64_t kPage = ScarlettTranslatedPageDirectory::kPageBytes;
    constexpr uint32_t kShift = ScarlettTranslatedPageDirectory::kPageShift;
    const uint64_t rawFirst = firstPage << kShift;
    const uint64_t rawLast = (endPage - 1ull) << kShift;
    const uint64_t cFirst = CanonicalizeStreamingPageAddress(rawFirst);
    const uint64_t cLast = CanonicalizeStreamingPageAddress(rawLast);
    outCanonFirst = (std::min)(cFirst, cLast);
    outCanonLast = (std::max)(cFirst, cLast);
    outAltFirst = 0ull;
    outAltLast = 0ull;
    const uint64_t spanBytes = (endPage - firstPage) << kShift;
    if (IsAddressInStreamingPagePool(rawFirst, spanBytes)) {
        return;
    }
    const uint64_t aFirstRaw = TranslateScarlettUmaAlias(rawFirst);
    const uint64_t aLastRaw = (rawLast == rawFirst)
        ? aFirstRaw
        : TranslateScarlettUmaAlias(rawLast);
    const uint64_t aFirst = (aFirstRaw >= 0x10000ull) ? (aFirstRaw & ~(kPage - 1ull)) : 0ull;
    const uint64_t aLast = (aLastRaw >= 0x10000ull) ? (aLastRaw & ~(kPage - 1ull)) : 0ull;
    if (rawFirst != rawLast) {
        const bool firstHas = (aFirst >= 0x10000ull);
        const bool lastHas = (aLast >= 0x10000ull);
        if (firstHas != lastHas ||
            (firstHas && (aFirst - rawFirst) != (aLast - rawLast))) {
            outAltFirst = 1ull;
            outAltLast = UINT64_MAX;
            return;
        }
    }
    if (aFirst >= 0x10000ull && (aFirst != rawFirst || aLast != rawLast)) {
        outAltFirst = (std::min)(aFirst, aLast);
        outAltLast = (std::max)(aFirst, aLast);
    }
}

[[nodiscard]] uint64_t ResolveBuilderWrittenWindowBytes(
    const ScarlettTranslatedPageDirectory::Config& config,
    const ScarlettTranslatedPageDirectory::DispatchPrepareRequest& req,
    size_t index,
    uint64_t addr,
    const ScarlettResourceAddressRegistry* resourceRegistry,
    const ScarlettAddressRangeTable* addressRanges,
    bool* outAuthoritative = nullptr) noexcept
{
    constexpr uint64_t kMaxWindow = ScarlettTranslatedPageDirectory::kMaxBuilderWrittenWindowBytes;
    uint64_t window = config.defaultWrittenWindowBytes;
    bool authoritative = false;
    if (req.writtenAddressWindowBytes && index < req.writtenAddressCount &&
        req.writtenAddressWindowBytes[index] > 0ull) {
        window = (std::min)(req.writtenAddressWindowBytes[index], kMaxWindow);
        authoritative = true;
    } else if (resourceRegistry) {
        ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (resourceRegistry->TryPeekAnyMetadata(addr, meta, D3D12_RESOURCE_DIMENSION_BUFFER) &&
            meta.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            meta.baseAddress <= addr) {
            const uint64_t effectiveSpan = (meta.backingBytes != 0ull)
                ? (std::min)(meta.backingBytes, meta.desc.Width)
                : meta.desc.Width;
            const uint64_t off = addr - meta.baseAddress;
            if (effectiveSpan > off) {
                window = (std::min)(effectiveSpan - off, kMaxWindow);
                authoritative = true;
            }
        }
    }
    if (!authoritative && addressRanges &&
        req.bvhCompletion != nullptr && addr == req.bvhOutput.titleAddress) {
        uint64_t rangeEnd = 0ull;
        if (addressRanges->QueryContainingRangeEnd(addr, rangeEnd) && rangeEnd > addr) {
            const uint64_t rem = rangeEnd - addr;
            if (rem > window && rem <= kMaxWindow) {
                window = rem;
                authoritative = true;
            }
        }
    }
    if (outAuthoritative) {
        *outAuthoritative = authoritative;
    }
    return window;
}

} // namespace

void ScarlettTranslatedPageDirectory::SetSubmissionDrainCallback(
    SubmissionDrainFn fn, void* ctx) noexcept
{
    g_submissionDrainContext.store(ctx, std::memory_order_relaxed);
    g_submissionDrain.store(fn, std::memory_order_release);
}

// ============================================================================
// Residency Helpers, Slot Reclamation, Eviction & Out-of-Lock Arena Allocation
// ============================================================================

void ScarlettTranslatedPageDirectory::Impl::PinArenaPageLocked(
    uint64_t page, HeldArenaPage& held, RecordingReferences* refs)
{
    if (!refs || refs->pages.contains(page)) {
        return;
    }
    if (!held.lifetimeLease) {
        held.lifetimeLease = std::make_shared<const uint8_t>(uint8_t{0});
    }
    refs->pages.emplace(page, held.lifetimeLease);
}

bool ScarlettTranslatedPageDirectory::Impl::CanAutomaticallyReclaimArenaPage(
    const HeldArenaPage& page) noexcept
{
    return !page.IsBvhOutputPinned() && !page.IsDirtyForGpuUpload() && !page.IsNeverUploaded() &&
           (!page.lifetimeLease || page.lifetimeLease.use_count() == 1);
}

void ScarlettTranslatedPageDirectory::Impl::MarkArenaPageDirtyLocked(
    uint64_t page, HeldArenaPage& held) noexcept
{
    if (held.IsDirtyForGpuUpload()) {
        return;
    }
    held.dirtyIndex = dirtyArenaPages.size();
    dirtyArenaPages.push_back(page);
    hasDirtyGpuWorkAtomic.store(true, std::memory_order_release);
}

uint32_t ScarlettTranslatedPageDirectory::Impl::MergeChangedDwords(
    const uint8_t* titlePiece,
    uint8_t* mirrorPiece,
    uint32_t pieceOffset,
    HeldArenaPage& held) noexcept
{
    if (std::memcmp(titlePiece, mirrorPiece, kMergePieceBytes) == 0) {
        return 0u;
    }
    uint32_t changed = 0u;
    static_assert(HeldArenaPage::kDirtyWordBits % 4u == 0u);
    static_assert(kMergePieceBytes % 16u == 0u);
    for (uint32_t off = 0u; off < kMergePieceBytes; off += 16u) {
        const auto title = _mm_loadu_si128(reinterpret_cast<const __m128i*>(titlePiece + off));
        const auto mirror = _mm_loadu_si128(reinterpret_cast<const __m128i*>(mirrorPiece + off));
        const unsigned mask = static_cast<unsigned>(
            _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(title, mirror)))) ^ 15u;
        if (mask == 0u) {
            continue;
        }
        _mm_storeu_si128(reinterpret_cast<__m128i*>(mirrorPiece + off), title);
        const uint32_t dword = (pieceOffset + off) / sizeof(uint32_t);
        held.dirtyDwords[dword / HeldArenaPage::kDirtyWordBits] |=
            uint64_t{mask} << (dword % HeldArenaPage::kDirtyWordBits);
        changed += std::popcount(mask);
    }
    return changed;
}

uint8_t* ScarlettTranslatedPageDirectory::Impl::ArenaMirrorDataLocked(FreeArenaSlot slot) noexcept
{
    return arenas[slot.arenaIndex].cpuMirror + slot.offsetInArena;
}

ScarlettTranslatedPageDirectory::Impl::MirrorPage&
ScarlettTranslatedPageDirectory::Impl::ArenaMirrorPageLocked(FreeArenaSlot slot) noexcept
{
    return arenas[slot.arenaIndex].mirrorPages[slot.offsetInArena / kPageBytes];
}

void ScarlettTranslatedPageDirectory::Impl::UnindexArenaMirrorLocked(FreeArenaSlot slot) noexcept
{
    auto& mirror = ArenaMirrorPageLocked(slot);
    if (mirror.indexedPfn) {
        mirrorByPfn.erase(mirror.indexedPfn);
        mirror.indexedPfn = 0ull;
    }
}

bool ScarlettTranslatedPageDirectory::Impl::AcquireArenaMirrorLocked(
    const uint8_t* bytes, uint64_t directPfn, FreeArenaSlot& out) noexcept
{
    if (directPfn) {
        const auto it = mirrorByPfn.find(directPfn);
        if (it != mirrorByPfn.end() &&
            std::memcmp(ArenaMirrorDataLocked(it->second), bytes, kPageBytes) == 0) {
            out = it->second;
            ++ArenaMirrorPageLocked(out).owners;
            return true;
        }
    }
    if (freeMirrorSlots.empty()) return false;
    const auto slot = freeMirrorSlots.back();
    auto* const data = ArenaMirrorDataLocked(slot);
    if (!::VirtualAlloc(data, kPageBytes, MEM_COMMIT, PAGE_READWRITE)) return false;
    freeMirrorSlots.pop_back();
    auto& arena = arenas[slot.arenaIndex];
    auto& mirror = ArenaMirrorPageLocked(slot);
    mirror.owners = 1u;
    arena.mirrorCommittedBytes += kPageBytes;
    std::memcpy(data, bytes, kPageBytes);
    out = slot;
    // The index is only an optimization. Failure to allocate index metadata
    // leaves a valid, privately owned baseline.
    if (directPfn) {
        try {
            const auto [it, inserted] = mirrorByPfn.try_emplace(directPfn, slot);
            if (inserted) mirror.indexedPfn = directPfn;
        } catch (...) {}
    }
    return true;
}

bool ScarlettTranslatedPageDirectory::Impl::ReleaseArenaMirrorLocked(FreeArenaSlot slot) noexcept
{
    auto& mirror = ArenaMirrorPageLocked(slot);
    if (mirror.owners > 1u) {
        --mirror.owners;
        return true;
    }
    if (!::VirtualFree(ArenaMirrorDataLocked(slot), kPageBytes, MEM_DECOMMIT)) return false;
    UnindexArenaMirrorLocked(slot);
    mirror.owners = 0u;
    arenas[slot.arenaIndex].mirrorCommittedBytes -= kPageBytes;
    freeMirrorSlots.push_back(slot);
    return true;
}

bool ScarlettTranslatedPageDirectory::Impl::EnsureWritableArenaMirrorLocked(HeldArenaPage& held) noexcept
{
    const auto old = held.mirrorSlot;
    if (ArenaMirrorPageLocked(old).owners == 1u) {
        UnindexArenaMirrorLocked(old);
        return true;
    }
    // One mirror slot per possible GPU slot guarantees spare capacity when
    // a shared baseline needs to diverge. Host commit can still fail.
    FreeArenaSlot replacement{};
    if (!AcquireArenaMirrorLocked(ArenaMirrorDataLocked(old), 0ull, replacement)) return false;
    (void)ReleaseArenaMirrorLocked(old); // shared: cannot decommit/fail
    held.mirrorSlot = replacement;
    return true;
}

void ScarlettTranslatedPageDirectory::Impl::ShareArenaMirrorLocked(
    HeldArenaPage& held, uint64_t directPfn) noexcept
{
    if (!directPfn) return;
    const auto slot = held.mirrorSlot;
    auto& mirror = ArenaMirrorPageLocked(slot);
    if (mirror.indexedPfn == directPfn) return;
    const auto existing = mirrorByPfn.find(directPfn);
    if (existing != mirrorByPfn.end()) {
        const auto candidate = existing->second;
        if (std::memcmp(ArenaMirrorDataLocked(candidate), ArenaMirrorDataLocked(slot), kPageBytes) == 0) {
            if (!ReleaseArenaMirrorLocked(slot)) return;
            ++ArenaMirrorPageLocked(candidate).owners;
            held.mirrorSlot = candidate;
            return;
        }
        // Prefer the latest fully sampled baseline. Older snapshots remain
        // owned by their respective VAs until they refresh or retire.
        UnindexArenaMirrorLocked(candidate);
    }
    UnindexArenaMirrorLocked(slot);
    try {
        const auto [it, inserted] = mirrorByPfn.try_emplace(directPfn, slot);
        if (inserted) mirror.indexedPfn = directPfn;
    } catch (...) {}
}

bool ScarlettTranslatedPageDirectory::Impl::EnsureArenaSlotAvailable(
    std::unique_lock<std::mutex>& lock)
{
    if (!freeArenaSlots.empty()) {
        return true;
    }
    if (!initialized || shuttingDown || !device) {
        return false;
    }
    // One committed arena is enough to satisfy many concurrent page faults.
    // Wait for the current grower instead of allocating a whole arena per fault.
    while (pendingArenaAllocations != 0u) {
        ++inFlightUnlockedOps;
        arenaGrowthCv.wait(lock, [&] {
            return pendingArenaAllocations == 0u || shuttingDown;
        });
        --inFlightUnlockedOps;
        if (shuttingDown) {
            if (inFlightUnlockedOps == 0u) shutdownCv.notify_all();
            return false;
        }
        if (!initialized || !device) return false;
        if (!freeArenaSlots.empty()) return true;
    }
    ReapNativeDescriptorRetirementsLocked();
    uint32_t reuseIndex = UINT32_MAX;
    for (uint32_t i = 0; i < arenas.size(); ++i) {
        const auto& candidate = arenas[i];
        if (!candidate.gpuBuffer &&
            copies[candidate.copyIndex - 1u].retiredDescriptorMarker.expired()) {
            reuseIndex = i;
            break;
        }
    }
    const uint32_t pagesPerArena = static_cast<uint32_t>(config.arenaBytes / kPageBytes);
    const uint32_t reservedCapacity =
        static_cast<uint32_t>(arenas.size() + pendingArenaAllocations) * pagesPerArena;
    const bool canAppend = reservedCapacity < config.maxArenaPages &&
        (copies.size() + pendingArenaAllocations) < config.maxCopies;
    if (pagesPerArena > 0u && (reuseIndex != UINT32_MAX || canAppend)) {
        const uint32_t allowedPages = reuseIndex != UINT32_MAX
            ? static_cast<uint32_t>(arenas[reuseIndex].capacityBytes / kPageBytes)
            : (std::min)(pagesPerArena, config.maxArenaPages - reservedCapacity);
        const uint64_t arenaBytes = uint64_t{allowedPages} * kPageBytes;
        Microsoft::WRL::ComPtr<ID3D12Device> localDevice = device;
        ++pendingArenaAllocations;

        Microsoft::WRL::ComPtr<ID3D12Resource> gpuBuf;
        void* cpuMem = nullptr;
        bool allocOk = false;
        {
            ScopedUnlockedOp unlocked(*this, lock);
            if (unlocked.Active()) {
                D3D12_HEAP_PROPERTIES defaultHeap{};
                defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
                defaultHeap.CreationNodeMask = 1u;
                defaultHeap.VisibleNodeMask = 1u;

                D3D12_RESOURCE_DESC desc{};
                desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                desc.Width = arenaBytes;
                desc.Height = 1u;
                desc.DepthOrArraySize = 1u;
                desc.MipLevels = 1u;
                desc.SampleDesc.Count = 1u;
                desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

                if (SUCCEEDED(localDevice->CreateCommittedResource(
                        &defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                        IID_PPV_ARGS(gpuBuf.GetAddressOf()))) && gpuBuf) {
                    (void)gpuBuf->SetName(L"ScarlettSlotMemory_ArenaGpu");
                    const auto budget = ScarlettVramBudget::GetPrimaryInstance();
                    if (!budget || SUCCEEDED(ScarlettBackingBudgetTag::AttachInternalL1(
                            gpuBuf.Get(), budget, arenaBytes))) {
                        cpuMem = ::VirtualAlloc(
                            nullptr, static_cast<SIZE_T>(arenaBytes),
                            MEM_RESERVE, PAGE_READWRITE);
                        allocOk = (cpuMem != nullptr);
                    }
                }
            }
        }
        --pendingArenaAllocations;
        // Publication below is protected by the same mutex as the wait predicate.
        arenaGrowthCv.notify_all();

        if (!allocOk || !initialized || shuttingDown ||
            (reuseIndex == UINT32_MAX && copies.size() >= config.maxCopies)) {
            if (cpuMem) {
                ::VirtualFree(cpuMem, 0u, MEM_RELEASE);
            }
            if (!freeArenaSlots.empty()) {
                return true;
            }
        } else {
            const uint32_t currentArenaCapacity = static_cast<uint32_t>(arenas.size()) * pagesPerArena;
            const size_t totalSlots = size_t{currentArenaCapacity} +
                (reuseIndex != UINT32_MAX ? 0u : allowedPages);
            std::vector<MirrorPage> mirrorPages;
            Microsoft::WRL::ComPtr<NativeCopySubmissionEpoch> successor;
            try {
                successor = Microsoft::WRL::Make<NativeCopySubmissionEpoch>(
                    std::make_shared<const uint8_t>(uint8_t{0}));
                if (!successor) throw std::bad_alloc();
                mirrorPages.resize(allowedPages);
                freeMirrorSlots.reserve(totalSlots);
                freeArenaSlots.reserve(totalSlots);
                arenaPageOrder.reserve(totalSlots);
                dirtyArenaPages.reserve(totalSlots);
                copies.reserve(copies.size() + 1u);
                arenas.reserve(arenas.size() + 1u);
            } catch (...) {
                ::VirtualFree(cpuMem, 0u, MEM_RELEASE);
                return !freeArenaSlots.empty();
            }

            const bool reuse = reuseIndex != UINT32_MAX;
            const uint32_t arenaIdx = reuse ? reuseIndex : static_cast<uint32_t>(arenas.size());
            const uint32_t copyIndex = reuse ? arenas[arenaIdx].copyIndex :
                static_cast<uint32_t>(copies.size() + 1u);
            CopyEntry copy{};
            copy.resource = gpuBuf;
            copy.retirementSuccessor = std::move(successor);
            copy.byteSize = arenaBytes;
            copy.kind = CopyKind::Arena;
            copy.openForAddressWrites = true;
            copy.arenaIndex = arenaIdx;
            if (reuse) {
                copies[copyIndex - 1u] = std::move(copy);
                // The previous generation is no longer reachable by submitted work.
                // Publish the replacement descriptor before any new directory entry.
                for (auto& kv : heaps) {
                    if (copyIndex <= kv.second.publishedCopyCount)
                        WriteCopyRawUavLocked(kv.second, copyIndex, copies[copyIndex - 1u]);
                }
            } else {
                copies.push_back(std::move(copy));
                copyCountAtomic.store(copyIndex, std::memory_order_release);
            }
            ++activeCopyCount;

            Arena arena{};
            arena.gpuBuffer = std::move(gpuBuf);
            arena.cpuMirror = static_cast<uint8_t*>(cpuMem);
            arena.mirrorPages = std::move(mirrorPages);
            arena.mirrorReservedBytes = arenaBytes;
            arena.capacityBytes = arenaBytes;
            arena.copyIndex = copyIndex;
            arena.currentState = D3D12_RESOURCE_STATE_COMMON;
            if (reuse) arenas[arenaIdx] = std::move(arena);
            else arenas.push_back(std::move(arena));

            for (uint32_t i = allowedPages; i > 0u; --i) {
                const uint32_t slotIdx = i - 1u;
                const FreeArenaSlot slot{arenaIdx, slotIdx * kPageBytes};
                freeArenaSlots.push_back(slot);
                freeMirrorSlots.push_back(slot);
            }
            return true;
        }
    }

    if (!initialized || shuttingDown) {
        return false;
    }
    const auto evict = [&]() noexcept {
        const uint64_t evStart = QpcNow();
        const uint32_t evicted = TryEvictColdArenaPagesLocked(64u);
        arenaEvictUs += QpcDeltaUs(evStart, QpcNow());
        return evicted != 0u;
    };
    if (!freeArenaSlots.empty() || evict()) {
        return true;
    }

    // Always rescan: a GPU fence or a discarded recording can release leases
    // between attempts in the same frame. Throttle only redundant drain calls.
    const auto drain = g_submissionDrain.load(std::memory_order_acquire);
    if (drain && !evictionDrainInProgress && GetTickCount64() >= nextEvictionDrainMs) {
        void* const ctx = g_submissionDrainContext.load(std::memory_order_relaxed);
        evictionDrainInProgress = true;
        ++arenaEvictDrains;
        {
            ScopedUnlockedOp unlocked(*this, lock);
            if (unlocked.Active()) {
                drain(ctx);
            }
        }
        evictionDrainInProgress = false;
        if (!initialized || shuttingDown) {
            return false;
        }
        if (!freeArenaSlots.empty() || evict()) {
            return true;
        }
        constexpr uint64_t kDrainRetryMs = 4ull;
        nextEvictionDrainMs = GetTickCount64() + kDrainRetryMs;
    }
    return false;
}

bool ScarlettTranslatedPageDirectory::Impl::ReclaimArenaPageLocked(uint64_t pageIndex) noexcept
{
    const auto it = heldArenaPages.find(pageIndex);
    if (it == heldArenaPages.end()) {
        return false;
    }
    if (it->second.lifetimeLease && it->second.lifetimeLease.use_count() > 1) {
        return false;
    }
    // A leased page may still be sampled or read back by another queue. Only
    // decommit after the existing lifetime check, before publishing a free slot.
    if (!ReleaseArenaMirrorLocked(it->second.mirrorSlot)) return false;
    if (it->second.readOnlyGuardTracked) {
        ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(
            it->second.readOnlyGuardPrimaryPage, kPageBytes);
    }
    const uint32_t arenaIndex = it->second.arenaIndex;
    const uint32_t offsetInArena = it->second.offsetInArena;
    const bool wasFaultMapped = it->second.faultMapped;
    const bool wasBvhPinned = it->second.IsBvhOutputPinned();
    const size_t sweepIndex = it->second.sweepIndex;
    const uint64_t lastSweep = arenaPageOrder.back();
    arenaPageOrder[sweepIndex] = lastSweep;
    heldArenaPages.find(lastSweep)->second.sweepIndex = sweepIndex;
    arenaPageOrder.pop_back();
    if (it->second.IsDirtyForGpuUpload()) {
        const size_t dirtyIndex = it->second.dirtyIndex;
        const uint64_t lastDirty = dirtyArenaPages.back();
        dirtyArenaPages[dirtyIndex] = lastDirty;
        heldArenaPages.find(lastDirty)->second.dirtyIndex = dirtyIndex;
        dirtyArenaPages.pop_back();
    }
    heldArenaPages.erase(it);
    ClearDirectoryEntryLocked(pageIndex);
    freeArenaSlots.push_back(FreeArenaSlot{arenaIndex, offsetInArena});
    auto& arena = arenas[arenaIndex];
    --arena.usedGpuSlots;
    if (arena.usedGpuSlots == 0u) arena.idleSinceFrame = UINT64_MAX;
    nextEvictionDrainMs = 0ull;
    if (wasFaultMapped && faultPagesMappedTotal > 0u) {
        --faultPagesMappedTotal;
    }
    if (wasBvhPinned) {
        const auto completion = arenaBvhCompletions.find(pageIndex);
        if (completion != arenaBvhCompletions.end()) {
            ForgetBvhBuildCompletionLocked(completion->second);
            arenaBvhCompletions.erase(completion);
        }
    }
    return true;
}

void ScarlettTranslatedPageDirectory::Impl::TrimEmptyArenasLocked(uint64_t frame) noexcept
{
    if (!initialized || shuttingDown || pendingArenaAllocations != 0u) return;
    ReapNativeDescriptorRetirementsLocked();
    // usedGpuSlots includes out-of-lock reservations. A shared CPU mirror
    // may still be owned by a page in another arena.
    bool keptWarm = false;
    for (uint32_t i = 0; i < arenas.size(); ++i) {
        auto& arena = arenas[i];
        if (!arena.gpuBuffer || arena.usedGpuSlots || arena.mirrorCommittedBytes) {
            arena.idleSinceFrame = UINT64_MAX;
            continue;
        }
        const auto belongs = [i](const FreeArenaSlot& s) { return s.arenaIndex == i; };
        if (!keptWarm) {
            keptWarm = true;
            arena.idleSinceFrame = UINT64_MAX;
            continue;
        }
        constexpr uint64_t kIdleFrames = 60u;
        if (arena.idleSinceFrame == UINT64_MAX || frame < arena.idleSinceFrame) {
            arena.idleSinceFrame = frame;
            continue;
        }
        if (frame - arena.idleSinceFrame < kIdleFrames) continue;
        auto& entry = copies[arena.copyIndex - 1u];
        if (!entry.retirementSuccessor || !nativeSubmissionEpoch) continue;
        // Free CPU reservation only when all mirror owners (including other
        // arenas' VAs) are gone. Keep GPU resource and descriptor alive through
        // the exact same submission epoch chain as native title buffers.
        if (!::VirtualFree(arena.cpuMirror, 0u, MEM_RELEASE)) continue;
        arena.cpuMirror = nullptr;
        arena.mirrorReservedBytes = 0u;
        std::vector<MirrorPage>().swap(arena.mirrorPages);
        std::erase_if(freeArenaSlots, belongs);
        std::erase_if(freeMirrorSlots, belongs);
        auto oldEpoch = std::move(nativeSubmissionEpoch);
        auto nextEpoch = std::move(entry.retirementSuccessor);
        oldEpoch->retiredResource = std::move(entry.resource);
        oldEpoch->next = nextEpoch;
        entry.retiredDescriptorMarker = oldEpoch->marker;
        nativeSubmissionEpoch = std::move(nextEpoch);
        arena.gpuBuffer.Reset();
        entry.kind = CopyKind::Invalidated;
        entry.byteSize = 0u;
        entry.openForAddressWrites = false;
        --activeCopyCount;
        pendingNativeDescriptorSlots.push_back(arena.copyIndex);
        oldEpoch.Reset();
        ReapNativeDescriptorRetirementsLocked();
    }
}

void ScarlettTranslatedPageDirectory::Impl::SweepArenaPages(
    std::unique_lock<std::mutex>& lock) noexcept
{
    if (!initialized || shuttingDown) {
        return;
    }
    constexpr size_t kSweepDivisor = 128u;
    const size_t steps = (arenaPageOrder.size() + kSweepDivisor - 1u) / kSweepDivisor;

    std::vector<uint64_t> probeCandidates;
    try {
        probeCandidates.reserve(steps);
    } catch (...) {
        return;
    }
    for (size_t s = 0u; s < steps && !arenaPageOrder.empty(); ++s) {
        arenaSweepCursor %= arenaPageOrder.size();
        const uint64_t page = arenaPageOrder[arenaSweepCursor++];
        const auto it = heldArenaPages.find(page);
        if (it != heldArenaPages.end() && CanAutomaticallyReclaimArenaPage(it->second)) {
            probeCandidates.push_back(page);
        }
    }
    // Perform VirtualQuery readability probes outside the directory mutex.
    std::vector<uint64_t> unreadablePages;
    {
        ScopedUnlockedOp unlocked(*this, lock);
        if (!unlocked.Active()) {
            return;
        }
        try {
            unreadablePages.reserve(probeCandidates.size());
            for (uint64_t page : probeCandidates) {
                if (!ProbeTitlePageReadableUnlocked(page << kPageShift)) {
                    unreadablePages.push_back(page);
                }
            }
        } catch (...) {
            return;
        }
        // Keep idle staging/readback recycler pools bounded once per frame sweep.
        (void)uploadStagingPool.TrimToBytes(8ull * 1024ull * 1024ull);
        (void)readbackSlabPool.TrimToBytes(4ull * 1024ull * 1024ull);
    }
    if (!initialized || shuttingDown) {
        return;
    }
    for (uint64_t page : unreadablePages) {
        const auto it = heldArenaPages.find(page);
        if (it != heldArenaPages.end() && CanAutomaticallyReclaimArenaPage(it->second)) {
            (void)ReclaimArenaPageLocked(page);
        }
    }
    if (heldArenaPages.size() > 1024u) {
        (void)TryEvictColdArenaPagesLocked(64u, 120ull);
    }
    TrimEmptyArenasLocked(currentFrame);
}

uint32_t ScarlettTranslatedPageDirectory::Impl::TryEvictColdArenaPagesLocked(
    uint32_t targetCount, uint64_t minAgeFrames) noexcept
{
    if (targetCount == 0u || heldArenaPages.empty()) {
        return 0u;
    }
    constexpr uint64_t kMinProtectFrames = 8ull;
    constexpr uint64_t kPreferredColdFrames = 60ull;
    struct Candidate {
        uint64_t page = 0ull;
        uint64_t lastTouched = 0ull;
        uint64_t lastLooked = 0ull;
    };
    constexpr unsigned kPreviousFrameTier = 3u;
    constexpr unsigned kEmergencyTier = 4u;
    const bool arenaFull = freeArenaSlots.empty();
    unsigned bestTier = kEmergencyTier + 1u;
    std::vector<Candidate> candidates;
    try {
        for (const auto& kv : heldArenaPages) {
            const HeldArenaPage& h = kv.second;
            const uint64_t age = currentFrame != UINT64_MAX && h.lastTouchedFrame < currentFrame
                ? currentFrame - h.lastTouchedFrame : 0ull;
            if (minAgeFrames != 0ull && age < minAgeFrames) {
                continue;
            }
            const unsigned tier = age >= kPreferredColdFrames ? 1u :
                age >= kMinProtectFrames ? 2u : age > 0ull ? kPreviousFrameTier : kEmergencyTier;
            if (tier > bestTier || (tier == kEmergencyTier && !arenaFull)) {
                continue;
            }
            if (!CanAutomaticallyReclaimArenaPage(h)) {
                continue;
            }
            // A colder eligible tier always takes precedence over warmer ones.
            if (tier < bestTier) {
                bestTier = tier;
                candidates.clear();
            }
            candidates.push_back({kv.first, h.lastTouchedFrame,
                h.lastLookedFrame == UINT64_MAX ? h.lastTouchedFrame : h.lastLookedFrame});
        }
    } catch (...) {
        return 0u;
    }
    if (candidates.empty()) {
        return 0u;
    }
    const size_t keep = (std::min)(candidates.size(), static_cast<size_t>(targetCount));
    std::partial_sort(
        candidates.begin(),
        candidates.begin() + static_cast<std::ptrdiff_t>(keep),
        candidates.end(),
        [bestTier](const Candidate& a, const Candidate& b) noexcept {
            if (bestTier == kEmergencyTier && a.lastLooked != b.lastLooked) {
                return a.lastLooked < b.lastLooked;
            }
            return a.lastTouched != b.lastTouched
                ? a.lastTouched < b.lastTouched : a.page < b.page;
        });
    uint32_t evicted = 0u;
    for (size_t i = 0u; i < keep; ++i) {
        if (ReclaimArenaPageLocked(candidates[i].page)) {
            ++evicted;
        }
    }
    arenaEvictPages += evicted;
    if (bestTier == kPreviousFrameTier) {
        arenaEvictTier3 += evicted;
    } else if (bestTier == kEmergencyTier) {
        arenaEvictTier4 += evicted;
    }
    return evicted;
}

bool ScarlettTranslatedPageDirectory::Impl::MapPageWithLock(
    std::unique_lock<std::mutex>& lock,
    uint64_t pageIndex,
    bool allowArenaFallback,
    bool* arenaCapacityBlocked,
    uint32_t* remainingRoArmBudget,
    RecordingReferences* refs)
{
    if (!initialized || shuttingDown || pageIndex < minTitlePage || pageIndex >= kClampSentinelPage) {
        return false;
    }
    const auto useMappedPage = [&]() {
        if (const auto existing = heldArenaPages.find(pageIndex); existing != heldArenaPages.end()) {
            existing->second.lastTouchedFrame = currentFrame;
            PinArenaPageLocked(pageIndex, existing->second, refs);
            return true;
        }
        return translated_shader_cache::DecodePageDirectoryCopyIndex(
            directoryShadow[pageIndex].copyIndexAndFlags) != 0u;
    };
    // Prefer an enclosing UAV-capable native title buffer.
    if (useMappedPage() || TryMapTitleBufferPageLocked(pageIndex)) {
        return true;
    }
    const uint64_t mapGenBeforeRefused = mapped_identity::MappingGeneration();
    if (mapGenBeforeRefused != 0ull && mapGenBeforeRefused != refusedPagesMapGen) {
        refusedPages.clear();
        refusedPagesMapGen = mapGenBeforeRefused;
    }
    if (!allowArenaFallback || refusedPages.find(pageIndex) != refusedPages.end()) {
        return false;
    }

    const uint64_t pageStart = pageIndex << kPageShift;
    if (freeArenaSlots.empty()) {
        // Check for an unbacked page before growing or evicting a full arena.
        bool readable = false;
        {
            ScopedUnlockedOp unlocked(*this, lock);
            if (unlocked.Active()) {
                readable = ProbeTitlePageReadableUnlocked(pageStart);
            }
        }
        if (!initialized || shuttingDown) {
            return false;
        }
        if (useMappedPage()) {
            return true;
        }
        if (!readable) {
            refusedPages.insert(pageIndex);
            return false;
        }
    }
    const bool slotAvailable = EnsureArenaSlotAvailable(lock);
    if (!initialized || shuttingDown) {
        return false;
    }
    if (useMappedPage()) {
        return true;
    }
    if (!slotAvailable) {
        if (arenaCapacityBlocked) {
            *arenaCapacityBlocked = true;
        }
        return false;
    }

    // Reserve before sampling so a later pressure drain cannot separate the
    // validated capture from its commit. Return the slot on every early exit.
    const FreeArenaSlot slot = freeArenaSlots.back();
    freeArenaSlots.pop_back();
    ++arenas[slot.arenaIndex].usedGpuSlots;
    arenas[slot.arenaIndex].idleSinceFrame = UINT64_MAX;
    const auto returnSlot = [this](const FreeArenaSlot* reserved) noexcept {
        --arenas[reserved->arenaIndex].usedGpuSlots;
        freeArenaSlots.push_back(*reserved);
    };
    std::unique_ptr<const FreeArenaSlot, decltype(returnSlot)> reservation(&slot, returnSlot);

    ScarlettWriteWatchJournal* const journal = writeWatchJournal;
    std::unique_ptr<InitialArenaPageCapture> capture(new (std::nothrow) InitialArenaPageCapture());
    if (!capture) {
        return false;
    }

    // Perform readability probe, PFN identity query, optional RO-guard pre-arm,
    // 64 KiB SEH read, and post-read identity verification outside the global mutex.
    {
        ScopedUnlockedOp unlocked(*this, lock);
        if (!unlocked.Active()) {
            return false;
        }
        if (!ProbeTitlePageReadableUnlocked(pageStart)) {
            capture->probeFailed = true;
        } else {
            capture->initialEpoch = journal ? journal->CurrentEpoch() : 0ull;
            capture->initialStripeEpoch = journal
                ? journal->StripeDirtyEpochSum(ScarlettWriteWatchJournal::ComputeStripeMask(
                      static_cast<uintptr_t>(pageStart), kPageBytes))
                : 0ull;

            const uint64_t idStart1 = QpcNow();
            capture->preIdentity = mapped_identity::QueryPageIdentity(
                pageStart, kPageBytes, TranslateScarlettUmaAlias(pageStart));
            capture->identityUs += QpcDeltaUs(idStart1, QpcNow());

            if (capture->preIdentity.kind >= 0) {
                auto& readOnlyPageGuard = ScarlettReadOnlyPageGuard::SharedInstance();
                if (capture->preIdentity.kind == 1) {
                    capture->preArm = TryArmReadOnlyGuardUnlocked(
                        readOnlyPageGuard, pageStart, capture->preIdentity.aliasVa, remainingRoArmBudget);
                }
                const uint64_t readStart = QpcNow();
                const bool readOk = ReadTitleBytesUnlocked(pageStart, capture->bytes.data(), kPageBytes);
                capture->readUs += QpcDeltaUs(readStart, QpcNow());

                const uint64_t idStart2 = QpcNow();
                if (readOk) {
                    // MappingGeneration() is incremented on every xmem map/unmap/remap.
                    // When unchanged across the read, post-read xmem identity is guaranteed identical.
                    if (capture->preIdentity.genBefore != 0ull &&
                        capture->preIdentity.genBefore == capture->preIdentity.genAfter &&
                        mapped_identity::MappingGeneration() == capture->preIdentity.genAfter) {
                        capture->postIdentity = capture->preIdentity;
                    } else {
                        capture->postIdentity = mapped_identity::QueryPageIdentity(
                            pageStart, kPageBytes, TranslateScarlettUmaAlias(pageStart));
                    }
                } else {
                    capture->postIdentity.kind = -1;
                }
                capture->identityUs += QpcDeltaUs(idStart2, QpcNow());

                if (readOk && capture->postIdentity.kind >= 0 &&
                    capture->preIdentity.kind == capture->postIdentity.kind &&
                    capture->preIdentity.aliasVa == capture->postIdentity.aliasVa &&
                    capture->preIdentity.pfn == capture->postIdentity.pfn) {
                    capture->valid = true;
                } else if (capture->preArm.armed) {
                    readOnlyPageGuard.DisarmRange(capture->preArm.primaryPage, kPageBytes);
                    capture->preArm.armed = false;
                }
            }
        }
    }

    auto& readOnlyPageGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    if (!initialized || shuttingDown) {
        if (capture->preArm.armed) {
            readOnlyPageGuard.DisarmRange(capture->preArm.primaryPage, kPageBytes);
        }
        return false;
    }
    arenaIdentityQueryUs += capture->identityUs;
    arenaReadMergeUs += capture->readUs;
    arenaGuardArmUs += capture->preArm.armUs;
    if (capture->preArm.attempted) {
        if (capture->preArm.armed) {
            ++arenaGuardArms;
            if (capture->preArm.nonStreaming) {
                ++arenaGuardNonStreamArms;
            }
        } else {
            ++arenaGuardArmFailures;
        }
    }
    // Re-check whether another thread concurrently mapped this page while unlocked.
    if (useMappedPage()) {
        return true;
    }
    if (capture->probeFailed) {
        refusedPages.insert(pageIndex);
        return false;
    }
    if (!capture->valid) {
        if (capture->preIdentity.kind < 0 && mapGenBeforeRefused != 0ull &&
            mapped_identity::MappingGeneration() == mapGenBeforeRefused) {
            refusedPages.insert(pageIndex);
        }
        return false;
    }

    Arena& arena = arenas[slot.arenaIndex];
    HeldArenaPage held{};
    held.physicalPfn = capture->preIdentity.pfn;
    held.identityKind = static_cast<int8_t>(capture->postIdentity.kind);
    held.lastMappingGen =
        (capture->postIdentity.genBefore != 0ull &&
         capture->postIdentity.genBefore == capture->postIdentity.genAfter)
            ? capture->postIdentity.genAfter
            : 0ull;
    if (capture->preArm.armed && capture->postIdentity.kind == 1) {
        bool preArmStillClean = false;
        uint64_t obsGen = capture->preArm.mappingGen;
        if (capture->preArm.isXmemMapped) {
            preArmStillClean = (capture->preArm.aliasCount != 0u && capture->preArm.aliasSetHash != 0ull)
                ? readOnlyPageGuard.IsXmemMappedPageStillClean(
                      capture->preArm.primaryPage,
                      capture->preArm.pfnSlot,
                      capture->preArm.epoch,
                      capture->preArm.physicalId,
                      capture->preArm.sectionMapEpoch,
                      capture->preArm.aliasCount,
                      capture->preArm.aliasSetHash,
                      obsGen)
                : readOnlyPageGuard.IsXmemMappedPageStillClean(
                      capture->preArm.primaryPage,
                      capture->preArm.pfnSlot,
                      capture->preArm.epoch,
                      capture->preArm.physicalId,
                      capture->preArm.sectionMapEpoch,
                      capture->preArm.peerPage,
                      obsGen);
        } else {
            preArmStillClean = readOnlyPageGuard.IsPageStillClean(
                capture->preArm.primaryPage, capture->preArm.pfnSlot, capture->preArm.epoch);
        }
        if (preArmStillClean) {
            held.readOnlyGuardTracked = true;
            held.readOnlyGuardIsXmemMapped = capture->preArm.isXmemMapped;
            held.readOnlyGuardPrimaryPage = capture->preArm.primaryPage;
            held.readOnlyGuardPeerPage = capture->preArm.peerPage;
            held.readOnlyGuardAliasCount = capture->preArm.aliasCount;
            held.readOnlyGuardAliasSetHash = capture->preArm.aliasSetHash;
            held.readOnlyGuardPfnSlot = capture->preArm.pfnSlot;
            held.readOnlyGuardEpoch = capture->preArm.epoch;
            held.readOnlyGuardPhysicalId = capture->preArm.physicalId;
            held.readOnlyGuardSectionMapEpoch = capture->preArm.sectionMapEpoch;
            held.readOnlyGuardAllocationBase = 0ull;
            if (capture->preArm.isXmemMapped && obsGen != 0ull) {
                held.lastMappingGen = obsGen;
            }
            ++arenaGuardPreArms;
        }
    } else if (capture->preArm.faultCooldown) {
        held.readOnlyGuardRetryAfterMs =
            GetTickCount64() + ScarlettReadOnlyPageGuard::kReArmCooldownMs;
    } else if (capture->preArm.attempted && !capture->preArm.armed) {
        held.readOnlyGuardArmFailures = 1u;
        held.readOnlyGuardRetryAfterMs =
            GetTickCount64() + (capture->preArm.backedOff ? 30000ull : 2000ull);
    }
    held.copyIndex = arena.copyIndex;
    held.arenaIndex = slot.arenaIndex;
    held.offsetInArena = slot.offsetInArena;
    held.lastWriteWatchEpoch = capture->initialEpoch;
    held.lastJournalStripeEpoch = capture->initialStripeEpoch;
    held.watchJournalAdvance = (journal != nullptr);
    held.lastLookedFrame = currentFrame;
    held.lastTouchedFrame = currentFrame;
    held.ownership = ArenaPageOwnership::PendingInitialSnapshot;
    held.sweepIndex = arenaPageOrder.size();
    held.dirtyIndex = dirtyArenaPages.size();
    held.sampleCommitSeq = 1ull;

    // Allocate the map node before committing backing: an allocation failure
    // must not leave a committed but free slot or inflate the byte counter.
    decltype(heldArenaPages)::iterator inserted;
    try {
        inserted = heldArenaPages.emplace(pageIndex, std::move(held)).first;
    } catch (const std::bad_alloc&) {
        if (capture->preArm.armed) {
            readOnlyPageGuard.DisarmRange(capture->preArm.primaryPage, kPageBytes);
        }
        return false;
    }
    // Explicit full-page PFN identity plus exact bytes can share a CPU
    // baseline. Inferred peer mappings never participate in this index.
    const auto& identity = capture->postIdentity;
    const uint64_t directPfn = identity.kind == 1 && identity.aliasVa == pageStart &&
        identity.stableMappingGen != 0ull &&
        identity.stableMappingGen == capture->preIdentity.stableMappingGen &&
        identity.stableMappingGen == mapped_identity::MappingGeneration() ? identity.pfn : 0ull;
    if (!AcquireArenaMirrorLocked(capture->bytes.data(), directPfn, inserted->second.mirrorSlot)) {
        heldArenaPages.erase(inserted);
        if (capture->preArm.armed) {
            readOnlyPageGuard.DisarmRange(capture->preArm.primaryPage, kPageBytes);
        }
        return false;
    }
    ++arenaInitialSnapshotPages;
    arenaPageOrder.push_back(pageIndex);
    dirtyArenaPages.push_back(pageIndex);
    hasDirtyGpuWorkAtomic.store(true, std::memory_order_release);
    (void)reservation.release();

    WriteDirectoryEntryLocked(pageIndex, arena.copyIndex, slot.offsetInArena, false);
    PinArenaPageLocked(pageIndex, inserted->second, refs);
    return true;
}

// ============================================================================
// Out-of-Lock Dirty Tracking & Linearizable OCC Commit
// ============================================================================

PageSampleJob ScarlettTranslatedPageDirectory::Impl::BuildPageSampleJobLocked(
    uint64_t page,
    HeldArenaPage& held,
    uint64_t frameIndex,
    bool submissionInitialRefresh,
    bool required,
    unsigned int diagnosticStage) const
{
    if (!held.lifetimeLease) {
        held.lifetimeLease = std::make_shared<const uint8_t>(uint8_t{0});
    }
    PageSampleJob job{};
    job.page = page;
    job.pageStart = page << kPageShift;
    job.frameIndex = frameIndex;
    job.expectedCommitSeq = held.sampleCommitSeq;
    job.expectedMappingRevision = held.mappingRevision;
    job.physicalPfn = held.physicalPfn;
    job.lastMappingGen = held.lastMappingGen;
    job.lastWriteWatchEpoch = held.lastWriteWatchEpoch;
    job.lastJournalStripeEpoch = held.lastJournalStripeEpoch;
    job.journalRetryAfterMs = held.journalRetryAfterMs;
    job.lastLookedFrame = held.lastLookedFrame;
    job.failedReadFrame = held.failedReadFrame;
    job.failedReadStripeEpoch = held.failedReadStripeEpoch;
    job.retryReadAfterMs = held.retryReadAfterMs;
    job.readOnlyGuardPrimaryPage = held.readOnlyGuardPrimaryPage;
    job.readOnlyGuardPeerPage = held.readOnlyGuardPeerPage;
    job.readOnlyGuardAliasSetHash = held.readOnlyGuardAliasSetHash;
    job.readOnlyGuardEpoch = held.readOnlyGuardEpoch;
    job.readOnlyGuardRetryAfterMs = held.readOnlyGuardRetryAfterMs;
    job.readOnlyGuardAllocationBase = held.readOnlyGuardAllocationBase;
    job.readOnlyGuardPhysicalId = held.readOnlyGuardPhysicalId;
    job.readOnlyGuardSectionMapEpoch = held.readOnlyGuardSectionMapEpoch;
    job.journalNonApplicableAllocBase = held.journalNonApplicableAllocBase;
    job.readOnlyGuardPfnSlot = held.readOnlyGuardPfnSlot;
    job.readOnlyGuardAliasCount = held.readOnlyGuardAliasCount;
    job.diagnosticStage = diagnosticStage;
    job.identityKind = held.identityKind;
    job.readOnlyGuardArmFailures = held.readOnlyGuardArmFailures;
    job.journalFailCount = held.journalFailCount;
    job.journalSupport = held.journalSupport;
    job.watchJournalAdvance = held.watchJournalAdvance;
    job.readOnlyGuardTracked = held.readOnlyGuardTracked;
    job.readOnlyGuardIsXmemMapped = held.readOnlyGuardIsXmemMapped;
    job.neverUploaded = held.IsNeverUploaded();
    job.initialUploadDeferred = held.IsInitialDeferred();
    job.submissionInitialRefresh = submissionInitialRefresh;
    job.required = required;
    job.lifetimeLease = held.lifetimeLease;
    return job;
}

void ScarlettTranslatedPageDirectory::Impl::SamplePageOutsideLock(
    const PageSampleJob& job,
    ScarlettWriteWatchJournal* journal,
    std::vector<ScarlettWriteWatchJournal::DirtyRange>& wwScratch,
    SampleScratchPool& scratchPool,
    uint32_t* remainingRoArmBudget,
    PageSampleOutcome& out) const noexcept
{
    out = {};
    out.page = job.page;
    out.frameIndex = job.frameIndex;
    out.expectedCommitSeq = job.expectedCommitSeq;
    out.expectedMappingRevision = job.expectedMappingRevision;
    out.expectedPfn = job.physicalPfn;
    out.diagnosticStage = job.diagnosticStage;
    out.submissionInitialRefresh = job.submissionInitialRefresh;
    out.required = job.required;
    out.lifetimeLease = job.lifetimeLease;
    out.observedEpoch = job.lastWriteWatchEpoch;

    auto& readOnlyPageGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    const uint64_t curXmemGen = mapped_identity::MappingGeneration();
    if (job.readOnlyGuardTracked && !job.initialUploadDeferred) {
        if (job.identityKind == 1 &&
            curXmemGen != 0ull &&
            curXmemGen == job.lastMappingGen &&
            readOnlyPageGuard.IsPageStillClean(
                job.readOnlyGuardPrimaryPage,
                job.readOnlyGuardPfnSlot,
                job.readOnlyGuardEpoch) &&
            (!job.readOnlyGuardIsXmemMapped || job.readOnlyGuardPeerPage == 0ull ||
             readOnlyPageGuard.IsPageStillClean(
                 job.readOnlyGuardPeerPage,
                 job.readOnlyGuardPfnSlot,
                 job.readOnlyGuardEpoch))) {
            out.status = PageSampleStatus::SkippedCleanRoGuard;
            out.roGuardFastGenSkip = true;
            return;
        }
        // Section-striped XMem MEM_MAPPED validation: when an unrelated XMem
        // remap bumps global MappingGeneration(), prove this page's section
        // stripe, PFN, and alias set are unchanged and advance observed gen
        // without disarming or re-reading 64 KiB.
        if (job.identityKind == 1 && job.readOnlyGuardIsXmemMapped) {
            const bool aliasStillMatches =
                (job.readOnlyGuardPrimaryPage == job.pageStart) ||
                ((TranslateScarlettUmaAlias(job.pageStart) & ~static_cast<uint64_t>(kPageBytes - 1u)) ==
                 job.readOnlyGuardPrimaryPage);
            uint64_t obsGen = job.lastMappingGen;
            const bool xmemClean = aliasStillMatches &&
                ((job.readOnlyGuardAliasCount != 0u && job.readOnlyGuardAliasSetHash != 0ull)
                    ? readOnlyPageGuard.IsXmemMappedPageStillClean(
                          job.readOnlyGuardPrimaryPage,
                          job.readOnlyGuardPfnSlot,
                          job.readOnlyGuardEpoch,
                          job.readOnlyGuardPhysicalId,
                          job.readOnlyGuardSectionMapEpoch,
                          job.readOnlyGuardAliasCount,
                          job.readOnlyGuardAliasSetHash,
                          obsGen)
                    : readOnlyPageGuard.IsXmemMappedPageStillClean(
                          job.readOnlyGuardPrimaryPage,
                          job.readOnlyGuardPfnSlot,
                          job.readOnlyGuardEpoch,
                          job.readOnlyGuardPhysicalId,
                          job.readOnlyGuardSectionMapEpoch,
                          job.readOnlyGuardPeerPage,
                          obsGen));
            if (xmemClean) {
                out.status = PageSampleStatus::SkippedCleanRoGuard;
                out.roGuardFastGenSkip = true;
                out.xmemGenAdvanced = (obsGen != job.lastMappingGen);
                out.newMappingGen = obsGen;
                return;
            }
        }
        // Private kind==0 RO-guard validates MEM_PRIVATE + AllocationBase + PAGE_READONLY
        // directly via VirtualQuery, so unrelated xmem physical mapping generation bumps
        // must not force redundant xmem identity queries.
        if (job.identityKind == 0 &&
            job.readOnlyGuardAllocationBase != 0ull &&
            readOnlyPageGuard.IsPrivatePageStillClean(
                job.readOnlyGuardPrimaryPage,
                job.readOnlyGuardAllocationBase,
                job.readOnlyGuardEpoch)) {
            out.status = PageSampleStatus::SkippedCleanRoGuard;
            out.roGuardFastGenSkip = true;
            return;
        }
    }

    // O(1) negative invalidId cache: an already-uploaded Active page confirmed
    // unmapped in this frame under the same XMem mapping generation does not
    // need repeated QueryPageIdentity probes until the generation or frame flips.
    if (job.identityKind < 0 && !job.neverUploaded && !job.initialUploadDeferred &&
        job.lastLookedFrame == job.frameIndex &&
        curXmemGen != 0ull && curXmemGen == job.lastMappingGen &&
        (!job.submissionInitialRefresh || job.physicalPfn != 0ull)) {
        out.preIdentity.kind = job.identityKind;
        out.status = PageSampleStatus::SkippedLookedOrBackoff;
        return;
    }

    const uint32_t stripeMask = ScarlettWriteWatchJournal::ComputeStripeMask(
        static_cast<uintptr_t>(job.pageStart), kPageBytes);
    const uint64_t idStart = QpcNow();
    out.preIdentity = mapped_identity::QueryPageIdentity(
        job.pageStart, kPageBytes, TranslateScarlettUmaAlias(job.pageStart));
    out.identityUs += QpcDeltaUs(idStart, QpcNow());
    if (out.preIdentity.kind < 0) {
        if (job.readOnlyGuardTracked) {
            readOnlyPageGuard.DisarmRange(job.readOnlyGuardPrimaryPage, kPageBytes);
        }
        out.newMappingGen =
            (out.preIdentity.genBefore != 0ull &&
             out.preIdentity.genBefore == out.preIdentity.genAfter)
                ? out.preIdentity.genAfter
                : curXmemGen;
        out.status = PageSampleStatus::InvalidIdentity;
        out.allRead = false;
        return;
    }

    out.pfnChanged = (out.preIdentity.pfn != job.physicalPfn);
    if (out.pfnChanged && job.readOnlyGuardTracked) {
        readOnlyPageGuard.DisarmRange(job.readOnlyGuardPrimaryPage, kPageBytes);
    }

    if (!out.pfnChanged && job.readOnlyGuardTracked && !job.initialUploadDeferred) {
        if (out.preIdentity.kind == 1) {
            // Mapping changes can add a new writable alias without changing
            // this VA's first PFN. The previous guard is not a proof for the
            // new mapping generation; re-read before accepting its contents.
            if (!job.readOnlyGuardIsXmemMapped &&
                out.preIdentity.stableMappingGen != 0ull &&
                out.preIdentity.stableMappingGen == job.lastMappingGen &&
                readOnlyPageGuard.IsPageStillClean(
                    job.readOnlyGuardPrimaryPage,
                    job.readOnlyGuardPfnSlot,
                    job.readOnlyGuardEpoch)) {
                out.status = PageSampleStatus::SkippedCleanRoGuard;
                return;
            }
            readOnlyPageGuard.DisarmRange(job.readOnlyGuardPrimaryPage, kPageBytes);
        } else if (out.preIdentity.kind == 0 && job.readOnlyGuardAllocationBase != 0ull) {
            if (readOnlyPageGuard.IsPrivatePageStillClean(
                    job.readOnlyGuardPrimaryPage,
                    job.readOnlyGuardAllocationBase,
                    job.readOnlyGuardEpoch)) {
                out.status = PageSampleStatus::SkippedCleanRoGuard;
                return;
            }
            // External VirtualFree/VirtualProtect invalidated private protection: disarm stale slot.
            readOnlyPageGuard.DisarmRange(job.readOnlyGuardPrimaryPage, kPageBytes);
        }
        out.roGuardInvalidated = true;
    }

    const uint64_t stripeEpoch = journal ? journal->StripeDirtyEpochSum(stripeMask) : 0ull;
    out.stripeEpoch = stripeEpoch;
    const bool effectiveWatchAdvance = !out.pfnChanged && job.watchJournalAdvance;
    const bool journalAdvanced = journal && effectiveWatchAdvance &&
        stripeEpoch != job.lastJournalStripeEpoch;
    if (!job.submissionInitialRefresh && !out.pfnChanged) {
        if (job.lastLookedFrame == job.frameIndex && !journalAdvanced && !out.roGuardInvalidated) {
            out.status = PageSampleStatus::SkippedLookedOrBackoff;
            return;
        }
        if (job.failedReadFrame == job.frameIndex &&
            job.failedReadStripeEpoch == stripeEpoch &&
            GetTickCount64() < job.retryReadAfterMs) {
            out.status = PageSampleStatus::SkippedLookedOrBackoff;
            out.readRetrySuppressed = true;
            return;
        }
    }

    const bool effectiveNeverUploaded = job.neverUploaded || out.pfnChanged;
    ScarlettArenaRefreshMask pieces{ScarlettArenaRefreshMask::kAll};
    bool sampled = false;
    uint64_t observedEpoch = job.lastWriteWatchEpoch;
    // For already-uploaded private pages (kind == 0), try arming PAGE_READONLY
    // BEFORE querying the WriteWatch journal so clean XMem pages promote to the
    // event-driven RO-guard fast skip instead of polling GetWriteWatch forever.
    // Ordering: VirtualProtect(PAGE_READONLY) completes first (TLB shootdown),
    // then QueryDirtySubPagesDetailed captures writes that occurred before
    // arming; any write after arming faults the VEH and invalidates the epoch.
    if (readOnlyPageGuard.IsEnabled() &&
        out.preIdentity.kind == 0 &&
        !effectiveNeverUploaded &&
        out.preIdentity.aliasVa == job.pageStart) {
        const uint64_t retryAfter = out.pfnChanged ? 0ull : job.readOnlyGuardRetryAfterMs;
        const uint64_t armNowMs = (retryAfter != 0ull) ? GetTickCount64() : 0ull;
        if (retryAfter == 0ull || armNowMs >= retryAfter) {
            const uint64_t privateAllocBase =
                ScarlettReadOnlyPageGuard::QueryPrivateGuardableAllocationBase(job.pageStart);
            if (privateAllocBase != 0ull) {
                out.roGuardArm = TryArmReadOnlyGuardUnlocked(
                    readOnlyPageGuard, job.pageStart, out.preIdentity.aliasVa, remainingRoArmBudget);
                out.roGuardArm.allocationBase = privateAllocBase;
                out.guardArmUs += out.roGuardArm.armUs;
            }
        }
    }
    if (journal && !effectiveNeverUploaded && out.preIdentity.kind != 1) {
        // MappingGeneration() tracks xmem physical mappings only; do not reset
        // failed WriteWatch backoff on unrelated xmem remaps for kind==0 pages.
        const bool kindChanged = (out.preIdentity.kind != job.identityKind);
        const auto* const pagePtr =
            reinterpret_cast<const void*>(static_cast<uintptr_t>(job.pageStart));
        // If the page was previously classified non-WriteWatch, re-check lock-free
        // whether xmem now tracks this VA (handles VA reuse into a WW reservation).
        const bool xmemNowTracked =
            (job.journalSupport == ArenaJournalSupport::NotApplicable) &&
            journal->HasXmemWriteWatch(pagePtr, kPageBytes);
        const bool permanentlyInapplicable =
            (job.journalSupport == ArenaJournalSupport::NotApplicable) &&
            !out.pfnChanged && !kindChanged && !xmemNowTracked;
        const bool retryJournal = !permanentlyInapplicable &&
            (out.pfnChanged || kindChanged || xmemNowTracked ||
             GetTickCount64() >= job.journalRetryAfterMs);
        wwScratch.clear();
        if (retryJournal) {
            uint64_t queriedAllocBase = 0ull;
            const auto qStatus = journal->QueryDirtySubPagesDetailed(
                pagePtr, kPageBytes, job.lastWriteWatchEpoch, wwScratch,
                observedEpoch, &queriedAllocBase);
            if (qStatus == ScarlettWriteWatchJournal::QueryStatus::Ok) {
                sampled = true;
                out.journalQuerySuccess = true;
                out.journalClean = wwScratch.empty();
            } else if (qStatus == ScarlettWriteWatchJournal::QueryStatus::NotApplicableNonPrivate) {
                // Non-private memory (MEM_IMAGE, MEM_MAPPED, streaming pool) structurally
                // cannot carry MEM_WRITE_WATCH; classify cleanly without logging failures.
                out.journalClassifiedNotApplicable = true;
                out.journalNonApplicableAllocBase = 0ull;
            } else if (qStatus == ScarlettWriteWatchJournal::QueryStatus::NotApplicableNoWriteWatch) {
                // Plain MEM_PRIVATE reservation without MEM_WRITE_WATCH (immutable VAD flag):
                // record once and suppress futile periodic retries until identity/xmem changes.
                out.journalQueryFailure = true;
                out.journalClassifiedNotApplicable = true;
                out.journalNonApplicableAllocBase = queriedAllocBase;
            } else {
                out.journalQueryFailure = true;
            }
        } else {
            out.journalRetrySuppressed = true;
        }
        if (sampled) {
            pieces.bits = 0u;
            for (const auto& range : wwScratch) {
                pieces.Add(range.offsetBytes, range.sizeBytes);
            }
            if (pieces.bits == 0u) {
                uma_upload_detail::InvalidateUmaIntervalCacheSlot(job.pageStart);
                if (!ProbeTitlePageReadableUnlocked(job.pageStart)) {
                    sampled = false;
                    pieces.bits = ScarlettArenaRefreshMask::kAll;
                }
            }
        }
    }
    out.sampledFromJournal = sampled;
    out.observedEpoch = observedEpoch;

    if (!out.roGuardArm.attempted &&
        !sampled && pieces.bits == ScarlettArenaRefreshMask::kAll &&
        readOnlyPageGuard.IsEnabled() &&
        (out.preIdentity.kind == 1 ||
         (out.preIdentity.kind == 0 && !effectiveNeverUploaded &&
          out.preIdentity.aliasVa == job.pageStart))) {
        const uint64_t retryAfter = out.pfnChanged ? 0ull : job.readOnlyGuardRetryAfterMs;
        const uint64_t armNowMs = (retryAfter != 0ull) ? GetTickCount64() : 0ull;
        if (retryAfter == 0ull || armNowMs >= retryAfter) {
            uint64_t privateAllocBase = 0ull;
            const bool canArm = (out.preIdentity.kind == 1) ||
                ((privateAllocBase = ScarlettReadOnlyPageGuard::QueryPrivateGuardableAllocationBase(
                      job.pageStart)) != 0ull);
            if (canArm) {
                out.roGuardArm = TryArmReadOnlyGuardUnlocked(
                    readOnlyPageGuard, job.pageStart, out.preIdentity.aliasVa, remainingRoArmBudget);
                out.roGuardArm.allocationBase = privateAllocBase;
                out.guardArmUs += out.roGuardArm.armUs;
            }
        }
    }

    const uint64_t readStart = QpcNow();
    uint8_t* dstBytes = nullptr;
    if (pieces.bits != 0u) {
        try {
            out.scratchSlot = scratchPool.size();
            scratchPool.emplace_back();
            dstBytes = scratchPool[out.scratchSlot].data();
        } catch (...) {
            out.scratchSlot = SIZE_MAX;
            out.allRead = false;
        }
    }
    for (uint32_t pieceOff = 0u; pieceOff < kPageBytes;) {
        if (!pieces.Contains(pieceOff)) {
            ++out.piecesSkipped;
            pieceOff += kMergePieceBytes;
            continue;
        }
        const uint32_t runBegin = pieceOff;
        do {
            pieceOff += kMergePieceBytes;
        } while (pieceOff < kPageBytes && pieces.Contains(pieceOff));
        const uint32_t runBytes = pieceOff - runBegin;
        ++out.readCalls;
        const bool runRead = dstBytes && ReadTitleBytesUnlocked(
            job.pageStart + runBegin, dstBytes + runBegin, runBytes);
        if (runRead && runBytes > kMergePieceBytes) {
            out.readCallsCoalesced += runBytes / kMergePieceBytes - 1u;
        }
        for (uint32_t off = runBegin; off < pieceOff; off += kMergePieceBytes) {
            bool pieceRead = runRead;
            if (!pieceRead && runBytes > kMergePieceBytes && dstBytes) {
                ++out.readCalls;
                pieceRead = ReadTitleBytesUnlocked(
                    job.pageStart + off, dstBytes + off, kMergePieceBytes);
            }
            if (!pieceRead) {
                ++out.readFailures;
                out.allRead = false;
                continue;
            }
            ++out.piecesRead;
            if (effectiveNeverUploaded) {
                ++out.initialPiecesRead;
            }
            out.validPieceMask |= (uint32_t{1u} << (off / kMergePieceBytes));
        }
    }
    out.readUs += QpcDeltaUs(readStart, QpcNow());

    const uint64_t verifyIdStart = QpcNow();
    if (out.preIdentity.genBefore != 0ull &&
        out.preIdentity.genBefore == out.preIdentity.genAfter &&
        mapped_identity::MappingGeneration() == out.preIdentity.genAfter) {
        out.postIdentity = out.preIdentity;
    } else {
        out.postIdentity = mapped_identity::QueryPageIdentity(
            job.pageStart, kPageBytes, TranslateScarlettUmaAlias(job.pageStart));
    }
    out.identityUs += QpcDeltaUs(verifyIdStart, QpcNow());
    if (out.postIdentity.kind < 0 ||
        out.postIdentity.kind != out.preIdentity.kind ||
        out.postIdentity.aliasVa != out.preIdentity.aliasVa ||
        out.postIdentity.pfn != out.preIdentity.pfn) {
        out.postIdentityMismatch = true;
        out.allRead = false;
        out.validPieceMask = 0u;
    }
    if (!out.allRead && out.roGuardArm.armed) {
        readOnlyPageGuard.DisarmRange(out.roGuardArm.primaryPage, kPageBytes);
        out.roGuardArm.armed = false;
    }

    out.status = PageSampleStatus::Sampled;
    arenaOutOfLockSamples.fetch_add(1ull, std::memory_order_relaxed);
}

bool ScarlettTranslatedPageDirectory::Impl::CommitPageSampleLocked(
    const PageSampleOutcome& outcome,
    const SampleScratchPool& scratchPool,
    bool& outRefreshed,
    bool& outComplete,
    bool& outNeedsRetry) noexcept
{
    outRefreshed = false;
    outComplete = true;
    outNeedsRetry = false;
    auto& readOnlyPageGuard = ScarlettReadOnlyPageGuard::SharedInstance();

    const auto it = heldArenaPages.find(outcome.page);
    if (it == heldArenaPages.end() || it->second.lifetimeLease != outcome.lifetimeLease) {
        if (outcome.roGuardArm.armed) {
            readOnlyPageGuard.DisarmRange(outcome.roGuardArm.primaryPage, kPageBytes);
        }
        outComplete = false;
        return false;
    }
    HeldArenaPage& held = it->second;
    // Verify OCC commit sequence, mapping revision, and physical PFN BEFORE
    // touching cpuMirror or held page metadata. Rejects A-B-A remaps and
    // concurrent sampler/readback-publish races cleanly for retry.
    if (held.sampleCommitSeq != outcome.expectedCommitSeq ||
        held.mappingRevision != outcome.expectedMappingRevision ||
        held.physicalPfn != outcome.expectedPfn) {
        if (outcome.roGuardArm.armed &&
            (!held.readOnlyGuardTracked || held.readOnlyGuardEpoch != outcome.roGuardArm.epoch)) {
            readOnlyPageGuard.DisarmRange(outcome.roGuardArm.primaryPage, kPageBytes);
        }
        outNeedsRetry = true;
        outComplete = false;
        return false;
    }

    held.lastTouchedFrame = outcome.frameIndex;
    arenaIdentityQueryUs += outcome.identityUs;
    arenaGuardArmUs += outcome.guardArmUs;
    arenaReadMergeUs += outcome.readUs;

    if (outcome.status == PageSampleStatus::SkippedCleanRoGuard) {
        ++arenaGuardCleanSkips;
        if (outcome.roGuardFastGenSkip) {
            ++arenaGuardFastGenSkips;
        }
        if (outcome.submissionInitialRefresh) {
            ++arenaSubmitRefreshPages;
        }
        if (outcome.xmemGenAdvanced && outcome.newMappingGen != 0ull) {
            held.lastMappingGen = outcome.newMappingGen;
        } else if (!outcome.roGuardFastGenSkip && outcome.preIdentity.stableMappingGen != 0ull) {
            held.lastMappingGen = outcome.preIdentity.stableMappingGen;
        } else if (!outcome.roGuardFastGenSkip &&
                   outcome.preIdentity.kind == 0 &&
                   outcome.preIdentity.genBefore != 0ull &&
                   outcome.preIdentity.genBefore == outcome.preIdentity.genAfter) {
            held.lastMappingGen = outcome.preIdentity.genAfter;
        }
        held.lastLookedFrame = outcome.frameIndex;
        held.failedReadFrame = UINT64_MAX;
        held.retryReadAfterMs = 0ull;
        return true;
    }

    if (outcome.status == PageSampleStatus::InvalidIdentity) {
        held.ClearRoGuardState();
        held.identityKind = -1;
        if (!held.IsNeverUploaded()) {
            held.lastMappingGen = outcome.newMappingGen;
            held.lastLookedFrame = outcome.frameIndex;
        } else {
            held.lastMappingGen = 0ull;
            held.lastLookedFrame = UINT64_MAX;
        }
        ++held.sampleCommitSeq;
        ++arenaInvalidIdentitySkips;
        outComplete = false;
        return true;
    }

    if (outcome.status == PageSampleStatus::SkippedLookedOrBackoff) {
        held.identityKind = static_cast<int8_t>(outcome.preIdentity.kind);
        if (outcome.preIdentity.stableMappingGen != 0ull) {
            held.lastMappingGen = outcome.preIdentity.stableMappingGen;
        }
        if (outcome.roGuardInvalidated) {
            held.ClearRoGuardState();
        }
        if (outcome.readRetrySuppressed) {
            ++arenaReadRetrySuppressed;
        }
        return true;
    }

    // Full sampled commit.
    // Verify post-read physical identity BEFORE modifying cpuMirror so a
    // mid-read unmap/remap or A-B-A page swap never merges torn/stale bytes.
    if (outcome.postIdentityMismatch) {
        if (outcome.roGuardArm.armed) {
            readOnlyPageGuard.DisarmRange(outcome.roGuardArm.primaryPage, kPageBytes);
        }
        if (held.readOnlyGuardTracked) {
            readOnlyPageGuard.DisarmRange(held.readOnlyGuardPrimaryPage, kPageBytes);
            held.ClearRoGuardState();
        }
        held.identityKind = static_cast<int8_t>(outcome.postIdentity.kind);
        const bool remappedToLivePage = (outcome.postIdentity.kind >= 0);
        if (remappedToLivePage) {
            held.physicalPfn = outcome.postIdentity.pfn;
        }
        ++held.mappingRevision;
        held.lastMappingGen = 0ull;
        held.readOnlyGuardArmFailures = 0u;
        held.readOnlyGuardRetryAfterMs = 0ull;
        held.lastLookedFrame = UINT64_MAX;
        held.failedReadFrame = outcome.frameIndex;
        held.failedReadStripeEpoch = outcome.stripeEpoch;
        held.retryReadAfterMs = GetTickCount64() + 16ull;
        held.watchJournalAdvance = false;
        held.journalRetryAfterMs = 0ull;
        held.journalFailCount = 0u;
        held.journalSupport = ArenaJournalSupport::Unknown;
        held.journalNonApplicableAllocBase = 0ull;
        held.readOnlyGuardAllocationBase = 0ull;
        if (remappedToLivePage || held.IsNeverUploaded()) {
            // A mid-read remap to a new PFN invalidates the old snapshot and
            // retries immediately; a never-uploaded page stays pending so
            // required submissions fail closed instead of publishing zeros.
            held.MarkPendingInitialSnapshot();
            // The old physical mapping's completion ticket cannot certify
            // the replacement page, even if its queue completes later.
            held.bvhOutputPinned = false;
            MarkArenaPageDirtyLocked(outcome.page, held);
            const auto completion = arenaBvhCompletions.find(outcome.page);
            if (completion != arenaBvhCompletions.end()) {
                ForgetBvhBuildCompletionLocked(completion->second);
                arenaBvhCompletions.erase(completion);
            }
            if (outcome.submissionInitialRefresh) {
                ++arenaSubmitRefreshFailures;
            }
        } else {
            // An already-uploaded Active page unmapped mid-read left cpuMirror
            // untouched; preserve its last valid committed GPU snapshot.
            ++arenaInvalidIdentitySkips;
        }
        ++held.sampleCommitSeq;
        outComplete = false;
        outNeedsRetry = remappedToLivePage;
        return false;
    }

    // An XMem physical page unmapped back to a non-placeholder reserved region
    // reports kind==0, pfn==0 and reads zero bytes. Treat it like InvalidIdentity
    // so an already-uploaded Active page keeps its last committed GPU snapshot
    // instead of reverting to PendingInitialSnapshot and failing submission.
    if (outcome.pfnChanged &&
        outcome.preIdentity.kind == 0 &&
        outcome.preIdentity.pfn == 0ull &&
        !outcome.allRead &&
        outcome.validPieceMask == 0u) {
        if (outcome.roGuardArm.armed) {
            readOnlyPageGuard.DisarmRange(outcome.roGuardArm.primaryPage, kPageBytes);
        }
        if (held.readOnlyGuardTracked) {
            readOnlyPageGuard.DisarmRange(held.readOnlyGuardPrimaryPage, kPageBytes);
            held.ClearRoGuardState();
        }
        held.identityKind = -1;
        held.lastMappingGen = 0ull;
        held.lastLookedFrame = UINT64_MAX;
        ++held.sampleCommitSeq;
        ++arenaInvalidIdentitySkips;
        outComplete = false;
        return true;
    }

    held.identityKind = static_cast<int8_t>(outcome.preIdentity.kind);
    if (outcome.pfnChanged) {
        held.ClearRoGuardState();
        held.physicalPfn = outcome.preIdentity.pfn;
        ++held.mappingRevision;
        held.lastMappingGen = 0ull;
        held.MarkPendingInitialSnapshot();
        held.bvhOutputPinned = false;
        held.readOnlyGuardArmFailures = 0u;
        held.readOnlyGuardRetryAfterMs = 0ull;
        held.lastLookedFrame = UINT64_MAX;
        held.failedReadFrame = UINT64_MAX;
        held.watchJournalAdvance = false;
        held.journalRetryAfterMs = 0ull;
        held.journalFailCount = 0u;
        held.journalSupport = ArenaJournalSupport::Unknown;
        held.journalNonApplicableAllocBase = 0ull;
        MarkArenaPageDirtyLocked(outcome.page, held);
        const auto completion = arenaBvhCompletions.find(outcome.page);
        if (completion != arenaBvhCompletions.end()) {
            ForgetBvhBuildCompletionLocked(completion->second);
            arenaBvhCompletions.erase(completion);
        }
    } else if (outcome.preIdentity.stableMappingGen != 0ull) {
        held.lastMappingGen = outcome.preIdentity.stableMappingGen;
    }

    if (outcome.roGuardInvalidated) {
        held.ClearRoGuardState();
    }
    if (outcome.journalRetrySuppressed) {
        ++arenaJournalRetrySuppressed;
        if (outcome.submissionInitialRefresh) {
            ++arenaSubmitJournalRetrySuppressed;
        }
    }
    if (outcome.journalQuerySuccess) {
        held.journalRetryAfterMs = 0ull;
        held.journalFailCount = 0u;
        held.journalSupport = ArenaJournalSupport::Supported;
        held.journalNonApplicableAllocBase = 0ull;
        ++arenaJournalQuerySuccesses;
        if (outcome.journalClean) {
            ++arenaJournalCleanPages;
        }
        if (outcome.submissionInitialRefresh) {
            ++arenaSubmitJournalQuerySuccesses;
            if (outcome.journalClean) {
                ++arenaSubmitJournalCleanPages;
            }
        }
    } else if (outcome.journalQueryFailure) {
        if (held.journalFailCount < 255u) {
            ++held.journalFailCount;
        }
        if (outcome.journalClassifiedNotApplicable) {
            held.journalSupport = ArenaJournalSupport::NotApplicable;
            held.journalNonApplicableAllocBase = outcome.journalNonApplicableAllocBase;
            held.journalRetryAfterMs = (std::numeric_limits<uint64_t>::max)();
        } else {
            const uint64_t jBackoffMs =
                (held.journalFailCount == 1u) ? 2000ull
                : (held.journalFailCount == 2u ? 8000ull : 30000ull);
            held.journalRetryAfterMs = GetTickCount64() + jBackoffMs;
        }
        ++arenaJournalQueryFailures;
        if (outcome.submissionInitialRefresh) {
            ++arenaSubmitJournalQueryFailures;
        }
    } else if (outcome.journalClassifiedNotApplicable) {
        held.journalSupport = ArenaJournalSupport::NotApplicable;
        held.journalNonApplicableAllocBase = outcome.journalNonApplicableAllocBase;
        held.journalRetryAfterMs = (std::numeric_limits<uint64_t>::max)();
    }

    if (outcome.roGuardArm.faultCooldown) {
        held.readOnlyGuardRetryAfterMs =
            GetTickCount64() + ScarlettReadOnlyPageGuard::kReArmCooldownMs;
    } else if (outcome.roGuardArm.attempted) {
        if (outcome.roGuardArm.armed) {
            ++arenaGuardArms;
            if (outcome.roGuardArm.nonStreaming) {
                ++arenaGuardNonStreamArms;
            }
            held.readOnlyGuardArmFailures = 0u;
            held.readOnlyGuardRetryAfterMs = 0ull;
        } else {
            ++arenaGuardArmFailures;
            if (held.readOnlyGuardArmFailures < 255u) {
                ++held.readOnlyGuardArmFailures;
            }
            const uint64_t backoffMs = outcome.roGuardArm.backedOff
                ? ScarlettReadOnlyPageGuard::kBackedOffReArmCooldownMs
                : (held.readOnlyGuardArmFailures >= 4u
                    ? 30000ull
                    : static_cast<uint64_t>(held.readOnlyGuardArmFailures) * 2000ull);
            held.readOnlyGuardRetryAfterMs = GetTickCount64() + backoffMs;
        }
    }

    const bool initial = held.IsNeverUploaded();
    if (outcome.submissionInitialRefresh) {
        ++arenaSubmitRefreshPages;
        if (initial) {
            ++arenaSubmitInitialRefreshPages;
        }
    }
    arenaRefreshPiecesSkipped += outcome.piecesSkipped;
    arenaRefreshReadCalls += outcome.readCalls;
    arenaReadCallsCoalesced += outcome.readCallsCoalesced;
    arenaRefreshReadFailures += outcome.readFailures;
    arenaRefreshPiecesRead += outcome.piecesRead;
    arenaRefreshInitialPiecesRead += outcome.initialPiecesRead;

    uint32_t changedDwords = 0u;
    // Never publish partial/torn bytes into cpuMirror for an initial snapshot.
    const bool canMergeMirror =
        outcome.scratchSlot < scratchPool.size() &&
        outcome.validPieceMask != 0u &&
        (outcome.allRead || !held.IsNeverUploaded());
    if (canMergeMirror) {
        const uint64_t mergeStart = QpcNow();
        uint8_t* mirrorBase = ArenaMirrorDataLocked(held.mirrorSlot);
        const uint8_t* sampledData = scratchPool[outcome.scratchSlot].data();
        uint32_t mask = outcome.validPieceMask;
        if (ArenaMirrorPageLocked(held.mirrorSlot).owners > 1u) {
            bool differs = false;
            for (uint32_t checkMask = mask; checkMask; checkMask &= checkMask - 1u) {
                const uint32_t off = static_cast<uint32_t>(std::countr_zero(checkMask)) * kMergePieceBytes;
                if (std::memcmp(sampledData + off, mirrorBase + off, kMergePieceBytes) != 0) {
                    differs = true;
                    break;
                }
            }
            if (!differs) {
                mask = 0u;
            } else {
                if (!EnsureWritableArenaMirrorLocked(held)) {
                    if (outcome.roGuardArm.armed)
                        readOnlyPageGuard.DisarmRange(outcome.roGuardArm.primaryPage, kPageBytes);
                    held.readOnlyGuardTracked = false;
                    held.lastLookedFrame = UINT64_MAX;
                    ++held.sampleCommitSeq;
                    outNeedsRetry = true;
                    outComplete = false;
                    return false;
                }
                mirrorBase = ArenaMirrorDataLocked(held.mirrorSlot);
            }
        }
        while (mask != 0u) {
            const uint32_t pieceIdx = static_cast<uint32_t>(std::countr_zero(mask));
            mask &= (mask - 1u);
            const uint32_t off = pieceIdx * kMergePieceBytes;
            changedDwords += MergeChangedDwords(
                sampledData + off, mirrorBase + off, off, held);
        }
        if (changedDwords) UnindexArenaMirrorLocked(held.mirrorSlot);
        // Rejoin converged baselines only after a full stable direct sample.
        // Each VA keeps its own dirty words and its own GPU allocation.
        const auto& identity = outcome.postIdentity;
        constexpr uint32_t fullMask = (1u << (kPageBytes / kMergePieceBytes)) - 1u;
        if (outcome.allRead && outcome.validPieceMask == fullMask && identity.kind == 1 &&
            identity.aliasVa == (outcome.page << kPageShift) &&
            identity.stableMappingGen != 0ull &&
            identity.stableMappingGen == mapped_identity::MappingGeneration()) {
            ShareArenaMirrorLocked(held, identity.pfn);
        }
        arenaReadMergeUs += QpcDeltaUs(mergeStart, QpcNow());
    }

    if (outcome.allRead) {
        if (held.IsInitialDeferred()) {
            WriteDirectoryEntryLocked(outcome.page, held.copyIndex, held.offsetInArena, false);
            held.ownership = ArenaPageOwnership::PendingInitialSnapshot;
        }
        held.lastLookedFrame = outcome.frameIndex;
        held.failedReadFrame = UINT64_MAX;
        held.retryReadAfterMs = 0ull;
        held.watchJournalAdvance = outcome.sampledFromJournal;
        if (outcome.sampledFromJournal) {
            held.lastWriteWatchEpoch = outcome.observedEpoch;
            held.lastJournalStripeEpoch = outcome.stripeEpoch;
        }
        if (outcome.postIdentity.stableMappingGen != 0ull) {
            held.lastMappingGen = outcome.postIdentity.stableMappingGen;
        } else if (outcome.postIdentity.kind == 0 &&
                   outcome.postIdentity.genBefore != 0ull &&
                   outcome.postIdentity.genBefore == outcome.postIdentity.genAfter) {
            held.lastMappingGen = outcome.postIdentity.genAfter;
        }
        if (outcome.roGuardArm.armed) {
            uint64_t obsGen = outcome.roGuardArm.mappingGen;
            bool stillClean = false;
            if (outcome.postIdentity.kind == 1) {
                stillClean = outcome.roGuardArm.isXmemMapped
                    ? ((outcome.roGuardArm.aliasCount != 0u && outcome.roGuardArm.aliasSetHash != 0ull)
                           ? readOnlyPageGuard.IsXmemMappedPageStillClean(
                                 outcome.roGuardArm.primaryPage,
                                 outcome.roGuardArm.pfnSlot,
                                 outcome.roGuardArm.epoch,
                                 outcome.roGuardArm.physicalId,
                                 outcome.roGuardArm.sectionMapEpoch,
                                 outcome.roGuardArm.aliasCount,
                                 outcome.roGuardArm.aliasSetHash,
                                 obsGen)
                           : readOnlyPageGuard.IsXmemMappedPageStillClean(
                                 outcome.roGuardArm.primaryPage,
                                 outcome.roGuardArm.pfnSlot,
                                 outcome.roGuardArm.epoch,
                                 outcome.roGuardArm.physicalId,
                                 outcome.roGuardArm.sectionMapEpoch,
                                 outcome.roGuardArm.peerPage,
                                 obsGen))
                    : readOnlyPageGuard.IsPageStillClean(
                          outcome.roGuardArm.primaryPage,
                          outcome.roGuardArm.pfnSlot,
                          outcome.roGuardArm.epoch);
            } else {
                stillClean = (outcome.roGuardArm.allocationBase != 0ull &&
                    readOnlyPageGuard.IsPrivatePageStillClean(
                        outcome.roGuardArm.primaryPage,
                        outcome.roGuardArm.allocationBase,
                        outcome.roGuardArm.epoch));
            }
            if (stillClean) {
                held.readOnlyGuardTracked = true;
                held.readOnlyGuardIsXmemMapped = outcome.roGuardArm.isXmemMapped;
                held.readOnlyGuardPrimaryPage = outcome.roGuardArm.primaryPage;
                held.readOnlyGuardPeerPage = outcome.roGuardArm.peerPage;
                held.readOnlyGuardAliasCount = outcome.roGuardArm.aliasCount;
                held.readOnlyGuardAliasSetHash = outcome.roGuardArm.aliasSetHash;
                held.readOnlyGuardPfnSlot = outcome.roGuardArm.pfnSlot;
                held.readOnlyGuardEpoch = outcome.roGuardArm.epoch;
                held.readOnlyGuardPhysicalId = outcome.roGuardArm.physicalId;
                held.readOnlyGuardSectionMapEpoch = outcome.roGuardArm.sectionMapEpoch;
                held.readOnlyGuardAllocationBase = outcome.roGuardArm.allocationBase;
                if (outcome.roGuardArm.isXmemMapped && obsGen != 0ull) {
                    held.lastMappingGen = obsGen;
                }
            } else {
                held.ClearRoGuardState();
                // A CPU write hit this page after arming PAGE_READONLY; do not
                // suppress a same-frame follow-up inspection via lastLookedFrame.
                held.lastLookedFrame = UINT64_MAX;
            }
        }
        outComplete = true;
    } else {
        if (outcome.roGuardArm.armed) {
            readOnlyPageGuard.DisarmRange(outcome.roGuardArm.primaryPage, kPageBytes);
        }
        held.ClearRoGuardState();
        held.lastLookedFrame = UINT64_MAX;
        held.failedReadFrame = outcome.frameIndex;
        held.failedReadStripeEpoch = outcome.stripeEpoch;
        held.retryReadAfterMs = GetTickCount64() + 16ull;
        if (outcome.submissionInitialRefresh) {
            ++arenaSubmitRefreshFailures;
        }
        outComplete = false;
    }

    if (changedDwords > 0u) {
        arenaDwordsMerged += changedDwords;
        MarkArenaPageDirtyLocked(outcome.page, held);
        outRefreshed = true;
    }
    ++held.sampleCommitSeq;
    return true;
}

ScarlettTranslatedPageDirectory::Impl::SampleBatchResult
ScarlettTranslatedPageDirectory::Impl::ExecuteArenaSampleBatch(
    std::unique_lock<std::mutex>& lock,
    std::vector<PageSampleJob> workList,
    uint64_t frameIndex,
    bool submissionMode,
    uint32_t* remainingRoArmBudget)
{
    SampleBatchResult result{};
    if (workList.empty()) {
        return result;
    }
    if (!initialized || shuttingDown) {
        result.hr = E_NOT_VALID_STATE;
        result.allComplete = false;
        return result;
    }

    auto& readOnlyPageGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    ScarlettWriteWatchJournal* const journal = writeWatchJournal;
    std::vector<ScarlettWriteWatchJournal::DirtyRange> wwScratch;
    SampleScratchPool scratchPool;
    std::vector<PageSampleOutcome> outcomes;
    constexpr unsigned kMaxSampleAttempts = 3u;

    for (unsigned attempt = 0u; attempt < kMaxSampleAttempts && !workList.empty(); ++attempt) {
        outcomes.clear();
        outcomes.resize(workList.size());
        scratchPool.clear();
        {
            ScopedUnlockedOp unlocked(*this, lock);
            if (!unlocked.Active()) {
                result.hr = E_NOT_VALID_STATE;
                result.allComplete = false;
                return result;
            }
            for (size_t i = 0u; i < workList.size(); ++i) {
                SamplePageOutsideLock(
                    workList[i], journal, wwScratch, scratchPool, remainingRoArmBudget, outcomes[i]);
            }
        }
        if (!initialized || shuttingDown) {
            for (const auto& oc : outcomes) {
                if (oc.roGuardArm.armed) {
                    readOnlyPageGuard.DisarmRange(oc.roGuardArm.primaryPage, kPageBytes);
                }
            }
            result.hr = E_NOT_VALID_STATE;
            result.allComplete = false;
            return result;
        }

        std::vector<PageSampleJob> retryWork;
        for (const auto& oc : outcomes) {
            bool refreshed = false;
            bool complete = true;
            bool needsRetry = false;
            (void)CommitPageSampleLocked(oc, scratchPool, refreshed, complete, needsRetry);
            if (needsRetry) {
                const auto it = heldArenaPages.find(oc.page);
                if (it != heldArenaPages.end()) {
                    retryWork.push_back(BuildPageSampleJobLocked(
                        oc.page, it->second, frameIndex, oc.submissionInitialRefresh, oc.required, oc.diagnosticStage));
                } else if (submissionMode && oc.required) {
                    result.hr = E_NOT_VALID_STATE;
                    result.allComplete = false;
                    return result;
                }
                continue;
            }
            if (refreshed) {
                ++result.refreshedPages;
            }
            if (!complete) {
                result.allComplete = false;
                if (submissionMode) {
                    const auto it = heldArenaPages.find(oc.page);
                    if (it == heldArenaPages.end()) {
                        if (oc.required) {
                            result.hr = E_NOT_VALID_STATE;
                            return result;
                        }
                        continue;
                    }
                    HeldArenaPage& held = it->second;
                    // Already-uploaded pages retain their last GPU snapshot.
                    // A never-uploaded page that is now genuinely unmapped has
                    // no backing to publish, so hide it until remapping permits
                    // a fresh initial snapshot. Live PFN remaps retry above and
                    // still fail closed below on retry exhaustion.
                    if (held.IsNeverUploaded()) {
                        if (held.identityKind < 0) {
                            ClearDirectoryEntryLocked(oc.page);
                            held.ownership = ArenaPageOwnership::DeferredIncomplete;
                            held.retryReadAfterMs = GetTickCount64() + 16ull;
                            continue;
                        }
                        if (oc.required) {
                            sync_diag::Note(
                                sync_diag::ArenaFailure, oc.page, oc.diagnosticStage,
                                held.physicalPfn, held.mappingRevision);
                            result.hr = HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
                            return result;
                        }
                        ClearDirectoryEntryLocked(oc.page);
                        held.ownership = ArenaPageOwnership::DeferredIncomplete;
                        held.retryReadAfterMs = GetTickCount64() + 16ull;
                    }
                }
            }
        }
        workList = std::move(retryWork);
    }

    // Never silently fall through after retry exhaustion: fail closed on any
    // remaining required submission page and report incomplete to batch callers.
    if (!workList.empty()) {
        result.allComplete = false;
        if (submissionMode) {
            for (const auto& pending : workList) {
                const auto it = heldArenaPages.find(pending.page);
                if (it != heldArenaPages.end() && it->second.IsNeverUploaded() &&
                    it->second.identityKind < 0) {
                    ClearDirectoryEntryLocked(pending.page);
                    it->second.ownership = ArenaPageOwnership::DeferredIncomplete;
                    it->second.retryReadAfterMs = GetTickCount64() + 16ull;
                    continue;
                }
                if (pending.required) {
                    const uint64_t pfn = (it != heldArenaPages.end())
                        ? it->second.physicalPfn : pending.physicalPfn;
                    const uint64_t rev = (it != heldArenaPages.end())
                        ? it->second.mappingRevision : pending.expectedMappingRevision;
                    sync_diag::Note(
                        sync_diag::ArenaFailure, pending.page, pending.diagnosticStage, pfn, rev);
                    ++arenaSubmitRetryExhaustions;
                    result.hr = HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
                    return result;
                }
                if (it != heldArenaPages.end() && it->second.IsNeverUploaded()) {
                    ClearDirectoryEntryLocked(pending.page);
                    it->second.ownership = ArenaPageOwnership::DeferredIncomplete;
                    it->second.retryReadAfterMs = GetTickCount64() + 16ull;
                }
            }
        }
    }
    return result;
}

bool ScarlettTranslatedPageDirectory::Impl::IsHeldRoGuardFastCleanLocked(
    uint64_t page,
    HeldArenaPage& held,
    ScarlettReadOnlyPageGuard& guard,
    uint64_t curXmemGen) const noexcept
{
    if (!held.readOnlyGuardTracked ||
        held.identityKind != 1 ||
        held.IsInitialDeferred() ||
        curXmemGen == 0ull) {
        return false;
    }
    if (curXmemGen != held.lastMappingGen) {
        uint64_t verifiedGen = 0ull;
        if (!held.readOnlyGuardIsXmemMapped ||
            held.readOnlyGuardPrimaryPage != (page << kPageShift) ||
            held.readOnlyGuardAliasCount == 0u ||
            held.readOnlyGuardAliasSetHash == 0ull ||
            !guard.TryVerifyXmemMappedPageLockFree(
                held.readOnlyGuardPrimaryPage,
                held.readOnlyGuardPfnSlot,
                held.readOnlyGuardEpoch,
                held.readOnlyGuardPhysicalId,
                held.readOnlyGuardSectionMapEpoch,
                held.readOnlyGuardAliasCount,
                held.readOnlyGuardAliasSetHash,
                curXmemGen,
                verifiedGen)) {
            return false;
        }
        held.lastMappingGen = verifiedGen;
        return true;
    }
    if (!guard.IsPageStillClean(
            held.readOnlyGuardPrimaryPage,
            held.readOnlyGuardPfnSlot,
            held.readOnlyGuardEpoch)) {
        return false;
    }
    if (held.readOnlyGuardIsXmemMapped && held.readOnlyGuardPeerPage != 0ull &&
        !guard.IsPageStillClean(
            held.readOnlyGuardPeerPage,
            held.readOnlyGuardPfnSlot,
            held.readOnlyGuardEpoch)) {
        return false;
    }
    return true;
}

uint32_t ScarlettTranslatedPageDirectory::Impl::RefreshArenaPagesBatch(
    std::unique_lock<std::mutex>& lock,
    std::span<const uint64_t> pages,
    uint64_t frameIndex,
    bool submissionInitialRefresh,
    bool* allPagesRead,
    uint32_t* remainingRoArmBudget)
{
    if (allPagesRead) {
        *allPagesRead = true;
    }
    if (pages.empty() || !initialized || shuttingDown) {
        return 0u;
    }

    auto& readOnlyPageGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    const uint64_t curXmemGen = mapped_identity::MappingGeneration();
    std::vector<PageSampleJob> jobs;
    jobs.reserve(pages.size());

    // Fast-skip lock-free clean RO-guarded pages under the short lock before
    // building out-of-lock sample jobs for pages that need inspection.
    for (uint64_t page : pages) {
        if (page >= kClampSentinelPage) {
            continue;
        }
        const auto it = heldArenaPages.find(page);
        if (it == heldArenaPages.end()) {
            continue;
        }
        HeldArenaPage& held = it->second;
        held.lastTouchedFrame = frameIndex;
        if (IsHeldRoGuardFastCleanLocked(page, held, readOnlyPageGuard, curXmemGen)) {
            ++arenaGuardCleanSkips;
            ++arenaGuardFastGenSkips;
            if (submissionInitialRefresh) {
                ++arenaSubmitRefreshPages;
            }
            held.lastLookedFrame = frameIndex;
            held.failedReadFrame = UINT64_MAX;
            held.retryReadAfterMs = 0ull;
            continue;
        }
        jobs.push_back(BuildPageSampleJobLocked(
            page, held, frameIndex, submissionInitialRefresh, /*required=*/true));
    }

    if (jobs.empty()) {
        return 0u;
    }

    const SampleBatchResult batch = ExecuteArenaSampleBatch(
        lock, std::move(jobs), frameIndex, /*submissionMode=*/false, remainingRoArmBudget);
    if (allPagesRead && (!batch.allComplete || FAILED(batch.hr))) {
        *allPagesRead = false;
    }
    return batch.refreshedPages;
}

bool ScarlettTranslatedPageDirectory::Impl::MapAndRefreshWindow(
    std::unique_lock<std::mutex>& lock,
    uint64_t firstPage,
    uint64_t endPage,
    uint64_t frameIndex,
    RecordingReferences* refs,
    uint32_t* remainingRoArmBudget,
    bool boundedWrittenSpan,
    bool openedForWrite)
{
    const uint64_t mappingGen = refs ? mapped_identity::MappingGeneration() : 0ull;
    const uint64_t poolGen = addressRanges ? addressRanges->Generation() : 0ull;
    auto refreshWindowEpoch = [&]() {
        if (refs && (refs->preparedFrame != frameIndex ||
                     refs->preparedDirectoryRevision != recordingWindowRevision ||
                     refs->preparedMappingGeneration != mappingGen ||
                     refs->preparedPoolGeneration != poolGen)) {
            refs->preparedArenaWindows.clear();
            refs->preparedNativeAddresses.clear();
            refs->preparedFrame = frameIndex;
            refs->preparedDirectoryRevision = recordingWindowRevision;
            refs->preparedMappingGeneration = mappingGen;
            refs->preparedPoolGeneration = poolGen;
        }
    };
    refreshWindowEpoch();
    if (refs) {
        if (const auto* cached = FindCoveringWindowEntry(
                refs->preparedArenaWindows, firstPage, endPage, openedForWrite)) {
            arenaRecordingWindowHits.fetch_add(1ull, std::memory_order_relaxed);
            arenaRecordingWindowPagesAvoided.fetch_add(endPage - firstPage, std::memory_order_relaxed);
            return cached->second.firstMapped;
        }
    }
    bool firstMapped = false;
    bool encounteredHole = false;
    bool fullyPreparedWindow = (refs != nullptr);
    const uint32_t reserve = (std::min)(config.maxFaultPagesPerFrame, config.maxArenaPages / 4u);
    const uint32_t speculativeLimit = config.maxArenaPages - reserve;
    std::vector<uint64_t> mappedArenaPagesToRefresh;
    mappedArenaPagesToRefresh.reserve(static_cast<size_t>((std::min)(endPage - firstPage, uint64_t{64ull})));

    for (uint64_t page = firstPage; page < endPage; ++page) {
        const bool explicitPage = (page == firstPage);
        const bool registeredRange = !encounteredHole ||
            (addressRanges && addressRanges->Contains(page << kPageShift, kPageBytes));
        const bool allowArena = explicitPage || boundedWrittenSpan ||
            (registeredRange && heldArenaPages.size() < speculativeLimit);
        bool capacityBlocked = false;
        if (MapPageWithLock(lock, page, allowArena, &capacityBlocked, remainingRoArmBudget, refs)) {
            if (heldArenaPages.find(page) != heldArenaPages.end()) {
                mappedArenaPagesToRefresh.push_back(page);
                fullyPreparedWindow = fullyPreparedWindow && refs->pages.contains(page);
            } else if (!IsNativeTitlePageLocked(page)) {
                fullyPreparedWindow = false;
            }
            if (explicitPage) {
                firstMapped = true;
            }
            continue;
        }
        // Stable refusedPages holes remain refused for the rest of this
        // (frame, recordingWindowRevision, mappingGen, poolGen) epoch, whereas
        // capacity/speculative-limit skips must stay uncached for retry.
        if (capacityBlocked || !refusedPages.contains(page)) {
            fullyPreparedWindow = false;
        }
        encounteredHole = true;
    }

    bool allRefreshed = true;
    if (!mappedArenaPagesToRefresh.empty()) {
        (void)RefreshArenaPagesBatch(
            lock, mappedArenaPagesToRefresh, frameIndex, false, &allRefreshed, remainingRoArmBudget);
    }
    if (!initialized || shuttingDown) {
        return false;
    }
    if (openedForWrite) {
        // Native buffers discovered during admission start read-only.
        OpenTitleBuffersInWrittenSpanLocked(firstPage, endPage);
    }

    if (fullyPreparedWindow && allRefreshed &&
        mapped_identity::MappingGeneration() == mappingGen &&
        (!addressRanges || addressRanges->Generation() == poolGen)) {
        const uint64_t preVerifyRoFaultSeq =
            ScarlettReadOnlyPageGuard::SharedInstance().CurrentFaultLogSeq();
        bool writableOpened = true;
        bool anyRefusedHole = false;
        bool hasRoGuardedPages = false;
        bool hasNonRoArenaPages = false;
        uint32_t nonRoWwStripeMask = 0u;
        std::vector<std::pair<uint64_t, std::weak_ptr<const void>>> windowArenaLeases;
        try {
            windowArenaLeases.reserve(mappedArenaPagesToRefresh.size());
        } catch (...) {
        }
        for (uint64_t page = firstPage; page < endPage; ++page) {
            if (IsNativeTitlePageLocked(page)) {
                writableOpened &= !translated_shader_cache::IsPageDirectoryEntryReadOnly(
                    directoryShadow[page].copyIndexAndFlags);
                continue;
            }
            if (refusedPages.contains(page)) {
                anyRefusedHole = true;
                continue;
            }
            const auto it = heldArenaPages.find(page);
            if (it == heldArenaPages.end() || it->second.IsInitialDeferred() ||
                it->second.lastLookedFrame != frameIndex || !refs->pages.contains(page)) {
                fullyPreparedWindow = false;
                break;
            }
            if (it->second.readOnlyGuardTracked) {
                hasRoGuardedPages = true;
            } else {
                hasNonRoArenaPages = true;
                nonRoWwStripeMask |= ScarlettWriteWatchJournal::ComputeStripeMask(
                    static_cast<uintptr_t>(page << kPageShift), kPageBytes);
            }
            if (it->second.lifetimeLease) {
                try {
                    windowArenaLeases.emplace_back(page, std::weak_ptr<const void>(it->second.lifetimeLease));
                } catch (...) {
                    fullyPreparedWindow = false;
                    break;
                }
            } else {
                fullyPreparedWindow = false;
                break;
            }
        }
        if (fullyPreparedWindow) {
            refreshWindowEpoch();
            try {
                auto [it, inserted] = refs->preparedArenaWindows.try_emplace(
                    firstPage,
                    RecordingReferences::PreparedWindow{
                        endPage, writableOpened, firstMapped, anyRefusedHole});
                if (!inserted) {
                    if (endPage > it->second.endPage) {
                        it->second.endPage = endPage;
                        it->second.writableOpened = writableOpened;
                        it->second.firstMapped = firstMapped;
                        it->second.hasRefusedHole = anyRefusedHole;
                    } else if (endPage == it->second.endPage && writableOpened) {
                        // A narrower write cannot grant permission for the cached suffix.
                        it->second.writableOpened = true;
                    }
                }
            } catch (...) {
            }

            // Publish into the directory-wide current-frame window cache so subsequent
            // fresh command lists in the same frame hit TryFastLockFreeDispatchPrepare
            // without taking Impl::mutex or re-walking RefreshArenaPagesBatch.
            FramePreparedWindowEntry sharedEntry{};
            sharedEntry.endPage = endPage;
            sharedEntry.roFaultLogSeq = hasRoGuardedPages ? preVerifyRoFaultSeq : 0ull;
            if (hasRoGuardedPages) {
                ComputeFrameWindowRoRanges(
                    firstPage, endPage,
                    sharedEntry.canonFirst64k, sharedEntry.canonLast64k,
                    sharedEntry.altFirst64k, sharedEntry.altLast64k);
            }
            sharedEntry.wwStripeMask = (hasNonRoArenaPages && writeWatchJournal) ? nonRoWwStripeMask : 0u;
            sharedEntry.wwStripeEpochSum = (sharedEntry.wwStripeMask != 0u)
                ? writeWatchJournal->StripeDirtyEpochSum(sharedEntry.wwStripeMask)
                : 0ull;
            sharedEntry.writableOpened = writableOpened;
            sharedEntry.firstMapped = firstMapped;
            sharedEntry.hasRefusedHole = anyRefusedHole;
            sharedEntry.hasRoGuardedPages = hasRoGuardedPages;
            sharedEntry.hasNonRoArenaPages = hasNonRoArenaPages;
            sharedEntry.arenaPageLeases = std::move(windowArenaLeases);

            AcquireSRWLockExclusive(&framePreparedLock);
            if (framePreparedFrame != frameIndex ||
                framePreparedDirRev != recordingWindowRevision ||
                framePreparedMapGen != mappingGen ||
                framePreparedPoolGen != poolGen) {
                framePreparedWindows.clear();
                framePreparedNativeAddresses.clear();
                framePreparedFrame = frameIndex;
                framePreparedDirRev = recordingWindowRevision;
                framePreparedMapGen = mappingGen;
                framePreparedPoolGen = poolGen;
            }
            try {
                const auto existing = framePreparedWindows.find(firstPage);
                if (existing != framePreparedWindows.end()) {
                    if (sharedEntry.endPage > existing->second.endPage) {
                        existing->second = std::move(sharedEntry);
                    } else if (sharedEntry.endPage == existing->second.endPage) {
                        sharedEntry.writableOpened =
                            sharedEntry.writableOpened || existing->second.writableOpened;
                        existing->second = std::move(sharedEntry);
                    }
                } else if (framePreparedWindows.size() < kMaxFramePreparedWindows) {
                    framePreparedWindows.emplace(firstPage, std::move(sharedEntry));
                }
            } catch (...) {
            }
            ReleaseSRWLockExclusive(&framePreparedLock);
        }
    }
    return firstMapped;
}

HRESULT ScarlettTranslatedPageDirectory::Impl::MapPackedSource(
    std::unique_lock<std::mutex>& lock,
    uint64_t address,
    uint64_t bytes,
    RecordingReferences* refs,
    bool retryRefused,
    uint32_t* remainingRoArmBudget,
    uint64_t headerQword,
    bool submissionForceWhole)
{
    if (bytes == 0ull || bytes - 1ull > UINT64_MAX - address) {
        return E_INVALIDARG;
    }
    const uint64_t first = address >> kPageShift;
    const uint64_t end = ((address + (bytes - 1ull)) >> kPageShift) + 1ull;

    // When a dehydrated/packed BLAS is submitted at a VA whose arena pages were
    // previously unpacked in-place on the GPU (either same VA reused for a new
    // BLAS or re-dehydrated after a frame gap), keep pages in their existing
    // arena slots (preventing directory-slot churn) and force a full 64 KiB
    // re-upload so unchanged CPU bytes cannot be skipped by RO-guard or delta diff.
    bool forceWholeUpload = false;
    if (submissionForceWhole && headerQword != 0ull) {
        const auto trackedIt = trackedPackedSources.find(address);
        const bool isNewOrReplaced =
            (trackedIt == trackedPackedSources.end()) ||
            (trackedIt->second.headerQword != headerQword) ||
            (trackedIt->second.byteLength != bytes);
        const bool gapExceeded =
            (trackedIt != trackedPackedSources.end()) &&
            (currentFrame != UINT64_MAX) &&
            (trackedIt->second.lastFrame != UINT64_MAX) &&
            (currentFrame > trackedIt->second.lastFrame + kPackedReuploadGapFrames);
        forceWholeUpload = isNewOrReplaced || gapExceeded;
        if (trackedIt != trackedPackedSources.end()) {
            trackedIt->second.headerQword = headerQword;
            trackedIt->second.byteLength = bytes;
            trackedIt->second.lastFrame = currentFrame;
        } else {
            if (trackedPackedSources.size() >= 16384u && currentFrame != UINT64_MAX) {
                for (auto pruneIt = trackedPackedSources.begin(); pruneIt != trackedPackedSources.end();) {
                    if (pruneIt->second.lastFrame != UINT64_MAX &&
                        currentFrame > pruneIt->second.lastFrame + 256ull) {
                        pruneIt = trackedPackedSources.erase(pruneIt);
                    } else {
                        ++pruneIt;
                    }
                }
            }
            trackedPackedSources.emplace(address, TrackedPackedSource{headerQword, bytes, currentFrame});
        }
    }

    auto& readOnlyPageGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    for (uint64_t page = first; page < end; ++page) {
        if (retryRefused) {
            refusedPages.erase(page);
        }
        bool capacityBlocked = false;
        if (!MapPageWithLock(lock, page, true, &capacityBlocked, remainingRoArmBudget, refs)) {
            if (!initialized || shuttingDown) {
                return E_NOT_VALID_STATE;
            }
            return HRESULT_FROM_WIN32(capacityBlocked ? ERROR_RETRY : ERROR_PARTIAL_COPY);
        }
        if (forceWholeUpload) {
            const auto heldIt = heldArenaPages.find(page);
            if (heldIt != heldArenaPages.end() && !heldIt->second.IsNeverUploaded()) {
                HeldArenaPage& held = heldIt->second;
                if (held.readOnlyGuardTracked) {
                    readOnlyPageGuard.DisarmRange(held.readOnlyGuardPrimaryPage, kPageBytes);
                    held.ClearRoGuardState();
                }
                held.MarkPendingInitialSnapshot();
                held.lastLookedFrame = UINT64_MAX;
                held.bvhOutputPinned = false;
                MarkArenaPageDirtyLocked(page, held);
            }
        }
    }
    return S_OK;
}

void ScarlettTranslatedPageDirectory::Impl::ScanUploadBufferForBlasPointers(
    std::unique_lock<std::mutex>& lock,
    uint64_t address,
    uint64_t frameIndex,
    RecordingReferences* refs,
    uint32_t* remainingRoArmBudget)
{
    if (!initialized || shuttingDown || !refs) {
        return;
    }
    const uint64_t minAddr = minTitlePage << kPageShift;
    if (address < minAddr || (address >> kPageShift) >= kClampSentinelPage) {
        return;
    }
    const uint64_t scanKey = address >> 12u;
    if (refs->scannedUploadPages.find(scanKey) != refs->scannedUploadPages.end()) {
        return;
    }

    // Determine bounded scan span: if inside a registered title buffer (e.g. a
    // TLAS instance-descriptor upload ring), scan up to 512 KiB (8,192 64-byte
    // D3D12_RAYTRACING_INSTANCE_DESC records). When no registry is attached
    // (unit tests), fall back to scanning one 64 KiB page.
    constexpr uint64_t kMaxUploadScanBytes = 512ull * 1024ull;
    uint64_t scanBytes = 0ull;
    if (resourceRegistry) {
        ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (!resourceRegistry->TryPeekAnyMetadata(
                address, meta, D3D12_RESOURCE_DIMENSION_BUFFER) ||
            meta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            address < meta.baseAddress ||
            address - meta.baseAddress >= meta.backingBytes) {
            try {
                refs->scannedUploadPages.insert(scanKey);
            } catch (...) {
            }
            return;
        }
        const uint64_t remBytes = meta.backingBytes - (address - meta.baseAddress);
        scanBytes = (std::min)(remBytes, kMaxUploadScanBytes);
    } else {
        scanBytes = kPageBytes;
    }
    const uint64_t alignedAddr = (address + 7ull) & ~7ull;
    if (alignedAddr < address || alignedAddr - address >= scanBytes) {
        try {
            refs->scannedUploadPages.insert(scanKey);
        } catch (...) {
        }
        return;
    }
    scanBytes = (scanBytes - (alignedAddr - address)) & ~7ull;
    if (scanBytes < sizeof(uint64_t)) {
        try {
            refs->scannedUploadPages.insert(scanKey);
        } catch (...) {
        }
        return;
    }

    const uint64_t selfPage = address >> kPageShift;
    constexpr size_t kMaxDiscoveredBlasPages = 256u;
    std::vector<uint64_t> discoveredPages;
    {
        ScopedUnlockedOp unlocked(*this, lock);
        if (!unlocked.Active()) {
            return;
        }
        constexpr size_t kChunkBytes = 4096u;
        std::array<uint64_t, kChunkBytes / sizeof(uint64_t)> chunkWords{};
        std::unordered_set<uint64_t> seenPages;
        uint64_t cursor = alignedAddr;
        uint64_t remaining = scanBytes;
        while (remaining >= sizeof(uint64_t) &&
               discoveredPages.size() < kMaxDiscoveredBlasPages) {
            const size_t step = static_cast<size_t>((std::min)(
                remaining, static_cast<uint64_t>(kChunkBytes)));
            if (!ReadTitleBytesUnlocked(cursor, chunkWords.data(), step)) {
                break;
            }
            const size_t wordCount = step / sizeof(uint64_t);
            for (size_t wi = 0u; wi < wordCount; ++wi) {
                const uint64_t word = chunkWords[wi];
                if ((word & 0xFFull) != 0ull || word < minAddr) {
                    continue;
                }
                const uint64_t targetPage = word >> kPageShift;
                if (targetPage >= kClampSentinelPage || targetPage == selfPage) {
                    continue;
                }
                if (addressRanges &&
                    !addressRanges->Contains(targetPage << kPageShift, kPageBytes)) {
                    continue;
                }
                if (seenPages.insert(targetPage).second) {
                    discoveredPages.push_back(targetPage);
                    if (discoveredPages.size() >= kMaxDiscoveredBlasPages) {
                        break;
                    }
                }
            }
            cursor += step;
            remaining -= step;
        }
    }
    if (!initialized || shuttingDown) {
        return;
    }
    try {
        refs->scannedUploadPages.insert(scanKey);
    } catch (...) {
    }
    for (const uint64_t blasPage : discoveredPages) {
        if (!initialized || shuttingDown) {
            return;
        }
        if (IsNativeTitlePageLocked(blasPage) ||
            heldArenaPages.find(blasPage) != heldArenaPages.end() ||
            refusedPages.find(blasPage) != refusedPages.end()) {
            continue;
        }
        (void)MapAndRefreshWindow(
            lock, blasPage, blasPage + 1ull, frameIndex, refs, remainingRoArmBudget);
    }
}

bool ScarlettTranslatedPageDirectory::Impl::HasMappedFaultEntriesLocked() const noexcept
{
    const uint32_t* raw = mappedFaultBufferAtomic.load(std::memory_order_acquire);
    if (!raw) {
        return false;
    }
    if ((raw[1] | raw[2] | raw[3]) != 0u) {
        return true;
    }
    __m128i acc = _mm_setzero_si128();
    for (uint32_t i = 4u; i < kFaultDwords; i += 4u) {
        acc = _mm_or_si128(acc, _mm_loadu_si128(reinterpret_cast<const __m128i*>(raw + i)));
    }
    return _mm_movemask_epi8(_mm_cmpeq_epi32(acc, _mm_setzero_si128())) != 0xFFFF;
}

uint32_t ScarlettTranslatedPageDirectory::Impl::DrainFaultPagesLocked(
    std::vector<uint64_t>& outPages, uint32_t maxPages)
{
    if (!mappedFaultBuffer) {
        return 0u;
    }
    const uint32_t limit = (maxPages > 0u) ? maxPages : config.maxFaultPagesPerFrame;
    auto* volFaults = reinterpret_cast<volatile uint32_t*>(mappedFaultBuffer);
    const auto needsNoService = [&](uint64_t page) noexcept {
        const bool mapped = translated_shader_cache::DecodePageDirectoryCopyIndex(
            directoryShadow[page].copyIndexAndFlags) != 0u;
        return !ScarlettFaultNeedsService(mapped, heldArenaPages.find(page) != heldArenaPages.end());
    };
    for (uint32_t i = 1u; i < kFaultDwords; ++i) {
        const uint32_t page = volFaults[i];
        if (page != 0u) {
            if (page >= minTitlePage && page < kClampSentinelPage &&
                !needsNoService(page) && faultBacklog.Push(page, minTitlePage, kClampSentinelPage)) {
                ++faultsDrained;
            }
            volFaults[i] = 0u;
        }
    }
    return faultBacklog.Drain(outPages, limit, needsNoService);
}

void ScarlettTranslatedPageDirectory::Impl::ServiceFaultPagesLocked(
    std::unique_lock<std::mutex>& lock, uint64_t frameIndex, uint32_t& roArmBudget)
{
    if (!initialized || shuttingDown || frameFaultPagesServiced >= config.maxFaultPagesPerFrame) {
        return;
    }
    const uint32_t remaining = config.maxFaultPagesPerFrame - frameFaultPagesServiced;
    std::vector<uint64_t> faultPages;
    (void)DrainFaultPagesLocked(faultPages, remaining);
    if (faultPages.empty()) {
        return;
    }
    frameFaultPagesServiced += static_cast<uint32_t>(faultPages.size());
    frameFaultPagesServicedAtomic.store(frameFaultPagesServiced, std::memory_order_release);
    bool arenaCapacityBlocked = false;
    std::vector<uint64_t> faultPagesToRefresh;
    faultPagesToRefresh.reserve(faultPages.size());
    for (uint64_t page : faultPages) {
        if (heldArenaPages.find(page) != heldArenaPages.end()) {
            faultPagesToRefresh.push_back(page);
            ++faultArenaRefreshes;
            continue;
        }
        const bool allowArena = !arenaCapacityBlocked &&
            faultPagesMappedTotal < config.maxFaultPagesTotal;
        if (MapPageWithLock(lock, page, allowArena, &arenaCapacityBlocked, &roArmBudget)) {
            if (const auto hit = heldArenaPages.find(page); hit != heldArenaPages.end()) {
                (void)ChargeScarlettFaultArenaPage(hit->second.faultMapped, faultPagesMappedTotal);
                faultPagesToRefresh.push_back(page);
            }
            ++faultPagesMapped;
        } else if (refusedPages.find(page) == refusedPages.end()) {
            bool readable = allowArena;
            if (!readable) {
                ScopedUnlockedOp unlocked(*this, lock);
                if (unlocked.Active()) {
                    readable = ProbeTitlePageReadableUnlocked(page << kPageShift);
                }
            }
            if (initialized && !shuttingDown && readable &&
                faultBacklog.Push(page, minTitlePage, kClampSentinelPage)) {
                ++faultRetries;
            }
        }
    }
    if (!faultPagesToRefresh.empty()) {
        (void)RefreshArenaPagesBatch(
            lock, faultPagesToRefresh, frameIndex, false, nullptr, &roArmBudget);
    }
}

// ============================================================================
// Lock-Free Recording Window Fast Path & Dispatch Preparation
// ============================================================================

translated_shader_cache::TranslatedPageDirectoryBinding
ScarlettTranslatedPageDirectory::Impl::TryFastLockFreeDispatchPrepare(
    const DispatchPrepareRequest& req, RecordingReferences* refs) const noexcept
{
    if (req.frameIndex != currentFrameAtomic.load(std::memory_order_acquire) ||
        req.bvhCompletion != nullptr ||
        submissionSyncFailed.load(std::memory_order_acquire)) {
        return {};
    }
    // At pass/command-list entry (no recording epoch yet for this frame),
    // peek the mapped fault ring so mid-frame GPU faults from an earlier pass
    // bail out into PrepareForDispatchImpl immediately instead of waiting a frame.
    if ((!refs || refs->preparedFrame != req.frameIndex) &&
        frameFaultPagesServicedAtomic.load(std::memory_order_relaxed) < config.maxFaultPagesPerFrame &&
        mappedFaultBufferAtomic.load(std::memory_order_acquire) != nullptr &&
        HasMappedFaultEntriesLocked()) {
        return {};
    }
    const SlotMemoryDispatchKind dispatchKind = req.EffectiveDispatchKind();
    const bool isBuilder = (dispatchKind == SlotMemoryDispatchKind::StructureBuilder);

    const uint64_t dirRev = recordingWindowRevisionAtomic.load(std::memory_order_acquire);
    const uint64_t mapGen = mapped_identity::MappingGeneration();
    const uint64_t poolGen = addressRanges ? addressRanges->Generation() : 0ull;
    const uint64_t minAddr = minTitlePage << kPageShift;
    const bool refsEpochValid =
        refs != nullptr &&
        refs->preparedFrame == req.frameIndex &&
        refs->preparedDirectoryRevision == dirRev &&
        refs->preparedMappingGeneration == mapGen &&
        refs->preparedPoolGeneration == poolGen;

    auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    struct SharedFrameCacheGuard {
        SRWLOCK* lock = nullptr;
        bool held = false;
        void Acquire(SRWLOCK* l) noexcept {
            if (!held) {
                lock = l;
                AcquireSRWLockShared(lock);
                held = true;
            }
        }
        void Release() noexcept {
            if (held) {
                ReleaseSRWLockShared(lock);
                held = false;
            }
        }
        ~SharedFrameCacheGuard() noexcept {
            Release();
        }
    } sharedCacheGuard;

    bool sharedEpochChecked = false;
    bool sharedEpochValid = false;
    bool usedSharedFrameCache = false;
    std::vector<std::pair<uint64_t, std::shared_ptr<const void>>> pendingPins;
    std::vector<std::pair<uint64_t, RecordingReferences::PreparedWindow>> pendingRefWindows;
    std::vector<uint64_t> pendingRefNativeAddrs;

    auto ensureSharedEpochValid = [&]() noexcept -> bool {
        if (!refs) {
            return false;
        }
        if (!sharedEpochChecked) {
            sharedCacheGuard.Acquire(&framePreparedLock);
            sharedEpochValid =
                (framePreparedFrame == req.frameIndex &&
                 framePreparedDirRev == dirRev &&
                 framePreparedMapGen == mapGen &&
                 framePreparedPoolGen == poolGen);
            sharedEpochChecked = true;
        }
        return sharedEpochValid;
    };

    auto isNativeAddressPrepared = [&](uint64_t addr) noexcept -> bool {
        if (refsEpochValid && refs->preparedNativeAddresses.contains(addr)) {
            return true;
        }
        if (!ensureSharedEpochValid()) {
            return false;
        }
        if (!framePreparedNativeAddresses.contains(addr)) {
            return false;
        }
        try {
            pendingRefNativeAddrs.push_back(addr);
            usedSharedFrameCache = true;
            return true;
        } catch (...) {
            return false;
        }
    };

    auto isPageWindowCovered = [&](uint64_t firstPage, uint64_t endPage,
                                   bool requireWritable) noexcept -> bool {
        if (refsEpochValid &&
            FindCoveringWindowEntry(
                refs->preparedArenaWindows, firstPage, endPage, requireWritable) != nullptr) {
            return true;
        }
        if (!ensureSharedEpochValid()) {
            return false;
        }
        const auto* sharedHit = FindCoveringWindowEntry(
            framePreparedWindows, firstPage, endPage, requireWritable);
        if (!sharedHit) {
            return false;
        }
        const auto& entry = sharedHit->second;
        if (entry.hasRoGuardedPages) {
            if (roGuard.CurrentFaultLogSeq() != entry.roFaultLogSeq &&
                roGuard.HasFaultOverlapRangesSince(
                    entry.roFaultLogSeq,
                    entry.canonFirst64k, entry.canonLast64k,
                    entry.altFirst64k, entry.altLast64k)) {
                return false;
            }
        }
        if (entry.hasNonRoArenaPages && writeWatchJournal && entry.wwStripeMask != 0u) {
            if (writeWatchJournal->StripeDirtyEpochSum(entry.wwStripeMask) != entry.wwStripeEpochSum) {
                return false;
            }
        }
        try {
            const size_t pinRollbackSize = pendingPins.size();
            for (const auto& [page, weakLease] : entry.arenaPageLeases) {
                if (page < firstPage || page >= endPage) {
                    continue;
                }
                if (refs->pages.contains(page)) {
                    continue;
                }
                auto strongLease = weakLease.lock();
                if (!strongLease) {
                    pendingPins.resize(pinRollbackSize);
                    return false;
                }
                pendingPins.emplace_back(page, std::move(strongLease));
            }
            pendingRefWindows.emplace_back(
                firstPage,
                RecordingReferences::PreparedWindow{
                    endPage,
                    entry.writableOpened || requireWritable,
                    entry.firstMapped,
                    entry.hasRefusedHole});
            usedSharedFrameCache = true;
            return true;
        } catch (...) {
            return false;
        }
    };

    auto commitSharedHitsToRefs = [&]() noexcept -> bool {
        if (!usedSharedFrameCache || !refs) {
            return true;
        }
        try {
            if (!refsEpochValid) {
                refs->preparedArenaWindows.clear();
                refs->preparedNativeAddresses.clear();
                refs->preparedFrame = req.frameIndex;
                refs->preparedDirectoryRevision = dirRev;
                refs->preparedMappingGeneration = mapGen;
                refs->preparedPoolGeneration = poolGen;
            }
            for (auto& [page, lease] : pendingPins) {
                refs->pages.try_emplace(page, std::move(lease));
            }
            for (const auto& [wFirst, win] : pendingRefWindows) {
                auto [it, inserted] = refs->preparedArenaWindows.try_emplace(wFirst, win);
                if (!inserted) {
                    if (win.endPage > it->second.endPage) {
                        it->second = win;
                    } else if (win.endPage == it->second.endPage && win.writableOpened) {
                        it->second.writableOpened = true;
                    }
                }
            }
            for (const uint64_t nativeAddr : pendingRefNativeAddrs) {
                refs->preparedNativeAddresses.insert(nativeAddr);
            }
            return true;
        } catch (...) {
            return false;
        }
    };

    uint64_t hitCount = 0ull;
    uint64_t pagesAvoided = 0ull;

    // Validate root constants directly in the lock-free fast path so ordinary
    // float/int constants do not force every dispatch onto the directory mutex.
    if (req.rootConstants && req.rootConstantCount > 0u) {
        auto checkConstAddr = [&](uint64_t addr) noexcept -> bool {
            if (addr < minAddr) {
                return true;
            }
            const uint64_t page = addr >> kPageShift;
            if (page >= kClampSentinelPage) {
                return true;
            }
            if (isPageWindowCovered(page, page + 1ull, false)) {
                ++hitCount;
                ++pagesAvoided;
                return true;
            }
            if (addressRanges) {
                // Ordinary non-address constants fail Contains() immediately under
                // the shared SRWLOCK; only genuine unmapped title addresses bail out.
                return !addressRanges->Contains(page << kPageShift, kPageBytes);
            }
            return !isBuilder;
        };
        for (size_t i = 0u; i < req.rootConstantCount; ++i) {
            const uint32_t c = req.rootConstants[i];
            if (i + 1u < req.rootConstantCount) {
                const uint32_t hi = req.rootConstants[i + 1u];
                if (hi >= 1u && hi <= 0x1Fu && c >= kPageBytes) {
                    const uint64_t addr = uint64_t{c} | (uint64_t{hi} << 32u);
                    if (!checkConstAddr(addr)) {
                        return {};
                    }
                }
            }
            if (isBuilder && c >= 0x01000000u && c < 0x20000000u) {
                const uint64_t addr = uint64_t{c} << 8u;
                if (!checkConstAddr(addr)) {
                    return {};
                }
            }
        }
    }

    // Case 1: Zero addresses and non-builder steady-state fast path.
    if (req.rootAddressCount == 0u && req.writtenAddressCount == 0u && !isBuilder) {
        sharedCacheGuard.Release();
        auto fast = TryBuildFastHeapBindingLockFree(req.visibleHeap);
        if (!fast.ready) {
            return {};
        }
        if (recordingWindowRevisionAtomic.load(std::memory_order_acquire) != dirRev ||
            currentFrameAtomic.load(std::memory_order_acquire) != req.frameIndex ||
            mapped_identity::MappingGeneration() != mapGen ||
            (addressRanges && addressRanges->Generation() != poolGen) ||
            submissionSyncFailed.load(std::memory_order_acquire)) {
            return {};
        }
        if (!commitSharedHitsToRefs()) {
            return {};
        }
        if (hitCount > 0ull) {
            arenaRecordingWindowHits.fetch_add(hitCount, std::memory_order_relaxed);
            arenaRecordingWindowPagesAvoided.fetch_add(pagesAvoided, std::memory_order_relaxed);
            arenaLockFreeWindowHits.fetch_add(hitCount, std::memory_order_relaxed);
        }
        return fast;
    }

    // Case 2: Every requested window is already pinned in this recording's
    // preparedArenaWindows/preparedNativeAddresses or the directory-wide current-frame
    // prepared window cache under current revision/gen.
    for (size_t i = 0u; i < req.writtenAddressCount; ++i) {
        const uint64_t addr = req.writtenAddresses ? req.writtenAddresses[i] : 0ull;
        if (addr < minAddr) {
            continue;
        }
        const uint64_t firstPage = addr >> kPageShift;
        if (firstPage >= kClampSentinelPage) {
            continue;
        }
        if (!refs) {
            return {};
        }
        if (isNativeAddressPrepared(addr)) {
            ++hitCount;
            ++pagesAvoided;
            continue;
        }
        bool authoritativeBuilderSpan = false;
        const uint64_t windowBytes = isBuilder
            ? ResolveBuilderWrittenWindowBytes(
                  config, req, i, addr, resourceRegistry.get(), addressRanges.get(),
                  &authoritativeBuilderSpan)
            : ResolveOrdinaryWrittenWindowBytes(config, req, i);
        const uint64_t endPage = ComputeWindowEndPage(
            addr, windowBytes, isBuilder && !authoritativeBuilderSpan, addressRanges.get());
        if (!isPageWindowCovered(firstPage, endPage, /*requireWritable=*/true)) {
            return {};
        }
        ++hitCount;
        pagesAvoided += (endPage - firstPage);
    }

    for (size_t i = 0u; i < req.rootAddressCount; ++i) {
        const uint64_t addr = req.rootAddresses ? req.rootAddresses[i] : 0ull;
        if (addr < minAddr) {
            continue;
        }
        const uint64_t firstPage = addr >> kPageShift;
        if (firstPage >= kClampSentinelPage) {
            continue;
        }
        if (!refs) {
            return {};
        }
        if (isBuilder) {
            bool written = false;
            for (size_t j = 0u; req.writtenAddresses && j < req.writtenAddressCount; ++j) {
                if (req.writtenAddresses[j] == addr) {
                    written = true;
                    break;
                }
            }
            if (!written) {
                if ((addr & (mapped_identity::PackedBvhHeader::kAlignmentBytes - 1u)) == 0u &&
                    !isNativeAddressPrepared(addr)) {
                    const auto cand = refs->packedSourceCandidates.find(addr);
                    if (cand == refs->packedSourceCandidates.end()) {
                        return {};
                    }
                    if (cand->second) {
                        ++hitCount;
                        continue;
                    }
                }
                if (refs->scannedUploadPages.find(addr >> 12u) == refs->scannedUploadPages.end()) {
                    return {};
                }
            }
        }
        const uint64_t windowBytes = isBuilder ? config.defaultViewWindowBytes : uint64_t{kPageBytes};
        const uint64_t endPage = ComputeWindowEndPage(
            addr, windowBytes, isBuilder, addressRanges.get());
        if (!isPageWindowCovered(firstPage, endPage, /*requireWritable=*/false)) {
            return {};
        }
        ++hitCount;
        pagesAvoided += (endPage - firstPage);
    }

    sharedCacheGuard.Release();
    auto fast = TryBuildFastHeapBindingLockFree(req.visibleHeap);
    if (!fast.ready) {
        return {};
    }
    // Seqlock-style post-check: verify no directory replacement, frame flip,
    // or xmem remap raced with our lock-free window check.
    if (recordingWindowRevisionAtomic.load(std::memory_order_acquire) != dirRev ||
        currentFrameAtomic.load(std::memory_order_acquire) != req.frameIndex ||
        mapped_identity::MappingGeneration() != mapGen ||
        (addressRanges && addressRanges->Generation() != poolGen) ||
        submissionSyncFailed.load(std::memory_order_acquire)) {
        return {};
    }
    if (!commitSharedHitsToRefs()) {
        return {};
    }
    if (hitCount > 0ull) {
        arenaRecordingWindowHits.fetch_add(hitCount, std::memory_order_relaxed);
        arenaRecordingWindowPagesAvoided.fetch_add(pagesAvoided, std::memory_order_relaxed);
        arenaLockFreeWindowHits.fetch_add(hitCount, std::memory_order_relaxed);
    }
    return fast;
}

translated_shader_cache::TranslatedPageDirectoryBinding
ScarlettTranslatedPageDirectory::Impl::PrepareForDispatchImpl(
    const DispatchPrepareRequest& req)
{
    if (req.bvhCompletion) {
        *req.bvhCompletion = {};
    }
    if (!req.cmdList || !req.visibleHeap || submissionSyncFailed.load(std::memory_order_acquire)) {
        return {};
    }

    RecordingReferences* refs = nullptr;
    if (req.recordingReferences) {
        if (!*req.recordingReferences) {
            *req.recordingReferences = Microsoft::WRL::Make<RecordingReferences>();
            if (!*req.recordingReferences) {
                return {};
            }
        }
        refs = req.recordingReferences->Get();
        if (std::find(refs->heaps.begin(), refs->heaps.end(), req.visibleHeap) == refs->heaps.end()) {
            refs->heaps.push_back(req.visibleHeap);
        }
    }

    if (auto fast = TryFastLockFreeDispatchPrepare(req, refs); fast.ready) {
        return fast;
    }

    const SlotMemoryDispatchKind dispatchKind = req.EffectiveDispatchKind();
    const bool isBuilder = (dispatchKind == SlotMemoryDispatchKind::StructureBuilder);

    const uint64_t lockWaitStart = QpcNow();
    std::unique_lock<std::mutex> lock(mutex);
    arenaLockWaitUs += QpcDeltaUs(lockWaitStart, QpcNow());
    if (!initialized || shuttingDown || !req.cmdList || !req.visibleHeap) {
        return {};
    }
    if (heaps.find(req.visibleHeap) == heaps.end()) {
        return {};
    }

    uint32_t dispatchRoArmBudget = (std::max)(1024u, config.maxFaultPagesPerFrame);
    if (req.frameIndex != currentFrame) {
        currentFrame = req.frameIndex;
        currentFrameAtomic.store(req.frameIndex, std::memory_order_release);
        nextEvictionDrainMs = 0ull;
        frameFaultPagesServiced = 0u;
        frameFaultPagesServicedAtomic.store(0u, std::memory_order_release);
        refusedPages.clear();
        refusedPagesMapGen = mapped_identity::MappingGeneration();
        SweepArenaPages(lock);
        if (!initialized || shuttingDown) {
            return {};
        }
        ServiceFaultPagesLocked(lock, req.frameIndex, dispatchRoArmBudget);
    } else if (frameFaultPagesServiced < config.maxFaultPagesPerFrame &&
               (faultBacklog.Size() > 0u || HasMappedFaultEntriesLocked())) {
        ServiceFaultPagesLocked(lock, req.frameIndex, dispatchRoArmBudget);
    }

    if (!initialized || shuttingDown) {
        return {};
    }

    // Root constants: 64-bit pairs require validated address ranges (or builder
    // fallback when no range table is provided). Compact 256-byte shifted
    // pointers are strictly builder-only.
    if (req.rootConstants && req.rootConstantCount > 0u) {
        const auto isPlausibleConstAddr = [&](uint64_t addr) noexcept -> bool {
            if (addr < (minTitlePage << kPageShift)) {
                return false;
            }
            if (addressRanges) {
                return addressRanges->Contains(addr & ~(uint64_t{kPageBytes} - 1u), kPageBytes);
            }
            return isBuilder;
        };
        for (size_t i = 0u; i < req.rootConstantCount; ++i) {
            const uint32_t c = req.rootConstants[i];
            if (i + 1u < req.rootConstantCount) {
                const uint32_t hi = req.rootConstants[i + 1u];
                if (hi >= 1u && hi <= 0x1Fu && c >= kPageBytes) {
                    const uint64_t addr = uint64_t{c} | (uint64_t{hi} << 32u);
                    const uint64_t page = addr >> kPageShift;
                    if (isPlausibleConstAddr(addr)) {
                        (void)MapAndRefreshWindow(
                            lock, page, page + 1ull, req.frameIndex, refs, &dispatchRoArmBudget);
                    }
                }
            }
            if (isBuilder && c >= 0x01000000u && c < 0x20000000u) {
                const uint64_t addr = uint64_t{c} << 8u;
                const uint64_t page = addr >> kPageShift;
                if (isPlausibleConstAddr(addr)) {
                    (void)MapAndRefreshWindow(
                        lock, page, page + 1ull, req.frameIndex, refs, &dispatchRoArmBudget);
                }
            }
        }
    }

    auto recordPreparedNativeAddress = [&](uint64_t titleAddr) {
        if (!refs) {
            return;
        }
        const uint64_t curMapGen = mapped_identity::MappingGeneration();
        const uint64_t poolGen = addressRanges ? addressRanges->Generation() : 0ull;
        if (refs->preparedFrame != req.frameIndex ||
            refs->preparedDirectoryRevision != recordingWindowRevision ||
            refs->preparedMappingGeneration != curMapGen ||
            refs->preparedPoolGeneration != poolGen) {
            refs->preparedArenaWindows.clear();
            refs->preparedNativeAddresses.clear();
            refs->preparedFrame = req.frameIndex;
            refs->preparedDirectoryRevision = recordingWindowRevision;
            refs->preparedMappingGeneration = curMapGen;
            refs->preparedPoolGeneration = poolGen;
        }
        try {
            refs->preparedNativeAddresses.insert(titleAddr);
        } catch (...) {
        }
        AcquireSRWLockExclusive(&framePreparedLock);
        if (framePreparedFrame != req.frameIndex ||
            framePreparedDirRev != recordingWindowRevision ||
            framePreparedMapGen != curMapGen ||
            framePreparedPoolGen != poolGen) {
            framePreparedWindows.clear();
            framePreparedNativeAddresses.clear();
            framePreparedFrame = req.frameIndex;
            framePreparedDirRev = recordingWindowRevision;
            framePreparedMapGen = curMapGen;
            framePreparedPoolGen = poolGen;
        }
        if (framePreparedNativeAddresses.size() < kMaxFramePreparedWindows) {
            try {
                framePreparedNativeAddresses.insert(titleAddr);
            } catch (...) {
            }
        }
        ReleaseSRWLockExclusive(&framePreparedLock);
    };

    bool mappedBvhOutput = false;
    uint64_t bvhOutputEndPage = 0ull;
    if (req.writtenAddresses && req.writtenAddressCount > 0u) {
        for (size_t i = 0u; i < req.writtenAddressCount; ++i) {
            const uint64_t addr = req.writtenAddresses[i];
            if (addr < (minTitlePage << kPageShift)) {
                continue;
            }
            const uint64_t firstPage = addr >> kPageShift;
            if (firstPage >= kClampSentinelPage) {
                continue;
            }
            if (OpenTitleBufferAtAddressLocked(addr)) {
                recordPreparedNativeAddress(addr);
                mappedBvhOutput |= (req.bvhCompletion != nullptr && addr == req.bvhOutput.titleAddress);
                continue;
            }
            bool authoritativeBuilderSpan = false;
            const uint64_t windowBytes = isBuilder
                ? ResolveBuilderWrittenWindowBytes(
                      config, req, i, addr, resourceRegistry.get(), addressRanges.get(),
                      &authoritativeBuilderSpan)
                : ResolveOrdinaryWrittenWindowBytes(config, req, i);
            const uint64_t endPage = ComputeWindowEndPage(
                addr, windowBytes, isBuilder && !authoritativeBuilderSpan, addressRanges.get());
            const bool isBvhTarget = (req.bvhCompletion != nullptr && addr == req.bvhOutput.titleAddress);
            const bool boundedWrittenSpan = authoritativeBuilderSpan || isBvhTarget ||
                (!isBuilder && req.writtenAddressWindowBytes && req.writtenAddressWindowBytes[i] > 0ull);
            if (MapAndRefreshWindow(
                    lock, firstPage, endPage, req.frameIndex, refs, &dispatchRoArmBudget,
                    boundedWrittenSpan, /*openedForWrite=*/true)) {
                if (isBvhTarget) {
                    mappedBvhOutput = true;
                    bvhOutputEndPage = (std::max)(bvhOutputEndPage, endPage);
                }
            }
        }
    }

    if (req.bvhCompletion && !mappedBvhOutput &&
        req.bvhOutput.titleAddress >= (minTitlePage << kPageShift)) {
        const uint64_t bvhAddr = req.bvhOutput.titleAddress;
        const uint64_t bvhPage = bvhAddr >> kPageShift;
        if (bvhPage < kClampSentinelPage) {
            if (OpenTitleBufferAtAddressLocked(bvhAddr)) {
                recordPreparedNativeAddress(bvhAddr);
                mappedBvhOutput = true;
            } else {
                uint64_t bvhEndPage = bvhPage + 1ull;
                if (req.bvhOutput.headerBytes > 0u) {
                    bvhEndPage = ComputeWindowEndPage(
                        bvhAddr, uint64_t{req.bvhOutput.headerBytes}, false, nullptr);
                }
                if (isBuilder) {
                    bool authSpan = false;
                    const uint64_t winBytes = ResolveBuilderWrittenWindowBytes(
                        config, req, req.writtenAddressCount, bvhAddr,
                        resourceRegistry.get(), addressRanges.get(), &authSpan);
                    bvhEndPage = (std::max)(bvhEndPage,
                        ComputeWindowEndPage(bvhAddr, winBytes, !authSpan, addressRanges.get()));
                }
                if (MapAndRefreshWindow(
                        lock, bvhPage, bvhEndPage, req.frameIndex, refs, &dispatchRoArmBudget,
                        /*boundedWrittenSpan=*/true, /*openedForWrite=*/true)) {
                    mappedBvhOutput = true;
                    bvhOutputEndPage = (std::max)(bvhOutputEndPage, bvhEndPage);
                }
            }
        }
    }

    if (req.rootAddresses && req.rootAddressCount > 0u) {
        for (size_t i = 0u; i < req.rootAddressCount; ++i) {
            const uint64_t addr = req.rootAddresses[i];
            if (addr < (minTitlePage << kPageShift)) {
                continue;
            }
            const uint64_t firstPage = addr >> kPageShift;
            if (firstPage >= kClampSentinelPage) {
                continue;
            }
            const uint64_t windowBytes = isBuilder ? config.defaultViewWindowBytes : uint64_t{kPageBytes};
            const uint64_t endPage = ComputeWindowEndPage(
                addr, windowBytes, isBuilder, addressRanges.get());
            bool packed = false;
            bool rootIsWritten = false;
            if (isBuilder) {
                for (size_t j = 0u; req.writtenAddresses && j < req.writtenAddressCount; ++j) {
                    rootIsWritten |= (req.writtenAddresses[j] == addr);
                }
            }
            if (isBuilder &&
                !rootIsWritten &&
                (addr & (mapped_identity::PackedBvhHeader::kAlignmentBytes - 1u)) == 0u &&
                refs) {
                if (!IsNativeTitlePageLocked(firstPage)) {
                    const auto [candidate, fresh] = refs->packedSourceCandidates.try_emplace(addr, false);
                    if (fresh) {
                        mapped_identity::PackedBvhHeader hdr{};
                        {
                            ScopedUnlockedOp unlocked(*this, lock);
                            if (unlocked.Active()) {
                                hdr = ProbePackedSourceUnlocked(addr);
                            }
                        }
                        if (!initialized || shuttingDown) {
                            return {};
                        }
                        candidate->second = hdr.valid;
                        if (hdr.valid) {
                            (void)MapPackedSource(
                                lock, addr, hdr.byteLength, refs, false, &dispatchRoArmBudget,
                                hdr.rawHeader, /*submissionForceWhole=*/false);
                        }
                    }
                    packed = candidate->second;
                }
            }
            if (!packed) {
                (void)MapAndRefreshWindow(
                    lock, firstPage, endPage, req.frameIndex, refs, &dispatchRoArmBudget);
                if (isBuilder && !rootIsWritten && refs) {
                    ScanUploadBufferForBlasPointers(
                        lock, addr, req.frameIndex, refs, &dispatchRoArmBudget);
                    if (!initialized || shuttingDown) {
                        return {};
                    }
                }
            }
        }
    }

    if (!initialized || shuttingDown || submissionSyncFailed.load(std::memory_order_acquire)) {
        return {};
    }
    // Binding readiness covers the heap wiring. Window lookahead may contain holes,
    // and submission revalidates the arena pages pinned by this recording.
    auto binding = BuildBindingForHeapLocked(req.visibleHeap);
    if (binding.ready && req.bvhCompletion && mappedBvhOutput) {
        *req.bvhCompletion = GetSlotMemoryBvhBuildCompletionLocked(
            req.bvhOutput, req.visibleHeap, bvhOutputEndPage);
    }
    return binding;
}

// ============================================================================
// Public Residency & Dispatch Preparation Entrypoints
// ============================================================================

bool ScarlettTranslatedPageDirectory::MapPage(uint64_t pageIndex, bool allowArenaFallback) noexcept
try
{
    if (!impl_) {
        return false;
    }
    std::unique_lock<std::mutex> lock(impl_->mutex);
    return impl_->MapPageWithLock(lock, pageIndex, allowArenaFallback);
}
catch (...) {
    return false;
}

bool ScarlettTranslatedPageDirectory::UnmapArenaPage(uint64_t pageIndex) noexcept
try
{
    if (!impl_) {
        return false;
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized || pageIndex >= kClampSentinelPage) {
        return false;
    }
    return m.ReclaimArenaPageLocked(pageIndex);
}
catch (...) {
    return false;
}

void ScarlettTranslatedPageDirectory::TrimEmptyArenas(uint64_t frame) noexcept
{
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->TrimEmptyArenasLocked(frame);
}

uint32_t ScarlettTranslatedPageDirectory::RefreshArenaPages(
    uint64_t firstPage,
    uint64_t endPageExclusive,
    uint64_t frameIndex) noexcept
try
{
    if (!impl_ || firstPage >= endPageExclusive) {
        return 0u;
    }
    Impl& m = *impl_;
    std::unique_lock<std::mutex> lock(m.mutex);
    if (!m.initialized || m.shuttingDown) {
        return 0u;
    }
    const uint64_t clampedEnd = (std::min)(endPageExclusive, uint64_t{kClampSentinelPage});
    if (firstPage >= clampedEnd) {
        return 0u;
    }
    std::vector<uint64_t> pages;
    pages.reserve(static_cast<size_t>((std::min)(clampedEnd - firstPage, uint64_t{256ull})));
    for (uint64_t page = firstPage; page < clampedEnd; ++page) {
        if (m.heldArenaPages.find(page) != m.heldArenaPages.end()) {
            pages.push_back(page);
        }
    }
    return m.RefreshArenaPagesBatch(lock, pages, frameIndex, false);
}
catch (...) {
    return 0u;
}

translated_shader_cache::TranslatedPageDirectoryBinding
ScarlettTranslatedPageDirectory::PrepareForDispatch(const DispatchPrepareRequest& req) noexcept
try
{
    if (!impl_) {
        if (req.bvhCompletion) {
            *req.bvhCompletion = {};
        }
        return {};
    }
    return impl_->PrepareForDispatchImpl(req);
}
catch (...) {
    if (req.bvhCompletion) {
        *req.bvhCompletion = {};
    }
    return {};
}

} // namespace pc_compat

