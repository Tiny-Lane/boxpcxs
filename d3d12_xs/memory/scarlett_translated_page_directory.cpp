#include "scarlett_translated_page_directory.h"
#include "scarlett_fault_backlog.h"
#include "scarlett_arena_refresh_mask.h"
#include "scarlett_mapped_identity.h"
#include "scarlett_memory_domains.h"
#include "../scarlett_sync_diagnostics.h"

#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_registry.h"
#include "../uma_upload/uma_upload_memory.h"
#include "scarlett_write_watch_journal.h"

#include <windows.h>
#include <wrl/implements.h>

#include <algorithm>
#include <bit>
#include <array>
#include <atomic>
#include <cstring>
#include <emmintrin.h>
#include <limits>
#include <mutex>
#include <new>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace pc_compat {

namespace {

class BvhBuildCompletion final :
    public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
public:
    alignas(8) volatile LONG64 completed = 0;
};

uint64_t QueryXMemMappingGeneration() noexcept {
    using Fn = UINT64(WINAPI*)();
    static std::atomic<Fn> s_fn{nullptr};
    static std::atomic<HMODULE> s_checkedMod{nullptr};
    Fn fn = s_fn.load(std::memory_order_acquire);
    if (!fn) {
        const HMODULE hXmem = ::GetModuleHandleW(L"xmem.dll");
        if (hXmem && hXmem != s_checkedMod.load(std::memory_order_acquire)) {
            fn = reinterpret_cast<Fn>(::GetProcAddress(hXmem, "XMemCompatGetMappingGeneration"));
            if (fn) {
                s_fn.store(fn, std::memory_order_release);
            }
            s_checkedMod.store(hXmem, std::memory_order_release);
        }
    }
    return fn ? static_cast<uint64_t>(fn()) : 0ull;
}

uint64_t QpcNow() noexcept {
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

uint64_t QpcDeltaUs(uint64_t start, uint64_t end) noexcept {
    if (end <= start) {
        return 0ull;
    }
    static const uint64_t s_freq = []() noexcept -> uint64_t {
        LARGE_INTEGER freq{};
        return (::QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
            ? static_cast<uint64_t>(freq.QuadPart)
            : 10000000ull;
    }();
    const uint64_t diff = end - start;
    const uint64_t secs = diff / s_freq;
    const uint64_t rem = diff % s_freq;
    return secs * 1000000ull + (rem * 1000000ull) / s_freq;
}

} // namespace

struct ScarlettTranslatedPageDirectory::Impl {
    enum class CopyKind : uint8_t {
        TitleBuffer = 0u,
        Arena = 1u,
        Invalidated = 2u,
    };

    struct BvhOutputCompletion {
        Microsoft::WRL::ComPtr<BvhBuildCompletion> marker;
        bool published = false;
    };

    struct CopyEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        uint64_t titleBaseAddress = 0ull;
        uint64_t effectiveSpanBytes = 0ull;
        uint64_t byteSize = 0ull;
        CopyKind kind = CopyKind::TitleBuffer;
        bool openForAddressWrites = false;
        BvhOutputCompletion bvhCompletion;
        uint32_t arenaIndex = UINT32_MAX;
        std::vector<uint64_t> mappedPages;
    };

    struct Arena {
        Microsoft::WRL::ComPtr<ID3D12Resource> gpuBuffer;
        uint8_t* cpuMirror = nullptr;
        uint32_t copyIndex = 0u;
        D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;
        ID3D12GraphicsCommandList* lastStateCmdList = nullptr;
        uint64_t lastStateFrame = UINT64_MAX;
    };

    struct FreeArenaSlot {
        uint32_t arenaIndex = 0u;
        uint32_t offsetInArena = 0u;
    };

    struct HeldArenaPage {
        static constexpr uint32_t kDirtyWordBits = 64u;
        static constexpr uint32_t kDwordsPerPage = kPageBytes / sizeof(uint32_t);
        std::array<uint64_t, kDwordsPerPage / kDirtyWordBits> dirtyDwords{};
        uint32_t copyIndex = 0u;
        uint32_t arenaIndex = 0u;
        uint32_t offsetInArena = 0u;
        uint64_t lastWriteWatchEpoch = 0ull;
        uint64_t lastJournalStripeEpoch = 0ull;
        bool watchJournalAdvance = false;
        uint64_t journalRetryAfterMs = 0ull;
        uint64_t journalFailureMappingGen = 0ull;
        uint64_t lastLookedFrame = UINT64_MAX;
        uint64_t failedReadFrame = UINT64_MAX;
        uint64_t failedReadStripeEpoch = 0ull;
        uint64_t retryReadAfterMs = 0ull;
        uint64_t lastTouchedFrame = 0ull;
        uint64_t physicalPfn = 0ull;
        uint64_t mappingRevision = 0ull;
        uint64_t lastMappingGen = 0ull;
        uint64_t readOnlyGuardPrimaryPage = 0ull;
        uint64_t readOnlyGuardPeerPage = 0ull;
        uint64_t readOnlyGuardEpoch = 0ull;
        uint32_t readOnlyGuardPfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
        int8_t identityKind = 0;
        uint8_t readOnlyGuardArmFailures = 0u;
        uint64_t readOnlyGuardRetryAfterMs = 0ull;
        size_t sweepIndex = 0u;
        size_t dirtyIndex = SIZE_MAX;
        [[nodiscard]] bool IsDirtyForGpuUpload() const noexcept { return dirtyIndex != SIZE_MAX; }
        bool neverUploaded = true;
        bool initialUploadDeferred = false;
        bool readOnlyGuardTracked = false;
        bool faultMapped = false;
        bool bvhOutputPinned = false;
        std::shared_ptr<const void> lifetimeLease;
    };

    struct HeapBindingState {
        ID3D12DescriptorHeap* visibleHeap = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE cpuStart{};
        uint32_t descriptorIncrement = 0u;
        uint32_t baseSlot = 0u;
        uint32_t slotCount = 0u;
        uint32_t publishedCopyCount = 0u;
        Microsoft::WRL::ComPtr<IUnknown> leaseKeepAlive;
    };

    struct FastHeapCacheEntry {
        std::atomic<ID3D12DescriptorHeap*> heap{nullptr};
        std::atomic<uint32_t> baseSlot{0u};
        std::atomic<uint32_t> slotCount{0u};
        std::atomic<uint32_t> publishedCopyCount{0u};
    };
    static constexpr size_t kFastHeapCacheSlots = 8u;

    void UpdateFastHeapCacheLocked(const HeapBindingState& state) noexcept
    {
        for (auto& slot : fastHeapCache) {
            if (slot.heap.load(std::memory_order_relaxed) == state.visibleHeap) {
                slot.baseSlot.store(state.baseSlot, std::memory_order_relaxed);
                slot.slotCount.store(state.slotCount, std::memory_order_relaxed);
                slot.publishedCopyCount.store(state.publishedCopyCount, std::memory_order_release);
                return;
            }
        }
        for (auto& slot : fastHeapCache) {
            if (slot.heap.load(std::memory_order_relaxed) == nullptr) {
                slot.baseSlot.store(state.baseSlot, std::memory_order_relaxed);
                slot.slotCount.store(state.slotCount, std::memory_order_relaxed);
                slot.publishedCopyCount.store(state.publishedCopyCount, std::memory_order_relaxed);
                slot.heap.store(state.visibleHeap, std::memory_order_release);
                return;
            }
        }
    }

    void RemoveFastHeapCacheLocked(ID3D12DescriptorHeap* visibleHeap) noexcept
    {
        for (auto& slot : fastHeapCache) {
            if (slot.heap.load(std::memory_order_relaxed) == visibleHeap) {
                slot.heap.store(nullptr, std::memory_order_release);
                slot.baseSlot.store(0u, std::memory_order_relaxed);
                slot.slotCount.store(0u, std::memory_order_relaxed);
                slot.publishedCopyCount.store(0u, std::memory_order_relaxed);
            }
        }
    }

    void ClearFastHeapCacheLocked() noexcept
    {
        for (auto& slot : fastHeapCache) {
            slot.heap.store(nullptr, std::memory_order_release);
            slot.baseSlot.store(0u, std::memory_order_relaxed);
            slot.slotCount.store(0u, std::memory_order_relaxed);
            slot.publishedCopyCount.store(0u, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] bool HasPopulatedBackingLocked() const noexcept
    {
        return initialized &&
               directoryGpuVa != 0ull &&
               faultGpuVa != 0ull &&
               activeCopyCount > 0u &&
               populatedPageCount > 0u &&
               gpuDirectorySynced;
    }

    void MarkDirectoryChunkDirtyLocked(uint64_t pageIndex) noexcept
    {
        const uint64_t byteOffset = pageIndex * sizeof(translated_shader_cache::PageDirectoryEntry);
        const uint32_t chunkIdx = static_cast<uint32_t>(byteOffset / kDirectoryChunkBytes);
        if (chunkIdx < kDirectoryChunkCount) {
            dirtyDirectoryChunks[chunkIdx >> 6u] |= (uint64_t{1} << (chunkIdx & 63u));
            gpuDirectorySynced = false;
            hasDirtyGpuWorkAtomic.store(true, std::memory_order_release);
        }
    }

    void WriteDirectoryEntryLocked(
        uint64_t pageIndex,
        uint32_t copyIndex1Based,
        uint32_t byteOffsetInCopy,
        bool readOnly) noexcept
    {
        if (pageIndex >= kClampSentinelPage || !directoryShadow) {
            return;
        }
        const bool wasMapped =
            translated_shader_cache::DecodePageDirectoryCopyIndex(
                directoryShadow[pageIndex].copyIndexAndFlags) != 0u;
        const auto encoded = translated_shader_cache::EncodePageDirectoryEntry(
            copyIndex1Based, byteOffsetInCopy, readOnly);

        const auto& previous = directoryShadow[pageIndex];
        if (previous.copyIndexAndFlags == encoded.copyIndexAndFlags &&
            previous.byteOffsetInCopy == encoded.byteOffsetInCopy) {
            return;
        }
        // Adding a previously unmapped page cannot invalidate a fully
        // mapped, pinned recording window. Only replacement can do so.
        if (wasMapped) ++recordingWindowRevision;
        directoryShadow[pageIndex] = encoded;

        if (!wasMapped && copyIndex1Based != 0u) {
            ++populatedPageCount;
            populatedPageCountAtomic.store(populatedPageCount, std::memory_order_release);
        }
        MarkDirectoryChunkDirtyLocked(pageIndex);
    }

    void ClearDirectoryEntryLocked(uint64_t pageIndex) noexcept
    {
        if (pageIndex >= kClampSentinelPage || !directoryShadow) {
            return;
        }
        const bool wasMapped =
            translated_shader_cache::DecodePageDirectoryCopyIndex(
                directoryShadow[pageIndex].copyIndexAndFlags) != 0u;
        if (!wasMapped) {
            return;
        }
        ++recordingWindowRevision;
        directoryShadow[pageIndex] = {};
        if (populatedPageCount > 0u) {
            --populatedPageCount;
            populatedPageCountAtomic.store(populatedPageCount, std::memory_order_release);
        }
        MarkDirectoryChunkDirtyLocked(pageIndex);
    }

    void WriteNullRawUavLocked(const HeapBindingState& heap, uint32_t relativeSlot) const noexcept
    {
        if (!device || relativeSlot >= heap.slotCount) {
            return;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC nullRaw{};
        nullRaw.Format = DXGI_FORMAT_R32_TYPELESS;
        nullRaw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        nullRaw.Buffer.FirstElement = 0u;
        nullRaw.Buffer.NumElements = 1u;
        nullRaw.Buffer.StructureByteStride = 0u;
        nullRaw.Buffer.CounterOffsetInBytes = 0ull;
        nullRaw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        const D3D12_CPU_DESCRIPTOR_HANDLE dst{
            heap.cpuStart.ptr + SIZE_T{relativeSlot} * SIZE_T{heap.descriptorIncrement}};
        device->CreateUnorderedAccessView(nullptr, nullptr, &nullRaw, dst);
    }

    void WriteCopyRawUavLocked(
        const HeapBindingState& heap,
        uint32_t copyIndex1Based,
        const CopyEntry& copy) const noexcept
    {
        if (!device || copyIndex1Based == 0u || copyIndex1Based >= heap.slotCount) {
            return;
        }
        if (copy.kind == CopyKind::Invalidated || !copy.resource || copy.byteSize < sizeof(uint32_t)) {
            WriteNullRawUavLocked(heap, copyIndex1Based);
            return;
        }
        const uint64_t dwordCount = copy.byteSize / sizeof(uint32_t);
        if (dwordCount == 0ull || dwordCount > UINT32_MAX) {
            WriteNullRawUavLocked(heap, copyIndex1Based);
            return;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC rawUav{};
        rawUav.Format = DXGI_FORMAT_R32_TYPELESS;
        rawUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        rawUav.Buffer.FirstElement = 0u;
        rawUav.Buffer.NumElements = static_cast<UINT>(dwordCount);
        rawUav.Buffer.StructureByteStride = 0u;
        rawUav.Buffer.CounterOffsetInBytes = 0ull;
        rawUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        const D3D12_CPU_DESCRIPTOR_HANDLE dst{
            heap.cpuStart.ptr + SIZE_T{copyIndex1Based} * SIZE_T{heap.descriptorIncrement}};
        device->CreateUnorderedAccessView(copy.resource.Get(), nullptr, &rawUav, dst);
    }

    void SyncHeapDescriptorsLocked(HeapBindingState& heap) const noexcept
    {
        const uint32_t maxPublish = (std::min)(
            static_cast<uint32_t>(copies.size()),
            heap.slotCount > 0u ? (heap.slotCount - 1u) : 0u);
        for (uint32_t idx = heap.publishedCopyCount; idx < maxPublish; ++idx) {
            WriteCopyRawUavLocked(heap, idx + 1u, copies[idx]);
        }
        if (maxPublish > heap.publishedCopyCount) {
            heap.publishedCopyCount = maxPublish;
        }
    }

    bool RegisterTitleBufferCopyLocked(
        ID3D12Resource* nativeBuffer,
        uint64_t titleBaseAddress,
        uint64_t effectiveSpanBytes,
        uint64_t resourceWidthBytes,
        uint32_t& outCopyIndex,
        bool& outFresh)
    {
        outCopyIndex = 0u;
        outFresh = false;
        const auto existing = copyIndexByNative.find(nativeBuffer);
        if (existing != copyIndexByNative.end()) {
            outCopyIndex = existing->second;
            return true;
        }
        if (copies.size() >= config.maxCopies) {
            return false;
        }
        CopyEntry entry{};
        entry.resource = nativeBuffer;
        entry.titleBaseAddress = titleBaseAddress;
        entry.effectiveSpanBytes = effectiveSpanBytes;
        entry.byteSize = resourceWidthBytes;
        entry.kind = CopyKind::TitleBuffer;
        entry.openForAddressWrites = false;
        copies.push_back(std::move(entry));
        const uint32_t copyIndex = static_cast<uint32_t>(copies.size());
        copyCountAtomic.store(copyIndex, std::memory_order_release);
        copyIndexByNative[nativeBuffer] = copyIndex;
        ++activeCopyCount;
        ++titleBufferCopyCount;
        outCopyIndex = copyIndex;
        outFresh = true;
        return true;
    }

    bool PopulateTitleBufferPagesLocked(uint32_t copyIndex, bool readOnly)
    {
        if (copyIndex == 0u || copyIndex > copies.size()) {
            return false;
        }
        CopyEntry& entry = copies[copyIndex - 1u];
        if (entry.kind != CopyKind::TitleBuffer || entry.effectiveSpanBytes < kPageBytes) {
            return false;
        }
        const uint64_t first = entry.titleBaseAddress;
        const uint64_t end = first + entry.effectiveSpanBytes;
        const uint64_t alignedStart = (first + kPageBytes - 1ull) & ~(uint64_t{kPageBytes} - 1ull);
        bool anyMapped = false;
        for (uint64_t at = alignedStart;
             at + kPageBytes <= end;
             at += kPageBytes) {
            const uint64_t page = at >> kPageShift;
            if (page < minTitlePage || page >= kClampSentinelPage) {
                continue;
            }
            const uint64_t byteOffset = at - first;
            if (byteOffset > UINT32_MAX || byteOffset + kPageBytes > entry.byteSize) {
                break;
            }
            if (translated_shader_cache::DecodePageDirectoryCopyIndex(
                    directoryShadow[page].copyIndexAndFlags) == 0u) {
                WriteDirectoryEntryLocked(
                    page, copyIndex, static_cast<uint32_t>(byteOffset), readOnly);
                entry.mappedPages.push_back(page);
                anyMapped = true;
            }
        }
        return anyMapped;
    }

    void OpenCopyForWritesLocked(uint32_t copyIndex) noexcept
    {
        if (copyIndex == 0u || copyIndex > copies.size()) {
            return;
        }
        CopyEntry& entry = copies[copyIndex - 1u];
        if (entry.kind != CopyKind::TitleBuffer || entry.openForAddressWrites) {
            return;
        }
        entry.openForAddressWrites = true;
        ++titleBuffersOpenedForWrite;
        for (uint64_t page : entry.mappedPages) {
            if (page < kClampSentinelPage &&
                translated_shader_cache::DecodePageDirectoryCopyIndex(
                    directoryShadow[page].copyIndexAndFlags) == copyIndex) {
                WriteDirectoryEntryLocked(
                    page, copyIndex, directoryShadow[page].byteOffsetInCopy, false);
            }
        }
    }

    bool OpenMappedTitleBufferForWritesLocked(uint64_t titleAddress, uint32_t copyIndex) noexcept
    {
        if (copyIndex == 0u || copyIndex > copies.size()) {
            return false;
        }
        const auto& entry = copies[copyIndex - 1u];
        const auto& page = directoryShadow[titleAddress >> kPageShift];
        const uint64_t pageOffset = titleAddress & (kPageBytes - 1ull);
        if (entry.kind != CopyKind::TitleBuffer || !entry.resource ||
            titleAddress < entry.titleBaseAddress ||
            titleAddress - entry.titleBaseAddress >= entry.effectiveSpanBytes ||
            translated_shader_cache::DecodePageDirectoryCopyIndex(page.copyIndexAndFlags) != copyIndex ||
            titleAddress - entry.titleBaseAddress != uint64_t{page.byteOffsetInCopy} + pageOffset) {
            return false;
        }
        OpenCopyForWritesLocked(copyIndex);
        return true;
    }

    BvhBuildCompletionTicket GetBvhBuildCompletionLocked(BvhOutputCompletion& completion) noexcept
    {
        if (completion.published) {
            return {};
        }
        if (!completion.marker) {
            completion.marker = Microsoft::WRL::Make<BvhBuildCompletion>();
            if (!completion.marker) {
                return {};
            }
            pendingBvhOutputs.fetch_add(1u, std::memory_order_release);
        }
        return {completion.marker, reinterpret_cast<uint64_t>(&completion.marker->completed)};
    }

    bool ObserveBvhBuildCompletionLocked(BvhOutputCompletion& completion) noexcept
    {
        if (!completion.marker || completion.published ||
            ReadAcquire64(&completion.marker->completed) != 1) {
            return false;
        }
        completion.published = true;
        completedBvhOutputs.fetch_add(1u, std::memory_order_release);
        pendingBvhOutputs.fetch_sub(1u, std::memory_order_release);
        return true;
    }

    void ForgetBvhBuildCompletionLocked(BvhOutputCompletion& completion) noexcept
    {
        if (completion.marker) {
            auto& count = completion.published ? completedBvhOutputs : pendingBvhOutputs;
            count.fetch_sub(1u, std::memory_order_release);
            completion = {};
        }
    }

    BvhBuildCompletionTicket GetSlotMemoryBvhBuildCompletionLocked(
        const BvhBuildOutput& output, ID3D12DescriptorHeap* heap) noexcept
    try
    {
        const uint64_t page = output.titleAddress >> kPageShift;
        const uint64_t pageOffset = output.titleAddress & (kPageBytes - 1u);
        if (page < minTitlePage || page >= kClampSentinelPage ||
            (pageOffset % sizeof(uint32_t)) != 0u ||
            output.headerBytes == 0u || output.headerBytes > kPageBytes - pageOffset) {
            return {};
        }
        const auto& directoryEntry = directoryShadow[page];
        const uint32_t copyIndex =
            translated_shader_cache::DecodePageDirectoryCopyIndex(directoryEntry.copyIndexAndFlags);
        const auto bound = heaps.find(heap);
        if (copyIndex == 0u || copyIndex > copies.size() || bound == heaps.end() ||
            copyIndex > bound->second.publishedCopyCount ||
            translated_shader_cache::IsPageDirectoryEntryReadOnly(directoryEntry.copyIndexAndFlags)) {
            return {};
        }
        CopyEntry& entry = copies[copyIndex - 1u];
        const uint64_t offset = uint64_t{directoryEntry.byteOffsetInCopy} + pageOffset;
        if (!entry.openForAddressWrites || !entry.resource) {
            return {};
        }
        if (entry.kind == CopyKind::TitleBuffer) {
            if (output.titleAddress < entry.titleBaseAddress ||
                output.titleAddress - entry.titleBaseAddress != offset ||
                offset > entry.effectiveSpanBytes ||
                output.headerBytes > entry.effectiveSpanBytes - offset) {
                return {};
            }
            return GetBvhBuildCompletionLocked(entry.bvhCompletion);
        }
        if (entry.kind == CopyKind::Arena) {
            const auto heldIt = heldArenaPages.find(page);
            if (heldIt == heldArenaPages.end() ||
                heldIt->second.copyIndex != copyIndex ||
                heldIt->second.offsetInArena != directoryEntry.byteOffsetInCopy ||
                offset > entry.byteSize ||
                output.headerBytes > entry.byteSize - offset) {
                return {};
            }
            // One arena resource backs many unrelated title pages. A fence for
            // one page cannot establish readiness for another page in that arena.
            auto completion = arenaBvhCompletions.try_emplace(page).first;
            auto ticket = GetBvhBuildCompletionLocked(completion->second);
            if (ticket.keepAlive) {
                heldIt->second.bvhOutputPinned = true;
                heldIt->second.lastTouchedFrame = currentFrame;
            } else if (!completion->second.marker) {
                arenaBvhCompletions.erase(completion);
            }
            return ticket;
        }
        return {};
    }
    catch (...) {
        return {};
    }

    // Open a title buffer only when the shader's page entry resolves to that
    // buffer and byte offset. An already mapped arena follows the arena path.
    bool OpenTitleBufferAtAddressLocked(uint64_t titleAddress)
    {
        if (!initialized || titleAddress < (minTitlePage << kPageShift)) {
            return false;
        }
        const uint64_t firstPage = titleAddress >> kPageShift;
        if (firstPage >= kClampSentinelPage) {
            return false;
        }
        if (MapPageLocked(firstPage, false)) {
            const uint32_t copyIdx = translated_shader_cache::DecodePageDirectoryCopyIndex(
                directoryShadow[firstPage].copyIndexAndFlags);
            return OpenMappedTitleBufferForWritesLocked(titleAddress, copyIdx);
        }
        if (!resourceRegistry) {
            return false;
        }
        ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
        ScarlettResourceAddressRegistry::ResolveOptions opts{};
        opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        opts.includeProxy = false;
        opts.includeNative = true;
        if (!resourceRegistry->ResolveAny(titleAddress, resolved, opts) ||
            !resolved.native ||
            resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            (resolved.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0u ||
            resolved.baseAddress > titleAddress) {
            return false;
        }
        const uint64_t effectiveSpan = (std::min)(resolved.backingBytes, resolved.desc.Width);
        if (effectiveSpan < kPageBytes ||
            (resolved.desc.Width / sizeof(uint32_t)) > UINT32_MAX) {
            return false;
        }
        uint32_t copyIndex = 0u;
        bool isFresh = false;
        if (!RegisterTitleBufferCopyLocked(
                resolved.native.Get(),
                resolved.baseAddress,
                effectiveSpan,
                resolved.desc.Width,
                copyIndex,
                isFresh)) {
            return false;
        }
        if (isFresh) {
            (void)PopulateTitleBufferPagesLocked(copyIndex, false);
        }
        return OpenMappedTitleBufferForWritesLocked(titleAddress, copyIndex);
    }

    bool ProbeTitlePageReadableLocked(uint64_t pageStart) const noexcept
    {
        if (config.requireAddressRangeTable &&
            (!addressRanges || !addressRanges->Contains(pageStart, kPageBytes))) {
            return false;
        }
        if (config.probeReadable) {
            return config.probeReadable(config.memoryHookContext, pageStart, kPageBytes);
        }
        const auto probe = uma_upload::QueryUmaRangeStateZeroExcept(pageStart, kPageBytes);
        return probe.readable && probe.state == MEM_COMMIT;
    }

    bool ReadTitleBytesLocked(uint64_t titleVa, void* dst, size_t bytes) const noexcept
    {
        if (!dst || bytes == 0u) {
            return false;
        }
        if (config.readTitleBytes) {
            return config.readTitleBytes(config.memoryHookContext, titleVa, dst, bytes);
        }
        return SafeReadUmaBytes(
            reinterpret_cast<const void*>(static_cast<uintptr_t>(titleVa)),
            dst,
            static_cast<SIZE_T>(bytes));
    }

    bool AllocateArenaLocked()
    {
        if (!device || copies.size() >= config.maxCopies) {
            return false;
        }
        const uint32_t pagesPerArena = static_cast<uint32_t>(config.arenaBytes / kPageBytes);
        const uint32_t currentArenaCapacity =
            static_cast<uint32_t>(arenas.size()) * pagesPerArena;
        if (pagesPerArena == 0u || currentArenaCapacity >= config.maxArenaPages) {
            return false;
        }
        const uint32_t allowedPages = (std::min)(
            pagesPerArena, config.maxArenaPages - currentArenaCapacity);
        const uint64_t arenaBytes = uint64_t{allowedPages} * kPageBytes;
        // Reserve metadata for every slot, including currently held ones.
        // Reclaiming a slot must never allocate memory or silently lose it.
        const size_t totalSlots = size_t{currentArenaCapacity} + allowedPages;
        freeArenaSlots.reserve(totalSlots);
        arenaPageOrder.reserve(totalSlots);
        dirtyArenaPages.reserve(totalSlots);
        copies.reserve(copies.size() + 1u);
        arenas.reserve(arenas.size() + 1u);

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

        Microsoft::WRL::ComPtr<ID3D12Resource> gpuBuf;
        if (FAILED(device->CreateCommittedResource(
                &defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(gpuBuf.GetAddressOf()))) || !gpuBuf) {
            return false;
        }
        (void)gpuBuf->SetName(L"ScarlettSlotMemory_ArenaGpu");

        void* cpuMem = ::VirtualAlloc(
            nullptr, static_cast<SIZE_T>(arenaBytes),
            MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!cpuMem) {
            return false;
        }

        const uint32_t arenaIdx = static_cast<uint32_t>(arenas.size());
        CopyEntry copy{};
        copy.resource = gpuBuf;
        copy.byteSize = arenaBytes;
        copy.kind = CopyKind::Arena;
        copy.openForAddressWrites = true;
        copy.arenaIndex = arenaIdx;
        copies.push_back(std::move(copy));
        const uint32_t copyIndex = static_cast<uint32_t>(copies.size());
        copyCountAtomic.store(copyIndex, std::memory_order_release);
        ++activeCopyCount;

        Arena arena{};
        arena.gpuBuffer = std::move(gpuBuf);
        arena.cpuMirror = static_cast<uint8_t*>(cpuMem);
        arena.copyIndex = copyIndex;
        arena.currentState = D3D12_RESOURCE_STATE_COMMON;
        arenas.push_back(std::move(arena));

        // Push in reverse so lowest offset pops first.
        for (uint32_t i = allowedPages; i > 0u; --i) {
            const uint32_t slotIdx = i - 1u;
            freeArenaSlots.push_back(FreeArenaSlot{arenaIdx, slotIdx * kPageBytes});
        }
        return true;
    }

    struct RoGuardArmResult {
        bool armed = false;
        bool nonStreaming = false;
        bool attempted = false;
        bool backedOff = false;
        uint64_t primaryPage = 0ull;
        uint64_t peerPage = 0ull;
        uint64_t epoch = 0ull;
        uint32_t pfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    };

    RoGuardArmResult TryArmReadOnlyGuardForPhysicalPageLocked(
        ScarlettReadOnlyPageGuard& readOnlyPageGuard,
        uint64_t pageStart,
        uint64_t alias,
        uint32_t* remainingRoArmBudget) noexcept
    {
        RoGuardArmResult out{};
        if (config.readTitleBytes ||
            pageStart < 0x10000ull ||
            (pageStart & (kPageBytes - 1u)) != 0ull ||
            !readOnlyPageGuard.IsEnabled()) {
            return out;
        }
        const bool pageInStream = IsAddressInStreamingPagePool(pageStart, kPageBytes);
        const bool aliasValid = alias >= 0x10000ull && (alias & (kPageBytes - 1u)) == 0ull;
        const bool aliasInStream =
            !pageInStream && aliasValid && IsAddressInStreamingPagePool(alias, kPageBytes);
        if (pageInStream || aliasInStream) {
            const uint64_t streamingAddress = pageInStream ? pageStart : alias;
            const auto streamingPage = QueryStreamingPageInfo(streamingAddress);
            if (streamingPage.kind != StreamingPageKind::DualMappedKind0 ||
                streamingPage.pfnSlot == ScarlettReadOnlyPageGuard::kUnknownPfnSlot ||
                !ResolveStreamingPoolPeerPages(streamingAddress, out.primaryPage, out.peerPage) ||
                out.primaryPage == 0ull || out.peerPage == 0ull) {
                return out;
            }
            out.pfnSlot = streamingPage.pfnSlot;
        } else {
            out.nonStreaming = true;
            out.primaryPage = pageStart;
            out.peerPage = (aliasValid && alias != pageStart) ? alias : 0ull;
            // Match uma_buffer_refresh.cpp non-streaming pfnSlot so shared guard
            // slots reuse armed state cleanly instead of disarming each other.
            out.pfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
        }

        const uint32_t maskedPfn = out.pfnSlot & ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
        const auto guardState = readOnlyPageGuard.QueryPageState(out.primaryPage);
        if (guardState.backedOff && guardState.pfnSlot == maskedPfn) {
            out.attempted = true;
            out.backedOff = true;
            ++arenaGuardArmFailures;
            return out;
        }
        const bool alreadyArmedSamePfn = guardState.armed && guardState.pfnSlot == maskedPfn;
        if (!alreadyArmedSamePfn && remainingRoArmBudget && *remainingRoArmBudget == 0u) {
            return out;
        }
        if (!alreadyArmedSamePfn && remainingRoArmBudget && *remainingRoArmBudget > 0u) {
            --(*remainingRoArmBudget);
        }
        out.attempted = true;
        const uint64_t armStart = QpcNow();
        out.armed = readOnlyPageGuard.TryArmPage(
            out.primaryPage, out.peerPage, out.pfnSlot, out.epoch);
        arenaGuardArmUs += QpcDeltaUs(armStart, QpcNow());
        if (out.armed) {
            ++arenaGuardArms;
            if (out.nonStreaming) {
                ++arenaGuardNonStreamArms;
            }
        } else {
            ++arenaGuardArmFailures;
        }
        return out;
    }

    static void PinArenaPageLocked(uint64_t page, HeldArenaPage& held, RecordingReferences* refs)
    {
        if (!refs || refs->pages.contains(page)) return;
        if (!held.lifetimeLease) held.lifetimeLease = std::make_shared<const uint8_t>(uint8_t{0});
        refs->pages.emplace(page, held.lifetimeLease);
    }

    bool MapPageLocked(
        uint64_t pageIndex,
        bool allowArenaFallback,
        bool* arenaCapacityBlocked = nullptr,
        uint32_t* remainingRoArmBudget = nullptr,
        RecordingReferences* refs = nullptr)
    {
        if (!initialized || pageIndex < minTitlePage || pageIndex >= kClampSentinelPage) {
            return false;
        }
        // A hidden pending upload still owns its arena slot. Handle both
        // visible and hidden arena mappings in a single lookup, and pin
        // recording dependencies here instead of looking the page up again.
        if (const auto existing = heldArenaPages.find(pageIndex); existing != heldArenaPages.end()) {
            existing->second.lastTouchedFrame = currentFrame;
            PinArenaPageLocked(pageIndex, existing->second, refs);
            return true;
        }
        if (translated_shader_cache::DecodePageDirectoryCopyIndex(
                directoryShadow[pageIndex].copyIndexAndFlags) != 0u) {
            return true;
        }
        const uint64_t pageStart = pageIndex << kPageShift;

        // 1. Prefer an enclosing UAV-capable title buffer from ScarlettResourceAddressRegistry.
        if (resourceRegistry) {
            ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
            ScarlettResourceAddressRegistry::ResolveOptions opts{};
            opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            opts.includeProxy = false;
            opts.includeNative = true;
            if (resourceRegistry->ResolveAny(pageStart, resolved, opts) &&
                resolved.native &&
                resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                (resolved.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u &&
                resolved.baseAddress <= pageStart) {
                const uint64_t effectiveSpan = (std::min)(resolved.backingBytes, resolved.desc.Width);
                const uint64_t offsetInBuf = pageStart - resolved.baseAddress;
                if (effectiveSpan >= kPageBytes &&
                    offsetInBuf <= effectiveSpan - kPageBytes &&
                    offsetInBuf <= UINT32_MAX &&
                    (resolved.desc.Width / sizeof(uint32_t)) <= UINT32_MAX) {
                    uint32_t copyIndex = 0u;
                    bool isFresh = false;
                    if (RegisterTitleBufferCopyLocked(
                            resolved.native.Get(),
                            resolved.baseAddress,
                            effectiveSpan,
                            resolved.desc.Width,
                            copyIndex,
                            isFresh)) {
                        const bool readOnly = !copies[copyIndex - 1u].openForAddressWrites;
                        if (isFresh) {
                            (void)PopulateTitleBufferPagesLocked(copyIndex, readOnly);
                        }
                        if (translated_shader_cache::DecodePageDirectoryCopyIndex(
                                directoryShadow[pageIndex].copyIndexAndFlags) == 0u) {
                            WriteDirectoryEntryLocked(
                                pageIndex, copyIndex, static_cast<uint32_t>(offsetInBuf), readOnly);
                            copies[copyIndex - 1u].mappedPages.push_back(pageIndex);
                        }
                        return true;
                    }
                }
            }
        }

        // A prior CPU-read failure only rejects the arena fallback. The
        // registry may have acquired a native backing since that failure.
        if (!allowArenaFallback || refusedPages.find(pageIndex) != refusedPages.end()) {
            return false;
        }

        // 2. Fallback to host-owned GPU arena for raw committed title memory.
        if (!ProbeTitlePageReadableLocked(pageStart)) {
            refusedPages.insert(pageIndex);
            return false;
        }
        // One allocation/eviction attempt is sufficient. A historical fault
        // drain can suppress repeated full-map eviction scans once this fails,
        // while continuing to resolve direct native title buffers.
        if (freeArenaSlots.empty() && !AllocateArenaLocked()) {
            if (evictionExhaustedFrame != currentFrame) {
                const uint64_t evStart = QpcNow();
                const uint32_t evicted = TryEvictColdArenaPagesLocked(64u);
                arenaEvictUs += QpcDeltaUs(evStart, QpcNow());
                if (evicted == 0u) {
                    evictionExhaustedFrame = currentFrame;
                }
            }
        }
        if (freeArenaSlots.empty()) {
            if (arenaCapacityBlocked) *arenaCapacityBlocked = true;
            return false;
        }

        const FreeArenaSlot slot = freeArenaSlots.back();
        Arena& arena = arenas[slot.arenaIndex];
        uint8_t* dst = arena.cpuMirror + slot.offsetInArena;
        // Capture before copying: a different journal consumer can publish a
        // write while this initial snapshot is being read.
        const uint64_t initialEpoch = writeWatchJournal ? writeWatchJournal->CurrentEpoch() : 0ull;
        const uint64_t initialStripeEpoch = writeWatchJournal
            ? writeWatchJournal->StripeDirtyEpochSum(ScarlettWriteWatchJournal::ComputeStripeMask(
                static_cast<uintptr_t>(pageStart), kPageBytes)) : 0ull;
        const uint64_t idStart1 = QpcNow();
        const uint64_t alias = TranslateScarlettUmaAlias(pageStart);
        uint64_t initialPfn = 0, verifiedPfn = 0;
        const int initialIdentity = mapped_identity::Query(pageStart, alias, kPageBytes, initialPfn);
        arenaIdentityQueryUs += QpcDeltaUs(idStart1, QpcNow());
        if (initialIdentity < 0) {
            return false;
        }
        auto& readOnlyPageGuard = ScarlettReadOnlyPageGuard::SharedInstance();
        RoGuardArmResult preArm{};
        if (initialIdentity == 1) {
            preArm = TryArmReadOnlyGuardForPhysicalPageLocked(
                readOnlyPageGuard, pageStart, alias, remainingRoArmBudget);
        }
        const uint64_t readStart = QpcNow();
        const bool readOk = ReadTitleBytesLocked(pageStart, dst, kPageBytes);
        arenaReadMergeUs += QpcDeltaUs(readStart, QpcNow());
        const uint64_t idStart2 = QpcNow();
        const uint64_t verifyGenPre = QueryXMemMappingGeneration();
        const int verifyIdentity = readOk
            ? mapped_identity::Query(pageStart, TranslateScarlettUmaAlias(pageStart), kPageBytes, verifiedPfn)
            : -1;
        const uint64_t verifyGenPost = QueryXMemMappingGeneration();
        arenaIdentityQueryUs += QpcDeltaUs(idStart2, QpcNow());
        if (!readOk || verifyIdentity < 0 || initialPfn != verifiedPfn) {
            if (preArm.armed) {
                readOnlyPageGuard.DisarmRange(preArm.primaryPage, kPageBytes);
            }
            return false;
        }

        HeldArenaPage held{};
        held.physicalPfn = initialPfn;
        held.identityKind = static_cast<int8_t>(verifyIdentity);
        held.lastMappingGen =
            (verifyIdentity == 1 && verifyGenPre != 0ull && verifyGenPre == verifyGenPost)
                ? verifyGenPre
                : 0ull;
        if (preArm.armed &&
            verifyIdentity == 1 &&
            readOnlyPageGuard.IsPageStillClean(preArm.primaryPage, preArm.pfnSlot, preArm.epoch)) {
            held.readOnlyGuardTracked = true;
            held.readOnlyGuardPrimaryPage = preArm.primaryPage;
            held.readOnlyGuardPeerPage = preArm.peerPage;
            held.readOnlyGuardPfnSlot = preArm.pfnSlot;
            held.readOnlyGuardEpoch = preArm.epoch;
            ++arenaGuardPreArms;
        } else if (preArm.attempted && !preArm.armed) {
            held.readOnlyGuardArmFailures = 1u;
            held.readOnlyGuardRetryAfterMs =
                GetTickCount64() + (preArm.backedOff ? 30000ull : 2000ull);
        }
        held.copyIndex = arena.copyIndex;
        held.arenaIndex = slot.arenaIndex;
        held.offsetInArena = slot.offsetInArena;
        held.lastWriteWatchEpoch = initialEpoch;
        held.lastJournalStripeEpoch = initialStripeEpoch;
        held.watchJournalAdvance = writeWatchJournal != nullptr;
        held.lastLookedFrame = currentFrame;
        held.lastTouchedFrame = currentFrame;
        held.neverUploaded = true;
        held.sweepIndex = arenaPageOrder.size();
        held.dirtyIndex = dirtyArenaPages.size();
        // The vectors have capacity for every allocated slot; insert into
        // the allocating map first so a failure leaves the free slot intact.
        auto inserted = heldArenaPages.emplace(pageIndex, std::move(held)).first;
        ++arenaInitialSnapshotPages;
        arenaPageOrder.push_back(pageIndex);
        dirtyArenaPages.push_back(pageIndex);
        hasDirtyGpuWorkAtomic.store(true, std::memory_order_release);
        freeArenaSlots.pop_back();

        WriteDirectoryEntryLocked(pageIndex, arena.copyIndex, slot.offsetInArena, false);
        PinArenaPageLocked(pageIndex, inserted->second, refs);
        return true;
    }

    bool ReclaimArenaPageLocked(uint64_t pageIndex) noexcept
    {
        const auto it = heldArenaPages.find(pageIndex);
        if (it == heldArenaPages.end()) {
            return false;
        }
        if (it->second.lifetimeLease && it->second.lifetimeLease.use_count() > 1) return false;
        if (it->second.readOnlyGuardTracked) {
            ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(
                it->second.readOnlyGuardPrimaryPage, kPageBytes);
        }
        const uint32_t arenaIndex = it->second.arenaIndex;
        const uint32_t offsetInArena = it->second.offsetInArena;
        const bool wasFaultMapped = it->second.faultMapped;
        const bool wasBvhPinned = it->second.bvhOutputPinned;
        // Remove both live-list entries before erasing the page. A remapped
        // VA must not inherit duplicate work from its previous slot.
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
        evictionExhaustedFrame = UINT64_MAX;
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

    // Both automatic reclamation paths must preserve GPU-owned BVH output
    // and unpublished CPU snapshots. CPU readability alone is not a lifetime
    // signal for a GPU-written structure.
    static bool CanAutomaticallyReclaimArenaPage(const HeldArenaPage& page) noexcept
    {
        return !page.bvhOutputPinned && !page.IsDirtyForGpuUpload() && !page.neverUploaded &&
            (!page.lifetimeLease || page.lifetimeLease.use_count() == 1);
    }

    void SweepArenaPagesLocked() noexcept
    {
        if (arenaPageOrder.empty()) {
            return;
        }
        constexpr size_t kSweepDivisor = 128u;
        const size_t steps = (std::max)(size_t{1u}, (arenaPageOrder.size() + kSweepDivisor - 1u) / kSweepDivisor);
        for (size_t s = 0u; s < steps && !arenaPageOrder.empty(); ++s) {
            arenaSweepCursor %= arenaPageOrder.size();
            const uint64_t page = arenaPageOrder[arenaSweepCursor];
            const auto it = heldArenaPages.find(page);
            if (CanAutomaticallyReclaimArenaPage(it->second) &&
                !ProbeTitlePageReadableLocked(page << kPageShift) && ReclaimArenaPageLocked(page)) {
                continue; // the swapped-in page occupies this same cursor
            }
            ++arenaSweepCursor;
        }
    }

    uint32_t TryEvictColdArenaPagesLocked(uint32_t targetCount) noexcept
    {
        if (targetCount == 0u || heldArenaPages.empty() || currentFrame == UINT64_MAX) {
            return 0u;
        }
        constexpr uint64_t kMinProtectFrames = 8ull;
        constexpr uint64_t kPreferredColdFrames = 60ull;
        struct Candidate {
            uint64_t page = 0ull;
            uint64_t lastTouched = 0ull;
        };
        std::vector<Candidate> candidates;
        try {
            candidates.reserve((std::min)(heldArenaPages.size(), size_t{512u}));
            for (const auto& kv : heldArenaPages) {
                const HeldArenaPage& h = kv.second;
                if (!CanAutomaticallyReclaimArenaPage(h)) {
                    continue;
                }
                if (currentFrame >= h.lastTouchedFrame &&
                    (currentFrame - h.lastTouchedFrame) >= kPreferredColdFrames) {
                    candidates.push_back(Candidate{kv.first, h.lastTouchedFrame});
                }
            }
            if (candidates.empty()) {
                for (const auto& kv : heldArenaPages) {
                    const HeldArenaPage& h = kv.second;
                    if (!CanAutomaticallyReclaimArenaPage(h)) {
                        continue;
                    }
                    if (currentFrame >= h.lastTouchedFrame &&
                        (currentFrame - h.lastTouchedFrame) >= kMinProtectFrames) {
                        candidates.push_back(Candidate{kv.first, h.lastTouchedFrame});
                    }
                }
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
            [](const Candidate& a, const Candidate& b) noexcept {
                return a.lastTouched < b.lastTouched;
            });
        uint32_t evicted = 0u;
        for (size_t i = 0u; i < keep; ++i) {
            if (ReclaimArenaPageLocked(candidates[i].page)) {
                ++evicted;
            }
        }
        return evicted;
    }

    void MarkArenaPageDirtyLocked(uint64_t page, HeldArenaPage& held) noexcept
    {
        if (held.IsDirtyForGpuUpload()) return;
        held.dirtyIndex = dirtyArenaPages.size();
        dirtyArenaPages.push_back(page);
        hasDirtyGpuWorkAtomic.store(true, std::memory_order_release);
    }

    static uint32_t MergeChangedDwords(
        const uint8_t* titlePiece,
        uint8_t* mirrorPiece,
        uint32_t pieceOffset,
        HeldArenaPage& held) noexcept
    {
        // The initial full CPU snapshot already exists, even before the
        // prologue publishes it. Only count/merge bytes that actually changed.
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
            if (mask == 0u) continue;
            // The CPU mirror is the previous CPU snapshot, not GPU storage.
            // Copying equal neighboring words here is safe; only changed
            // lanes enter the GPU delta mask and can be uploaded later.
            _mm_storeu_si128(reinterpret_cast<__m128i*>(mirrorPiece + off), title);
            const uint32_t dword = (pieceOffset + off) / sizeof(uint32_t);
            held.dirtyDwords[dword / HeldArenaPage::kDirtyWordBits] |=
                uint64_t{mask} << (dword % HeldArenaPage::kDirtyWordBits);
            changed += std::popcount(mask);
        }
        return changed;
    }

    uint32_t RefreshArenaPagesLocked(
        uint64_t firstPage,
        uint64_t endPageExclusive,
        uint64_t frameIndex,
        bool submissionInitialRefresh = false,
        bool* allPagesRead = nullptr,
        uint32_t* remainingRoArmBudget = nullptr)
    {
        if (allPagesRead) *allPagesRead = true;
        uint32_t refreshedPages = 0u;
        auto& wwDirty = refreshWwDirtyScratch;
        auto& readOnlyPageGuard = ScarlettReadOnlyPageGuard::SharedInstance();
        auto& pageBuf = refreshPageScratch;
        const uint64_t curXmemGen = QueryXMemMappingGeneration();

        for (uint64_t page = firstPage; page < endPageExclusive && page < kClampSentinelPage; ++page) {
            const auto it = heldArenaPages.find(page);
            if (it == heldArenaPages.end()) {
                continue;
            }
            HeldArenaPage& held = it->second;
            held.lastTouchedFrame = frameIndex;
            // Lock-free fast path for RO-guarded xmem physical pages when the
            // global xmem mapping generation has not advanced since we last
            // verified identity == 1 and physicalPfn.
            if (held.readOnlyGuardTracked &&
                held.identityKind == 1 &&
                !held.initialUploadDeferred &&
                curXmemGen != 0ull &&
                curXmemGen == held.lastMappingGen &&
                readOnlyPageGuard.IsPageStillClean(
                    held.readOnlyGuardPrimaryPage,
                    held.readOnlyGuardPfnSlot,
                    held.readOnlyGuardEpoch)) {
                ++arenaGuardCleanSkips;
                ++arenaGuardFastGenSkips;
                if (submissionInitialRefresh) ++arenaSubmitRefreshPages;
                held.lastLookedFrame = frameIndex;
                held.failedReadFrame = UINT64_MAX;
                held.retryReadAfterMs = 0ull;
                continue;
            }
            // A different UMA consumer may have sampled writes after our
            // last inspection, even in the same frame. Never ignore a newer
            // journal watermark solely because the frame number is unchanged.
            const uint64_t pageStart = page << kPageShift;
            const uint32_t stripeMask = ScarlettWriteWatchJournal::ComputeStripeMask(
                static_cast<uintptr_t>(pageStart), kPageBytes);
            const uint64_t idStart = QpcNow();
            const uint64_t idGenPre = QueryXMemMappingGeneration();
            const uint64_t alias = TranslateScarlettUmaAlias(pageStart);
            uint64_t currentPfn = 0;
            const int identity = mapped_identity::Query(pageStart, alias, kPageBytes, currentPfn);
            const uint64_t idGenPost = QueryXMemMappingGeneration();
            arenaIdentityQueryUs += QpcDeltaUs(idStart, QpcNow());
            if (identity < 0) {
                if (held.readOnlyGuardTracked) {
                    readOnlyPageGuard.DisarmRange(held.readOnlyGuardPrimaryPage, kPageBytes);
                    held.readOnlyGuardTracked = false;
                }
                held.identityKind = -1;
                held.lastMappingGen = 0ull;
                // Preserve GPU-owned contents while CPU memory is unavailable.
                held.lastLookedFrame = UINT64_MAX;
                if (allPagesRead) *allPagesRead = false;
                continue;
            }
            held.identityKind = static_cast<int8_t>(identity);
            if (currentPfn != held.physicalPfn) {
                if (held.readOnlyGuardTracked) {
                    readOnlyPageGuard.DisarmRange(held.readOnlyGuardPrimaryPage, kPageBytes);
                    held.readOnlyGuardTracked = false;
                }
                // A replacement allocation needs a complete publication,
                // even if its CPU bytes happen to match the old CPU mirror.
                held.physicalPfn = currentPfn;
                ++held.mappingRevision;
                held.lastMappingGen = 0ull;
                held.neverUploaded = true;
                held.readOnlyGuardArmFailures = 0u;
                held.readOnlyGuardRetryAfterMs = 0ull;
                held.lastLookedFrame = UINT64_MAX;
                held.failedReadFrame = UINT64_MAX;
                held.watchJournalAdvance = false;
                held.journalRetryAfterMs = 0ull;
                held.journalFailureMappingGen = 0ull;
                // neverUploaded already requires a full-page copy.
                MarkArenaPageDirtyLocked(page, held);
                if (held.bvhOutputPinned) {
                    auto completion = arenaBvhCompletions.find(page);
                    if (completion != arenaBvhCompletions.end()) {
                        ForgetBvhBuildCompletionLocked(completion->second);
                        arenaBvhCompletions.erase(completion);
                    }
                    held.bvhOutputPinned = false;
                }
            } else if (identity == 1 && idGenPre != 0ull && idGenPre == idGenPost) {
                held.lastMappingGen = idGenPre;
            }
            bool readOnlyGuardInvalidated = false;
            if (held.readOnlyGuardTracked && !held.initialUploadDeferred) {
                if (readOnlyPageGuard.IsPageStillClean(
                        held.readOnlyGuardPrimaryPage,
                        held.readOnlyGuardPfnSlot,
                        held.readOnlyGuardEpoch)) {
                    ++arenaGuardCleanSkips;
                    if (submissionInitialRefresh) ++arenaSubmitRefreshPages;
                    held.lastLookedFrame = frameIndex;
                    held.failedReadFrame = UINT64_MAX;
                    held.retryReadAfterMs = 0ull;
                    continue;
                }
                held.readOnlyGuardTracked = false;
                readOnlyGuardInvalidated = true;
            }
            // The stripe generation is sampled before the copy/query. A
            // concurrent observation can cause one extra refresh, never hide
            // a write; unrelated stripes do not invalidate this page.
            const uint64_t stripeEpoch = writeWatchJournal
                ? writeWatchJournal->StripeDirtyEpochSum(stripeMask) : 0ull;
            const bool journalAdvanced = writeWatchJournal && held.watchJournalAdvance &&
                stripeEpoch != held.lastJournalStripeEpoch;
            if (!submissionInitialRefresh) {
                if (held.lastLookedFrame == frameIndex && !journalAdvanced && !readOnlyGuardInvalidated) continue;
                if (held.failedReadFrame == frameIndex &&
                    held.failedReadStripeEpoch == stripeEpoch &&
                    GetTickCount64() < held.retryReadAfterMs) {
                    ++arenaReadRetrySuppressed;
                    continue;
                }
            }
            // Before the first upload, a complete CPU snapshot serves as the
            // baseline. Retain the pre-copy watermark so an independently
            // observed write in this frame still invalidates that snapshot.
            uint64_t observedEpoch = held.lastWriteWatchEpoch;
            static_assert(kPageBytes == ScarlettArenaRefreshMask::kPageBytes);
            static_assert(kMergePieceBytes == ScarlettArenaRefreshMask::kPieceBytes);
            ScarlettArenaRefreshMask pieces{ScarlettArenaRefreshMask::kAll};
            bool sampled = false;
            // The final submission refresh must catch writes made after command
            // recording. Use Write Watch when available and retain the full-page
            // fallback for initial uploads or mappings the journal cannot track.
            // Physical xmem section mappings (identity == 1) never support
            // MEM_WRITE_WATCH, so skip journal/VirtualQuery overhead for them.
            if (writeWatchJournal && !held.neverUploaded && identity != 1) {
                // A failed probe is not evidence of clean memory. Briefly
                // suppress repeated unsupported/failed WriteWatch queries,
                // but still take the complete CPU snapshot on every refresh.
                // A new XMem mapping generation invalidates the suppression.
                const uint64_t nowMs = GetTickCount64();
                const bool retryJournal = held.journalFailureMappingGen != idGenPost ||
                    nowMs >= held.journalRetryAfterMs;
                wwDirty.clear();
                if (retryJournal) {
                    sampled = writeWatchJournal->QueryDirtySubPages(
                        reinterpret_cast<const void*>(static_cast<uintptr_t>(pageStart)),
                        kPageBytes, held.lastWriteWatchEpoch, wwDirty, observedEpoch);
                    if (sampled) {
                        held.journalRetryAfterMs = 0ull;
                    } else {
                        held.journalFailureMappingGen = idGenPost;
                        held.journalRetryAfterMs = nowMs + 250ull;
                    }
                } else {
                    ++arenaJournalRetrySuppressed;
                    if (submissionInitialRefresh) ++arenaSubmitJournalRetrySuppressed;
                }
                if (sampled) {
                    ++arenaJournalQuerySuccesses;
                    if (wwDirty.empty()) ++arenaJournalCleanPages;
                    if (submissionInitialRefresh) {
                        ++arenaSubmitJournalQuerySuccesses;
                        if (wwDirty.empty()) ++arenaSubmitJournalCleanPages;
                    }
                    pieces.bits = 0u;
                    for (const auto& range : wwDirty) {
                        pieces.Add(range.offsetBytes, range.sizeBytes);
                    }
                    // GetWriteWatch can report a clean reservation even when
                    // its pages were decommitted. A clean write log does not
                    // prove that the CPU mapping is still readable.
                    if (pieces.bits == 0u) {
                        uma_upload_detail::InvalidateUmaIntervalCacheSlot(pageStart);
                        if (!ProbeTitlePageReadableLocked(pageStart)) {
                            sampled = false;
                            pieces.bits = ScarlettArenaRefreshMask::kAll;
                        }
                    }
                } else if (retryJournal) {
                    ++arenaJournalQueryFailures;
                    if (submissionInitialRefresh) ++arenaSubmitJournalQueryFailures;
                }
            }

            uint64_t readOnlyGuardPrimaryPage = 0ull;
            uint64_t readOnlyGuardPeerPage = 0ull;
            uint64_t readOnlyGuardEpoch = 0ull;
            uint32_t readOnlyGuardPfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
            bool readOnlyGuardArmed = false;
            if (!sampled && pieces.bits == ScarlettArenaRefreshMask::kAll && identity == 1 &&
                readOnlyPageGuard.IsEnabled()) {
                const uint64_t armNowMs =
                    (held.readOnlyGuardRetryAfterMs != 0ull) ? GetTickCount64() : 0ull;
                const bool retryAllowed =
                    (held.readOnlyGuardRetryAfterMs == 0ull) || (armNowMs >= held.readOnlyGuardRetryAfterMs);
                if (retryAllowed) {
                    const RoGuardArmResult armRes = TryArmReadOnlyGuardForPhysicalPageLocked(
                        readOnlyPageGuard, pageStart, alias, remainingRoArmBudget);
                    if (armRes.armed) {
                        readOnlyGuardArmed = true;
                        readOnlyGuardPrimaryPage = armRes.primaryPage;
                        readOnlyGuardPeerPage = armRes.peerPage;
                        readOnlyGuardPfnSlot = armRes.pfnSlot;
                        readOnlyGuardEpoch = armRes.epoch;
                        held.readOnlyGuardArmFailures = 0u;
                        held.readOnlyGuardRetryAfterMs = 0ull;
                    } else if (armRes.attempted) {
                        if (held.readOnlyGuardArmFailures < 255u) {
                            ++held.readOnlyGuardArmFailures;
                        }
                        const uint64_t backoffMs = armRes.backedOff
                            ? 30000ull
                            : (held.readOnlyGuardArmFailures >= 4u
                                ? 30000ull
                                : static_cast<uint64_t>(held.readOnlyGuardArmFailures) * 2000ull);
                        held.readOnlyGuardRetryAfterMs =
                            (armNowMs != 0ull ? armNowMs : GetTickCount64()) + backoffMs;
                    }
                }
            }

            Arena& arena = arenas[held.arenaIndex];
            uint8_t* mirrorBase = arena.cpuMirror + held.offsetInArena;
            uint32_t changedDwords = 0u;
            bool allRead = true;
            const bool initial = held.neverUploaded;
            if (submissionInitialRefresh) {
                ++arenaSubmitRefreshPages;
                if (initial) ++arenaSubmitInitialRefreshPages;
            }
            const uint64_t readMergeStart = QpcNow();
            // Coalesce consecutive dirty 4 KiB pieces into a single safe
            // read. If that span is not entirely readable, retry piecewise
            // so a protection hole does not discard neighboring updates.
            for (uint32_t pieceOff = 0u; pieceOff < kPageBytes;) {
                if (!pieces.Contains(pieceOff)) {
                    ++arenaRefreshPiecesSkipped;
                    pieceOff += kMergePieceBytes;
                    continue;
                }
                const uint32_t runBegin = pieceOff;
                do {
                    pieceOff += kMergePieceBytes;
                } while (pieceOff < kPageBytes && pieces.Contains(pieceOff));
                const uint32_t runBytes = pieceOff - runBegin;
                ++arenaRefreshReadCalls;
                const bool runRead = ReadTitleBytesLocked(pageStart + runBegin,
                    pageBuf.data() + runBegin, runBytes);
                if (runRead && runBytes > kMergePieceBytes) {
                    arenaReadCallsCoalesced += runBytes / kMergePieceBytes - 1u;
                }
                for (uint32_t off = runBegin; off < pieceOff; off += kMergePieceBytes) {
                    bool pieceRead = runRead;
                    if (!pieceRead && runBytes > kMergePieceBytes) {
                        ++arenaRefreshReadCalls;
                        pieceRead = ReadTitleBytesLocked(pageStart + off,
                            pageBuf.data() + off, kMergePieceBytes);
                    }
                    if (!pieceRead) {
                        ++arenaRefreshReadFailures;
                        allRead = false;
                        continue;
                    }
                    ++arenaRefreshPiecesRead;
                    if (initial) ++arenaRefreshInitialPiecesRead;
                    changedDwords += MergeChangedDwords(
                        pageBuf.data() + off, mirrorBase + off, off, held);
                }
            }
            arenaReadMergeUs += QpcDeltaUs(readMergeStart, QpcNow());
            const uint64_t verifyIdStart = QpcNow();
            const uint64_t verifyGenPre = QueryXMemMappingGeneration();
            uint64_t verifiedPfn = 0;
            const int verifyIdentity = mapped_identity::Query(
                pageStart, TranslateScarlettUmaAlias(pageStart), kPageBytes, verifiedPfn);
            const uint64_t verifyGenPost = QueryXMemMappingGeneration();
            arenaIdentityQueryUs += QpcDeltaUs(verifyIdStart, QpcNow());
            if (verifyIdentity < 0 || verifiedPfn != currentPfn) {
                allRead = false;
                ++held.mappingRevision;
                held.lastMappingGen = 0ull;
                held.neverUploaded = true;
                MarkArenaPageDirtyLocked(page, held);
            }
            // A failed read must not consume the journal watermark or mark
            // the page inspected for this frame. Successful pieces remain
            // dirty in the CPU mirror and will be uploaded normally.
            if (allRead) {
                if (held.initialUploadDeferred) {
                    WriteDirectoryEntryLocked(page, held.copyIndex, held.offsetInArena, false);
                    held.initialUploadDeferred = false;
                }
                held.lastLookedFrame = frameIndex;
                held.failedReadFrame = UINT64_MAX;
                held.retryReadAfterMs = 0ull;
                held.watchJournalAdvance = sampled;
                if (sampled) {
                    held.lastWriteWatchEpoch = observedEpoch;
                    held.lastJournalStripeEpoch = stripeEpoch;
                }
                if (verifyIdentity == 1 && verifyGenPre != 0ull && verifyGenPre == verifyGenPost) {
                    held.lastMappingGen = verifyGenPre;
                }
                if (readOnlyGuardArmed) {
                    held.readOnlyGuardTracked = true;
                    held.readOnlyGuardPrimaryPage = readOnlyGuardPrimaryPage;
                    held.readOnlyGuardPeerPage = readOnlyGuardPeerPage;
                    held.readOnlyGuardPfnSlot = readOnlyGuardPfnSlot;
                    held.readOnlyGuardEpoch = readOnlyGuardEpoch;
                }
            } else {
                if (readOnlyGuardArmed) {
                    readOnlyPageGuard.DisarmRange(readOnlyGuardPrimaryPage, kPageBytes);
                    held.readOnlyGuardTracked = false;
                }
                held.lastLookedFrame = UINT64_MAX;
                held.failedReadFrame = frameIndex;
                held.failedReadStripeEpoch = stripeEpoch;
                held.retryReadAfterMs = GetTickCount64() + 16ull;
                if (submissionInitialRefresh) ++arenaSubmitRefreshFailures;
                if (allPagesRead) *allPagesRead = false;
            }

            if (changedDwords > 0u) {
                arenaDwordsMerged += changedDwords;
                MarkArenaPageDirtyLocked(page, held);
                ++refreshedPages;
            }
        }
        return refreshedPages;
    }

    // The window length is a heuristic, not a resource extent. Once a hole
    // is found, only registered title ranges justify more arena allocations.
    // Native-backed mappings remain eligible regardless of the arena budget.
    // Keep up to one frame of fault-service capacity available to GPU feedback.
    bool MapAndRefreshWindowLocked(uint64_t firstPage, uint64_t endPage, uint64_t frameIndex,
        RecordingReferences* refs, uint32_t* remainingRoArmBudget = nullptr)
    {
        // Like Victory's per-list first_use, reuse a window only after every
        // page has been mapped and retained by this recording. Content is
        // refreshed again at submission, including writes after recording.
        const uint64_t mappingGen = refs ? QueryXMemMappingGeneration() : 0ull;
        auto refreshWindowEpoch = [&]() {
            if (refs && (refs->preparedFrame != frameIndex ||
                         refs->preparedDirectoryRevision != recordingWindowRevision ||
                         refs->preparedMappingGeneration != mappingGen)) {
                refs->preparedArenaWindows.clear();
                refs->preparedFrame = frameIndex;
                refs->preparedDirectoryRevision = recordingWindowRevision;
                refs->preparedMappingGeneration = mappingGen;
            }
        };
        refreshWindowEpoch();
        if (refs) {
            const auto cached = refs->preparedArenaWindows.find(firstPage);
            if (cached != refs->preparedArenaWindows.end() && cached->second >= endPage) {
                ++arenaRecordingWindowHits;
                arenaRecordingWindowPagesAvoided += endPage - firstPage;
                return true;
            }
        }
        bool firstMapped = false;
        bool encounteredHole = false;
        bool fullyPinnedArena = refs != nullptr;
        uint64_t runStart = firstPage;
        const uint32_t reserve = (std::min)(config.maxFaultPagesPerFrame, config.maxArenaPages / 4u);
        const uint32_t speculativeLimit = config.maxArenaPages - reserve;
        for (uint64_t page = firstPage; page < endPage; ++page) {
            const bool explicitPage = page == firstPage;
            const bool registeredRange = !encounteredHole ||
                (addressRanges && addressRanges->Contains(page << kPageShift, kPageBytes));
            const bool allowArena = explicitPage ||
                (registeredRange && heldArenaPages.size() < speculativeLimit);
            if (MapPageLocked(page, allowArena, nullptr, remainingRoArmBudget, refs)) {
                fullyPinnedArena = fullyPinnedArena && refs->pages.contains(page);
                if (explicitPage) firstMapped = true;
                continue;
            }
            fullyPinnedArena = false;
            encounteredHole = true;
            if (runStart < page) (void)RefreshArenaPagesLocked(runStart, page, frameIndex, false, nullptr, remainingRoArmBudget);
            runStart = page + 1ull;
        }
        if (runStart < endPage) (void)RefreshArenaPagesLocked(runStart, endPage, frameIndex, false, nullptr, remainingRoArmBudget);
        // Do not cache an incomplete/hidden snapshot or a native mapping
        // which lacks an arena lifetime pin. Keep retries on the slow path.
        if (fullyPinnedArena && firstMapped && QueryXMemMappingGeneration() == mappingGen) {
            for (uint64_t page = firstPage; page < endPage; ++page) {
                const auto it = heldArenaPages.find(page);
                if (it == heldArenaPages.end() || it->second.initialUploadDeferred ||
                    it->second.lastLookedFrame != frameIndex || IsNativeTitlePageLocked(page)) {
                    fullyPinnedArena = false;
                    break;
                }
            }
            if (fullyPinnedArena) {
                refreshWindowEpoch();
                // A cache allocation failure cannot invalidate a dispatch
                // whose resource mappings and lifetime pins already succeeded.
                try {
                    auto [it, inserted] = refs->preparedArenaWindows.try_emplace(firstPage, endPage);
                    if (!inserted) it->second = (std::max)(it->second, endPage);
                } catch (...) {}
            }
        }
        return firstMapped;
    }

    // The packed BLAS input convention observed in Victory is not a generic
    // D3D12 resource-size field. Only inspect explicitly named, aligned,
    // read-only builder inputs outside registered native title buffers.
    uint64_t PackedSourceBytesLocked(uint64_t address) const noexcept
    {
        if ((address & 255u) != 0u || address < (minTitlePage << kPageShift) ||
            address >= (uint64_t{kClampSentinelPage} << kPageShift)) return 0;
        if (!ProbeTitlePageReadableLocked(address & ~(uint64_t{kPageBytes} - 1u))) return 0;
        std::array<uint32_t, 2> header{};
        if (!ReadTitleBytesLocked(address, header.data(), sizeof(header))) return 0;
        const uint64_t size = (uint64_t{header[1]} + 1u) * 64u;
        constexpr uint64_t kPackedMax = 64ull << 20u;
        if ((header[0] & 0xffffu) != 6u || (header[0] & 0x81000000u) != 0x81000000u ||
            header[1] == 0u || size > kPackedMax ||
            size > (uint64_t{kClampSentinelPage} << kPageShift) - address) return 0;
        return size;
    }

    // A native title-buffer registration already maps the enclosing range.
    bool IsNativeTitlePageLocked(uint64_t page) const noexcept
    {
        const uint32_t copy = translated_shader_cache::DecodePageDirectoryCopyIndex(
            directoryShadow[page].copyIndexAndFlags);
        return copy && copy <= copies.size() && copies[copy - 1u].kind == CopyKind::TitleBuffer;
    }

    bool MapPackedSourceLocked(uint64_t address, uint64_t bytes, RecordingReferences* refs,
        bool retryRefused = false, uint32_t* remainingRoArmBudget = nullptr)
    {
        const uint64_t first = address >> kPageShift;
        const uint64_t end = ((address + bytes - 1u) >> kPageShift) + 1u;
        // This is a validated span, not a speculative default view window.
        // Stop on a real hole or capacity failure; the caller retries at
        // submission, after the title's streaming dependencies are ready.
        for (uint64_t page = first; page < end; ++page) {
            // Recording-time refusals must not suppress late streaming.
            if (retryRefused) refusedPages.erase(page);
            if (!MapPageLocked(page, true, nullptr, remainingRoArmBudget, refs)) return false;
        }
        return true;
    }

    HRESULT RecordSyncLocked(
        ID3D12GraphicsCommandList* cmdList,
        D3D12_COMMAND_LIST_TYPE listType,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* transferKeepAlive,
        D3D12_RESOURCE_STATES* inoutDirectoryState,
        bool finishInCommon = false)
    {
        if (!initialized || !cmdList || !device) {
            return E_INVALIDARG;
        }
        const bool listStartedCommon =
            (!inoutDirectoryState || *inoutDirectoryState == D3D12_RESOURCE_STATE_COMMON);

        const auto retainResource = [&](const Microsoft::WRL::ComPtr<ID3D12Resource>& res) {
            if (!res) {
                return;
            }
            if (transferKeepAlive) {
                transferKeepAlive->push_back(res);
            } else {
                internalUploadRetain.push_back(res);
            }
        };

        // 1. Upload dirty 64 KiB chunks of the page directory (coalesced).
        uint32_t dirtyChunks = 0u;
        for (uint64_t word : dirtyDirectoryChunks) {
            dirtyChunks += static_cast<uint32_t>(std::popcount(word));
        }

        if (dirtyChunks != 0u) {
            // The title can record another list before the GPU reads this copy.
            // Each recorded copy owns the bytes it was recorded with.
            auto uploadDesc = directoryGpuBuffer->GetDesc();
            uploadDesc.Width = uint64_t{dirtyChunks} * kDirectoryChunkBytes;
            D3D12_HEAP_PROPERTIES uploadHeap{};
            uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
            uploadHeap.CreationNodeMask = 1u;
            uploadHeap.VisibleNodeMask = 1u;
            Microsoft::WRL::ComPtr<ID3D12Resource> upload;
            const HRESULT createHr = device->CreateCommittedResource(
                &uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upload.GetAddressOf()));
            if (FAILED(createHr)) {
                return createHr;
            }
            const D3D12_RANGE noRead{0u, 0u};
            void* mapped = nullptr;
            const HRESULT mapHr = upload->Map(0u, &noRead, &mapped);
            if (FAILED(mapHr) || !mapped) {
                return FAILED(mapHr) ? mapHr : E_FAIL;
            }
            auto* uploadBytes = static_cast<uint8_t*>(mapped);
            const auto* shadowBytes = reinterpret_cast<const uint8_t*>(directoryShadow.get());
            retainResource(directoryGpuBuffer);
            retainResource(faultBuffer);
            retainResource(upload);
            const D3D12_RESOURCE_STATES finalState = finishInCommon
                ? D3D12_RESOURCE_STATE_COMMON
                : (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE)
                    ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                    : (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            const D3D12_RESOURCE_STATES beforeState =
                inoutDirectoryState ? *inoutDirectoryState : D3D12_RESOURCE_STATE_COMMON;

            if (beforeState != D3D12_RESOURCE_STATE_COPY_DEST) {
                D3D12_RESOURCE_BARRIER toDest{};
                toDest.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                toDest.Transition.pResource = directoryGpuBuffer.Get();
                toDest.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                toDest.Transition.StateBefore = beforeState;
                toDest.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                cmdList->ResourceBarrier(1u, &toDest);
            }

            uint32_t chunksUploaded = 0u;
            uint32_t c = 0u;
            while (c < kDirectoryChunkCount) {
                const bool isDirty =
                    ((dirtyDirectoryChunks[c >> 6u] >> (c & 63u)) & 1ull) != 0ull;
                if (!isDirty) {
                    ++c;
                    continue;
                }
                const uint32_t runStart = c;
                while (c < kDirectoryChunkCount &&
                       (((dirtyDirectoryChunks[c >> 6u] >> (c & 63u)) & 1ull) != 0ull)) {
                    ++c;
                }
                const uint32_t runLen = c - runStart;
                const uint64_t byteOffset = uint64_t{runStart} * kDirectoryChunkBytes;
                const uint64_t byteCount = uint64_t{runLen} * kDirectoryChunkBytes;
                const uint64_t uploadOffset = uint64_t{chunksUploaded} * kDirectoryChunkBytes;
                std::memcpy(uploadBytes + uploadOffset, shadowBytes + byteOffset,
                            static_cast<size_t>(byteCount));
                cmdList->CopyBufferRegion(
                    directoryGpuBuffer.Get(), byteOffset, upload.Get(), uploadOffset, byteCount);
                chunksUploaded += runLen;
            }

            upload->Unmap(0u, nullptr);

            D3D12_RESOURCE_BARRIER toRead{};
            toRead.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toRead.Transition.pResource = directoryGpuBuffer.Get();
            toRead.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            toRead.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            toRead.Transition.StateAfter = finalState;
            cmdList->ResourceBarrier(1u, &toRead);
            if (inoutDirectoryState) {
                *inoutDirectoryState = finalState;
            }

            dirtyDirectoryChunks.fill(0ull);
            gpuDirectorySynced = (populatedPageCount > 0u);
            ++directorySyncs;
            directoryChunksUploaded += chunksUploaded;
        }

        // 2. Upload only CPU-written dwords on existing pages. A BVH shader can
        // have updated the other dwords since the CPU mirror was captured.
        if (!dirtyArenaPages.empty()) {
            struct DirtyArenaItem {
                uint32_t arenaIndex = 0u;
                uint32_t offsetInArena = 0u;
                HeldArenaPage* page = nullptr;
            };
            std::vector<DirtyArenaItem> items;
            items.reserve(dirtyArenaPages.size());
            for (uint64_t page : dirtyArenaPages) {
                auto& held = heldArenaPages.at(page);
                if (!held.initialUploadDeferred)
                    items.push_back(DirtyArenaItem{held.arenaIndex, held.offsetInArena, &held});
            }
            if (!items.empty()) {
                std::sort(items.begin(), items.end(),
                    [](const DirtyArenaItem& a, const DirtyArenaItem& b) noexcept {
                        if (a.arenaIndex != b.arenaIndex) {
                            return a.arenaIndex < b.arenaIndex;
                        }
                        return a.offsetInArena < b.offsetInArena;
                    });

                struct CopySpan {
                    uint32_t arenaIndex;
                    uint64_t destination;
                    uint64_t stagingOffset;
                    uint64_t byteCount;
                };
                std::vector<CopySpan> copySpans;
                std::vector<uint32_t> touchedArenas;
                uint64_t stagingBytes = 0u;
                for (const auto& item : items) {
                    const auto& page = *item.page;
                    const auto append = [&](uint32_t firstByte, uint32_t byteCount) {
                        const uint64_t dest = uint64_t{item.offsetInArena} + firstByte;
                        if (touchedArenas.empty() || touchedArenas.back() != item.arenaIndex) {
                            touchedArenas.push_back(item.arenaIndex);
                        }
                        if (!copySpans.empty() && copySpans.back().arenaIndex == item.arenaIndex &&
                            copySpans.back().destination + copySpans.back().byteCount == dest) {
                            copySpans.back().byteCount += byteCount;
                        } else {
                            copySpans.push_back({item.arenaIndex, dest, stagingBytes, byteCount});
                        }
                        stagingBytes += byteCount;
                    };
                    if (page.neverUploaded) {
                        append(0u, kPageBytes);
                        continue;
                    }
                    for (uint32_t wordIndex = 0u; wordIndex < page.dirtyDwords.size(); ++wordIndex) {
                        uint64_t bits = page.dirtyDwords[wordIndex];
                        while (bits != 0u) {
                            const auto start = static_cast<uint32_t>(std::countr_zero(bits));
                            const auto count = static_cast<uint32_t>(std::countr_one(bits >> start));
                            const uint32_t dword = wordIndex * HeldArenaPage::kDirtyWordBits + start;
                            append(dword * sizeof(uint32_t), count * sizeof(uint32_t));
                            const uint32_t end = start + count;
                            bits = end == HeldArenaPage::kDirtyWordBits ? 0u : ((bits >> end) << end);
                        }
                    }
                }
                if (stagingBytes != 0u) {
                    D3D12_HEAP_PROPERTIES uploadHeap{};
                    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
                    uploadHeap.CreationNodeMask = 1u;
                    uploadHeap.VisibleNodeMask = 1u;

                    D3D12_RESOURCE_DESC stageDesc{};
                    stageDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    stageDesc.Width = stagingBytes;
                    stageDesc.Height = 1u;
                    stageDesc.DepthOrArraySize = 1u;
                    stageDesc.MipLevels = 1u;
                    stageDesc.SampleDesc.Count = 1u;
                    stageDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

                    Microsoft::WRL::ComPtr<ID3D12Resource> staging;
                    const HRESULT hr = device->CreateCommittedResource(
                        &uploadHeap, D3D12_HEAP_FLAG_NONE, &stageDesc,
                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                        IID_PPV_ARGS(staging.GetAddressOf()));
                    if (FAILED(hr) || !staging) {
                        return FAILED(hr) ? hr : E_OUTOFMEMORY;
                    }

                    void* mappedRaw = nullptr;
                    const D3D12_RANGE noRead{0u, 0u};
                    if (FAILED(staging->Map(0u, &noRead, &mappedRaw)) || !mappedRaw) {
                        return E_FAIL;
                    }

                    auto* stageBytes = static_cast<uint8_t*>(mappedRaw);
                    for (const auto& span : copySpans) {
                        const Arena& arena = arenas[span.arenaIndex];
                        std::memcpy(
                            stageBytes + span.stagingOffset,
                            arena.cpuMirror + span.destination,
                            static_cast<size_t>(span.byteCount));
                    }
                    staging->Unmap(0u, nullptr);

                    std::vector<D3D12_RESOURCE_BARRIER> preBarriers;
                    preBarriers.reserve(touchedArenas.size());
                    for (uint32_t arenaIdx : touchedArenas) {
                        Arena& arena = arenas[arenaIdx];
                        // Buffers decay to COMMON across ExecuteCommandLists boundaries; only
                        // reuse UNORDERED_ACCESS as StateBefore within the same command list.
                        const D3D12_RESOURCE_STATES beforeState =
                            (!listStartedCommon &&
                             arena.lastStateCmdList == cmdList &&
                             arena.lastStateFrame == currentFrame)
                                ? arena.currentState
                                : D3D12_RESOURCE_STATE_COMMON;
                        if (beforeState != D3D12_RESOURCE_STATE_COPY_DEST) {
                            D3D12_RESOURCE_BARRIER b{};
                            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            b.Transition.pResource = arena.gpuBuffer.Get();
                            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            b.Transition.StateBefore = beforeState;
                            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                            preBarriers.push_back(b);
                        }
                    }
                    if (!preBarriers.empty()) {
                        cmdList->ResourceBarrier(
                            static_cast<UINT>(preBarriers.size()), preBarriers.data());
                    }

                    for (const auto& span : copySpans) {
                        cmdList->CopyBufferRegion(
                            arenas[span.arenaIndex].gpuBuffer.Get(),
                            span.destination,
                            staging.Get(),
                            span.stagingOffset,
                            span.byteCount);
                    }

                    std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
                    postBarriers.reserve(touchedArenas.size());
                    for (uint32_t arenaIdx : touchedArenas) {
                        Arena& arena = arenas[arenaIdx];
                        D3D12_RESOURCE_BARRIER b{};
                        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        b.Transition.pResource = arena.gpuBuffer.Get();
                        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                        b.Transition.StateAfter = finishInCommon
                            ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                        postBarriers.push_back(b);
                        arena.currentState = b.Transition.StateAfter;
                        arena.lastStateCmdList = cmdList;
                        arena.lastStateFrame = currentFrame;
                        retainResource(arena.gpuBuffer);
                    }
                    if (!postBarriers.empty()) {
                        cmdList->ResourceBarrier(
                            static_cast<UINT>(postBarriers.size()), postBarriers.data());
                    }

                    arenaPageUploads += items.size();
                    retainResource(staging);
                }
                // One retirement path for both empty deltas and GPU copies.
                // Items point into the map protected by the directory mutex;
                // no mapping changes occur during copy recording.
                for (const auto& item : items) {
                    item.page->dirtyIndex = SIZE_MAX;
                    item.page->neverUploaded = false;
                    item.page->dirtyDwords.fill(0ull);
                }
            }
            // Compact and reindex deferred pages in a single pass.
            size_t retained = 0u;
            for (uint64_t page : dirtyArenaPages) {
                auto& held = heldArenaPages.at(page);
                if (held.initialUploadDeferred) {
                    held.dirtyIndex = retained;
                    dirtyArenaPages[retained++] = page;
                }
            }
            dirtyArenaPages.resize(retained);
        }

        hasDirtyGpuWorkAtomic.store(!dirtyArenaPages.empty(), std::memory_order_release);
        gpuDirectorySyncedAtomic.store(gpuDirectorySynced, std::memory_order_release);
        return S_OK;
    }

    uint32_t DrainFaultPagesLocked(std::vector<uint64_t>& outPages, uint32_t maxPages)
    {
        if (!mappedFaultBuffer) {
            return 0u;
        }
        const uint32_t limit =
            (maxPages > 0u) ? maxPages : config.maxFaultPagesPerFrame;
        auto* volFaults = reinterpret_cast<volatile uint32_t*>(mappedFaultBuffer);
        const auto needsNoService = [&](uint64_t page) noexcept {
            // An arena page can be present in the CPU directory while the
            // shader still sees an older mapping or stale bytes. Keep its
            // fault feedback; only directly backed title buffers can skip it.
            const bool mapped = translated_shader_cache::DecodePageDirectoryCopyIndex(
                directoryShadow[page].copyIndexAndFlags) != 0u;
            return !ScarlettFaultNeedsService(mapped, heldArenaPages.find(page) != heldArenaPages.end());
        };
        for (uint32_t i = 1u; i < kFaultDwords; ++i) {
            const uint32_t page = volFaults[i];
            if (page != 0u) {
                // Preserve valid unprocessed entries in CPU-owned storage
                // before clearing the ring. The per-frame cap limits service,
                // not ingestion. Repeated arena faults can request a refresh.
                if (page >= minTitlePage && page < kClampSentinelPage &&
                    !needsNoService(page) && faultBacklog.Push(page, minTitlePage, kClampSentinelPage)) {
                    ++faultsDrained;
                }
                volFaults[i] = 0u;
            }
        }
        return faultBacklog.Drain(outPages, limit, needsNoService);
    }

    translated_shader_cache::TranslatedPageDirectoryBinding BuildBindingForHeapLocked(
        ID3D12DescriptorHeap* visibleHeap) noexcept
    {
        translated_shader_cache::TranslatedPageDirectoryBinding b{};
        if (!initialized || !visibleHeap || directoryGpuVa == 0ull || faultGpuVa == 0ull) {
            return b;
        }
        const auto it = heaps.find(visibleHeap);
        if (it == heaps.end()) {
            return b;
        }
        // Entries contain stable copy indices. A short run cannot represent
        // higher indices even when earlier copies have been invalidated.
        if (copies.size() >= it->second.slotCount) {
            return b;
        }
        if (it->second.publishedCopyCount < copies.size()) {
            SyncHeapDescriptorsLocked(it->second);
            UpdateFastHeapCacheLocked(it->second);
        }
        b.pageDirectoryVa = directoryGpuVa;
        b.pageDirectoryBytes = kDirectoryBytes;
        b.faultBufferVa = faultGpuVa;
        b.faultBufferBytes = kFaultBytes;
        b.memoryHeapBaseSlot = it->second.baseSlot;
        b.memoryHeapSlotCount = it->second.slotCount;
        b.populatedCopyCount = activeCopyCount;
        b.populatedPageCount = populatedPageCount;
        b.ready = initialized &&
                  directoryGpuVa != 0ull &&
                  faultGpuVa != 0ull &&
                  it->second.slotCount >= 2u;
        return b;
    }

    mutable std::mutex mutex;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    std::shared_ptr<ScarlettResourceAddressRegistry> resourceRegistry;
    std::shared_ptr<ScarlettAddressRangeTable> addressRanges;
    ScarlettWriteWatchJournal* writeWatchJournal = nullptr;
    Config config{};
    uint64_t minTitlePage = 0x10000ull;

    Microsoft::WRL::ComPtr<ID3D12Resource> directoryGpuBuffer;
    std::unique_ptr<translated_shader_cache::PageDirectoryEntry[]> directoryShadow;
    D3D12_GPU_VIRTUAL_ADDRESS directoryGpuVa = 0ull;

    Microsoft::WRL::ComPtr<ID3D12Resource> faultBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> faultReadbackBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> faultZeroUploadBuffer;
    uint32_t* mappedFaultBuffer = nullptr;
    bool faultBufferCpuMapped = false;
    D3D12_GPU_VIRTUAL_ADDRESS faultGpuVa = 0ull;

    std::array<uint64_t, kDirectoryChunkWords> dirtyDirectoryChunks{};
    uint64_t recordingWindowRevision = 0ull;
    bool gpuDirectorySynced = false;
    bool initialized = false;
    std::atomic<bool> runtimeWiringReady{false};
    std::atomic<bool> hasDirtyGpuWorkAtomic{false};
    std::atomic<bool> submissionSyncFailed{false};
    std::atomic<bool> gpuDirectorySyncedAtomic{false};
    std::atomic<uint32_t> populatedPageCountAtomic{0u};
    std::atomic<uint32_t> copyCountAtomic{0u};
    std::atomic<uint64_t> directoryGpuVaAtomic{0ull};
    std::atomic<uint64_t> faultGpuVaAtomic{0ull};
    std::atomic<ID3D12Resource*> directoryGpuResourceAtomic{nullptr};
    std::atomic<ID3D12Resource*> faultResourceAtomic{nullptr};
    std::atomic<uint64_t> currentFrameAtomic{UINT64_MAX};
    std::atomic<uint32_t> pendingBvhOutputs{0u};
    std::atomic<uint32_t> completedBvhOutputs{0u};
    std::array<FastHeapCacheEntry, kFastHeapCacheSlots> fastHeapCache{};
    std::array<uint8_t, kPageBytes> refreshPageScratch{};
    std::vector<ScarlettWriteWatchJournal::DirtyRange> refreshWwDirtyScratch;

    std::vector<CopyEntry> copies;
    std::unordered_map<const ID3D12Resource*, uint32_t> copyIndexByNative;
    std::vector<Arena> arenas;
    std::vector<FreeArenaSlot> freeArenaSlots;
    std::unordered_map<uint64_t, HeldArenaPage> heldArenaPages;
    std::unordered_map<uint64_t, BvhOutputCompletion> arenaBvhCompletions;
    std::vector<uint64_t> arenaPageOrder;
    size_t arenaSweepCursor = 0u;
    std::vector<uint64_t> dirtyArenaPages;
    std::unordered_set<uint64_t> refusedPages;
    std::unordered_map<ID3D12DescriptorHeap*, HeapBindingState> heaps;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> internalUploadRetain;

    uint32_t populatedPageCount = 0u;
    uint32_t activeCopyCount = 0u;
    uint32_t titleBufferCopyCount = 0u;
    uint32_t faultPagesMappedTotal = 0u;
    ScarlettFaultBacklog faultBacklog;
    uint64_t currentFrame = UINT64_MAX;
    uint64_t evictionExhaustedFrame = UINT64_MAX;

    uint64_t faultsDrained = 0ull;
    uint64_t faultPagesMapped = 0ull;
    uint64_t faultArenaRefreshes = 0ull;
    uint64_t faultRetries = 0ull;
    uint64_t directorySyncs = 0ull;
    uint64_t directoryChunksUploaded = 0ull;
    uint64_t arenaPageUploads = 0ull;
    uint64_t arenaDwordsMerged = 0ull;
    uint64_t arenaInitialSnapshotPages = 0ull;
    uint64_t arenaRefreshInitialPiecesRead = 0ull;
    uint64_t arenaRefreshReadCalls = 0ull;
    uint64_t arenaSubmitInitialRefreshPages = 0ull;
    uint64_t arenaRefreshPiecesRead = 0ull;
    uint64_t arenaRefreshPiecesSkipped = 0ull;
    uint64_t arenaRefreshReadFailures = 0ull;
    uint64_t arenaJournalQuerySuccesses = 0ull;
    uint64_t arenaJournalQueryFailures = 0ull;
    uint64_t arenaJournalRetrySuppressed = 0ull;
    uint64_t arenaSubmitJournalRetrySuppressed = 0ull;
    uint64_t arenaReadCallsCoalesced = 0ull;
    uint64_t arenaJournalCleanPages = 0ull;
    uint64_t arenaSubmitJournalQuerySuccesses = 0ull;
    uint64_t arenaSubmitJournalQueryFailures = 0ull;
    uint64_t arenaSubmitJournalCleanPages = 0ull;
    uint64_t arenaGuardCleanSkips = 0ull;
    uint64_t arenaGuardFastGenSkips = 0ull;
    uint64_t arenaGuardArms = 0ull;
    uint64_t arenaGuardNonStreamArms = 0ull;
    uint64_t arenaGuardPreArms = 0ull;
    uint64_t arenaGuardArmFailures = 0ull;
    uint64_t arenaRecordingWindowHits = 0ull;
    uint64_t arenaRecordingWindowPagesAvoided = 0ull;
    uint64_t arenaLockWaitUs = 0ull;
    uint64_t arenaIdentityQueryUs = 0ull;
    uint64_t arenaGuardArmUs = 0ull;
    uint64_t arenaReadMergeUs = 0ull;
    uint64_t arenaEvictUs = 0ull;
    uint64_t arenaSyncRecordUs = 0ull;
    uint64_t arenaReadRetrySuppressed = 0ull;
    uint64_t arenaSubmitRefreshPages = 0ull;
    uint64_t arenaSubmitRefreshFailures = 0ull;
    uint64_t titleBuffersOpenedForWrite = 0ull;
    uint64_t titleBuffersUnregistered = 0ull;
};

ScarlettTranslatedPageDirectory::ScarlettTranslatedPageDirectory() noexcept
    : impl_(new (std::nothrow) Impl())
{
}

ScarlettTranslatedPageDirectory::~ScarlettTranslatedPageDirectory() noexcept
{
    Shutdown();
}

HRESULT ScarlettTranslatedPageDirectory::Initialize(
    ID3D12Device* device,
    std::shared_ptr<ScarlettResourceAddressRegistry> resourceRegistry,
    std::shared_ptr<ScarlettAddressRangeTable> addressRanges,
    ScarlettWriteWatchJournal* writeWatchJournal,
    const Config& config) noexcept
try
{
    if (!impl_) {
        impl_.reset(new (std::nothrow) Impl());
        if (!impl_) {
            return E_OUTOFMEMORY;
        }
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (m.initialized) {
        return S_OK;
    }
    if (!device) {
        return E_INVALIDARG;
    }
    if (config.arenaBytes == 0ull || (config.arenaBytes % kPageBytes) != 0ull ||
        config.arenaBytes > (256ull * 1024ull * 1024ull) ||
        config.maxCopies == 0u || config.maxCopies > kMaxCopies) {
        return E_INVALIDARG;
    }

    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    defaultHeap.CreationNodeMask = 1u;
    defaultHeap.VisibleNodeMask = 1u;

    D3D12_RESOURCE_DESC dirDesc{};
    dirDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    dirDesc.Width = kDirectoryBytes;
    dirDesc.Height = 1u;
    dirDesc.DepthOrArraySize = 1u;
    dirDesc.MipLevels = 1u;
    dirDesc.SampleDesc.Count = 1u;
    dirDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    Microsoft::WRL::ComPtr<ID3D12Resource> dirGpu;
    HRESULT hr = device->CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &dirDesc,
        D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(dirGpu.GetAddressOf()));
    if (FAILED(hr) || !dirGpu) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    (void)dirGpu->SetName(L"ScarlettSlotMemory_PageDirectoryGpu");

    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    uploadHeap.CreationNodeMask = 1u;
    uploadHeap.VisibleNodeMask = 1u;

    const D3D12_RANGE noRead{0u, 0u};

    std::unique_ptr<translated_shader_cache::PageDirectoryEntry[]> shadow(
        new (std::nothrow) translated_shader_cache::PageDirectoryEntry[kDirectoryPages]{});
    if (!shadow) {
        return E_OUTOFMEMORY;
    }

    D3D12_RESOURCE_DESC faultDesc{};
    faultDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    faultDesc.Width = kFaultBytes;
    faultDesc.Height = 1u;
    faultDesc.DepthOrArraySize = 1u;
    faultDesc.MipLevels = 1u;
    faultDesc.SampleDesc.Count = 1u;
    faultDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    faultDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    Microsoft::WRL::ComPtr<ID3D12Resource> faultBuf;
    Microsoft::WRL::ComPtr<ID3D12Resource> faultReadback;
    Microsoft::WRL::ComPtr<ID3D12Resource> faultZeroUpload;
    uint32_t* mappedFault = nullptr;
    bool faultCpuMapped = false;

    D3D12_HEAP_PROPERTIES customSharedHeap{};
    customSharedHeap.Type = D3D12_HEAP_TYPE_CUSTOM;
    customSharedHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    customSharedHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    customSharedHeap.CreationNodeMask = 1u;
    customSharedHeap.VisibleNodeMask = 1u;

    if (SUCCEEDED(device->CreateCommittedResource(
            &customSharedHeap, D3D12_HEAP_FLAG_NONE, &faultDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(faultBuf.GetAddressOf()))) && faultBuf) {
        void* mappedFaultRaw = nullptr;
        if (SUCCEEDED(faultBuf->Map(0u, nullptr, &mappedFaultRaw)) && mappedFaultRaw) {
            std::memset(mappedFaultRaw, 0, static_cast<size_t>(kFaultBytes));
            mappedFault = static_cast<uint32_t*>(mappedFaultRaw);
            faultCpuMapped = true;
        } else {
            faultBuf.Reset();
        }
    }

    if (!faultBuf) {
        hr = device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &faultDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(faultBuf.GetAddressOf()));
        if (FAILED(hr) || !faultBuf) {
            return FAILED(hr) ? hr : E_FAIL;
        }

        D3D12_HEAP_PROPERTIES readbackHeap{};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
        readbackHeap.CreationNodeMask = 1u;
        readbackHeap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC stagingFaultDesc = faultDesc;
        stagingFaultDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        hr = device->CreateCommittedResource(
            &readbackHeap, D3D12_HEAP_FLAG_NONE, &stagingFaultDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(faultReadback.GetAddressOf()));
        if (FAILED(hr) || !faultReadback) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        void* mappedRb = nullptr;
        if (SUCCEEDED(faultReadback->Map(0u, nullptr, &mappedRb)) && mappedRb) {
            mappedFault = static_cast<uint32_t*>(mappedRb);
        }

        hr = device->CreateCommittedResource(
            &uploadHeap, D3D12_HEAP_FLAG_NONE, &stagingFaultDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(faultZeroUpload.GetAddressOf()));
        if (SUCCEEDED(hr) && faultZeroUpload) {
            void* mappedZero = nullptr;
            if (SUCCEEDED(faultZeroUpload->Map(0u, &noRead, &mappedZero)) && mappedZero) {
                std::memset(mappedZero, 0, static_cast<size_t>(kFaultBytes));
                faultZeroUpload->Unmap(0u, nullptr);
            }
        }
    }
    (void)faultBuf->SetName(L"ScarlettSlotMemory_FaultBuffer");

    m.device = device;
    m.resourceRegistry = std::move(resourceRegistry);
    m.addressRanges = std::move(addressRanges);
    m.writeWatchJournal = writeWatchJournal
        ? writeWatchJournal
        : (config.useSharedWriteWatchJournal ? &ScarlettWriteWatchJournal::SharedInstance() : nullptr);
    m.config = config;
    m.minTitlePage = (std::max)(uint64_t{1ull}, config.minTitleAddress >> kPageShift);

    m.submissionSyncFailed.store(false, std::memory_order_release);
    m.directoryGpuBuffer = std::move(dirGpu);
    m.directoryShadow = std::move(shadow);
    m.directoryGpuVa = m.directoryGpuBuffer->GetGPUVirtualAddress();
    m.directoryGpuVaAtomic.store(m.directoryGpuVa, std::memory_order_release);
    m.directoryGpuResourceAtomic.store(m.directoryGpuBuffer.Get(), std::memory_order_release);

    m.faultBuffer = std::move(faultBuf);
    m.faultReadbackBuffer = std::move(faultReadback);
    m.faultZeroUploadBuffer = std::move(faultZeroUpload);
    m.mappedFaultBuffer = mappedFault;
    m.faultBufferCpuMapped = faultCpuMapped;
    m.faultGpuVa = m.faultBuffer->GetGPUVirtualAddress();
    m.faultGpuVaAtomic.store(m.faultGpuVa, std::memory_order_release);
    m.faultResourceAtomic.store(m.faultBuffer.Get(), std::memory_order_release);
    m.evictionExhaustedFrame = UINT64_MAX;

    m.dirtyDirectoryChunks.fill(0ull);
    ++m.recordingWindowRevision;
    m.gpuDirectorySynced = false;
    m.hasDirtyGpuWorkAtomic.store(false, std::memory_order_release);
    m.gpuDirectorySyncedAtomic.store(false, std::memory_order_release);
    m.populatedPageCountAtomic.store(0u, std::memory_order_release);
    m.copyCountAtomic.store(0u, std::memory_order_release);
    m.currentFrameAtomic.store(UINT64_MAX, std::memory_order_release);
    m.ClearFastHeapCacheLocked();
    m.initialized = true;
    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

void ScarlettTranslatedPageDirectory::Shutdown() noexcept
{
    if (!impl_) {
        return;
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    m.runtimeWiringReady.store(false, std::memory_order_release);
    m.initialized = false;

    m.heaps.clear();
    m.ClearFastHeapCacheLocked();
    m.internalUploadRetain.clear();
    m.dirtyArenaPages.clear();
    {
        auto& readOnlyPageGuard = ScarlettReadOnlyPageGuard::SharedInstance();
        for (const auto& kv : m.heldArenaPages) {
            if (kv.second.readOnlyGuardTracked) {
                readOnlyPageGuard.DisarmRange(kv.second.readOnlyGuardPrimaryPage, kPageBytes);
            }
        }
    }
    m.heldArenaPages.clear();
    m.arenaBvhCompletions.clear();
    m.arenaPageOrder.clear();
    m.arenaSweepCursor = 0u;
    m.freeArenaSlots.clear();
    m.copyIndexByNative.clear();
    m.copies.clear();
    m.refusedPages.clear();

    for (Impl::Arena& arena : m.arenas) {
        if (arena.cpuMirror) {
            ::VirtualFree(arena.cpuMirror, 0u, MEM_RELEASE);
            arena.cpuMirror = nullptr;
        }
        arena.gpuBuffer.Reset();
    }
    m.arenas.clear();

    if (m.faultBufferCpuMapped && m.faultBuffer && m.mappedFaultBuffer) {
        m.faultBuffer->Unmap(0u, nullptr);
    } else if (!m.faultBufferCpuMapped && m.faultReadbackBuffer && m.mappedFaultBuffer) {
        m.faultReadbackBuffer->Unmap(0u, nullptr);
    }
    m.mappedFaultBuffer = nullptr;
    m.faultBufferCpuMapped = false;
    m.faultZeroUploadBuffer.Reset();
    m.faultReadbackBuffer.Reset();
    m.faultBuffer.Reset();
    m.faultGpuVa = 0ull;
    m.faultGpuVaAtomic.store(0ull, std::memory_order_release);
    m.faultResourceAtomic.store(nullptr, std::memory_order_release);

    m.directoryGpuBuffer.Reset();
    m.directoryShadow.reset();
    m.directoryGpuVa = 0ull;
    m.directoryGpuVaAtomic.store(0ull, std::memory_order_release);
    m.directoryGpuResourceAtomic.store(nullptr, std::memory_order_release);

    m.dirtyDirectoryChunks.fill(0ull);
    m.populatedPageCount = 0u;
    m.populatedPageCountAtomic.store(0u, std::memory_order_release);
    m.copyCountAtomic.store(0u, std::memory_order_release);
    m.hasDirtyGpuWorkAtomic.store(false, std::memory_order_release);
    m.gpuDirectorySyncedAtomic.store(false, std::memory_order_release);
    m.activeCopyCount = 0u;
    m.titleBufferCopyCount = 0u;
    ++m.recordingWindowRevision;
    m.gpuDirectorySynced = false;
    m.faultPagesMappedTotal = 0u;
    m.faultBacklog.Clear();
    m.currentFrame = UINT64_MAX;
    m.currentFrameAtomic.store(UINT64_MAX, std::memory_order_release);
    m.evictionExhaustedFrame = UINT64_MAX;
    m.titleBuffersOpenedForWrite = 0ull;
    m.pendingBvhOutputs.store(0u, std::memory_order_release);
    m.completedBvhOutputs.store(0u, std::memory_order_release);

    m.writeWatchJournal = nullptr;
    m.addressRanges.reset();
    m.resourceRegistry.reset();
    m.device.Reset();
}

void ScarlettTranslatedPageDirectory::SetRuntimeWiringReady(bool ready) noexcept
{
    if (impl_) {
        impl_->runtimeWiringReady.store(ready, std::memory_order_release);
    }
}

bool ScarlettTranslatedPageDirectory::IsRuntimeWiringReady() const noexcept
{
    return impl_ && impl_->runtimeWiringReady.load(std::memory_order_acquire);
}

bool ScarlettTranslatedPageDirectory::IsInitialized() const noexcept
{
    if (!impl_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->initialized;
}

bool ScarlettTranslatedPageDirectory::CanEnableSlotMemoryPsoCreation() const noexcept
{
    if (!impl_ || !impl_->runtimeWiringReady.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->initialized && impl_->directoryGpuVa != 0ull && impl_->faultGpuVa != 0ull;
}

bool ScarlettTranslatedPageDirectory::IsHeapRegisteredFast(
    ID3D12DescriptorHeap* visibleHeap) const noexcept
{
    if (!impl_ || !visibleHeap) {
        return false;
    }
    for (const auto& slot : impl_->fastHeapCache) {
        if (slot.heap.load(std::memory_order_acquire) == visibleHeap) {
            return slot.slotCount.load(std::memory_order_relaxed) >= 2u;
        }
    }
    return false;
}

bool ScarlettTranslatedPageDirectory::HasCompletedBvhBuild() const noexcept
{
    if (!impl_) {
        return false;
    }
    Impl& m = *impl_;
    if (m.completedBvhOutputs.load(std::memory_order_acquire) != 0u) {
        return true;
    }
    if (m.pendingBvhOutputs.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    std::unique_lock<std::mutex> lock(m.mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        return false;
    }
    for (auto& entry : m.copies) {
        if (m.ObserveBvhBuildCompletionLocked(entry.bvhCompletion)) {
            return true;
        }
    }
    for (auto& entry : m.arenaBvhCompletions) {
        if (m.ObserveBvhBuildCompletionLocked(entry.second)) {
            return true;
        }
    }
    return m.completedBvhOutputs.load(std::memory_order_relaxed) != 0u;
}

Microsoft::WRL::ComPtr<IUnknown> ScarlettTranslatedPageDirectory::PrepareBvhBuildCompletion(
    ID3D12Resource* output, uint64_t titleAddress, uint64_t& completionAddress) noexcept
try
{
    completionAddress = 0ull;
    if (!impl_ || !output) {
        return {};
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    const uint64_t page = titleAddress >> kPageShift;
    if (!m.initialized || page < m.minTitlePage || page >= kClampSentinelPage) {
        return {};
    }
    // A resource created before the page directory may only be in the VA
    // registry. Resolve an empty page against that registry first.
    if (!m.MapPageLocked(page, false)) {
        return {};
    }
    const auto it = m.copyIndexByNative.find(output);
    if (it == m.copyIndexByNative.end()) {
        return {};
    }
    const uint32_t copyIndex = it->second;
    auto& entry = m.copies[copyIndex - 1u];
    if (entry.bvhCompletion.published || !m.OpenMappedTitleBufferForWritesLocked(titleAddress, copyIndex)) {
        return {};
    }
    auto ticket = m.GetBvhBuildCompletionLocked(entry.bvhCompletion);
    completionAddress = ticket.address;
    return std::move(ticket.keepAlive);
}
catch (...) {
    completionAddress = 0ull;
    return {};
}

namespace {

std::mutex g_primaryPageDirMutex;
std::weak_ptr<ScarlettTranslatedPageDirectory> g_primaryPageDir;

} // namespace

void ScarlettTranslatedPageDirectory::SetPrimaryInstance(
    std::shared_ptr<ScarlettTranslatedPageDirectory> instance) noexcept
{
    std::lock_guard<std::mutex> lock(g_primaryPageDirMutex);
    g_primaryPageDir = std::move(instance);
}

std::shared_ptr<ScarlettTranslatedPageDirectory>
ScarlettTranslatedPageDirectory::GetPrimaryInstance() noexcept
{
    std::lock_guard<std::mutex> lock(g_primaryPageDirMutex);
    return g_primaryPageDir.lock();
}

HRESULT ScarlettTranslatedPageDirectory::RegisterHeapRun(const HeapRunAllocation& run) noexcept
try
{
    if (!impl_) {
        return E_NOT_VALID_STATE;
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized || !m.device) {
        return E_NOT_VALID_STATE;
    }
    if (!run.visibleHeap || run.cpuStart.ptr == 0u || run.descriptorIncrement == 0u ||
        run.slotCount < 2u || run.slotCount > (kMaxCopies + 1u)) {
        return E_INVALIDARG;
    }

    const D3D12_DESCRIPTOR_HEAP_DESC desc = run.visibleHeap->GetDesc();
    if (desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
        (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0u ||
        run.baseSlot >= desc.NumDescriptors || run.slotCount > desc.NumDescriptors - run.baseSlot ||
        run.descriptorIncrement != m.device->GetDescriptorHandleIncrementSize(desc.Type)) {
        return E_INVALIDARG;
    }
    const auto heapStart = run.visibleHeap->GetCPUDescriptorHandleForHeapStart();
    if (run.cpuStart.ptr != heapStart.ptr + SIZE_T{run.baseSlot} * run.descriptorIncrement) {
        return E_INVALIDARG;
    }
    if (m.heaps.find(run.visibleHeap) != m.heaps.end()) {
        return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
    }

    Impl::HeapBindingState state{};
    state.visibleHeap = run.visibleHeap;
    state.cpuStart = run.cpuStart;
    state.descriptorIncrement = run.descriptorIncrement;
    state.baseSlot = run.baseSlot;
    state.slotCount = run.slotCount;
    state.leaseKeepAlive = run.leaseKeepAlive;
    state.publishedCopyCount = 0u;

    auto& heap = m.heaps.emplace(run.visibleHeap, std::move(state)).first->second;
    for (uint32_t i = 0u; i < heap.slotCount; ++i) {
        m.WriteNullRawUavLocked(heap, i);
    }
    m.SyncHeapDescriptorsLocked(heap);
    m.UpdateFastHeapCacheLocked(heap);
    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

void ScarlettTranslatedPageDirectory::UnregisterHeap(ID3D12DescriptorHeap* visibleHeap) noexcept
{
    if (!impl_ || !visibleHeap) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->heaps.erase(visibleHeap);
    impl_->RemoveFastHeapCacheLocked(visibleHeap);
}

bool ScarlettTranslatedPageDirectory::RegisterTitleBuffer(
    ID3D12Resource* nativeBuffer,
    uint64_t titleBaseAddress,
    uint64_t backingBytes,
    bool writable) noexcept
try
{
    if (!impl_) {
        return false;
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized || !nativeBuffer || titleBaseAddress == 0ull || backingBytes < kPageBytes) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = nativeBuffer->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0u) {
        return false;
    }
    const uint64_t effectiveBytes = (std::min)(backingBytes, desc.Width);
    if (effectiveBytes < kPageBytes || (desc.Width / sizeof(uint32_t)) > UINT32_MAX) {
        return false;
    }
    uint32_t copyIndex = 0u;
    bool isFresh = false;
    if (!m.RegisterTitleBufferCopyLocked(
            nativeBuffer, titleBaseAddress, effectiveBytes, desc.Width, copyIndex, isFresh)) {
        return false;
    }
    const bool readOnly = !writable && !m.copies[copyIndex - 1u].openForAddressWrites;
    const bool mappedAny = m.PopulateTitleBufferPagesLocked(copyIndex, readOnly);
    if (writable) {
        m.OpenCopyForWritesLocked(copyIndex);
    }
    return mappedAny || !m.copies[copyIndex - 1u].mappedPages.empty();
}
catch (...) {
    return false;
}

bool ScarlettTranslatedPageDirectory::UnregisterTitleBuffer(ID3D12Resource* nativeBuffer) noexcept
{
    if (!impl_ || !nativeBuffer) {
        return false;
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized) {
        return false;
    }
    const auto it = m.copyIndexByNative.find(nativeBuffer);
    if (it == m.copyIndexByNative.end()) {
        return false;
    }
    const uint32_t copyIndex = it->second;
    m.copyIndexByNative.erase(it);
    if (copyIndex == 0u || copyIndex > m.copies.size()) {
        return false;
    }
    Impl::CopyEntry& entry = m.copies[copyIndex - 1u];
    if (entry.kind != Impl::CopyKind::TitleBuffer) {
        return false;
    }
    for (uint64_t page : entry.mappedPages) {
        if (page < kClampSentinelPage &&
            translated_shader_cache::DecodePageDirectoryCopyIndex(
                m.directoryShadow[page].copyIndexAndFlags) == copyIndex) {
            m.ClearDirectoryEntryLocked(page);
        }
    }
    entry.mappedPages.clear();
    entry.resource.Reset();
    entry.kind = Impl::CopyKind::Invalidated;
    entry.byteSize = 0ull;
    m.ForgetBvhBuildCompletionLocked(entry.bvhCompletion);
    entry.openForAddressWrites = false;
    if (m.activeCopyCount > 0u) {
        --m.activeCopyCount;
    }
    if (m.titleBufferCopyCount > 0u) {
        --m.titleBufferCopyCount;
    }
    ++m.titleBuffersUnregistered;

    for (auto& kv : m.heaps) {
        if (copyIndex <= kv.second.publishedCopyCount) {
            m.WriteNullRawUavLocked(kv.second, copyIndex);
        }
    }
    return true;
}

bool ScarlettTranslatedPageDirectory::MapPage(uint64_t pageIndex, bool allowArenaFallback) noexcept
try
{
    if (!impl_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->MapPageLocked(pageIndex, allowArenaFallback);
}
catch (...) {
    return false;
}

bool ScarlettTranslatedPageDirectory::IsWritableTitleBufferRange(
    uint64_t titleAddress, uint64_t byteLength, ID3D12Resource* nativeBuffer,
    uint64_t nativeOffset) const noexcept
{
    if (!impl_ || !nativeBuffer || !byteLength || titleAddress >= (uint64_t{kClampSentinelPage} << kPageShift) ||
        byteLength > (uint64_t{kClampSentinelPage} << kPageShift) - titleAddress) return false;
    const Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized || titleAddress < (m.minTitlePage << kPageShift)) return false;
    uint64_t remaining = byteLength;
    while (remaining) {
        const auto& page = m.directoryShadow[titleAddress >> kPageShift];
        const auto copyIndex = translated_shader_cache::DecodePageDirectoryCopyIndex(page.copyIndexAndFlags);
        if (!copyIndex || copyIndex > m.copies.size() ||
            translated_shader_cache::IsPageDirectoryEntryReadOnly(page.copyIndexAndFlags)) return false;
        const auto& copy = m.copies[copyIndex - 1u];
        const uint64_t within = titleAddress & (kPageBytes - 1ull);
        const uint64_t chunk = (std::min)(remaining, kPageBytes - within);
        if (copy.kind != Impl::CopyKind::TitleBuffer || copy.resource.Get() != nativeBuffer ||
            !copy.openForAddressWrites || titleAddress < copy.titleBaseAddress ||
            titleAddress - copy.titleBaseAddress != nativeOffset ||
            uint64_t{page.byteOffsetInCopy} + within != nativeOffset ||
            nativeOffset > copy.effectiveSpanBytes || chunk > copy.effectiveSpanBytes - nativeOffset) return false;
        titleAddress += chunk;
        nativeOffset += chunk;
        remaining -= chunk;
    }
    return true;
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

uint32_t ScarlettTranslatedPageDirectory::RefreshArenaPages(
    uint64_t firstPage,
    uint64_t endPageExclusive,
    uint64_t frameIndex) noexcept
try
{
    if (!impl_) {
        return 0u;
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized || firstPage >= endPageExclusive) {
        return 0u;
    }
    return m.RefreshArenaPagesLocked(firstPage, endPageExclusive, frameIndex);
}
catch (...) {
    return 0u;
}

HRESULT ScarlettTranslatedPageDirectory::PrepareSubmissionUpload(
    D3D12_COMMAND_LIST_TYPE type, SubmissionUpload& upload,
    const std::unordered_set<uint64_t>* referencedArenaPages,
    std::span<RecordingReferences* const> recordings) noexcept
try
{
    upload = {};
    if (!impl_ || (type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
                   type != D3D12_COMMAND_LIST_TYPE_COMPUTE)) return E_INVALIDARG;
    Impl& m = *impl_;
    if (m.submissionSyncFailed.load(std::memory_order_acquire)) return E_FAIL;
    if (recordings.empty() && (!referencedArenaPages || referencedArenaPages->empty()) &&
        !m.hasDirtyGpuWorkAtomic.load(std::memory_order_acquire)) return S_FALSE;
    const uint64_t lockWaitStart = QpcNow();
    std::lock_guard<std::mutex> lock(m.mutex);
    m.arenaLockWaitUs += QpcDeltaUs(lockWaitStart, QpcNow());
    if (!m.initialized || !m.device) return E_NOT_VALID_STATE;
    // Cap new VirtualProtect RO-guard arms per submission to avoid VAD/TLB storms
    // while still converging all active arena pages within a few frames.
    uint32_t submissionRoArmBudget = 256u;
    // The common single-list submission already owns a deduplicated map of
    // pinned pages. Borrow it instead of allocating and hashing another set
    // under the directory mutex. Packed sources may append pages below.
    const RecordingReferences* const singleRecording =
        !referencedArenaPages && recordings.size() == 1 ? recordings.front() : nullptr;
    std::unordered_set<uint64_t> combinedPages;
    if (!recordings.empty()) {
        if (!singleRecording && referencedArenaPages) combinedPages = *referencedArenaPages;
        for (auto* refs : recordings) {
            if (!refs) continue;
            for (const auto& candidate : refs->packedSourceCandidates) {
                const uint64_t address = candidate.first;
                const uint64_t page = address >> kPageShift;
                if (m.IsNativeTitlePageLocked(page)) continue;
                // Re-read the header now, not the old recording-time bytes.
                const uint64_t size = m.PackedSourceBytesLocked(address);
                if (size && !m.MapPackedSourceLocked(address, size, refs, true, &submissionRoArmBudget)) {
                    sync_diag::Note(sync_diag::ArenaFailure, page, 6, size);
                    return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
                }
            }
            if (!singleRecording) {
                for (const auto& [page, lease] : refs->pages) combinedPages.insert(page);
            }
        }
        // Newly mapped pages may introduce copy numbers after the list was
        // closed. Publish only the previously unused descriptor suffix of
        // each heap used by these recordings before the directory upload.
        for (auto* refs : recordings) {
            if (!refs) continue;
            for (auto* heap : refs->heaps) {
                if (!m.BuildBindingForHeapLocked(heap).ready) return E_NOT_VALID_STATE;
            }
        }
        if (!singleRecording) referencedArenaPages = &combinedPages;
    }
    const auto isRequired = [&](uint64_t page) noexcept {
        if (singleRecording) return singleRecording->pages.contains(page);
        return !referencedArenaPages || referencedArenaPages->contains(page);
    };
    // Never expose an incomplete initial snapshot. An unrelated pending
    // allocation can be hidden and retried; a required page must fail closed.
    const auto refreshForSubmission = [&](uint64_t page, auto& held, bool required,
                                          unsigned int diagnosticStage) -> HRESULT {
        if (!required && held.initialUploadDeferred && GetTickCount64() < held.retryReadAfterMs) {
            return S_OK;
        }
        bool complete = false;
        (void)m.RefreshArenaPagesLocked(
            page, page + 1ull, m.currentFrame, true, &complete, &submissionRoArmBudget);
        if (complete || !held.neverUploaded) return S_OK;
        if (required) {
            sync_diag::Note(sync_diag::ArenaFailure, page, diagnosticStage, held.physicalPfn, held.mappingRevision);
            return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
        }
        m.ClearDirectoryEntryLocked(page);
        held.initialUploadDeferred = true;
        held.retryReadAfterMs = GetTickCount64() + 16;
        return S_OK;
    };
    // Re-read pending pages first to merge late CPU deltas while preserving
    // GPU-owned dwords. Clean pages follow, so new dirty entries cannot
    // invalidate the pending loop's iterator.
    for (const uint64_t page : m.dirtyArenaPages) {
        const auto it = m.heldArenaPages.find(page);
        if (it != m.heldArenaPages.end() && it->second.IsDirtyForGpuUpload()) {
            const bool required = isRequired(page);
            const HRESULT hr = refreshForSubmission(page, it->second, required, 1u);
            if (FAILED(hr)) return hr;
        }
    }
    const auto refreshReferencedCleanPage = [&](uint64_t page) -> HRESULT {
        const auto it = m.heldArenaPages.find(page);
        if (it == m.heldArenaPages.end()) return E_NOT_VALID_STATE;
        if (!it->second.IsDirtyForGpuUpload()) {
            return refreshForSubmission(page, it->second, true, 2u);
        }
        return S_OK;
    };
    if (singleRecording) {
        for (const auto& [page, lease] : singleRecording->pages) {
            const HRESULT hr = refreshReferencedCleanPage(page);
            if (FAILED(hr)) return hr;
        }
    } else if (referencedArenaPages) {
        for (const uint64_t page : *referencedArenaPages) {
            const HRESULT hr = refreshReferencedCleanPage(page);
            if (FAILED(hr)) return hr;
        }
    }
    if (!m.hasDirtyGpuWorkAtomic.load(std::memory_order_relaxed)) return S_FALSE;
    const bool readyDirectory = std::any_of(m.dirtyDirectoryChunks.begin(), m.dirtyDirectoryChunks.end(), [](uint64_t word) { return word != 0; });
    const bool readyArena = std::any_of(m.dirtyArenaPages.begin(), m.dirtyArenaPages.end(), [&](uint64_t page) { return !m.heldArenaPages.at(page).initialUploadDeferred; });
    if (!readyDirectory && !readyArena) return S_FALSE;
    const uint64_t syncStart = QpcNow();
    HRESULT hr = m.device->CreateCommandAllocator(type, IID_PPV_ARGS(upload.allocator.GetAddressOf()));
    if (SUCCEEDED(hr)) hr = m.device->CreateCommandList(0, type, upload.allocator.Get(), nullptr,
        IID_PPV_ARGS(upload.list.GetAddressOf()));
    if (FAILED(hr)) {
        m.arenaSyncRecordUs += QpcDeltaUs(syncStart, QpcNow());
        return hr;
    }
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    hr = m.RecordSyncLocked(upload.list.Get(), type, &upload.resources, &state, /*finishInCommon=*/true);
    if (SUCCEEDED(hr)) hr = upload.list->Close();
    m.arenaSyncRecordUs += QpcDeltaUs(syncStart, QpcNow());
    if (FAILED(hr)) {
        m.submissionSyncFailed.store(true, std::memory_order_release);
        return hr;
    }
    upload.keepAlive.reserve(upload.resources.size() + 1u);
    upload.keepAlive.push_back(upload.allocator.Get());
    for (const auto& resource : upload.resources) upload.keepAlive.push_back(resource.Get());
    return S_OK;
}
catch (...) {
    InvalidateSubmissionSync();
    return E_FAIL;
}

HRESULT ScarlettTranslatedPageDirectory::PrepareArenaReadback(
    D3D12_COMMAND_LIST_TYPE type, const std::unordered_set<uint64_t>& pages,
    ArenaReadbackBatch& batch) noexcept
try
{
    batch = {};
    if (pages.empty()) return S_FALSE;
    if (!impl_ || (type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        type != D3D12_COMMAND_LIST_TYPE_COMPUTE)) return E_INVALIDARG;
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized || !m.device) return E_NOT_VALID_STATE;
    if (m.submissionSyncFailed.load(std::memory_order_acquire)) return E_FAIL;
    ArenaReadbackBatch next;
    std::vector<uint32_t> offsets;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1u;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1u;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    for (const uint64_t page : pages) {
        const auto it = m.heldArenaPages.find(page);
        if (it == m.heldArenaPages.end()) continue;
        auto& held = it->second;
        PlacedBufferReadback rb{};
        rb.source = m.arenas[held.arenaIndex].gpuBuffer;
        rb.titleBacking = reinterpret_cast<void*>(static_cast<uintptr_t>(page << kPageShift));
        rb.rawArenaBackingBytes = kPageBytes;
        rb.rowBytes = rb.titlePitch = kPageBytes;
        rb.hostFootprint = {0ull, {DXGI_FORMAT_UNKNOWN, kPageBytes, 1u, 1u, kPageBytes}};
        // The queue prepares readback before its upload prologue. Adopt an
        // observed replacement before taking the readback identity, so a
        // legitimate new submission does not inherit the previous revision.
        const uint64_t pageStart = page << kPageShift;
        uint64_t currentPfn = 0;
        if (mapped_identity::Query(pageStart, TranslateScarlettUmaAlias(pageStart), kPageBytes, currentPfn) < 0) {
            sync_diag::Note(sync_diag::ArenaFailure, page, 3, held.physicalPfn, held.mappingRevision);
            return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
        }
        if (currentPfn != held.physicalPfn) {
            bool complete = false;
            (void)m.RefreshArenaPagesLocked(page, page + 1ull, m.currentFrame, true, &complete);
            if (!complete) {
                sync_diag::Note(sync_diag::ArenaFailure, page, 4, held.physicalPfn, held.mappingRevision, currentPfn);
                return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
            }
        }
        rb.rawArenaMappingRevision = held.mappingRevision;
        if (!rb.CaptureMappingGeneration() ||
            !rb.ValidateRawArenaPhysicalPage(held.physicalPfn, held.mappingRevision)) {
            sync_diag::Note(sync_diag::ArenaFailure, page, 5, held.physicalPfn, held.mappingRevision, currentPfn);
            return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
        }
        if (!held.lifetimeLease) held.lifetimeLease = std::make_shared<const uint8_t>(uint8_t{0});
        rb.rawArenaLease = held.lifetimeLease;
        offsets.push_back(held.offsetInArena);
        next.records.push_back(std::move(rb));
    }
    if (next.records.empty()) return S_FALSE;
    // Pack page pairs in bounded slabs rather than one committed resource per
    // page. Both command lists and the publication records retain the slabs.
    constexpr size_t kPagesPerSlab = 64u; // at most 8 MiB per resource
    for (size_t first = 0; first < next.records.size(); first += kPagesPerSlab) {
        const size_t count = (std::min)(kPagesPerSlab, next.records.size() - first);
        desc.Width = 2ull * kPageBytes * count;
        Microsoft::WRL::ComPtr<ID3D12Resource> slab;
        const HRESULT hr = m.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(slab.GetAddressOf()));
        if (FAILED(hr)) return hr;
        for (size_t i = 0; i < count; ++i) {
            auto& rb = next.records[first + i];
            rb.readback = slab;
            rb.compareBeforeOffset = 2ull * kPageBytes * i;
            rb.hostFootprint.Offset = rb.compareBeforeOffset + kPageBytes;
        }
    }
    // The first snapshot may share the first consumer's native submission.
    // The last snapshot still starts after a native execution boundary.
    const auto record = [&](SubmissionUpload& transfer, bool after) -> HRESULT {
        HRESULT hr = m.device->CreateCommandAllocator(type, IID_PPV_ARGS(transfer.allocator.GetAddressOf()));
        if (SUCCEEDED(hr)) hr = m.device->CreateCommandList(0u, type, transfer.allocator.Get(),
            nullptr, IID_PPV_ARGS(transfer.list.GetAddressOf()));
        if (FAILED(hr)) return hr;
        transfer.keepAlive.push_back(transfer.allocator.Get());
        std::unordered_set<ID3D12Resource*> sources;
        std::vector<D3D12_RESOURCE_BARRIER> restore;
        ID3D12Resource* retainedSlab = nullptr;
        for (size_t i = 0; i < next.records.size(); ++i) {
            const auto& rb = next.records[i];
            if (sources.insert(rb.source.Get()).second) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {rb.source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
                transfer.list->ResourceBarrier(1u, &b);
                transfer.resources.push_back(rb.source);
                transfer.keepAlive.push_back(rb.source.Get());
                if (!after) {
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    restore.push_back(b);
                }
            }
            transfer.list->CopyBufferRegion(rb.readback.Get(),
                after ? rb.hostFootprint.Offset : rb.compareBeforeOffset,
                rb.source.Get(), offsets[i], kPageBytes);
            if (retainedSlab != rb.readback.Get()) {
                retainedSlab = rb.readback.Get();
                transfer.resources.push_back(rb.readback);
                transfer.keepAlive.push_back(retainedSlab);
            }
        }
        if (!restore.empty()) transfer.list->ResourceBarrier(static_cast<UINT>(restore.size()), restore.data());
        return transfer.list->Close();
    };
    HRESULT hr = record(next.before, false);
    if (SUCCEEDED(hr)) hr = record(next.after, true);
    if (FAILED(hr)) return hr;
    batch = std::move(next);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (...) { return E_FAIL; }

HRESULT ScarlettTranslatedPageDirectory::PublishArenaReadback(const PlacedBufferReadback& record) noexcept
{
    if (!impl_ || !record.rawArenaLease || record.rawArenaBackingBytes != kPageBytes) return E_INVALIDARG;
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized) return E_NOT_VALID_STATE;
    const uint64_t base = reinterpret_cast<uintptr_t>(record.titleBacking);
    const auto it = m.heldArenaPages.find(base >> kPageShift);
    if (it == m.heldArenaPages.end() || it->second.lifetimeLease != record.rawArenaLease ||
        it->second.neverUploaded) return S_FALSE;
    auto& held = it->second;
    auto& arena = m.arenas[held.arenaIndex];
    // The readback lease pins the slot, not its physical identity. A remap
    // may have republished the same slot for another PFN since capture.
    // Check the arena baseline as well as the destination checked by Publish.
    if (!record.ValidateRawArenaPhysicalPage(held.physicalPfn, held.mappingRevision) ||
        arena.gpuBuffer.Get() != record.source.Get() || (base & (kPageBytes - 1u))) return S_FALSE;

    // GPU-origin CPU publications must update the CPU baseline under the
    // same lock as RefreshArenaPagesLocked. Otherwise WriteWatch reuploads
    // these old GPU values on the next prologue, possibly after a newer GPU write.
    struct MirrorUpdate {
        uint64_t base;
        uint8_t* mirror;
        Impl::HeldArenaPage* page;
    } update{base, arena.cpuMirror + held.offsetInArena, &held};
    return record.Publish([](void* context, UINT64 address, const std::byte* bytes, size_t count) noexcept {
        auto& target = *static_cast<MirrorUpdate*>(context);
        const size_t offset = static_cast<size_t>(address - target.base);
        if (offset > kPageBytes || count > kPageBytes - offset) return;
        std::memcpy(target.mirror + offset, bytes, count);
        for (size_t dword = offset / sizeof(uint32_t); dword < (offset + count) / sizeof(uint32_t); ++dword) {
            target.page->dirtyDwords[dword / Impl::HeldArenaPage::kDirtyWordBits] &=
                ~(uint64_t{1} << (dword % Impl::HeldArenaPage::kDirtyWordBits));
        }
    }, &update);
}

void ScarlettTranslatedPageDirectory::InvalidateSubmissionSync() noexcept
{
    if (impl_) impl_->submissionSyncFailed.store(true, std::memory_order_release);
}

HRESULT ScarlettTranslatedPageDirectory::RecordSync(
    ID3D12GraphicsCommandList* cmdList,
    D3D12_COMMAND_LIST_TYPE listType,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* transferKeepAlive,
    D3D12_RESOURCE_STATES* inoutDirectoryState) noexcept
try
{
    if (!impl_) {
        return E_NOT_VALID_STATE;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->RecordSyncLocked(cmdList, listType, transferKeepAlive, inoutDirectoryState);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT ScarlettTranslatedPageDirectory::RecordFaultReadbackAndClear(
    ID3D12GraphicsCommandList* cmdList,
    D3D12_RESOURCE_STATES* inoutFaultState) noexcept
{
    if (!impl_) {
        return E_NOT_VALID_STATE;
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized || !cmdList || !m.faultBuffer) {
        return E_INVALIDARG;
    }
    if (m.faultBufferCpuMapped || !m.faultReadbackBuffer || !m.faultZeroUploadBuffer) {
        return S_FALSE;
    }
    const D3D12_RESOURCE_STATES beforeState =
        inoutFaultState ? *inoutFaultState : D3D12_RESOURCE_STATE_COMMON;
    if (beforeState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = m.faultBuffer.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = beforeState;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmdList->ResourceBarrier(1u, &b);
    }
    cmdList->CopyBufferRegion(m.faultReadbackBuffer.Get(), 0ull, m.faultBuffer.Get(), 0ull, kFaultBytes);

    D3D12_RESOURCE_BARRIER toDest{};
    toDest.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toDest.Transition.pResource = m.faultBuffer.Get();
    toDest.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    toDest.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    toDest.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    cmdList->ResourceBarrier(1u, &toDest);

    cmdList->CopyBufferRegion(m.faultBuffer.Get(), 0ull, m.faultZeroUploadBuffer.Get(), 0ull, kFaultBytes);

    D3D12_RESOURCE_BARRIER toCommon{};
    toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toCommon.Transition.pResource = m.faultBuffer.Get();
    toCommon.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    cmdList->ResourceBarrier(1u, &toCommon);
    if (inoutFaultState) {
        *inoutFaultState = D3D12_RESOURCE_STATE_COMMON;
    }
    return S_OK;
}

uint32_t ScarlettTranslatedPageDirectory::DrainFaultPages(
    std::vector<uint64_t>& outPages,
    uint32_t maxPages) noexcept
try
{
    outPages.clear();
    if (!impl_) {
        return 0u;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) {
        return 0u;
    }
    return impl_->DrainFaultPagesLocked(outPages, maxPages);
}
catch (...) {
    outPages.clear();
    return 0u;
}

translated_shader_cache::TranslatedPageDirectoryBinding
ScarlettTranslatedPageDirectory::BuildBindingForHeap(ID3D12DescriptorHeap* visibleHeap) noexcept
{
    if (!impl_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->BuildBindingForHeapLocked(visibleHeap);
}

translated_shader_cache::TranslatedPageDirectoryBinding
ScarlettTranslatedPageDirectory::PrepareForDispatch(const DispatchPrepareRequest& req) noexcept
try
{
    if (req.bvhCompletion) {
        *req.bvhCompletion = {};
    }
    if (!impl_) {
        return {};
    }
    Impl& m = *impl_;
    if (!req.cmdList || !req.visibleHeap || m.submissionSyncFailed.load(std::memory_order_acquire)) {
        return {};
    }

    RecordingReferences* refs = nullptr;
    if (req.recordingReferences) {
        if (!*req.recordingReferences) {
            *req.recordingReferences = Microsoft::WRL::Make<RecordingReferences>();
            if (!*req.recordingReferences) return {};
        }
        refs = req.recordingReferences->Get();
        if (std::find(refs->heaps.begin(), refs->heaps.end(), req.visibleHeap) == refs->heaps.end())
            refs->heaps.push_back(req.visibleHeap);
    }

    // Lock-free CPU binding path: when this frame has been drained and no
    // root addresses need inspection, pending uploads do not invalidate an
    // already published descriptor run. The submit prologue handles them.
    if (req.frameIndex == m.currentFrameAtomic.load(std::memory_order_acquire) &&
        req.rootAddressCount == 0u &&
        req.writtenAddressCount == 0u &&
        req.rootConstantCount == 0u &&
        !req.bvhCompletion &&
        !req.isBuilder) {
        const uint64_t dirVa = m.directoryGpuVaAtomic.load(std::memory_order_acquire);
        const uint64_t faultVa = m.faultGpuVaAtomic.load(std::memory_order_acquire);
        const uint32_t copiesCount = m.copyCountAtomic.load(std::memory_order_acquire);
        if (dirVa != 0ull && faultVa != 0ull) {
            for (const auto& slot : m.fastHeapCache) {
                if (slot.heap.load(std::memory_order_acquire) == req.visibleHeap) {
                    const uint32_t slotCount = slot.slotCount.load(std::memory_order_relaxed);
                    const uint32_t published = slot.publishedCopyCount.load(std::memory_order_acquire);
                    if (slotCount >= 2u && copiesCount < slotCount && published >= copiesCount) {
                        translated_shader_cache::TranslatedPageDirectoryBinding fast{};
                        fast.pageDirectoryVa = dirVa;
                        fast.pageDirectoryBytes = kDirectoryBytes;
                        fast.faultBufferVa = faultVa;
                        fast.faultBufferBytes = kFaultBytes;
                        fast.memoryHeapBaseSlot = slot.baseSlot.load(std::memory_order_relaxed);
                        fast.memoryHeapSlotCount = slotCount;
                        fast.populatedCopyCount = copiesCount;
                        fast.populatedPageCount = m.populatedPageCountAtomic.load(std::memory_order_relaxed);
                        fast.ready = true;
                        return fast;
                    }
                    break;
                }
            }
        }
    }

    const uint64_t lockWaitStart = QpcNow();
    std::lock_guard<std::mutex> lock(m.mutex);
    m.arenaLockWaitUs += QpcDeltaUs(lockWaitStart, QpcNow());
    if (!m.initialized || !req.cmdList || !req.visibleHeap) {
        return {};
    }
    if (m.heaps.find(req.visibleHeap) == m.heaps.end()) {
        return {};
    }

    uint32_t dispatchRoArmBudget = 128u;
    if (req.frameIndex != m.currentFrame) {
        m.currentFrame = req.frameIndex;
        m.currentFrameAtomic.store(req.frameIndex, std::memory_order_release);
        m.evictionExhaustedFrame = UINT64_MAX;
        m.refusedPages.clear();
        m.SweepArenaPagesLocked();
        std::vector<uint64_t> faultPages;
        (void)m.DrainFaultPagesLocked(faultPages, m.config.maxFaultPagesPerFrame);
        bool arenaCapacityBlocked = false;
        for (uint64_t page : faultPages) {
            // A full fault-arena budget must not block direct title-buffer
            // mappings. Those do not consume a host arena allocation.
            // A repeated fault on a held page is a refresh, not a new
            // allocation. Do not spend resident budget or miscount it.
            if (m.heldArenaPages.find(page) != m.heldArenaPages.end()) {
                // Historical GPU faults are background residency work, not
                // an explicit dependency of this newly recorded dispatch.
                (void)m.RefreshArenaPagesLocked(page, page + 1ull, req.frameIndex, false, nullptr, &dispatchRoArmBudget);
                ++m.faultArenaRefreshes;
                continue;
            }
            const bool allowArena = !arenaCapacityBlocked &&
                m.faultPagesMappedTotal < m.config.maxFaultPagesTotal;
            if (m.MapPageLocked(page, allowArena, &arenaCapacityBlocked, &dispatchRoArmBudget)) {
                if (const auto hit = m.heldArenaPages.find(page); hit != m.heldArenaPages.end()) {
                    (void)ChargeScarlettFaultArenaPage(hit->second.faultMapped, m.faultPagesMappedTotal);
                }
                ++m.faultPagesMapped;
                (void)m.RefreshArenaPagesLocked(page, page + 1ull, req.frameIndex, false, nullptr, &dispatchRoArmBudget);
            } else if (m.refusedPages.find(page) == m.refusedPages.end() &&
                       (allowArena || m.ProbeTitlePageReadableLocked(page << kPageShift))) {
                // The resident arena can be full even below the separate
                // fault-page budget (builder pages also occupy its slots).
                // Retain transient failures for a later frame; unreadable
                // addresses are excluded until the shader reports them again.
                if (m.faultBacklog.Push(page, m.minTitlePage, kClampSentinelPage)) ++m.faultRetries;
            }
        }
    }

    // Traversal shaders can also carry 64-bit title addresses in constants.
    // Restrict speculative mappings to validated ranges; the compact 256-byte
    // address encoding remains builder-only.
    if (req.rootConstants && req.rootConstantCount > 0u) {
        const auto isPlausibleBuilderAddr = [&](uint64_t addr) noexcept -> bool {
            if (addr < (m.minTitlePage << kPageShift)) {
                return false;
            }
            if (m.addressRanges) {
                return m.addressRanges->Contains(addr & ~(uint64_t{kPageBytes} - 1u), kPageBytes);
            }
            return req.isBuilder;
        };
        for (size_t i = 0u; i < req.rootConstantCount; ++i) {
            const uint32_t c = req.rootConstants[i];
            if (i + 1u < req.rootConstantCount) {
                const uint32_t hi = req.rootConstants[i + 1u];
                if (hi >= 1u && hi <= 0x1Fu && c >= kPageBytes) {
                    const uint64_t addr = uint64_t{c} | (uint64_t{hi} << 32u);
                    const uint64_t page = addr >> kPageShift;
                    if (isPlausibleBuilderAddr(addr)) {
                        (void)m.MapAndRefreshWindowLocked(page, page + 1ull, req.frameIndex, refs, &dispatchRoArmBudget);
                    }
                }
            }
            if (req.isBuilder && c >= 0x01000000u && c < 0x20000000u) {
                const uint64_t addr = uint64_t{c} << 8u;
                const uint64_t page = addr >> kPageShift;
                if (isPlausibleBuilderAddr(addr)) {
                    (void)m.MapAndRefreshWindowLocked(page, page + 1ull, req.frameIndex, refs, &dispatchRoArmBudget);
                }
            }
        }
    }

    bool mappedBvhOutput = false;
    if (req.writtenAddresses && req.writtenAddressCount > 0u) {
        for (size_t i = 0u; i < req.writtenAddressCount; ++i) {
            const uint64_t addr = req.writtenAddresses[i];
            if (addr < (m.minTitlePage << kPageShift)) {
                continue;
            }
            const uint64_t firstPage = addr >> kPageShift;
            if (firstPage >= kClampSentinelPage) {
                continue;
            }
            if (m.OpenTitleBufferAtAddressLocked(addr)) {
                mappedBvhOutput |= req.bvhCompletion && addr == req.bvhOutput.titleAddress;
                continue;
            }
            const uint64_t windowBytes =
                req.isBuilder ? m.config.defaultWrittenWindowBytes : uint64_t{kPageBytes};
            const uint64_t endPage = (std::min)(
                uint64_t{kClampSentinelPage},
                ((addr + windowBytes - 1ull) >> kPageShift) + 1ull);
            if (m.MapAndRefreshWindowLocked(firstPage, endPage, req.frameIndex, refs, &dispatchRoArmBudget)) {
                mappedBvhOutput |= (req.bvhCompletion != nullptr && addr == req.bvhOutput.titleAddress);
            }
        }
    }

    if (req.bvhCompletion && !mappedBvhOutput &&
        req.bvhOutput.titleAddress >= (m.minTitlePage << kPageShift)) {
        const uint64_t bvhAddr = req.bvhOutput.titleAddress;
        const uint64_t bvhPage = bvhAddr >> kPageShift;
        if (bvhPage < kClampSentinelPage) {
            if (m.OpenTitleBufferAtAddressLocked(bvhAddr)) {
                mappedBvhOutput = true;
            } else if (m.MapAndRefreshWindowLocked(bvhPage, bvhPage + 1ull, req.frameIndex, refs, &dispatchRoArmBudget)) {
                mappedBvhOutput = true;
            }
        }
    }

    if (req.rootAddresses && req.rootAddressCount > 0u) {
        for (size_t i = 0u; i < req.rootAddressCount; ++i) {
            const uint64_t addr = req.rootAddresses[i];
            if (addr < (m.minTitlePage << kPageShift)) {
                continue;
            }
            const uint64_t firstPage = addr >> kPageShift;
            if (firstPage >= kClampSentinelPage) {
                continue;
            }
            const uint64_t windowBytes =
                req.isBuilder ? m.config.defaultViewWindowBytes : uint64_t{kPageBytes};
            const uint64_t endPage = (std::min)(
                uint64_t{kClampSentinelPage},
                ((addr + windowBytes - 1ull) >> kPageShift) + 1ull);
            bool packed = false;
            if (req.isBuilder && (addr & 255u) == 0u && refs) {
                bool written = false;
                for (size_t j = 0; req.writtenAddresses && j < req.writtenAddressCount; ++j)
                    written |= req.writtenAddresses[j] == addr;
                if (!written && !m.IsNativeTitlePageLocked(firstPage)) {
                    // Record even an absent header: streaming may complete
                    // only after this command list is recorded.
                    const auto [candidate, fresh] = refs->packedSourceCandidates.try_emplace(addr, false);
                    if (fresh) {
                        const uint64_t size = m.PackedSourceBytesLocked(addr);
                        candidate->second = size != 0u;
                        if (size) (void)m.MapPackedSourceLocked(addr, size, refs, false, &dispatchRoArmBudget);
                    }
                    packed = candidate->second;
                }
            }
            if (!packed) (void)m.MapAndRefreshWindowLocked(firstPage, endPage, req.frameIndex, refs, &dispatchRoArmBudget);
        }
    }

    // Only prepare CPU-side mappings during recording. The queue constructs
    // one ordered upload prologue immediately before actual execution.
    auto binding = m.BuildBindingForHeapLocked(req.visibleHeap);
    if (binding.ready && req.bvhCompletion && mappedBvhOutput) {
        *req.bvhCompletion = m.GetSlotMemoryBvhBuildCompletionLocked(req.bvhOutput, req.visibleHeap);
    }
    return binding;
}
catch (...) {
    return {};
}

std::shared_ptr<const translated_shader_cache::TranslatedPageDirectoryResources>
ScarlettTranslatedPageDirectory::SnapshotPopulatedResources() const noexcept
try
{
    if (!impl_) {
        return {};
    }
    const Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.HasPopulatedBackingLocked()) {
        return {};
    }
    auto res = std::make_shared<translated_shader_cache::TranslatedPageDirectoryResources>();
    res->directoryBuffer = m.directoryGpuBuffer;
    res->faultBuffer = m.faultBuffer;
    res->faultReadbackBuffer = m.faultReadbackBuffer;
    res->directoryVa = m.directoryGpuVa;
    res->faultVa = m.faultGpuVa;
    res->populatedCopyCount = m.activeCopyCount;
    res->populatedPageCount = m.populatedPageCount;
    res->gpuDirectorySynced = m.gpuDirectorySynced;
    return res;
}
catch (...) {
    return {};
}

bool ScarlettTranslatedPageDirectory::LookupPageEntry(
    uint64_t pageIndex,
    translated_shader_cache::PageDirectoryEntry& outEntry) const noexcept
{
    outEntry = {};
    if (!impl_ || pageIndex >= kDirectoryPages) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized || !impl_->directoryShadow) {
        return false;
    }
    outEntry = impl_->directoryShadow[pageIndex];
    return translated_shader_cache::DecodePageDirectoryCopyIndex(outEntry.copyIndexAndFlags) != 0u;
}

ScarlettTranslatedPageDirectory::Stats ScarlettTranslatedPageDirectory::SnapshotStats() const noexcept
{
    Stats s{};
    if (!impl_) {
        return s;
    }
    const Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    s.initialized = m.initialized;
    s.runtimeWiringReady = m.runtimeWiringReady.load(std::memory_order_acquire);
    s.faultBufferCpuMapped = m.faultBufferCpuMapped;
    s.gpuDirectorySynced = m.gpuDirectorySynced;
    s.copyCount = static_cast<uint32_t>(m.copies.size());
    s.activeCopyCount = m.activeCopyCount;
    s.titleBufferCopyCount = m.titleBufferCopyCount;
    s.arenaCount = static_cast<uint32_t>(m.arenas.size());
    s.populatedPageCount = m.populatedPageCount;
    s.arenaPageCount = static_cast<uint32_t>(m.heldArenaPages.size());
    s.boundHeapCount = static_cast<uint32_t>(m.heaps.size());
    s.faultsDrained = m.faultsDrained;
    s.faultPagesMapped = m.faultPagesMapped;
    s.faultArenaRefreshes = m.faultArenaRefreshes;
    s.faultRetries = m.faultRetries;
    s.pendingFaultPages = static_cast<uint32_t>(m.faultBacklog.Size());
    s.residentFaultArenaPages = m.faultPagesMappedTotal;
    s.directorySyncs = m.directorySyncs;
    s.directoryChunksUploaded = m.directoryChunksUploaded;
    s.arenaPageUploads = m.arenaPageUploads;
    s.arenaDwordsMerged = m.arenaDwordsMerged;
    s.arenaInitialSnapshotPages = m.arenaInitialSnapshotPages;
    s.arenaRefreshInitialPiecesRead = m.arenaRefreshInitialPiecesRead;
    s.arenaRefreshReadCalls = m.arenaRefreshReadCalls;
    s.arenaSubmitInitialRefreshPages = m.arenaSubmitInitialRefreshPages;
    s.arenaRefreshPiecesRead = m.arenaRefreshPiecesRead;
    s.arenaRefreshPiecesSkipped = m.arenaRefreshPiecesSkipped;
    s.arenaRefreshReadFailures = m.arenaRefreshReadFailures;
    s.arenaJournalQuerySuccesses = m.arenaJournalQuerySuccesses;
    s.arenaJournalQueryFailures = m.arenaJournalQueryFailures;
    s.arenaJournalRetrySuppressed = m.arenaJournalRetrySuppressed;
    s.arenaSubmitJournalRetrySuppressed = m.arenaSubmitJournalRetrySuppressed;
    s.arenaReadCallsCoalesced = m.arenaReadCallsCoalesced;
    s.arenaJournalCleanPages = m.arenaJournalCleanPages;
    s.arenaSubmitJournalQuerySuccesses = m.arenaSubmitJournalQuerySuccesses;
    s.arenaSubmitJournalQueryFailures = m.arenaSubmitJournalQueryFailures;
    s.arenaSubmitJournalCleanPages = m.arenaSubmitJournalCleanPages;
    s.arenaGuardCleanSkips = m.arenaGuardCleanSkips;
    s.arenaGuardFastGenSkips = m.arenaGuardFastGenSkips;
    s.arenaGuardArms = m.arenaGuardArms;
    s.arenaGuardNonStreamArms = m.arenaGuardNonStreamArms;
    s.arenaGuardPreArms = m.arenaGuardPreArms;
    s.arenaGuardArmFailures = m.arenaGuardArmFailures;
    s.arenaRecordingWindowHits = m.arenaRecordingWindowHits;
    s.arenaRecordingWindowPagesAvoided = m.arenaRecordingWindowPagesAvoided;
    s.arenaLockWaitUs = m.arenaLockWaitUs;
    s.arenaIdentityQueryUs = m.arenaIdentityQueryUs;
    s.arenaGuardArmUs = m.arenaGuardArmUs;
    s.arenaReadMergeUs = m.arenaReadMergeUs;
    s.arenaEvictUs = m.arenaEvictUs;
    s.arenaSyncRecordUs = m.arenaSyncRecordUs;
    s.arenaReadRetrySuppressed = m.arenaReadRetrySuppressed;
    s.arenaSubmitRefreshPages = m.arenaSubmitRefreshPages;
    s.arenaSubmitRefreshFailures = m.arenaSubmitRefreshFailures;
    s.titleBuffersOpenedForWrite = m.titleBuffersOpenedForWrite;
    s.titleBuffersUnregistered = m.titleBuffersUnregistered;
    return s;
}

ID3D12Resource* ScarlettTranslatedPageDirectory::DirectoryGpuResourceForTesting() const noexcept
{
    if (!impl_) {
        return nullptr;
    }
    return impl_->directoryGpuResourceAtomic.load(std::memory_order_acquire);
}

Microsoft::WRL::ComPtr<ID3D12Resource>
ScarlettTranslatedPageDirectory::ArenaResourceForTesting(uint64_t pageIndex) const noexcept
{
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->heldArenaPages.find(pageIndex);
    if (it == impl_->heldArenaPages.end()) return {};
    return impl_->arenas[it->second.arenaIndex].gpuBuffer;
}

ID3D12Resource* ScarlettTranslatedPageDirectory::FaultResourceForTesting() const noexcept
{
    if (!impl_) {
        return nullptr;
    }
    return impl_->faultResourceAtomic.load(std::memory_order_acquire);
}

} // namespace pc_compat
