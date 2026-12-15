#include "scarlett_page_directory_internal.h"
#include "../scarlett_gpu_written_tracker.h"

namespace pc_compat {

using namespace page_dir_detail;

namespace {

std::mutex g_primaryPageDirMutex;
std::weak_ptr<ScarlettTranslatedPageDirectory> g_primaryPageDir;

struct PendingTitleBufferRegistration {
    Microsoft::WRL::ComPtr<ID3D12Resource> nativeBuffer;
    uint64_t titleBaseAddress = 0ull;
    uint64_t backingBytes = 0ull;
    uint64_t nativeOffset = 0ull;
    bool writable = false;
};

// Leaf lock strictly ordered inside Impl::mutex; buffers startup RegisterTitleBuffer
// calls issued while the page directory is lazily configured before MaterializeLocked().
std::mutex g_pendingTitleBufsMutex;
std::unordered_map<const void*, std::vector<PendingTitleBufferRegistration>> g_pendingTitleBufs;

std::vector<PendingTitleBufferRegistration> TakePendingTitleBuffers(const void* implKey) noexcept
{
    std::vector<PendingTitleBufferRegistration> out;
    std::lock_guard<std::mutex> lock(g_pendingTitleBufsMutex);
    if (const auto it = g_pendingTitleBufs.find(implKey); it != g_pendingTitleBufs.end()) {
        out = std::move(it->second);
        g_pendingTitleBufs.erase(it);
    }
    return out;
}

// Lifetime-safe weak registry table allowing GpuWrittenResourceTracker::MarkWritten
// to resolve unwrapped native D3D12 buffers to their title VA span for XMem GPU-RO
// clipping without holding strong references or nesting locks inside tracker shards.
struct GpuWrittenRegistryBridge {
    static constexpr size_t kMaxRegistries = 8u;
    SRWLOCK lock = SRWLOCK_INIT;
    std::array<std::weak_ptr<ScarlettResourceAddressRegistry>, kMaxRegistries> slots{};

    static GpuWrittenRegistryBridge& Instance() noexcept
    {
        static auto* const s_bridge = new GpuWrittenRegistryBridge();
        return *s_bridge;
    }

    static bool ResolveNativeTitleSpan(
        void* ctx,
        const ID3D12Resource* native,
        UINT64& outTitleBase,
        UINT64& outSpanBytes) noexcept
    {
        outTitleBase = 0ull;
        outSpanBytes = 0ull;
        if (!ctx || !native) {
            return false;
        }
        auto& self = *static_cast<GpuWrittenRegistryBridge*>(ctx);
        std::array<std::shared_ptr<ScarlettResourceAddressRegistry>, kMaxRegistries> pinned{};
        size_t count = 0u;
        AcquireSRWLockShared(&self.lock);
        for (const auto& w : self.slots) {
            if (auto sp = w.lock()) {
                pinned[count++] = std::move(sp);
            }
        }
        ReleaseSRWLockShared(&self.lock);
        for (size_t i = 0u; i < count; ++i) {
            ScarlettResourceAddressRegistry::SpanMetadata meta{};
            // This callback describes ordinary mappings beginning at native byte zero.
            if (pinned[i]->TryPeekUnprojectedBufferMetadata(native, meta) &&
                meta.baseAddress >= 0x10000ull &&
                meta.backingBytes > 0ull) {
                outTitleBase = meta.baseAddress;
                outSpanBytes = meta.backingBytes;
                return true;
            }
        }
        return false;
    }

    void Register(const std::shared_ptr<ScarlettResourceAddressRegistry>& reg) noexcept
    {
        if (!reg) {
            return;
        }
        AcquireSRWLockExclusive(&lock);
        size_t freeIdx = kMaxRegistries;
        bool exists = false;
        for (size_t i = 0u; i < kMaxRegistries; ++i) {
            auto sp = slots[i].lock();
            if (sp.get() == reg.get()) {
                exists = true;
                break;
            }
            if (!sp && freeIdx == kMaxRegistries) {
                freeIdx = i;
            }
        }
        if (!exists) {
            const size_t target = (freeIdx < kMaxRegistries) ? freeIdx : (kMaxRegistries - 1u);
            slots[target] = reg;
        }
        ReleaseSRWLockExclusive(&lock);
        GpuWrittenResourceTracker::Instance().SetNativeTitleSpanResolver(
            &GpuWrittenRegistryBridge::ResolveNativeTitleSpan, this);
    }
};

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
            uint64_t occupied = 0ull;
            for (const auto& s : fastHeapCache) {
                if (s.heap.load(std::memory_order_relaxed) != nullptr) ++occupied;
            }
            if (occupied > fastHeapCachePeakCount) fastHeapCachePeakCount = occupied;
            return;
        }
    }
    fastHeapCacheDropCount.fetch_add(1ull, std::memory_order_relaxed);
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
    if (!directoryShadow.Write(pageIndex, encoded)) {
        return;
    }
    // Adding a previously unmapped page cannot invalidate a fully mapped,
    // pinned recording window, except when that page was cached as a refused hole.
    const bool clearedRefusedHole = (!wasMapped && refusedPages.erase(pageIndex) > 0u);
    if (wasMapped || clearedRefusedHole) {
        ++recordingWindowRevision;
        recordingWindowRevisionAtomic.store(recordingWindowRevision, std::memory_order_release);
    }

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
    (void)directoryShadow.Write(pageIndex, {});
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
    uint64_t nativeOffset,
    uint32_t& outCopyIndex,
    size_t& outBindingIndex,
    bool& outFresh)
{
    outCopyIndex = 0u;
    outBindingIndex = 0u;
    outFresh = false;
    constexpr uint64_t maxTitleEnd = uint64_t{kClampSentinelPage} << kPageShift;
    if (!nativeBuffer || !titleBaseAddress || (titleBaseAddress & 3u) != 0u ||
        titleBaseAddress >= maxTitleEnd || effectiveSpanBytes < kPageBytes ||
        effectiveSpanBytes > maxTitleEnd - titleBaseAddress ||
        nativeOffset > resourceWidthBytes ||
        effectiveSpanBytes > resourceWidthBytes - nativeOffset ||
        (nativeOffset & 3u) != 0u) return false;
    const TitleBufferBinding binding{titleBaseAddress, effectiveSpanBytes, nativeOffset, false};
    const auto existing = copyIndexByNative.find(nativeBuffer);
    if (existing != copyIndexByNative.end()) {
        auto& entry = copies[existing->second - 1u];
        if (entry.kind != CopyKind::TitleBuffer || entry.byteSize != resourceWidthBytes) return false;
        for (size_t i = 0; i < entry.titleBindings.size(); ++i) {
            const auto& old = entry.titleBindings[i];
            if (old.base == binding.base && old.span == binding.span &&
                old.nativeOffset == binding.nativeOffset) {
                outCopyIndex = existing->second;
                outBindingIndex = i;
                return true;
            }
            const uint64_t overlap = (std::max)(old.base, binding.base);
            if (overlap < (std::min)(old.base + old.span, binding.base + binding.span) &&
                old.nativeOffset + (overlap - old.base) !=
                binding.nativeOffset + (overlap - binding.base)) return false;
        }
        entry.titleBindings.push_back(binding);
        outCopyIndex = existing->second;
        outBindingIndex = entry.titleBindings.size() - 1u;
        outFresh = true;
        return true;
    }
    if (copies.size() + pendingArenaAllocations >= config.maxCopies) return false;
    CopyEntry entry{};
    entry.retirementSuccessor = Microsoft::WRL::Make<page_dir_detail::NativeCopySubmissionEpoch>(
        std::make_shared<const uint8_t>(uint8_t{0}));
    if (!entry.retirementSuccessor) return false;
    entry.resource = nativeBuffer;
    entry.titleBindings.push_back(binding);
    entry.byteSize = resourceWidthBytes;
    entry.kind = CopyKind::TitleBuffer;
    const uint32_t copyIndex = static_cast<uint32_t>(copies.size() + 1u);
    const auto [it, inserted] = copyIndexByNative.emplace(nativeBuffer, copyIndex);
    if (!inserted) return false;
    try {
        copies.push_back(std::move(entry));
    } catch (...) {
        copyIndexByNative.erase(it);
        throw;
    }
    copyCountAtomic.store(copyIndex, std::memory_order_release);
    ++activeCopyCount;
    ++titleBufferCopyCount;
    outCopyIndex = copyIndex;
    outFresh = true;
    return true;
}

bool ScarlettTranslatedPageDirectory::Impl::PopulateTitleBufferPagesLocked(
    uint32_t copyIndex, size_t bindingIndex)
{
    if (copyIndex == 0u || copyIndex > copies.size()) return false;
    auto& entry = copies[copyIndex - 1u];
    if (entry.kind != CopyKind::TitleBuffer || bindingIndex >= entry.titleBindings.size()) return false;
    const auto& binding = entry.titleBindings[bindingIndex];
    const uint64_t end = binding.base + binding.span;
    const uint64_t alignedStart = (binding.base + kPageBytes - 1ull) & ~(uint64_t{kPageBytes} - 1ull);
    bool anyMapped = false;
    for (uint64_t at = alignedStart; at <= end && end - at >= kPageBytes; at += kPageBytes) {
        const uint64_t page = at >> kPageShift;
        if (page < minTitlePage || page >= kClampSentinelPage) continue;
        const uint64_t byteOffset = binding.nativeOffset + (at - binding.base);
        if (byteOffset > UINT32_MAX || byteOffset + kPageBytes > entry.byteSize) break;
        const auto old = directoryShadow[page];
        const auto oldCopy = translated_shader_cache::DecodePageDirectoryCopyIndex(old.copyIndexAndFlags);
        if (!oldCopy) {
            // Reserve bookkeeping before publishing the directory entry.
            entry.mappedPages.push_back(page);
            WriteDirectoryEntryLocked(page, copyIndex, static_cast<uint32_t>(byteOffset), !binding.writable);
            anyMapped = true;
        } else if (oldCopy == copyIndex && old.byteOffsetInCopy == byteOffset) {
            if (binding.writable)
                WriteDirectoryEntryLocked(page, copyIndex, old.byteOffsetInCopy, false);
            anyMapped = true;
        }
    }
    return anyMapped;
}

void ScarlettTranslatedPageDirectory::Impl::OpenTitleBindingForWritesLocked(
    uint32_t copyIndex, size_t bindingIndex) noexcept
{
    if (!copyIndex || copyIndex > copies.size()) return;
    auto& entry = copies[copyIndex - 1u];
    if (entry.kind != CopyKind::TitleBuffer || bindingIndex >= entry.titleBindings.size()) return;
    auto& binding = entry.titleBindings[bindingIndex];
    if (binding.writable) return;
    binding.writable = true;
    if (!entry.openForAddressWrites) ++titleBuffersOpenedForWrite;
    entry.openForAddressWrites = true;
    for (uint64_t page : entry.mappedPages) {
        const auto& mapped = directoryShadow[page];
        if (translated_shader_cache::DecodePageDirectoryCopyIndex(mapped.copyIndexAndFlags) == copyIndex &&
            binding.Covers(page << kPageShift, mapped.byteOffsetInCopy, kPageBytes)) {
            WriteDirectoryEntryLocked(page, copyIndex, mapped.byteOffsetInCopy, false);
        }
    }
}

bool ScarlettTranslatedPageDirectory::Impl::OpenMappedTitleBufferForWritesLocked(
    uint64_t titleAddress, uint32_t copyIndex) noexcept
{
    if (!copyIndex || copyIndex > copies.size()) return false;
    auto& entry = copies[copyIndex - 1u];
    const auto& page = directoryShadow[titleAddress >> kPageShift];
    const uint64_t offset = uint64_t{page.byteOffsetInCopy} + (titleAddress & (kPageBytes - 1ull));
    if (entry.kind != CopyKind::TitleBuffer || !entry.resource ||
        translated_shader_cache::DecodePageDirectoryCopyIndex(page.copyIndexAndFlags) != copyIndex) return false;
    size_t candidate = SIZE_MAX;
    for (size_t i = 0; i < entry.titleBindings.size(); ++i) {
        const auto& binding = entry.titleBindings[i];
        if (!binding.Covers(titleAddress, offset, 1u)) continue;
        if (binding.writable) return true;
        // Prefer the narrowest explicit binding instead of broadening an
        // unrelated overlapping range's permissions.
        if (candidate == SIZE_MAX || binding.span < entry.titleBindings[candidate].span)
            candidate = i;
    }
    if (candidate == SIZE_MAX) return false;
    OpenTitleBindingForWritesLocked(copyIndex, candidate);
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
    const BvhBuildOutput& output, ID3D12DescriptorHeap* heap, uint64_t mappedEndPage) noexcept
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
        if (std::none_of(entry.titleBindings.begin(), entry.titleBindings.end(), [&](const auto& binding) {
                return binding.writable && binding.Covers(output.titleAddress, offset, output.headerBytes);
            })) {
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
        if (ticket.keepAlive || completion->second.published) {
            // Pin every Arena page covering the full mapped BVH output extent
            // so eviction cannot punch holes into pages 1..N-1 of a live BVH.
            const uint64_t headerEndPage =
                ((output.titleAddress + uint64_t{output.headerBytes} - 1ull) >> kPageShift) + 1ull;
            const uint64_t pinEndPage = (std::min)(
                uint64_t{kClampSentinelPage},
                (std::max)(headerEndPage, mappedEndPage));
            for (uint64_t p = page; p < pinEndPage; ++p) {
                const auto pIt = heldArenaPages.find(p);
                if (pIt != heldArenaPages.end()) {
                    pIt->second.bvhOutputPinned = true;
                    pIt->second.lastTouchedFrame = currentFrame;
                }
            }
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

static bool ResolveTitleBufferProjection(
    ScarlettResourceAddressRegistry& registry,
    uint64_t titleAddress,
    ScarlettResourceAddressRegistry::ResolvedEntry& resolved,
    uint64_t& effectiveSpan) noexcept
{
    ScarlettResourceAddressRegistry::ResolveOptions opts{};
    opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    opts.includeProxy = false;
    if (!registry.ResolveAny(titleAddress, resolved, opts) ||
        !resolved.native ||
        resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (resolved.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0u ||
        resolved.nativeBaseOffset > resolved.desc.Width ||
        resolved.desc.Width / sizeof(uint32_t) > UINT32_MAX) {
        return false;
    }
    // The registration describes the title extent. The raw UAV still describes
    // the full native buffer, so directory entries carry the added native offset.
    effectiveSpan = (std::min)(resolved.backingBytes, resolved.desc.Width - resolved.nativeBaseOffset);
    return effectiveSpan >= ScarlettTranslatedPageDirectory::kPageBytes &&
        resolved.offset < effectiveSpan &&
        registry.IsNativeBindingCurrent(resolved.native.Get(), resolved.token);
}

bool ScarlettTranslatedPageDirectory::Impl::TryMapTitleBufferPageLocked(uint64_t pageIndex)
{
    if (!resourceRegistry) {
        return false;
    }
    ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    uint64_t effectiveSpan = 0ull;
    if (!ResolveTitleBufferProjection(*resourceRegistry, pageIndex << kPageShift, resolved, effectiveSpan) ||
        resolved.offset > effectiveSpan - kPageBytes) {
        return false;
    }
    const uint64_t nativeOffset = resolved.nativeBaseOffset + resolved.offset;
    if (nativeOffset > UINT32_MAX) {
        return false;
    }
    uint32_t copyIndex = 0u;
    size_t bindingIndex = 0u;
    bool isFresh = false;
    if (!RegisterTitleBufferCopyLocked(
            resolved.native.Get(), resolved.baseAddress, effectiveSpan, resolved.desc.Width,
            resolved.nativeBaseOffset, copyIndex, bindingIndex, isFresh)) return false;
    if (isFresh) (void)PopulateTitleBufferPagesLocked(copyIndex, bindingIndex);
    const auto& mapped = directoryShadow[pageIndex];
    const auto oldCopy = translated_shader_cache::DecodePageDirectoryCopyIndex(mapped.copyIndexAndFlags);
    if (!oldCopy) {
        auto& entry = copies[copyIndex - 1u];
        entry.mappedPages.push_back(pageIndex);
        WriteDirectoryEntryLocked(pageIndex, copyIndex, static_cast<uint32_t>(nativeOffset),
                                  !entry.titleBindings[bindingIndex].writable);
        return true;
    }
    return oldCopy == copyIndex && mapped.byteOffsetInCopy == nativeOffset;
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
    uint64_t effectiveSpan = 0ull;
    if (!ResolveTitleBufferProjection(*resourceRegistry, titleAddress, resolved, effectiveSpan)) {
        return false;
    }
    uint32_t copyIndex = 0u;
    size_t bindingIndex = 0u;
    bool isFresh = false;
    if (!RegisterTitleBufferCopyLocked(
            resolved.native.Get(), resolved.baseAddress, effectiveSpan, resolved.desc.Width,
            resolved.nativeBaseOffset, copyIndex, bindingIndex, isFresh)) return false;
    // Open the resolved binding for writes before populating so even unaligned
    // head/tail buffers mark their full 64 KiB interior pages writable instead
    // of leaving bit-31 read-only entries that silently drop GPU stores.
    OpenTitleBindingForWritesLocked(copyIndex, bindingIndex);
    (void)PopulateTitleBufferPagesLocked(copyIndex, bindingIndex);
    return OpenMappedTitleBufferForWritesLocked(titleAddress, copyIndex);
}

void ScarlettTranslatedPageDirectory::Impl::OpenTitleBuffersInWrittenSpanLocked(
    uint64_t firstPage, uint64_t endPage) noexcept
{
    if (!initialized || !directoryShadow) {
        return;
    }
    const uint64_t clampedEnd = (std::min)(endPage, uint64_t{kClampSentinelPage});
    for (uint64_t page = (std::max)(firstPage, minTitlePage); page < clampedEnd; ++page) {
        const auto& entry = directoryShadow[page];
        if (!translated_shader_cache::IsPageDirectoryEntryReadOnly(entry.copyIndexAndFlags)) {
            continue;
        }
        const uint32_t copyIdx =
            translated_shader_cache::DecodePageDirectoryCopyIndex(entry.copyIndexAndFlags);
        if (copyIdx != 0u && copyIdx <= copies.size() &&
            copies[copyIdx - 1u].kind == CopyKind::TitleBuffer) {
            (void)OpenMappedTitleBufferForWritesLocked(page << kPageShift, copyIdx);
        }
    }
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
    heapFastMissCount.fetch_add(1ull, std::memory_order_relaxed);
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
        const uint64_t xmemCandidate = aliasValid ? alias : pageStart;
        const auto preState = readOnlyPageGuard.QueryPageState(xmemCandidate);
        if (preState.faulted && preState.faultCooldownActive) {
            out.faultCooldown = true;
            return out;
        }
        if (preState.backedOff && !preState.backoffCooldownElapsed) {
            out.attempted = true;
            out.backedOff = true;
            return out;
        }
        if (!preState.armed && remainingRoArmBudget && *remainingRoArmBudget == 0u) {
            return out;
        }
        ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof armedProof{};
        ScarlettReadOnlyPageGuard::XmemArmStatus xmemStatus =
            ScarlettReadOnlyPageGuard::XmemArmStatus::Failed;
        const uint64_t armStart = QpcNow();
        const bool xmemArmed = readOnlyPageGuard.TryArmXmemMappedPage(
            xmemCandidate, armedProof, out.epoch, &xmemStatus);
        const uint64_t xmemArmUs = QpcDeltaUs(armStart, QpcNow());
        if (xmemArmed) {
            if (!preState.armed && remainingRoArmBudget && *remainingRoArmBudget > 0u) {
                --(*remainingRoArmBudget);
            }
            out.attempted = true;
            out.armed = true;
            out.armUs = xmemArmUs;
            out.isXmemMapped = true;
            out.primaryPage = armedProof.primaryPage;
            out.peerPage = armedProof.peerPage;
            out.aliasCount = armedProof.writableAliasCount;
            out.aliasSetHash = armedProof.aliasSetHash;
            out.pfnSlot = armedProof.pfnSlot;
            out.physicalId = armedProof.physicalId;
            out.sectionMapEpoch = armedProof.sectionMapEpoch;
            out.mappingGen = armedProof.observedGlobalMapGen;
            return out;
        }
        if (xmemStatus == ScarlettReadOnlyPageGuard::XmemArmStatus::CooldownOrBackedOff) {
            out.armUs = xmemArmUs;
            out.faultCooldown = true;
            return out;
        }
        if (xmemStatus != ScarlettReadOnlyPageGuard::XmemArmStatus::NotXmemMapped) {
            if (!preState.armed && remainingRoArmBudget && *remainingRoArmBudget > 0u) {
                --(*remainingRoArmBudget);
            }
            out.attempted = true;
            out.armUs = xmemArmUs;
            return out;
        }
        out.primaryPage = pageStart;
        out.peerPage = (aliasValid && alias != pageStart) ? alias : 0ull;
        out.pfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    }

    const uint32_t maskedPfn = out.pfnSlot & ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    const auto guardState = readOnlyPageGuard.QueryPageState(out.primaryPage);
    if (guardState.faulted && guardState.pfnSlot == maskedPfn &&
        guardState.faultCooldownActive) {
        out.faultCooldown = true;
        return out;
    }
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

HRESULT ScarlettTranslatedPageDirectory::Impl::MaterializeLocked() noexcept
try
{
    if (initialized) {
        return S_OK;
    }
    if (shuttingDown || !device) {
        return E_NOT_VALID_STATE;
    }
    if (materializeFailed) {
        return materializeError;
    }
    auto recordFailure = [&](HRESULT failHr) noexcept -> HRESULT {
        const HRESULT outHr = FAILED(failHr) ? failHr : E_FAIL;
        materializeFailed = true;
        materializeError = outHr;
        configuredLazy = false;
        return outHr;
    };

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
        return recordFailure(hr);
    }
    (void)dirGpu->SetName(L"ScarlettSlotMemory_PageDirectoryGpu");

    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    uploadHeap.CreationNodeMask = 1u;
    uploadHeap.VisibleNodeMask = 1u;
    const D3D12_RANGE noRead{0u, 0u};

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
            return recordFailure(hr);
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
            return recordFailure(hr);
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

    auto nativeEpoch = Microsoft::WRL::Make<page_dir_detail::NativeCopySubmissionEpoch>(
        std::make_shared<const uint8_t>(uint8_t{0}));
    if (!nativeEpoch) {
        return recordFailure(E_OUTOFMEMORY);
    }
    pendingNativeDescriptorSlots.reserve(config.maxCopies);
    nativeSubmissionEpoch = std::move(nativeEpoch);

    submissionSyncFailed.store(false, std::memory_order_release);
    AdoptDirectoryGpuBacking(directoryGpuBuffer, std::move(dirGpu), kDirectoryBytes);
    directoryShadow.Activate();
    directoryGpuVa = directoryGpuBuffer->GetGPUVirtualAddress();
    directoryGpuVaAtomic.store(directoryGpuVa, std::memory_order_release);
    directoryGpuResourceAtomic.store(directoryGpuBuffer.Get(), std::memory_order_release);

    faultBuffer = std::move(faultBuf);
    faultReadbackBuffer = std::move(faultReadback);
    faultZeroUploadBuffer = std::move(faultZeroUpload);
    mappedFaultBuffer = mappedFault;
    mappedFaultBufferAtomic.store(mappedFault, std::memory_order_release);
    faultBufferCpuMapped = faultCpuMapped;
    faultGpuVa = faultBuffer->GetGPUVirtualAddress();
    faultGpuVaAtomic.store(faultGpuVa, std::memory_order_release);
    faultResourceAtomic.store(faultBuffer.Get(), std::memory_order_release);
    nextEvictionDrainMs = 0ull;

    dirtyDirectoryChunks.fill(0ull);
    ++recordingWindowRevision;
    recordingWindowRevisionAtomic.store(recordingWindowRevision, std::memory_order_release);
    gpuDirectorySynced = false;
    hasDirtyGpuWorkAtomic.store(false, std::memory_order_release);
    populatedPageCountAtomic.store(0u, std::memory_order_release);
    copyCountAtomic.store(0u, std::memory_order_release);
    currentFrameAtomic.store(UINT64_MAX, std::memory_order_release);
    ClearFastHeapCacheLocked();
    configuredLazy = false;
    initialized = true;
    // Replay startup UAV buffers registered while lazily configured before materialization.
    auto pendingRegs = TakePendingTitleBuffers(this);
    for (const auto& reg : pendingRegs) {
        if (!reg.nativeBuffer) {
            continue;
        }
        const D3D12_RESOURCE_DESC regDesc = reg.nativeBuffer->GetDesc();
        if (regDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            (regDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0u ||
            reg.nativeOffset > regDesc.Width) {
            continue;
        }
        const uint64_t effBytes = (std::min)(reg.backingBytes, regDesc.Width - reg.nativeOffset);
        if (effBytes < kPageBytes || (regDesc.Width / sizeof(uint32_t)) > UINT32_MAX) {
            continue;
        }
        uint32_t copyIndex = 0u;
        size_t bindingIndex = 0u;
        bool isFresh = false;
        if (!RegisterTitleBufferCopyLocked(
                reg.nativeBuffer.Get(), reg.titleBaseAddress, effBytes, regDesc.Width,
                reg.nativeOffset, copyIndex, bindingIndex, isFresh)) {
            continue;
        }
        if (reg.writable) {
            OpenTitleBindingForWritesLocked(copyIndex, bindingIndex);
        }
        static_cast<void>(PopulateTitleBufferPagesLocked(copyIndex, bindingIndex));
    }
    return S_OK;
}
catch (const std::bad_alloc&) {
    materializeFailed = true;
    materializeError = E_OUTOFMEMORY;
    configuredLazy = false;
    return E_OUTOFMEMORY;
}
catch (...) {
    materializeFailed = true;
    materializeError = E_FAIL;
    configuredLazy = false;
    return E_FAIL;
}

HRESULT ScarlettTranslatedPageDirectory::InstallConfig(
    ID3D12Device* device,
    std::shared_ptr<ScarlettResourceAddressRegistry> resourceRegistry,
    std::shared_ptr<ScarlettAddressRangeTable> addressRanges,
    ScarlettWriteWatchJournal* writeWatchJournal,
    const Config& config,
    bool lazy) noexcept
{
    if (!impl_) {
        impl_.reset(new (std::nothrow) Impl());
        if (!impl_) {
            return E_OUTOFMEMORY;
        }
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (m.shuttingDown) return E_NOT_VALID_STATE;
    if (m.initialized || (lazy && m.configuredLazy)) {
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
    m.shuttingDown = false;
    m.inFlightUnlockedOps = 0u;
    m.pendingArenaAllocations = 0u;
    m.device = device;
    GpuWrittenRegistryBridge::Instance().Register(resourceRegistry);
    m.resourceRegistry = std::move(resourceRegistry);
    m.addressRanges = std::move(addressRanges);
    m.writeWatchJournal = writeWatchJournal
        ? writeWatchJournal
        : (config.useSharedWriteWatchJournal ? &ScarlettWriteWatchJournal::SharedInstance() : nullptr);
    m.config = config;
    m.minTitlePage = (std::max)(uint64_t{1ull}, config.minTitleAddress >> kPageShift);
    m.materializeFailed = false;
    m.materializeError = S_OK;
    if (lazy) {
        m.configuredLazy = true;
        return S_OK;
    }
    return m.MaterializeLocked();
}

HRESULT ScarlettTranslatedPageDirectory::ConfigureLazy(
    ID3D12Device* device,
    std::shared_ptr<ScarlettResourceAddressRegistry> resourceRegistry,
    std::shared_ptr<ScarlettAddressRangeTable> addressRanges,
    ScarlettWriteWatchJournal* writeWatchJournal,
    const Config& config) noexcept
{
    return InstallConfig(
        device, std::move(resourceRegistry), std::move(addressRanges), writeWatchJournal, config, true);
}

void ScarlettTranslatedPageDirectory::Shutdown() noexcept
{
    if (!impl_) {
        return;
    }
    Impl& m = *impl_;
    std::vector<PendingTitleBufferRegistration> droppedPending;
    std::unique_lock<std::mutex> lock(m.mutex);
    if (m.shuttingDown) return; // A retiring heap lease may reenter teardown.
    m.runtimeWiringReady.store(false, std::memory_order_release);
    m.shuttingDown = true;
    m.arenaGrowthCv.notify_all();
    m.shutdownCv.wait(lock, [&]() noexcept { return m.inFlightUnlockedOps == 0u; });
    m.initialized = false;
    m.configuredLazy = false;
    m.materializeFailed = false;
    m.materializeError = S_OK;
    droppedPending = TakePendingTitleBuffers(&m);

    // Invalidate all readers before dropping the mutex. A lease may
    // release the last heap reference and call back into the directory.
    // Extract one node at a time so teardown needs no allocation.
    m.ClearFastHeapCacheLocked();
    while (!m.heaps.empty()) {
        auto retired = m.heaps.extract(m.heaps.begin());
        lock.unlock();
        retired.mapped().leaseKeepAlive.Reset();
        lock.lock();
    }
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
    m.trackedPackedSources.clear();
    m.arenaPageOrder.clear();
    m.arenaSweepCursor = 0u;
    m.freeArenaSlots.clear();
    m.freeMirrorSlots.clear();
    m.mirrorByPfn.clear();
    m.copyIndexByNative.clear();
    m.copies.clear();
    m.nativeSubmissionEpoch.Reset();
    m.pendingNativeDescriptorSlots.clear();
    m.refusedPages.clear();
    m.refusedPagesMapGen = 0ull;

    for (Impl::Arena& arena : m.arenas) {
        if (arena.cpuMirror) {
            ::VirtualFree(arena.cpuMirror, 0u, MEM_RELEASE);
            arena.cpuMirror = nullptr;
        }
        // Native allocation accounting follows the resource's lifetime tag.
        arena.gpuBuffer.Reset();
    }
    m.arenas.clear();

    m.mappedFaultBufferAtomic.store(nullptr, std::memory_order_release);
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
    m.directoryShadow.Reset();
    m.directoryGpuVa = 0ull;
    m.directoryGpuVaAtomic.store(0ull, std::memory_order_release);
    m.directoryGpuResourceAtomic.store(nullptr, std::memory_order_release);

    m.dirtyDirectoryChunks.fill(0ull);
    m.populatedPageCount = 0u;
    m.populatedPageCountAtomic.store(0u, std::memory_order_release);
    m.copyCountAtomic.store(0u, std::memory_order_release);
    m.hasDirtyGpuWorkAtomic.store(false, std::memory_order_release);
    m.activeCopyCount = 0u;
    m.titleBufferCopyCount = 0u;
    ++m.recordingWindowRevision;
    m.recordingWindowRevisionAtomic.store(m.recordingWindowRevision, std::memory_order_release);
    AcquireSRWLockExclusive(&m.framePreparedLock);
    m.framePreparedWindows.clear();
    m.framePreparedNativeAddresses.clear();
    m.framePreparedFrame = UINT64_MAX;
    m.framePreparedDirRev = UINT64_MAX;
    m.framePreparedMapGen = UINT64_MAX;
    m.framePreparedPoolGen = UINT64_MAX;
    ReleaseSRWLockExclusive(&m.framePreparedLock);
    m.gpuDirectorySynced = false;
    m.faultPagesMappedTotal = 0u;
    m.frameFaultPagesServiced = 0u;
    m.frameFaultPagesServicedAtomic.store(0u, std::memory_order_release);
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

void ScarlettTranslatedPageDirectory::MarkRuntimeWiringReady() noexcept
{
    if (impl_) {
        impl_->runtimeWiringReady.store(true, std::memory_order_release);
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
    if (impl_->initialized) {
        return impl_->directoryGpuVa != 0ull && impl_->faultGpuVa != 0ull;
    }
    return impl_->configuredLazy && !impl_->materializeFailed && impl_->device != nullptr;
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
    impl_->heapFastMissCount.fetch_add(1ull, std::memory_order_relaxed);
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
    if (!m.initialized && m.configuredLazy) {
        if (FAILED(m.MaterializeLocked())) {
            return {};
        }
    }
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

void ScarlettTranslatedPageDirectory::ClearPrimaryInstanceIf(
    const std::shared_ptr<ScarlettTranslatedPageDirectory>& expected) noexcept
{
    if (!expected) return;
    std::lock_guard<std::mutex> lock(g_primaryPageDirMutex);
    // Compare control blocks while holding the same mutex as publication;
    // do not promote an unrelated directory (or run its destructor here).
    if (!g_primaryPageDir.owner_before(expected) && !expected.owner_before(g_primaryPageDir))
        g_primaryPageDir.reset();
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
    if (m.shuttingDown) {
        return E_NOT_VALID_STATE;
    }
    if (!m.initialized && m.configuredLazy) {
        const HRESULT matHr = m.MaterializeLocked();
        if (FAILED(matHr)) {
            return matHr;
        }
    }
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
    Microsoft::WRL::ComPtr<IUnknown> leaseToRelease;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto it = impl_->heaps.find(visibleHeap);
        if (it == impl_->heaps.end()) {
            return;
        }
        // Move the lease out before erasing so its teardown (bridge pool
        // locks, possible final native heap release) runs below, after the
        // directory mutex is released, while the registration and the
        // fast-cache entry are already removed under the lock.
        leaseToRelease = std::move(it->second.leaseKeepAlive);
        impl_->heaps.erase(it);
        impl_->RemoveFastHeapCacheLocked(visibleHeap);
    }
}

bool ScarlettTranslatedPageDirectory::RegisterTitleBuffer(
    ID3D12Resource* nativeBuffer,
    uint64_t titleBaseAddress,
    uint64_t backingBytes,
    bool writable,
    uint64_t nativeOffset) noexcept
try
{
    if (!impl_) {
        return false;
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!nativeBuffer || titleBaseAddress == 0ull || backingBytes < kPageBytes) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = nativeBuffer->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0u) {
        return false;
    }
    if (nativeOffset > desc.Width) return false;
    const uint64_t effectiveBytes = (std::min)(backingBytes, desc.Width - nativeOffset);
    if (effectiveBytes < kPageBytes || (desc.Width / sizeof(uint32_t)) > UINT32_MAX) return false;
    if (!m.initialized) {
        if (!m.configuredLazy || m.shuttingDown || m.materializeFailed) {
            return false;
        }
        constexpr uint64_t maxTitleEnd = uint64_t{kClampSentinelPage} << kPageShift;
        if ((titleBaseAddress & 3u) != 0u || (nativeOffset & 3u) != 0u ||
            titleBaseAddress >= maxTitleEnd || effectiveBytes > maxTitleEnd - titleBaseAddress) {
            return false;
        }
        std::lock_guard<std::mutex> pLock(g_pendingTitleBufsMutex);
        auto& list = g_pendingTitleBufs[&m];
        for (auto& existing : list) {
            if (existing.nativeBuffer.Get() == nativeBuffer &&
                existing.titleBaseAddress == titleBaseAddress &&
                existing.backingBytes == backingBytes &&
                existing.nativeOffset == nativeOffset) {
                existing.writable = existing.writable || writable;
                return true;
            }
        }
        const size_t maxPending = static_cast<size_t>(m.config.maxCopies) * 4u;
        if (list.size() >= maxPending) {
            return false;
        }
        list.push_back(PendingTitleBufferRegistration{
            nativeBuffer, titleBaseAddress, backingBytes, nativeOffset, writable});
        return true;
    }
    uint32_t copyIndex = 0u;
    size_t bindingIndex = 0u;
    bool isFresh = false;
    if (!m.RegisterTitleBufferCopyLocked(nativeBuffer, titleBaseAddress, effectiveBytes, desc.Width,
            nativeOffset, copyIndex, bindingIndex, isFresh)) return false;
    if (writable) m.OpenTitleBindingForWritesLocked(copyIndex, bindingIndex);
    return m.PopulateTitleBufferPagesLocked(copyIndex, bindingIndex);
}
catch (...) {
    return false;
}

bool ScarlettTranslatedPageDirectory::Impl::InvalidateTitleBufferCopyLocked(ID3D12Resource* nativeBuffer) noexcept
{
    auto& m = *this;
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
    entry.titleBindings.clear();
    // Old consumers can still have the previous page directory on the GPU.
    // Do not overwrite their raw UAV or destroy its resource. Each new epoch
    // is preallocated, and the old node releases its resource on retirement.
    auto oldEpoch = std::move(m.nativeSubmissionEpoch);
    auto nextEpoch = std::move(entry.retirementSuccessor);
    oldEpoch->retiredResource = std::move(entry.resource);
    oldEpoch->next = nextEpoch;
    entry.retiredDescriptorMarker = oldEpoch->marker;
    m.nativeSubmissionEpoch = std::move(nextEpoch);
    oldEpoch.Reset();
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

    m.pendingNativeDescriptorSlots.push_back(copyIndex);
    m.ReapNativeDescriptorRetirementsLocked();
    return true;
}

void ScarlettTranslatedPageDirectory::Impl::ReapNativeDescriptorRetirementsLocked() noexcept
{
    size_t completed = 0u;
    while (completed < pendingNativeDescriptorSlots.size()) {
        const uint32_t index = pendingNativeDescriptorSlots[completed];
        auto& entry = copies[index - 1u];
        if (!entry.retiredDescriptorMarker.expired()) break;
        // No earlier submitted batch can still reach this slot. Indices are
        // not reused; subsequent batches see the updated page directory.
        for (auto& kv : heaps) {
            if (index <= kv.second.publishedCopyCount) WriteNullRawUavLocked(kv.second, index);
        }
        entry.retiredDescriptorMarker.reset();
        ++completed;
    }
    // Arena indices can be reused after retirement. Compact completed entries
    // so the pre-reserved vector remains bounded by the number of copy slots.
    if (completed != 0u) {
        pendingNativeDescriptorSlots.erase(pendingNativeDescriptorSlots.begin(),
            pendingNativeDescriptorSlots.begin() + completed);
    }
}

bool ScarlettTranslatedPageDirectory::UnregisterTitleBuffer(ID3D12Resource* nativeBuffer) noexcept
{
    if (!impl_ || !nativeBuffer) return false;
    std::vector<PendingTitleBufferRegistration> removedPending;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) {
        std::lock_guard<std::mutex> pLock(g_pendingTitleBufsMutex);
        if (const auto it = g_pendingTitleBufs.find(impl_.get()); it != g_pendingTitleBufs.end()) {
            auto& list = it->second;
            bool removedAny = false;
            size_t writeIdx = 0u;
            for (size_t i = 0u; i < list.size(); ++i) {
                if (list[i].nativeBuffer.Get() == nativeBuffer) {
                    removedAny = true;
                    try {
                        removedPending.push_back(std::move(list[i]));
                    } catch (...) {
                    }
                } else {
                    if (writeIdx != i) {
                        list[writeIdx] = std::move(list[i]);
                    }
                    ++writeIdx;
                }
            }
            list.resize(writeIdx);
            if (list.empty()) {
                g_pendingTitleBufs.erase(it);
            }
            return removedAny;
        }
        return false;
    }
    return impl_->InvalidateTitleBufferCopyLocked(nativeBuffer);
}

bool ScarlettTranslatedPageDirectory::UnregisterTitleBufferBinding(
    ID3D12Resource* nativeBuffer, uint64_t titleBaseAddress) noexcept
{
    if (!impl_ || !nativeBuffer || !titleBaseAddress) return false;
    auto& m = *impl_;
    std::vector<PendingTitleBufferRegistration> removedPending;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized) {
        std::lock_guard<std::mutex> pLock(g_pendingTitleBufsMutex);
        if (const auto it = g_pendingTitleBufs.find(&m); it != g_pendingTitleBufs.end()) {
            auto& list = it->second;
            bool removedAny = false;
            size_t writeIdx = 0u;
            for (size_t i = 0u; i < list.size(); ++i) {
                if (list[i].nativeBuffer.Get() == nativeBuffer &&
                    list[i].titleBaseAddress == titleBaseAddress) {
                    removedAny = true;
                    try {
                        removedPending.push_back(std::move(list[i]));
                    } catch (...) {
                    }
                } else {
                    if (writeIdx != i) {
                        list[writeIdx] = std::move(list[i]);
                    }
                    ++writeIdx;
                }
            }
            list.resize(writeIdx);
            if (list.empty()) {
                g_pendingTitleBufs.erase(it);
            }
            return removedAny;
        }
        return false;
    }
    const auto it = m.copyIndexByNative.find(nativeBuffer);
    if (it == m.copyIndexByNative.end()) return false;
    const uint32_t copyIndex = it->second;
    auto& entry = m.copies[copyIndex - 1u];
    if (!std::erase_if(entry.titleBindings, [&](const auto& binding) {
            return binding.base == titleBaseAddress;
        })) return false;
    if (entry.titleBindings.empty()) return m.InvalidateTitleBufferCopyLocked(nativeBuffer);

    // Keep pages covered by surviving bindings, including overlapping aliases
    // with the same native offset. Recompute their per-VA write permission.
    std::erase_if(entry.mappedPages, [&](uint64_t page) {
        const auto mapped = m.directoryShadow[page];
        if (translated_shader_cache::DecodePageDirectoryCopyIndex(mapped.copyIndexAndFlags) != copyIndex)
            return true;
        bool covered = false, writable = false;
        for (const auto& binding : entry.titleBindings) {
            if (binding.Covers(page << kPageShift, mapped.byteOffsetInCopy, kPageBytes)) {
                covered = true;
                writable |= binding.writable;
            }
        }
        if (!covered) m.ClearDirectoryEntryLocked(page);
        else m.WriteDirectoryEntryLocked(page, copyIndex, mapped.byteOffsetInCopy, !writable);
        return !covered;
    });
    entry.openForAddressWrites = std::any_of(entry.titleBindings.begin(), entry.titleBindings.end(),
        [](const auto& binding) { return binding.writable; });
    return true;
}

static bool HasHeldArenaOverlap(const auto& pages, uint64_t begin, uint64_t end) noexcept
{
    if (begin >= end || pages.empty()) return false;
    constexpr auto shift = ScarlettTranslatedPageDirectory::kPageShift;
    const uint64_t first = begin >> shift;
    const uint64_t last = (end - 1ull) >> shift;
    if (last - first >= pages.size()) {
        return std::any_of(pages.begin(), pages.end(), [&](const auto& item) noexcept {
            return item.first >= first && item.first <= last;
        });
    }
    for (uint64_t page = first; page <= last; ++page) {
        if (pages.contains(page)) return true;
    }
    return false;
}

bool ScarlettTranslatedPageDirectory::HasRawArenaOverlap(uint64_t address, uint64_t bytes) const noexcept
{
    if (!impl_ || !bytes) return false;
    if (bytes > UINT64_MAX - address) return true;
    std::lock_guard lock(impl_->mutex);
    return HasHeldArenaOverlap(impl_->heldArenaPages, address, address + bytes);
}

HRESULT ScarlettTranslatedPageDirectory::TryLockRawArenaCopyRanges(
    std::span<const ReadbackPublicationRange> windows, std::unique_lock<std::mutex>& guard) const noexcept
{
    if (!impl_ || windows.empty()) return S_OK;
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || impl_->pendingArenaAllocations) return HRESULT_FROM_WIN32(ERROR_BUSY);
    for (const auto& window : windows) {
        if (HasHeldArenaOverlap(impl_->heldArenaPages, window.begin, window.end)) {
            return E_NOTIMPL;
        }
    }
    guard = std::move(lock);
    return S_OK;
}

bool ScarlettTranslatedPageDirectory::IsWritableTitleBufferRange(
    uint64_t titleAddress, uint64_t byteLength, ID3D12Resource* nativeBuffer,
    uint64_t nativeOffset) const noexcept
{
    return MatchesTitleBufferRange(titleAddress, byteLength, nativeBuffer, nativeOffset, true);
}

bool ScarlettTranslatedPageDirectory::IsReadableTitleBufferRange(
    uint64_t titleAddress, uint64_t byteLength, ID3D12Resource* nativeBuffer,
    uint64_t nativeOffset) const noexcept
{
    return MatchesTitleBufferRange(titleAddress, byteLength, nativeBuffer, nativeOffset, false);
}

bool ScarlettTranslatedPageDirectory::MatchesTitleBufferRange(
    uint64_t titleAddress, uint64_t byteLength, ID3D12Resource* nativeBuffer,
    uint64_t nativeOffset, bool write) const noexcept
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
            (write && translated_shader_cache::IsPageDirectoryEntryReadOnly(page.copyIndexAndFlags))) {
            return false;
        }
        const auto& copy = m.copies[copyIndex - 1u];
        const uint64_t within = titleAddress & (kPageBytes - 1ull);
        const uint64_t chunk = (std::min)(remaining, kPageBytes - within);
        if (copy.kind != Impl::CopyKind::TitleBuffer || copy.resource.Get() != nativeBuffer ||
            (write && !copy.openForAddressWrites) ||
            uint64_t{page.byteOffsetInCopy} + within != nativeOffset ||
            std::none_of(copy.titleBindings.begin(), copy.titleBindings.end(), [&](const auto& binding) {
                return (!write || binding.writable) && binding.Covers(titleAddress, nativeOffset, chunk);
            })) {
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
    s.populatedPageCount = m.populatedPageCount;
    s.arenaPageCount = static_cast<uint32_t>(m.heldArenaPages.size());
    for (const auto& arena : m.arenas) {
        if (arena.gpuBuffer) {
            ++s.arenaCount;
            s.arenaGpuBytes += arena.capacityBytes;
        } else if (!m.copies[arena.copyIndex - 1u].retiredDescriptorMarker.expired()) {
            s.arenaRetiredGpuBytes += arena.capacityBytes;
        }
        s.arenaMirrorReservedBytes += arena.mirrorReservedBytes;
        s.arenaMirrorCommittedBytes += arena.mirrorCommittedBytes;
    }
    s.boundHeapCount = static_cast<uint32_t>(m.heaps.size());
    for (const auto& slot : m.fastHeapCache) {
        if (slot.heap.load(std::memory_order_relaxed) != nullptr) ++s.fastHeapCacheCount;
    }
    s.fastHeapCachePeakCount = static_cast<uint32_t>(m.fastHeapCachePeakCount);
    s.fastHeapCacheDropCount = m.fastHeapCacheDropCount.load(std::memory_order_relaxed);
    s.heapFastMissCount = m.heapFastMissCount.load(std::memory_order_relaxed);
    s.faultsDrained = m.faultsDrained;
    s.faultPagesMapped = m.faultPagesMapped;
    s.faultArenaRefreshes = m.faultArenaRefreshes;
    s.faultRetries = m.faultRetries;
    s.pendingFaultPages = static_cast<uint32_t>(m.faultBacklog.Size());
    s.residentFaultArenaPages = m.faultPagesMappedTotal;
    s.directorySyncs = m.directorySyncs;
    s.directoryChunksUploaded = m.directoryChunksUploaded;
    s.arenaPageUploads = m.arenaPageUploads;
    s.uploadSnapshotDecommittedBytes = m.uploadSnapshotDecommittedBytes.load(std::memory_order_relaxed);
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

ID3D12Resource* ScarlettTranslatedPageDirectory::DirectoryGpuResource() const noexcept
{
    if (!impl_) {
        return nullptr;
    }
    return impl_->directoryGpuResourceAtomic.load(std::memory_order_acquire);
}

ID3D12Resource* ScarlettTranslatedPageDirectory::FaultResource() const noexcept
{
    if (!impl_) {
        return nullptr;
    }
    return impl_->faultResourceAtomic.load(std::memory_order_acquire);
}

} // namespace pc_compat

