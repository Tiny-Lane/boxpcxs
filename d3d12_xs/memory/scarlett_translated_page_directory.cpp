#include "scarlett_page_directory_internal.h"
#include "../scarlett_vram_budget.h"

namespace pc_compat {

using namespace page_dir_detail;

namespace {

std::mutex g_primaryPageDirMutex;
std::weak_ptr<ScarlettTranslatedPageDirectory> g_primaryPageDir;

} // namespace

// ============================================================================
// Address Mapping, Copy Table, Heap Runs & BVH Completion
// ============================================================================

void ScarlettTranslatedPageDirectory::Impl::UpdateFastHeapCacheLocked(
    const HeapBindingState& state) noexcept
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

void ScarlettTranslatedPageDirectory::Impl::RemoveFastHeapCacheLocked(
    ID3D12DescriptorHeap* visibleHeap) noexcept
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

void ScarlettTranslatedPageDirectory::Impl::ClearFastHeapCacheLocked() noexcept
{
    for (auto& slot : fastHeapCache) {
        slot.heap.store(nullptr, std::memory_order_release);
        slot.baseSlot.store(0u, std::memory_order_relaxed);
        slot.slotCount.store(0u, std::memory_order_relaxed);
        slot.publishedCopyCount.store(0u, std::memory_order_relaxed);
    }
}

bool ScarlettTranslatedPageDirectory::Impl::HasPopulatedBackingLocked() const noexcept
{
    return initialized &&
           directoryGpuVa != 0ull &&
           faultGpuVa != 0ull &&
           activeCopyCount > 0u &&
           populatedPageCount > 0u &&
           gpuDirectorySynced;
}

void ScarlettTranslatedPageDirectory::Impl::MarkDirectoryChunkDirtyLocked(
    uint64_t pageIndex) noexcept
{
    const uint64_t byteOffset = pageIndex * sizeof(translated_shader_cache::PageDirectoryEntry);
    const uint32_t chunkIdx = static_cast<uint32_t>(byteOffset / kDirectoryChunkBytes);
    if (chunkIdx < kDirectoryChunkCount) {
        dirtyDirectoryChunks[chunkIdx >> 6u] |= (uint64_t{1} << (chunkIdx & 63u));
        gpuDirectorySynced = false;
        hasDirtyGpuWorkAtomic.store(true, std::memory_order_release);
    }
}

void ScarlettTranslatedPageDirectory::Impl::WriteDirectoryEntryLocked(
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
    // Adding a previously unmapped page cannot invalidate a fully mapped,
    // pinned recording window. Only replacement can do so.
    if (wasMapped) {
        ++recordingWindowRevision;
        recordingWindowRevisionAtomic.store(recordingWindowRevision, std::memory_order_release);
    }
    directoryShadow[pageIndex] = encoded;

    if (!wasMapped && copyIndex1Based != 0u) {
        ++populatedPageCount;
        populatedPageCountAtomic.store(populatedPageCount, std::memory_order_release);
    }
    MarkDirectoryChunkDirtyLocked(pageIndex);
}

void ScarlettTranslatedPageDirectory::Impl::ClearDirectoryEntryLocked(
    uint64_t pageIndex) noexcept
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
    recordingWindowRevisionAtomic.store(recordingWindowRevision, std::memory_order_release);
    directoryShadow[pageIndex] = {};
    if (populatedPageCount > 0u) {
        --populatedPageCount;
        populatedPageCountAtomic.store(populatedPageCount, std::memory_order_release);
    }
    MarkDirectoryChunkDirtyLocked(pageIndex);
}

void ScarlettTranslatedPageDirectory::Impl::WriteNullRawUavLocked(
    const HeapBindingState& heap, uint32_t relativeSlot) const noexcept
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

void ScarlettTranslatedPageDirectory::Impl::WriteCopyRawUavLocked(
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

void ScarlettTranslatedPageDirectory::Impl::SyncHeapDescriptorsLocked(
    HeapBindingState& heap) const noexcept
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

bool ScarlettTranslatedPageDirectory::Impl::RegisterTitleBufferCopyLocked(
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
    if (copies.size() + pendingArenaAllocations >= config.maxCopies) {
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

bool ScarlettTranslatedPageDirectory::Impl::PopulateTitleBufferPagesLocked(
    uint32_t copyIndex, bool readOnly)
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
    for (uint64_t at = alignedStart; at + kPageBytes <= end; at += kPageBytes) {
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

void ScarlettTranslatedPageDirectory::Impl::OpenCopyForWritesLocked(
    uint32_t copyIndex) noexcept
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

bool ScarlettTranslatedPageDirectory::Impl::OpenMappedTitleBufferForWritesLocked(
    uint64_t titleAddress, uint32_t copyIndex) noexcept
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

ScarlettTranslatedPageDirectory::BvhBuildCompletionTicket
ScarlettTranslatedPageDirectory::Impl::GetBvhBuildCompletionLocked(
    BvhOutputCompletion& completion) noexcept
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

bool ScarlettTranslatedPageDirectory::Impl::ObserveBvhBuildCompletionLocked(
    BvhOutputCompletion& completion) noexcept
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

void ScarlettTranslatedPageDirectory::Impl::ForgetBvhBuildCompletionLocked(
    BvhOutputCompletion& completion) noexcept
{
    if (completion.marker) {
        auto& count = completion.published ? completedBvhOutputs : pendingBvhOutputs;
        count.fetch_sub(1u, std::memory_order_release);
        completion = {};
    }
}

ScarlettTranslatedPageDirectory::BvhBuildCompletionTicket
ScarlettTranslatedPageDirectory::Impl::GetSlotMemoryBvhBuildCompletionLocked(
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
        auto completion = arenaBvhCompletions.try_emplace(page).first;
        auto ticket = GetBvhBuildCompletionLocked(completion->second);
        if (ticket.keepAlive) {
            heldIt->second.ownership = ArenaPageOwnership::GpuOutputPinned;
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

bool ScarlettTranslatedPageDirectory::Impl::TryMapTitleBufferPageLocked(uint64_t pageIndex)
{
    if (!resourceRegistry) {
        return false;
    }
    const uint64_t pageStart = pageIndex << kPageShift;
    ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    ScarlettResourceAddressRegistry::ResolveOptions opts{};
    opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    opts.includeProxy = false;
    opts.includeNative = true;
    if (!resourceRegistry->ResolveAny(pageStart, resolved, opts) ||
        !resolved.native ||
        resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (resolved.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0u ||
        resolved.baseAddress > pageStart) {
        return false;
    }
    const uint64_t effectiveSpan = (std::min)(resolved.backingBytes, resolved.desc.Width);
    const uint64_t offsetInBuf = pageStart - resolved.baseAddress;
    if (effectiveSpan < kPageBytes ||
        offsetInBuf > effectiveSpan - kPageBytes ||
        offsetInBuf > UINT32_MAX ||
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

bool ScarlettTranslatedPageDirectory::Impl::OpenTitleBufferAtAddressLocked(uint64_t titleAddress)
{
    if (!initialized || titleAddress < (minTitlePage << kPageShift)) {
        return false;
    }
    const uint64_t firstPage = titleAddress >> kPageShift;
    if (firstPage >= kClampSentinelPage) {
        return false;
    }
    if (heldArenaPages.find(firstPage) != heldArenaPages.end()) {
        return false;
    }
    if (translated_shader_cache::DecodePageDirectoryCopyIndex(
            directoryShadow[firstPage].copyIndexAndFlags) != 0u ||
        TryMapTitleBufferPageLocked(firstPage)) {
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

bool ScarlettTranslatedPageDirectory::Impl::IsNativeTitlePageLocked(uint64_t page) const noexcept
{
    const uint32_t copy = translated_shader_cache::DecodePageDirectoryCopyIndex(
        directoryShadow[page].copyIndexAndFlags);
    return copy != 0u && copy <= copies.size() && copies[copy - 1u].kind == CopyKind::TitleBuffer;
}

translated_shader_cache::TranslatedPageDirectoryBinding
ScarlettTranslatedPageDirectory::Impl::BuildBindingForHeapLocked(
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

translated_shader_cache::TranslatedPageDirectoryBinding
ScarlettTranslatedPageDirectory::Impl::TryBuildFastHeapBindingLockFree(
    ID3D12DescriptorHeap* visibleHeap) const noexcept
{
    const uint64_t dirVa = directoryGpuVaAtomic.load(std::memory_order_acquire);
    const uint64_t faultVa = faultGpuVaAtomic.load(std::memory_order_acquire);
    const uint32_t copiesCount = copyCountAtomic.load(std::memory_order_acquire);
    if (dirVa == 0ull || faultVa == 0ull || !visibleHeap) {
        return {};
    }
    for (const auto& slot : fastHeapCache) {
        if (slot.heap.load(std::memory_order_acquire) == visibleHeap) {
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
                fast.populatedPageCount = populatedPageCountAtomic.load(std::memory_order_relaxed);
                fast.ready = true;
                return fast;
            }
            break;
        }
    }
    return {};
}

// ============================================================================
// Lock-Free Memory Probing, RO-Guard Arming & Packed Source Parsing
// ============================================================================

bool ScarlettTranslatedPageDirectory::Impl::ProbeTitlePageReadableUnlocked(
    uint64_t pageStart) const noexcept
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

bool ScarlettTranslatedPageDirectory::Impl::ReadTitleBytesUnlocked(
    uint64_t titleVa, void* dst, size_t bytes) const noexcept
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

mapped_identity::PackedBvhHeader
ScarlettTranslatedPageDirectory::Impl::ProbePackedSourceUnlocked(uint64_t address) const noexcept
{
    const uint64_t minAddr = minTitlePage << kPageShift;
    const uint64_t maxAddr = uint64_t{kClampSentinelPage} << kPageShift;
    if ((address & (mapped_identity::PackedBvhHeader::kAlignmentBytes - 1u)) != 0u ||
        address < minAddr || address >= maxAddr) {
        return {};
    }
    if (!ProbeTitlePageReadableUnlocked(address & ~(uint64_t{kPageBytes} - 1u))) {
        return {};
    }
    std::array<uint32_t, 2> header{};
    if (!ReadTitleBytesUnlocked(address, header.data(), sizeof(header))) {
        return {};
    }
    return mapped_identity::DecodePackedBvhHeader(header[0], header[1], address, minAddr, maxAddr);
}

RoGuardArmResult ScarlettTranslatedPageDirectory::Impl::TryArmReadOnlyGuardUnlocked(
    ScarlettReadOnlyPageGuard& readOnlyPageGuard,
    uint64_t pageStart,
    uint64_t alias,
    uint32_t* remainingRoArmBudget) const noexcept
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
        out.pfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    }

    const uint32_t maskedPfn = out.pfnSlot & ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    const auto guardState = readOnlyPageGuard.QueryPageState(out.primaryPage);
    if (guardState.backedOff && guardState.pfnSlot == maskedPfn &&
        !guardState.backoffCooldownElapsed) {
        out.attempted = true;
        out.backedOff = true;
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
    out.armUs = QpcDeltaUs(armStart, QpcNow());
    return out;
}

// ============================================================================
// Public Lifecycle, Address Mapping & Diagnostic API
// ============================================================================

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

    m.shuttingDown = false;
    m.inFlightUnlockedOps = 0u;
    m.pendingArenaAllocations = 0u;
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
    m.accountedDirectoryL1Bytes = 0ull;
    if (auto budget = ScarlettVramBudget::GetPrimaryInstance()) {
        budget->RecordInternalL1Alloc(kDirectoryBytes);
        m.accountedDirectoryL1Bytes = kDirectoryBytes;
    }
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
    m.nextEvictionDrainMs = 0ull;

    m.dirtyDirectoryChunks.fill(0ull);
    ++m.recordingWindowRevision;
    m.recordingWindowRevisionAtomic.store(m.recordingWindowRevision, std::memory_order_release);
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
    std::unique_lock<std::mutex> lock(m.mutex);
    m.runtimeWiringReady.store(false, std::memory_order_release);
    m.shuttingDown = true;
    m.shutdownCv.wait(lock, [&]() noexcept { return m.inFlightUnlockedOps == 0u; });
    m.initialized = false;

    m.heaps.clear();
    m.ClearFastHeapCacheLocked();
    m.internalUploadRetain.clear();
    m.transferRecorderPool.Clear();
    m.uploadStagingPool.Clear();
    m.readbackSlabPool.Clear();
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

    const auto budget = ScarlettVramBudget::GetPrimaryInstance();
    for (Impl::Arena& arena : m.arenas) {
        if (arena.cpuMirror) {
            ::VirtualFree(arena.cpuMirror, 0u, MEM_RELEASE);
            arena.cpuMirror = nullptr;
        }
        if (arena.accountedL1Bytes > 0ull) {
            if (budget) {
                budget->RecordInternalL1Free(arena.accountedL1Bytes);
            }
            arena.accountedL1Bytes = 0ull;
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

    if (m.accountedDirectoryL1Bytes > 0ull) {
        if (budget) {
            budget->RecordInternalL1Free(m.accountedDirectoryL1Bytes);
        }
        m.accountedDirectoryL1Bytes = 0ull;
    }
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
    m.recordingWindowRevisionAtomic.store(m.recordingWindowRevision, std::memory_order_release);
    m.gpuDirectorySynced = false;
    m.faultPagesMappedTotal = 0u;
    m.faultBacklog.Clear();
    m.currentFrame = UINT64_MAX;
    m.currentFrameAtomic.store(UINT64_MAX, std::memory_order_release);
    m.nextEvictionDrainMs = 0ull;
    m.titleBuffersOpenedForWrite = 0ull;
    m.pendingBvhOutputs.store(0u, std::memory_order_release);
    m.completedBvhOutputs.store(0u, std::memory_order_release);

    m.writeWatchJournal = nullptr;
    m.addressRanges.reset();
    m.resourceRegistry.reset();
    m.device.Reset();
    m.shuttingDown = false;
}

void ScarlettTranslatedPageDirectory::SetRuntimeWiringReady(bool ready) noexcept
{
    if (impl_) {
        impl_->runtimeWiringReady.store(ready, std::memory_order_release);
    }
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
    std::unique_lock<std::mutex> lock(m.mutex);
    const uint64_t page = titleAddress >> kPageShift;
    if (!m.initialized || page < m.minTitlePage || page >= kClampSentinelPage) {
        return {};
    }
    if (!m.MapPageWithLock(lock, page, false)) {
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

bool ScarlettTranslatedPageDirectory::IsWritableTitleBufferRange(
    uint64_t titleAddress, uint64_t byteLength, ID3D12Resource* nativeBuffer,
    uint64_t nativeOffset) const noexcept
{
    if (!impl_ || !nativeBuffer || !byteLength || titleAddress >= (uint64_t{kClampSentinelPage} << kPageShift) ||
        byteLength > (uint64_t{kClampSentinelPage} << kPageShift) - titleAddress) {
        return false;
    }
    const Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized || titleAddress < (m.minTitlePage << kPageShift)) {
        return false;
    }
    uint64_t remaining = byteLength;
    while (remaining) {
        const auto& page = m.directoryShadow[titleAddress >> kPageShift];
        const auto copyIndex = translated_shader_cache::DecodePageDirectoryCopyIndex(page.copyIndexAndFlags);
        if (!copyIndex || copyIndex > m.copies.size() ||
            translated_shader_cache::IsPageDirectoryEntryReadOnly(page.copyIndexAndFlags)) {
            return false;
        }
        const auto& copy = m.copies[copyIndex - 1u];
        const uint64_t within = titleAddress & (kPageBytes - 1ull);
        const uint64_t chunk = (std::min)(remaining, kPageBytes - within);
        if (copy.kind != Impl::CopyKind::TitleBuffer || copy.resource.Get() != nativeBuffer ||
            !copy.openForAddressWrites || titleAddress < copy.titleBaseAddress ||
            titleAddress - copy.titleBaseAddress != nativeOffset ||
            uint64_t{page.byteOffsetInCopy} + within != nativeOffset ||
            nativeOffset > copy.effectiveSpanBytes || chunk > copy.effectiveSpanBytes - nativeOffset) {
            return false;
        }
        titleAddress += chunk;
        nativeOffset += chunk;
        remaining -= chunk;
    }
    return true;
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
    s.arenaRecordingWindowHits = m.arenaRecordingWindowHits.load(std::memory_order_relaxed);
    s.arenaRecordingWindowPagesAvoided = m.arenaRecordingWindowPagesAvoided.load(std::memory_order_relaxed);
    s.arenaLockFreeWindowHits = m.arenaLockFreeWindowHits.load(std::memory_order_relaxed);
    s.arenaOutOfLockSamples = m.arenaOutOfLockSamples.load(std::memory_order_relaxed);
    s.arenaLockWaitUs = m.arenaLockWaitUs;
    s.arenaIdentityQueryUs = m.arenaIdentityQueryUs;
    s.arenaGuardArmUs = m.arenaGuardArmUs;
    s.arenaReadMergeUs = m.arenaReadMergeUs;
    s.arenaEvictUs = m.arenaEvictUs;
    s.arenaEvictPages = m.arenaEvictPages;
    s.arenaEvictTier3 = m.arenaEvictTier3;
    s.arenaEvictTier4 = m.arenaEvictTier4;
    s.arenaEvictDrains = m.arenaEvictDrains;
    s.arenaSyncRecordUs = m.arenaSyncRecordUs;
    s.arenaReadRetrySuppressed = m.arenaReadRetrySuppressed;
    s.arenaSubmitRefreshPages = m.arenaSubmitRefreshPages;
    s.arenaSubmitRefreshFailures = m.arenaSubmitRefreshFailures;
    s.arenaInvalidIdentitySkips = m.arenaInvalidIdentitySkips;
    s.arenaSubmitRetryExhaustions = m.arenaSubmitRetryExhaustions;
    s.titleBuffersOpenedForWrite = m.titleBuffersOpenedForWrite;
    s.titleBuffersUnregistered = m.titleBuffersUnregistered;
    const auto recMetrics = m.transferRecorderPool.Metrics();
    s.uploadRecorderPoolHits = recMetrics.hits;
    s.uploadRecorderPoolMisses = recMetrics.misses;
    const auto stgMetrics = m.uploadStagingPool.Metrics();
    s.uploadStagingPoolHits = stgMetrics.hits;
    s.uploadStagingPoolMisses = stgMetrics.misses;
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
    if (!impl_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->heldArenaPages.find(pageIndex);
    if (it == impl_->heldArenaPages.end()) {
        return {};
    }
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

