// Out-of-line mirror stores, native-view index, pending-raw history, and GPU resolution helpers.
#include "../scarlett_descriptor_bridge.h"
#include "../scarlett_translated_shader_cache.h"
#include "../scarlett_resource_registry.h"
#include "../memory/scarlett_writable_buffer_use.h"
#include "../memory/scarlett_resource_pool_core.h"
#include "../core/d3d12_xs_internal.h"

namespace pc_compat {

namespace {

inline LONGLONG QpcNowLocal() noexcept
{
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline LONGLONG QpcTicksForTenthMsLocal(LONGLONG tenthsMs) noexcept
{
    static const LONGLONG s_freq = []() noexcept {
        LARGE_INTEGER f{};
        ::QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0LL) ? f.QuadPart : 10000000LL;
    }();
    return (s_freq * tenthsMs) / 10000LL;
}

UINT64 BufferViewFirstElementBytes(DXGI_FORMAT format, UINT structuredStride, bool isRaw) noexcept
{
    if (structuredStride != 0u) return static_cast<UINT64>(structuredStride);
    if (isRaw || format == DXGI_FORMAT_R32_TYPELESS) return 4ull;
    const UINT typed = srv_backing::TypedBufferElementBytes(format);
    return typed != 0u ? static_cast<UINT64>(typed) : 4ull;
}

UINT64 BufferSrvByteLength(const D3D12_SHADER_RESOURCE_VIEW_DESC& srv) noexcept
{
    const auto& buffer = srv.Buffer;
    return UINT64{buffer.NumElements} * BufferViewFirstElementBytes(
        srv.Format, buffer.StructureByteStride, (buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0);
}

struct VisibleViewHeapEntry {
    const ScarlettDescriptorBridge* bridge = nullptr;
    const ScarlettDescriptorBridge::Heap* heap = nullptr;
};

struct VisibleViewHeapRegistry {
    std::mutex mutex;
    std::unordered_map<ID3D12DescriptorHeap*, VisibleViewHeapEntry> entries;
};

VisibleViewHeapRegistry& GetVisibleViewHeapRegistry() noexcept
{
    // Immortal singleton: never destroyed during DLL_PROCESS_DETACH, holds zero COM refs.
    static VisibleViewHeapRegistry* const s_registry = new VisibleViewHeapRegistry();
    return *s_registry;
}

bool ReadMirroredSamplerToken(
    const uint8_t* srcPtr, bool validated, ScarlettDescriptorBridge::SamplerMirrorToken& outTok) noexcept
{
    if (validated) {
        std::memcpy(&outTok, srcPtr, sizeof(outTok));
        return true;
    }
    return descriptor_bridge_detail::SehCopyMemory(&outTok, srcPtr, sizeof(outTok));
}

template <typename SetT, typename ElemT>
bool SmallSetInsert(SetT& s, const ElemT& item)
{
    if (s.large) return s.large->insert(item).second;
    for (uint32_t i = 0u; i < s.smallCount; ++i) {
        if (s.inlineItems[i] == item) return false;
    }
    if (s.smallCount < SetT::kSmallCap) {
        s.inlineItems[s.smallCount++] = item;
        return true;
    }
    using LargeSet = typename decltype(s.large)::element_type;
    auto set = std::make_unique<LargeSet>();
    set->reserve(SetT::kSmallCap * 2u);
    for (uint32_t i = 0u; i < s.smallCount; ++i) set->insert(s.inlineItems[i]);
    const bool inserted = set->insert(item).second;
    s.large = std::move(set);
    s.smallCount = 0u;
    return inserted;
}

template <typename SetT, typename ElemT>
bool SmallSetErase(SetT& s, const ElemT& item) noexcept
{
    if (s.large) return s.large->erase(item) != 0u;
    for (uint32_t i = 0u; i < s.smallCount; ++i) {
        if (s.inlineItems[i] == item) {
            s.inlineItems[i] = s.inlineItems[--s.smallCount];
            return true;
        }
    }
    return false;
}

template <typename SetT, typename ElemT>
size_t SmallSetCopyBatch(const SetT& s, ElemT* out, size_t maxOut, bool& outMore) noexcept
{
    size_t copied = 0u;
    if (s.large) {
        for (const ElemT& v : *s.large) {
            if (copied >= maxOut) {
                outMore = true;
                break;
            }
            out[copied++] = v;
        }
        return copied;
    }
    const size_t n = static_cast<size_t>(s.smallCount);
    copied = (std::min)(n, maxOut);
    for (size_t i = 0u; i < copied; ++i) out[i] = s.inlineItems[i];
    if (n > copied) outMore = true;
    return copied;
}

template <typename RecordT, typename OnResFn, typename OnLazyFn>
void VisitMirrorRecordIndexKeys(const RecordT& rec, OnResFn&& onRes, OnLazyFn&& onLazy)
{
    const ID3D12Resource* const res = rec.resource.Get();
    const ID3D12Resource* const ctr = rec.counter.Get();
    const ID3D12Resource* const shadowSrc = rec.uavShadow.sourceNativeResource.Get();
    onRes(res);
    if (ctr && ctr != res) onRes(ctr);
    if (shadowSrc && shadowSrc != res && shadowSrc != ctr) onRes(shadowSrc);
    const ScarlettResourceLazyHandle* const lazy = rec.lazyHandle.get();
    const ScarlettResourceLazyHandle* const ctrLazy = rec.counterLazyHandle.get();
    onLazy(lazy);
    if (ctrLazy && ctrLazy != lazy) onLazy(ctrLazy);
}

bool DecodeMirrorRecordSlot(
    uint32_t recordId, uint32_t expectedGen, uint32_t shardCount, uint32_t shardCap,
    uint32_t& outShard, uint32_t& outSlot) noexcept
{
    if (recordId == 0u || expectedGen == 0u) return false;
    const uint32_t raw = recordId - 1u;
    outShard = raw & (shardCount - 1u);
    outSlot = raw >> 6u;
    return outSlot < shardCap;
}

template <typename SlotT, size_t MaxChunks>
SlotT* ResolvePendingChunk(
    const std::array<std::atomic<SlotT*>, MaxChunks>& chunks,
    uint32_t contentId, uint32_t gen, size_t idx, size_t chunkShift) noexcept
{
    if (contentId == 0u || gen == 0u) return nullptr;
    const size_t chunkIdx = idx >> chunkShift;
    return chunkIdx < MaxChunks ? chunks[chunkIdx].load(std::memory_order_acquire) : nullptr;
}

template <typename T>
T* EnsureAtomicArray(std::atomic<T*>& slot, std::mutex& mtx, size_t count) noexcept
{
    if (T* existing = slot.load(std::memory_order_acquire)) return existing;
    std::lock_guard<std::mutex> lock(mtx);
    if (T* existing = slot.load(std::memory_order_relaxed)) return existing;
    T* created = new (std::nothrow) T[count]{};
    if (created) slot.store(created, std::memory_order_release);
    return created;
}

template <typename KeyT, typename DescT, typename NormFn>
void PopulateMirrorViewKeyDesc(KeyT& key, const DescT* desc, DescT& normOut, NormFn&& normFn) noexcept
{
    if (!desc) return;
    normOut = normFn(*desc);
    key.descLen = static_cast<uint32_t>(sizeof(normOut));
    std::memcpy(key.descBytes.data(), &normOut, sizeof(normOut));
}

template <typename InternRes>
bool PublishInternedMirrorToken(
    uint32_t kindAndGen, UINT encodedStride, const InternRes& res,
    ScarlettDescriptorBridge::CpuMirrorToken& outToken) noexcept
{
    if (!res.ok) return false;
    outToken.magic = ScarlettDescriptorBridge::kCpuMirrorTokenMagic;
    outToken.kindAndGen = kindAndGen;
    outToken.view.recordId = res.recordId;
    outToken.view.encodedStride = encodedStride;
    outToken.view.contentHash = res.contentHash;
    outToken.view.reserved = 0ull;
    return true;
}

D3D12_SHADER_RESOURCE_VIEW_DESC BuildRawSrvDescFromUavShadow(
    const ScarlettDescriptorBridge::UavShadowEntry& sh) noexcept
{
    D3D12_SHADER_RESOURCE_VIEW_DESC srcDesc{};
    srcDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    srcDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srcDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    const UINT64 startDword = sh.srcByteOffset / 4ull;
    const UINT64 endByte = (sh.srcByteOffset <= (UINT64_MAX - sh.copyByteSize))
        ? (sh.srcByteOffset + sh.copyByteSize) : UINT64_MAX;
    const UINT64 endDword = (endByte <= (UINT64_MAX - 3ull))
        ? ((endByte + 3ull) / 4ull) : (UINT64_MAX / 4ull);
    const UINT64 numDwords = (endDword > startDword) ? (endDword - startDword) : 1ull;
    srcDesc.Buffer.FirstElement = startDword;
    srcDesc.Buffer.NumElements = static_cast<UINT>(
        (std::min<UINT64>)(numDwords, static_cast<UINT64>(UINT_MAX)));
    srcDesc.Buffer.StructureByteStride = 0u;
    srcDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    return srcDesc;
}

template <typename HeapPtr>
HeapPtr FindVisibleViewHeap(const std::vector<HeapPtr>& heaps, ID3D12DescriptorHeap* visibleHeap) noexcept
{
    for (HeapPtr heap : heaps) {
        if (heap && heap->NativeVisibleHeap() == visibleHeap) return heap;
    }
    return nullptr;
}

template <typename FnAtom, typename LockT, typename DescT>
bool TryInvokeDeferredTexMat(
    const FnAtom& fnAtom, LockT& lock, void* const& ctxRef,
    const DescT& desc, bool allowCreate,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outRes, D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc,
    HRESULT* outHr = nullptr) noexcept
{
    using FnType = decltype(fnAtom.load(std::memory_order_relaxed));
    FnType fn = nullptr;
    void* ctx = nullptr;
    if (fnAtom.load(std::memory_order_acquire) != nullptr) {
        std::shared_lock texLock(lock);
        fn = fnAtom.load(std::memory_order_relaxed);
        ctx = ctxRef;
    }
    if (!fn) {
        if (outHr) *outHr = E_NOTIMPL;
        outRes.Reset();
        return false;
    }
    const HRESULT hr = fn(ctx, desc, allowCreate, outRes, outSrvDesc);
    if (outHr) *outHr = hr;
    if (FAILED(hr) || !outRes) {
        outRes.Reset();
        return false;
    }
    return true;
}

} // namespace

// --- SamplerMirrorStore and direct mirrored sampler sync ---

bool ScarlettDescriptorBridge::SamplerMirrorStore::Intern(const D3D12_SAMPLER_DESC& desc, SamplerMirrorToken& outTok) noexcept
{
    outTok = {};
    Key key{};
    key.desc = desc;
    // Normalize -0.0f to +0.0f so identical samplers deduplicate reliably.
    if (key.desc.MipLODBias == 0.0f) key.desc.MipLODBias = 0.0f;
    if (key.desc.MinLOD == 0.0f) key.desc.MinLOD = 0.0f;
    if (key.desc.MaxLOD == 0.0f) key.desc.MaxLOD = 0.0f;
    for (float& c : key.desc.BorderColor) {
        if (c == 0.0f) c = 0.0f;
    }
    const uint32_t h32 = HashKey32(key);
    std::unique_lock lock(lock_);
    uint32_t id = 0u;
    if (const auto it = map_.find(key); it != map_.end()) {
        id = it->second;
    } else {
        try {
            id = static_cast<uint32_t>(entries_.size()) + 1u;
            entries_.push_back(key.desc);
            map_.emplace(key, id);
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    outTok.magic = kSamplerMirrorTokenMagic;
    outTok.generation = 1u;
    outTok.recordId = id;
    outTok.hash32 = h32;
    return true;
}

bool ScarlettDescriptorBridge::SamplerMirrorStore::Lookup(const SamplerMirrorToken& tok, D3D12_SAMPLER_DESC& outDesc) const noexcept
{
    if (tok.magic != kSamplerMirrorTokenMagic || tok.generation != 1u || tok.recordId == 0u) return false;
    std::shared_lock lock(lock_);
    const size_t idx = static_cast<size_t>(tok.recordId - 1u);
    if (idx >= entries_.size()) return false;
    outDesc = entries_[idx];
    return true;
}

uint32_t ScarlettDescriptorBridge::SamplerMirrorStore::HashKey32(const Key& key) noexcept
{
    const auto* bytes = reinterpret_cast<const uint8_t*>(&key.desc);
    uint64_t h = 0x534D50549E3779B9ull;
    for (size_t i = 0u; i < sizeof(D3D12_SAMPLER_DESC); ++i) {
        h = (h ^ bytes[i]) * 0x100000001B3ull;
    }
    const uint32_t v = static_cast<uint32_t>(h ^ (h >> 32u));
    return v != 0u ? v : 1u;
}

UINT ScarlettDescriptorBridge::SyncDirectMirroredSamplerRange(
    Heap& heap, UINT startSlot, UINT count, bool* outComplete, bool includeStaging) const noexcept
{
    if (outComplete) *outComplete = false;
    if (count == 0u || heap.type_ != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ||
        (!includeStaging && !heap.visible_) || !heap.mirrorXboxCpu_) {
        return 0u;
    }
    const UINT directSlots = heap.DirectVisibleCount();
    const UINT availableSlots = includeStaging ? heap.LogicalCount() : directSlots;
    const UINT slotStride = heap.cpuRanges_[0].increment;
    const UINT64 baseAddr = heap.cpuRanges_[0].base;
    if (startSlot >= availableSlots || slotStride < sizeof(SamplerMirrorToken) || baseAddr == 0ull) return 0u;
    const UINT endSlot = startSlot + (std::min)(count, availableSlots - startSlot);
    std::atomic<uint64_t>* const sigs = heap.EnsureLastSyncedTokenSigs();
    const UINT sigCount = sigs ? heap.lastSyncedTokenSigCount_ : 0u;
    const uint8_t* const basePtr = reinterpret_cast<const uint8_t*>(static_cast<SIZE_T>(baseAddr));
    // A watched read needs to report an inaccessible token so the caller
    // can recover after the kernel has already consumed its dirty bit.
    const bool validated = heap.mirrorRangeValidated_ && !outComplete;
    const bool fullValidatedScan = !includeStaging && validated && startSlot == 0u && endSlot == directSlots;
    uint64_t scanH0 = 0ull;
    uint64_t scanH1 = 0ull;
    if (fullValidatedScan) {
        const SIZE_T totalBytes = SIZE_T{directSlots} * SIZE_T{slotStride};
        const SIZE_T fullWords = totalBytes / sizeof(uint64_t);
        uint64_t a0 = 0x243F6A8885A308D3ull ^ uint64_t{directSlots};
        uint64_t a1 = 0x13198A2E03707344ull ^ uint64_t{slotStride};
        uint64_t a2 = 0xA4093822299F31D0ull;
        uint64_t a3 = 0x082EFA98EC4E6C89ull;
        SIZE_T w = 0u;
        for (; w + 4u <= fullWords; w += 4u) {
            uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
            std::memcpy(&w0, basePtr + (w + 0u) * 8u, 8u);
            std::memcpy(&w1, basePtr + (w + 1u) * 8u, 8u);
            std::memcpy(&w2, basePtr + (w + 2u) * 8u, 8u);
            std::memcpy(&w3, basePtr + (w + 3u) * 8u, 8u);
            a0 = std::rotl(a0 ^ w0, 17) * 0x9E3779B185EBCA87ull;
            a1 = std::rotl(a1 + w1, 23) * 0xC2B2AE3D27D4EB4Full;
            a2 = std::rotl(a2 ^ w2, 31) * 0x165667B19E3779F9ull;
            a3 = std::rotl(a3 + w3, 25) * 0x85EBCA77C2B2AE63ull;
        }
        for (; w < fullWords; ++w) {
            uint64_t v = 0ull;
            std::memcpy(&v, basePtr + w * 8u, 8u);
            a0 = std::rotl(a0 ^ v, 19) * 0x9E3779B185EBCA87ull;
        }
        const SIZE_T remBytes = totalBytes - fullWords * sizeof(uint64_t);
        if (remBytes != 0u) {
            uint64_t tail = 0ull;
            std::memcpy(&tail, basePtr + fullWords * sizeof(uint64_t), remBytes);
            a1 = std::rotl(a1 ^ tail, 29) * 0xC2B2AE3D27D4EB4Full;
        }
        scanH0 = SplitMix64(a0 ^ a2);
        scanH1 = SplitMix64(a1 ^ a3);
        if (scanH0 == 0ull) scanH0 = 1ull;
        if (scanH1 == 0ull) scanH1 = 1ull;
        if (heap.samplerMirrorHash0_.load(std::memory_order_acquire) == scanH0 &&
            heap.samplerMirrorHash1_.load(std::memory_order_acquire) == scanH1 &&
            heap.samplerMirrorHashSlots_.load(std::memory_order_acquire) == directSlots) {
            return 0u;
        }
    }
    const auto writeSlot = [&](UINT slot, const D3D12_SAMPLER_DESC& desc, uint8_t initState, uint64_t sig) noexcept {
        const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
        device_->CreateSampler(&desc, dstStaging);
        if (slot < directSlots) {
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))};
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        }
        heap.initialized_[slot].store(initState, std::memory_order_release);
        heap.StoreLastSyncedTokenSig(slot, sig);
    };
    UINT synced = 0u;
    bool allClean = true;
    for (UINT slot = startSlot; slot < endSlot; ++slot) {
        SamplerMirrorToken tok{};
        const uint8_t* const srcPtr = basePtr + SIZE_T{slot} * slotStride;
        if (!ReadMirroredSamplerToken(srcPtr, validated, tok)) {
            allClean = false;
            break;
        }
        const uint64_t prevSig = (sigs && slot < sigCount) ? sigs[slot].load(std::memory_order_acquire) : 0ull;
        if (tok.magic != kSamplerMirrorTokenMagic) {
            if (prevSig != 0ull) {
                std::lock_guard<std::mutex> syncLock(samplerSyncMutex_);
                if (!sigs || slot >= sigCount || sigs[slot].load(std::memory_order_acquire) != 0ull) {
                    // Re-verify alias under samplerSyncMutex_ in case CreateSampler just wrote a token.
                    SamplerMirrorToken curTok{};
                    if (!ReadMirroredSamplerToken(srcPtr, validated, curTok) ||
                        curTok.magic == kSamplerMirrorTokenMagic) {
                        allClean = false;
                        continue;
                    }
                    writeSlot(slot, DefaultSampler(), Heap::kSlotStateUninitialized, 0ull);
                    ++synced;
                }
            }
            continue;
        }
        const uint64_t sig = ComputeSamplerMirrorTokenSig(tok);
        if (sig == prevSig) continue;
        D3D12_SAMPLER_DESC samplerDesc{};
        if (!samplerMirrorStore_.Lookup(tok, samplerDesc)) {
            allClean = false;
            continue;
        }
        std::lock_guard<std::mutex> syncLock(samplerSyncMutex_);
        if (sigs && slot < sigCount && sigs[slot].load(std::memory_order_acquire) == sig) continue;
        // Re-verify alias under samplerSyncMutex_ so ClearInitialized cannot be resurrected.
        SamplerMirrorToken curTok{};
        if (!ReadMirroredSamplerToken(srcPtr, validated, curTok) ||
            curTok.magic != kSamplerMirrorTokenMagic || ComputeSamplerMirrorTokenSig(curTok) != sig) {
            allClean = false;
            continue;
        }
        writeSlot(slot, samplerDesc, Heap::kSlotStateNative, sig);
        ++synced;
    }
    if (fullValidatedScan) {
        if (synced == 0u && allClean) {
            std::lock_guard<std::mutex> syncLock(samplerSyncMutex_);
            heap.samplerMirrorHash1_.store(scanH1, std::memory_order_release);
            heap.samplerMirrorHashSlots_.store(directSlots, std::memory_order_release);
            heap.samplerMirrorHash0_.store(scanH0, std::memory_order_release);
        } else if (synced > 0u) {
            heap.samplerMirrorHash0_.store(0ull, std::memory_order_release);
        }
    }
    if (outComplete) *outComplete = allClean;
    return synced;
}

// --- MirrorViewKey hashing and CpuMirrorRecordStore ---

uint64_t ScarlettDescriptorBridge::HashMirrorViewKey(const MirrorViewKey& key) noexcept
{
    uint64_t h = 0xCBF29CE484222325ull;
    auto mix = [&](uint64_t v) noexcept { h = (h ^ v) * 0x100000001B3ull; };
    mix(static_cast<uint64_t>(key.kind) | (key.useDefaultDesc ? 0x100ull : 0ull) |
        (static_cast<uint64_t>(key.descLen) << 16u) | (uint64_t{key.eagerEncodedStride} << 32u));
    mix(static_cast<uint64_t>(key.primaryPtr));
    mix(static_cast<uint64_t>(key.counterPtr));
    if (key.projection.token) mix(key.projection.token);
    if (key.projection.titleVa) mix(key.projection.titleVa);
    if (key.projection.counterToken) mix(key.projection.counterToken);
    if (key.shadowCopyBytes) {
        mix(key.shadowSrcOffset);
        mix(key.shadowCopyBytes);
    }
    if (key.umaBackingRange.first) {
        mix(key.umaBackingRange.first);
        mix(key.umaBackingRange.second);
        mix(reinterpret_cast<uintptr_t>(key.sparsePiece));
    }
    const uint32_t fullWords = key.descLen / 8u;
    for (uint32_t i = 0u; i < fullWords; ++i) {
        uint64_t w = 0ull;
        std::memcpy(&w, key.descBytes.data() + size_t{i} * 8u, sizeof(w));
        mix(w);
    }
    const uint32_t tailStart = fullWords * 8u;
    if (tailStart < key.descLen) {
        uint64_t tail = 0ull;
        std::memcpy(&tail, key.descBytes.data() + tailStart, key.descLen - tailStart);
        mix(tail);
    }
    return SplitMix64(h);
}

uint64_t ScarlettDescriptorBridge::ComputeCbvStateSig(const CpuMirrorToken& tok,
                                   const D3D12_CONSTANT_BUFFER_VIEW_DESC& cbvDesc) noexcept
{
    const uint64_t baseSig = ComputeCpuMirrorTokenSig(tok);
    if (cbvDesc.BufferLocation == tok.cbv.gpuVa && cbvDesc.SizeInBytes == tok.cbv.alignedSize) return baseSig;
    const uint64_t vaMix = SplitMix64(cbvDesc.BufferLocation ^ (uint64_t{cbvDesc.SizeInBytes} << 32u));
    uint64_t vaTag23 = (vaMix >> 41u) & ((uint64_t{1} << 23u) - 1ull);
    if (vaTag23 == 0ull) vaTag23 = 1ull;
    uint64_t stateSig = (baseSig & kCbvBaseSigMask) | (vaTag23 << 40u);
    if (stateSig == 0ull || stateSig == baseSig ||
        stateSig == ComputeFailedTokenSig(baseSig) || stateSig == ComputeEvictedTokenSig(baseSig)) {
        stateSig ^= (uint64_t{1} << 40u);
    }
    return stateSig;
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::SmallSlotSet::RehashLarge(size_t newCap)
{
    std::vector<uint32_t> next(newCap, kEmptySlot);
    const size_t mask = newCap - 1u;
    uint32_t live = 0u;
    for (const uint32_t v : largeTable) {
        if (v == kEmptySlot || v == kTombstoneSlot) continue;
        size_t idx = static_cast<size_t>(HashSlot(v)) & mask;
        while (next[idx] != kEmptySlot) {
            idx = (idx + 1u) & mask;
        }
        next[idx] = v;
        ++live;
    }
    largeTable.swap(next);
    largeLive = live;
    largeTombstones = 0u;
    scanHint = 0u;
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::SmallSlotSet::Insert(uint32_t slot)
{
    if (slot >= kTombstoneSlot) return;
    if (largeTable.empty()) {
        for (uint32_t i = 0u; i < smallCount; ++i) {
            if (inlineItems[i] == slot) return;
        }
        if (smallCount < kSmallCap) {
            inlineItems[smallCount++] = slot;
            return;
        }
        constexpr size_t kInitCap = 32u;
        std::vector<uint32_t> tbl(kInitCap, kEmptySlot);
        const size_t mask = kInitCap - 1u;
        auto putFresh = [&](uint32_t v) noexcept {
            size_t idx = static_cast<size_t>(HashSlot(v)) & mask;
            while (tbl[idx] != kEmptySlot) {
                idx = (idx + 1u) & mask;
            }
            tbl[idx] = v;
        };
        for (uint32_t i = 0u; i < smallCount; ++i) putFresh(inlineItems[i]);
        putFresh(slot);
        largeTable.swap(tbl);
        largeLive = smallCount + 1u;
        largeTombstones = 0u;
        smallCount = 0u;
        scanHint = 0u;
        return;
    }
    if ((static_cast<size_t>(largeLive) + static_cast<size_t>(largeTombstones) + 1u) * 10u >=
        largeTable.size() * 7u) {
        const size_t nextCap = (static_cast<size_t>(largeLive) * 2u >= largeTable.size())
            ? (largeTable.size() * 2u)
            : largeTable.size();
        RehashLarge(nextCap);
    }
    const size_t cap = largeTable.size();
    const size_t mask = cap - 1u;
    size_t idx = static_cast<size_t>(HashSlot(slot)) & mask;
    size_t firstTomb = cap;
    for (size_t step = 0u; step < cap; ++step) {
        const uint32_t cur = largeTable[idx];
        if (cur == slot) return;
        if (cur == kEmptySlot) {
            const size_t target = (firstTomb < cap) ? firstTomb : idx;
            if (firstTomb < cap) --largeTombstones;
            largeTable[target] = slot;
            ++largeLive;
            if (target < scanHint) scanHint = static_cast<uint32_t>(target);
            return;
        }
        if (cur == kTombstoneSlot && firstTomb == cap) {
            firstTomb = idx;
        }
        idx = (idx + 1u) & mask;
    }
    if (firstTomb < cap) {
        --largeTombstones;
        largeTable[firstTomb] = slot;
        ++largeLive;
        if (firstTomb < scanHint) scanHint = static_cast<uint32_t>(firstTomb);
    }
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::SmallSlotSet::Erase(uint32_t slot) noexcept
{
    if (slot >= kTombstoneSlot) return;
    if (largeTable.empty()) {
        for (uint32_t i = 0u; i < smallCount; ++i) {
            if (inlineItems[i] == slot) {
                inlineItems[i] = inlineItems[--smallCount];
                return;
            }
        }
        return;
    }
    const size_t cap = largeTable.size();
    const size_t mask = cap - 1u;
    size_t idx = static_cast<size_t>(HashSlot(slot)) & mask;
    for (size_t step = 0u; step < cap; ++step) {
        const uint32_t cur = largeTable[idx];
        if (cur == kEmptySlot) return;
        if (cur == slot) {
            largeTable[idx] = kTombstoneSlot;
            --largeLive;
            ++largeTombstones;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

size_t ScarlettDescriptorBridge::CpuMirrorRecordStore::SmallSlotSet::CopyBatch(uint32_t* out, size_t maxOut, bool& outMore) const noexcept
{
    if (maxOut == 0u) {
        if (!Empty()) outMore = true;
        return 0u;
    }
    if (largeTable.empty()) {
        const size_t count = (std::min)(static_cast<size_t>(smallCount), maxOut);
        for (size_t i = 0u; i < count; ++i) out[i] = inlineItems[i];
        if (smallCount > count) outMore = true;
        return count;
    }
    const size_t cap = largeTable.size();
    size_t i = scanHint;
    while (i < cap && (largeTable[i] == kEmptySlot || largeTable[i] == kTombstoneSlot)) {
        ++i;
    }
    scanHint = static_cast<uint32_t>(i);
    size_t count = 0u;
    for (; i < cap; ++i) {
        const uint32_t v = largeTable[i];
        if (v == kEmptySlot || v == kTombstoneSlot) continue;
        if (count < maxOut) {
            out[count++] = v;
        } else {
            outMore = true;
            break;
        }
    }
    return count;
}

uint32_t ScarlettDescriptorBridge::CpuMirrorRecordStore::FindDedupLocked(
    const Shard& shard, const MirrorViewKey& key, uint64_t hash) noexcept
{
    const size_t cap = shard.dedupTable.size();
    if (cap == 0u) return kNoFreeSlot;
    const size_t mask = cap - 1u;
    size_t idx = static_cast<size_t>(hash >> 6u) & mask;
    for (size_t step = 0u; step < cap; ++step) {
        const DedupBucket& b = shard.dedupTable[idx];
        if (b.localSlot == kNoFreeSlot) return kNoFreeSlot;
        if (b.localSlot != kDedupTombstone && b.hash == hash &&
            b.localSlot < shard.slots.size() &&
            shard.slots[b.localSlot].record &&
            shard.slots[b.localSlot].key == key) {
            return b.localSlot;
        }
        idx = (idx + 1u) & mask;
    }
    return kNoFreeSlot;
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::RehashDedupLocked(Shard& shard, size_t newCap)
{
    std::vector<DedupBucket> next(newCap);
    const size_t mask = newCap - 1u;
    uint32_t live = 0u;
    for (const DedupBucket& b : shard.dedupTable) {
        if (b.localSlot == kNoFreeSlot || b.localSlot == kDedupTombstone) continue;
        size_t idx = static_cast<size_t>(b.hash >> 6u) & mask;
        while (next[idx].localSlot != kNoFreeSlot) {
            idx = (idx + 1u) & mask;
        }
        next[idx] = b;
        ++live;
    }
    shard.dedupTable.swap(next);
    shard.dedupLive = live;
    shard.dedupTombstones = 0u;
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::InsertDedupLocked(
    Shard& shard, uint64_t hash, uint32_t localSlot)
{
    if (shard.dedupTable.empty()) {
        RehashDedupLocked(shard, 64u);
    } else if ((static_cast<size_t>(shard.dedupLive) + static_cast<size_t>(shard.dedupTombstones) + 1u) * 4u >=
               shard.dedupTable.size() * 3u) {
        const size_t nextCap = (static_cast<size_t>(shard.dedupLive) * 2u >= shard.dedupTable.size())
            ? (shard.dedupTable.size() * 2u)
            : shard.dedupTable.size();
        RehashDedupLocked(shard, nextCap);
    }
    const size_t cap = shard.dedupTable.size();
    const size_t mask = cap - 1u;
    size_t idx = static_cast<size_t>(hash >> 6u) & mask;
    for (size_t step = 0u; step < cap; ++step) {
        DedupBucket& b = shard.dedupTable[idx];
        if (b.localSlot == kNoFreeSlot || b.localSlot == kDedupTombstone) {
            if (b.localSlot == kDedupTombstone) --shard.dedupTombstones;
            b.hash = hash;
            b.localSlot = localSlot;
            ++shard.dedupLive;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::EraseDedupLocked(
    Shard& shard, uint32_t targetSlot, uint64_t hash) noexcept
{
    const size_t cap = shard.dedupTable.size();
    if (cap == 0u) return;
    const size_t mask = cap - 1u;
    size_t idx = static_cast<size_t>(hash >> 6u) & mask;
    for (size_t step = 0u; step < cap; ++step) {
        DedupBucket& b = shard.dedupTable[idx];
        if (b.localSlot == kNoFreeSlot) return;
        if (b.localSlot == targetSlot) {
            b.localSlot = kDedupTombstone;
            b.hash = 0ull;
            --shard.dedupLive;
            ++shard.dedupTombstones;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::AddRecordToIndicesLocked(Shard& shard, const MirrorViewRecord& rec, uint32_t localSlot)
{
    VisitMirrorRecordIndexKeys(
        rec,
        [&](const ID3D12Resource* key) { AddKeySlotLocked(shard.resourceIndex, key, localSlot); },
        [&](const ScarlettResourceLazyHandle* key) { AddKeySlotLocked(shard.lazyIndex, key, localSlot); });
    AddKeySlotLocked(shard.projectionIndex, rec.projection.token, localSlot);
    if (rec.projection.counterToken != rec.projection.token) {
        AddKeySlotLocked(shard.projectionIndex, rec.projection.counterToken, localSlot);
    }
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::RemoveRecordFromIndicesLocked(Shard& shard, const MirrorViewRecord& rec, uint32_t localSlot) noexcept
{
    VisitMirrorRecordIndexKeys(
        rec,
        [&](const ID3D12Resource* key) noexcept { RemoveKeySlotLocked(shard.resourceIndex, key, localSlot); },
        [&](const ScarlettResourceLazyHandle* key) noexcept { RemoveKeySlotLocked(shard.lazyIndex, key, localSlot); });
    RemoveKeySlotLocked(shard.projectionIndex, rec.projection.token, localSlot);
    if (rec.projection.counterToken != rec.projection.token) {
        RemoveKeySlotLocked(shard.projectionIndex, rec.projection.counterToken, localSlot);
    }
}

bool ScarlettDescriptorBridge::CpuMirrorRecordStore::ShardHasMatchLocked(const Shard& shard,
                                const ID3D12Resource* resource,
                                const ID3D12Resource* unwrapped,
                                const ScarlettResourceLazyHandle* lazyPtr) noexcept
{
    if (!shard.resourceIndex.empty()) {
        if (shard.resourceIndex.find(resource) != shard.resourceIndex.end()) return true;
        if (unwrapped && unwrapped != resource &&
            shard.resourceIndex.find(unwrapped) != shard.resourceIndex.end()) {
            return true;
        }
    }
    return lazyPtr && !shard.lazyIndex.empty() && shard.lazyIndex.find(lazyPtr) != shard.lazyIndex.end();
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::Shard::AddEvictable(uint32_t index) noexcept
{
    slots[index].previousEvictable = evictableTail;
    if (evictableTail == kNoFreeSlot) evictableHead = index;
    else slots[evictableTail].next = index;
    evictableTail = index;
    ++evictableCount;
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::Shard::RemoveEvictable(uint32_t index) noexcept
{
    if (!IsEvictable(index)) return;
    auto& slot = slots[index];
    const uint32_t previous = slot.previousEvictable;
    const uint32_t next = slot.next;
    if (previous == kNoFreeSlot) evictableHead = next;
    else slots[previous].next = next;
    if (next == kNoFreeSlot) evictableTail = previous;
    else slots[next].previousEvictable = previous;
    slot.previousEvictable = kNoFreeSlot;
    slot.next = kNoFreeSlot;
    if (evictableCount != 0u) --evictableCount;
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::Shard::ReleaseSlot(uint32_t index) noexcept
{
    RemoveEvictable(index);
    slots[index].next = freeHead;
    freeHead = index;
}

auto ScarlettDescriptorBridge::CpuMirrorRecordStore::Intern(const MirrorViewKey& key,
                        std::atomic<uint64_t>& evictionEpoch,
                    ID3D12Resource* resource,
                    ID3D12Resource* counter,
                    const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
                    const std::shared_ptr<ScarlettResourceLazyHandle>& counterLazyHandle,
                    const D3D12_SHADER_RESOURCE_VIEW_DESC* srvDesc,
                    const D3D12_UNORDERED_ACCESS_VIEW_DESC* uavDesc,
                    uint32_t encodedStride,
                    const DeferredUmaTexMirrorDesc* deferredUmaTex,
                    const UavShadowEntry* uavShadow,
                    bool referencedByPendingRaw,
                    UINT64 umaFallbackBufTitleVa,
                    UINT64 initialTitleVa,
                    bool protectFromCapacityEviction,
                    const UmaBackingSpan& umaBacking) noexcept -> InternResult
{
    InternResult out{};
    const uint64_t hash = HashMirrorViewKey(key);
    const uint32_t shardIdx = static_cast<uint32_t>(hash & (kShardCount - 1u));
    Shard& shard = shards_[shardIdx];
    const auto applyPendingMeta = [&](const MirrorViewRecord& r) noexcept {
        if (referencedByPendingRaw && !r.referencedByPendingRaw.load(std::memory_order_relaxed)) {
            r.referencedByPendingRaw.store(true, std::memory_order_release);
        }
        if (umaFallbackBufTitleVa != 0ull &&
            r.umaFallbackBufTitleVa.load(std::memory_order_relaxed) == 0ull) {
            r.umaFallbackBufTitleVa.store(umaFallbackBufTitleVa, std::memory_order_release);
        }
        if (initialTitleVa != 0ull && initialTitleVa != UINT64_MAX &&
            r.cachedTitleVa.load(std::memory_order_relaxed) == 0ull) {
            r.cachedTitleVa.store(initialTitleVa, std::memory_order_release);
        }
    };
    bool needsPromotion = false;
    const auto findLive = [&](bool canPromote) noexcept {
        const uint32_t localSlot = FindDedupLocked(shard, key, hash);
        if (localSlot == kNoFreeSlot || localSlot >= shard.slots.size() || !shard.slots[localSlot].record) {
            return false;
        }
        if (protectFromCapacityEviction && shard.IsEvictable(localSlot)) {
            if (!canPromote) {
                needsPromotion = true;
                return false;
            }
            // A pending decode can intern the same view before the title gets a token for it.
            shard.RemoveEvictable(localSlot);
        }
        const auto& existing = shard.slots[localSlot].record;
        applyPendingMeta(*existing);
        out.recordId = EncodeRecordId(shardIdx, localSlot);
        out.generation = existing->generation;
        out.contentHash = existing->contentHash;
        out.ok = true;
        return true;
    };
    {
        std::shared_lock lock(shard.lock);
        if (findLive(false)) return out;
    }
    if (needsPromotion) {
        std::unique_lock lock(shard.lock);
        if (findLive(true)) return out;
    }
    // Allocate and populate the new record outside shard.lock to eliminate heap
    // allocation contention inside the per-shard unique critical section.
    std::shared_ptr<MirrorViewRecord> rec;
    try {
        rec = std::make_shared<MirrorViewRecord>();
        rec->resource = resource;
        rec->counter = counter;
        rec->lazyHandle = lazyHandle;
        rec->counterLazyHandle = counterLazyHandle;
        if (srvDesc) rec->srv = *srvDesc;
        if (uavDesc) rec->uav = *uavDesc;
        if (uavShadow && (uavShadow->shadowResource || uavShadow->sourceNativeResource)) rec->uavShadow = *uavShadow;
        rec->projection = key.projection;
        rec->umaBacking = umaBacking;
        if (deferredUmaTex) rec->deferredUmaTex = std::make_shared<DeferredUmaTexMirrorDesc>(*deferredUmaTex);
        rec->contentHash = hash;
        rec->encodedStride = encodedStride;
        rec->kind = key.kind;
        rec->useDefaultDesc = key.useDefaultDesc;
        applyPendingMeta(*rec);
    } catch (const std::bad_alloc&) {
        return {};
    }
    constexpr size_t kEvictBatch = 256u;
    std::array<std::shared_ptr<const MirrorViewRecord>, kEvictBatch> evictedBatch{};
    size_t evictedCount = 0u;
    {
        std::unique_lock lock(shard.lock);
        if (findLive(true)) {
            lock.unlock();
            rec.reset();
            return out;
        }
        uint32_t localSlot = kNoFreeSlot;
        try {
            if (shard.freeHead != kNoFreeSlot) {
                localSlot = shard.freeHead;
                shard.freeHead = shard.slots[localSlot].next;
                shard.slots[localSlot].next = kNoFreeSlot;
            } else if (shard.evictableCount >= kShardSoftCapacity && shard.evictableHead != kNoFreeSlot) {
                const auto evictHeadLocked = [&]() noexcept -> uint32_t {
                    const uint32_t victimSlot = shard.evictableHead;
                    shard.RemoveEvictable(victimSlot);
                    auto& victim = shard.slots[victimSlot];
                    if (victim.record) {
                        const uint64_t victimHash = victim.record->contentHash;
                        RemoveRecordFromIndicesLocked(shard, *victim.record, victimSlot);
                        EraseDedupLocked(shard, victimSlot, victimHash);
                        evictedBatch[evictedCount++] = std::move(victim.record);
                    }
                    victim.key = {};
                    return victimSlot;
                };
                localSlot = evictHeadLocked();
                // Batch-evict up to kEvictBatch oldest evictable slots under one
                // evictionEpoch bump so active table sharing does not thrash 1-for-1
                // once shards fill to kShardSoftCapacity.
                while (evictedCount < kEvictBatch && shard.evictableHead != kNoFreeSlot) {
                    const uint32_t extraSlot = evictHeadLocked();
                    shard.ReleaseSlot(extraSlot);
                }
                if (evictedCount != 0u) {
                    evictionEpoch.fetch_add(1ull, std::memory_order_release);
                    shard.liveCount.fetch_sub(static_cast<uint32_t>(evictedCount), std::memory_order_release);
                }
            } else {
                const size_t size = shard.slots.size();
                if (size == kMaxShardSlots) return {};
                if (size == shard.slots.capacity()) {
                    const size_t nextCapacity = size < kShardSoftCapacity
                        ? (std::min)(size_t{kShardSoftCapacity}, (std::max)(size_t{64u}, size * 2u))
                        : (std::min)(size_t{kMaxShardSlots}, size + size / 4u);
                    shard.slots.reserve(nextCapacity);
                }
                // Title memory can retain copies outside tracked heaps. Grow only when no
                // candidate can be replaced without invalidating one of those copies.
                shard.slots.emplace_back();
                localSlot = static_cast<uint32_t>(size);
            }
            auto& slot = shard.slots[localSlot];
            uint32_t gen = (slot.generation + 1u) & 0x0FFFFFFFu;
            if (gen == 0u) gen = 1u;
            rec->generation = gen;
            try {
                AddRecordToIndicesLocked(shard, *rec, localSlot);
                InsertDedupLocked(shard, hash, localSlot);
            } catch (const std::bad_alloc&) {
                RemoveRecordFromIndicesLocked(shard, *rec, localSlot);
                EraseDedupLocked(shard, localSlot, hash);
                throw;
            }
            slot.generation = gen;
            slot.key = key;
            slot.record = std::move(rec);
            if (!protectFromCapacityEviction) shard.AddEvictable(localSlot);
            shard.liveCount.fetch_add(1u, std::memory_order_release);
            out = {EncodeRecordId(shardIdx, localSlot), gen, hash, true, evictedCount != 0u};
        } catch (const std::bad_alloc&) {
            if (localSlot != kNoFreeSlot) shard.ReleaseSlot(localSlot);
            out = {};
        }
    }
    rec.reset();
    for (size_t i = 0u; i < evictedCount; ++i) evictedBatch[i].reset();
    return out;
}

auto ScarlettDescriptorBridge::CpuMirrorRecordStore::Lookup(
    uint32_t recordId, uint32_t expectedGen, LookupFailure* failure) const noexcept
    -> std::shared_ptr<const MirrorViewRecord>
{
    uint32_t shardIdx = 0u, localSlot = 0u;
    if (!DecodeMirrorRecordSlot(recordId, expectedGen, kShardCount, kMaxShardSlots, shardIdx, localSlot)) {
        if (failure) failure->stage = "invalid-record-id";
        return nullptr;
    }
    const Shard& shard = shards_[shardIdx];
    std::shared_lock lock(shard.lock);
    if (localSlot >= shard.slots.size()) {
        if (failure) failure->stage = "record-slot-never-allocated";
        return nullptr;
    }
    const auto& slot = shard.slots[localSlot];
    if (slot.record && slot.record->generation == expectedGen) {
        if (!slot.record->umaBacking.IsRetired()) return slot.record;
        if (failure) failure->stage = "uma-backing-retired";
        return nullptr;
    }
    if (failure) {
        failure->stage = slot.record ? "record-generation-mismatch" : "record-slot-empty";
        failure->observedGeneration = slot.generation;
    }
    return nullptr;
}

auto ScarlettDescriptorBridge::CpuMirrorRecordStore::RevalidateStrong(
    const CpuMirrorToken& token) const noexcept
    -> std::shared_ptr<const MirrorViewRecord>
{
    if (token.magic != kCpuMirrorTokenMagic || IsPendingRawToken(token)) return nullptr;
    const uint32_t expectedGen = UnpackGen(token.kindAndGen);
    const uint8_t expectedKind = UnpackKind(token.kindAndGen);
    uint32_t shardIdx = 0u, localSlot = 0u;
    if (!DecodeMirrorRecordSlot(token.view.recordId, expectedGen, kShardCount, kMaxShardSlots, shardIdx, localSlot)) {
        return nullptr;
    }
    const Shard& shard = shards_[shardIdx];
    std::shared_lock lock(shard.lock);
    if (localSlot >= shard.slots.size()) return nullptr;
    const auto& rec = shard.slots[localSlot].record;
    if (!rec || rec->generation != expectedGen || rec->kind != expectedKind ||
        rec->contentHash != token.view.contentHash || rec->umaBacking.IsRetired()) {
        return nullptr;
    }
    if ((expectedKind == kCpuMirrorKindSrv || expectedKind == kCpuMirrorKindUav) &&
        rec->encodedStride != token.view.encodedStride) {
        return nullptr;
    }
    return rec;
}

bool ScarlettDescriptorBridge::CpuMirrorRecordStore::IsRecordLiveWithKind(
    uint32_t recordId, uint32_t expectedGen, uint8_t expectedKind) const noexcept
{
    uint32_t shardIdx = 0u, localSlot = 0u;
    if (!DecodeMirrorRecordSlot(recordId, expectedGen, kShardCount, kMaxShardSlots, shardIdx, localSlot)) return false;
    const Shard& shard = shards_[shardIdx];
    std::shared_lock lock(shard.lock);
    if (localSlot >= shard.slots.size()) return false;
    const auto& rec = shard.slots[localSlot].record;
    return rec && rec->generation == expectedGen && rec->kind == expectedKind &&
        !rec->umaBacking.IsRetired();
}

bool ScarlettDescriptorBridge::CpuMirrorRecordStore::ProtectTitleRecord(const CpuMirrorToken& token) noexcept
{
    const uint32_t expectedGen = UnpackGen(token.kindAndGen);
    const uint8_t expectedKind = UnpackKind(token.kindAndGen);
    uint32_t shardIdx = 0u, localSlot = 0u;
    if (!DecodeMirrorRecordSlot(token.view.recordId, expectedGen, kShardCount, kMaxShardSlots, shardIdx, localSlot)) {
        return false;
    }
    Shard& shard = shards_[shardIdx];
    std::unique_lock lock(shard.lock);
    if (localSlot >= shard.slots.size()) return false;
    const auto& rec = shard.slots[localSlot].record;
    if (!rec || rec->generation != expectedGen || rec->kind != expectedKind ||
        rec->contentHash != token.view.contentHash) {
        return false;
    }
    if ((expectedKind == kCpuMirrorKindSrv || expectedKind == kCpuMirrorKindUav) &&
        rec->encodedStride != token.view.encodedStride) {
        return false;
    }
    shard.RemoveEvictable(localSlot);
    return true;
}

bool ScarlettDescriptorBridge::CpuMirrorRecordStore::ForgetResource(
    ID3D12Resource* resource, bool allowComDeref, bool* outRemovedPendingRaw, UINT64 projectionToken) noexcept
{
    if (outRemovedPendingRaw) *outRemovedPendingRaw = false;
    if (!resource && !projectionToken) return false;
    bool removedAny = false;
    bool removedPendingRaw = false;
    ID3D12Resource* const unwrapped = allowComDeref ? ScarlettResource::UnwrapIfMaterialized(resource) : nullptr;
    std::shared_ptr<ScarlettResourceLazyHandle> targetLazy;
    if (allowComDeref) {
        if (auto* sr = ScarlettResource::TryFromResource(resource)) targetLazy = sr->GetLazyHandle();
    }
    const ScarlettResourceLazyHandle* const lazyPtr = targetLazy.get();
    for (uint32_t shardIdx = 0u; shardIdx < kShardCount; ++shardIdx) {
        Shard& shard = shards_[shardIdx];
        if (shard.liveCount.load(std::memory_order_acquire) == 0u) continue;
        {
            std::shared_lock readLock(shard.lock);
            if (projectionToken ? !shard.projectionIndex.contains(projectionToken) :
                !ShardHasMatchLocked(shard, resource, unwrapped, lazyPtr)) continue;
        }
        for (;;) {
            std::array<std::shared_ptr<const MirrorViewRecord>, 64u> dropped{};
            size_t droppedCount = 0u;
            bool more = false;
            {
                std::unique_lock writeLock(shard.lock);
                std::array<uint32_t, 64u> matchedSlots{};
                size_t matchedCount = 0u;
                auto collectFrom = [&](const auto& indexMap, auto keyPtr) noexcept {
                    if (!keyPtr) return;
                    const auto idxIt = indexMap.find(keyPtr);
                    if (idxIt == indexMap.end()) return;
                    if (matchedCount >= matchedSlots.size()) {
                        more = true;
                        return;
                    }
                    matchedCount += idxIt->second.CopyBatch(
                        matchedSlots.data() + matchedCount, matchedSlots.size() - matchedCount, more);
                };
                collectFrom(shard.resourceIndex, resource);
                if (unwrapped && unwrapped != resource) collectFrom(shard.resourceIndex, unwrapped);
                if (lazyPtr) collectFrom(shard.lazyIndex, lazyPtr);
                collectFrom(shard.projectionIndex, projectionToken);
                bool madeProgress = false;
                for (size_t i = 0u; i < matchedCount; ++i) {
                    const uint32_t slot = matchedSlots[i];
                    if (slot >= shard.slots.size() || !shard.slots[slot].record) {
                        RemoveKeySlotLocked(shard.resourceIndex, resource, slot);
                        if (unwrapped && unwrapped != resource) RemoveKeySlotLocked(shard.resourceIndex, unwrapped, slot);
                        if (lazyPtr) RemoveKeySlotLocked(shard.lazyIndex, lazyPtr, slot);
                        RemoveKeySlotLocked(shard.projectionIndex, projectionToken, slot);
                        madeProgress = true;
                        continue;
                    }
                    auto& entry = shard.slots[slot];
                    const auto& rec = entry.record;
                    if (rec->referencedByPendingRaw.load(std::memory_order_acquire)) removedPendingRaw = true;
                    const uint64_t recHash = rec->contentHash;
                    RemoveRecordFromIndicesLocked(shard, *rec, slot);
                    EraseDedupLocked(shard, slot, recHash);
                    dropped[droppedCount++] = std::move(entry.record);
                    entry.key = {};
                    uint32_t gen = (entry.generation + 1u) & 0x0FFFFFFFu;
                    entry.generation = (gen != 0u) ? gen : 1u;
                    shard.liveCount.fetch_sub(1u, std::memory_order_release);
                    shard.ReleaseSlot(slot);
                    madeProgress = true;
                }
                if (!madeProgress) more = false;
            }
            for (size_t i = 0u; i < droppedCount; ++i) dropped[i].reset();
            if (droppedCount > 0u) removedAny = true;
            if (!more) break;
        }
    }
    if (outRemovedPendingRaw) *outRemovedPendingRaw = removedPendingRaw;
    return removedAny;
}

// --- PendingRawHistoryStore ---

ScarlettDescriptorBridge::PendingRawHistoryStore::~PendingRawHistoryStore() noexcept
{
    for (auto& shard : dedupShards_) {
        delete[] shard.table;
        shard.table = nullptr;
        shard.slotMask = 0u;
        shard.entryCount = 0u;
    }
    for (auto& chunk : chunks_) delete[] chunk.exchange(nullptr, std::memory_order_relaxed);
    for (auto& fchunk : fastChunks_) delete[] fchunk.exchange(nullptr, std::memory_order_relaxed);
    delete[] clockBits_.exchange(nullptr, std::memory_order_relaxed);
}

uint32_t ScarlettDescriptorBridge::PendingRawHistoryStore::InternContent(bool isUav, const void* resBytes, uint8_t resLen,
                       const void* viewBytes, uint8_t viewLen, uint64_t precomputedHash) noexcept
{
    if (!resBytes || !viewBytes || resLen == 0u || resLen > 56u || viewLen == 0u || viewLen > 64u) return 0u;
    const uint8_t uavFlag = isUav ? 1u : 0u;
    const uint64_t h = (precomputedHash != 0ull)
        ? precomputedHash : HashPendingRawBytes(isUav, resBytes, resLen, viewBytes, viewLen);
    const uint64_t tag = (h != 0ull) ? h : 1ull;
    DedupShard& shard = dedupShards_[static_cast<size_t>(h) & (kShardCount - 1u)];
    const auto probeTable = [&](const DedupEntry* tbl, size_t mask, size_t bucket, size_t* outEmpty) noexcept -> uint32_t {
        if (outEmpty) *outEmpty = kMaxProbe;
        for (size_t p = 0u; p < kMaxProbe; ++p) {
            const DedupEntry& entry = tbl[(bucket + p) & mask];
            const uint64_t entryTag = entry.tag.load(std::memory_order_relaxed);
            if (entryTag == 0ull) {
                if (outEmpty) *outEmpty = p;
                break;
            }
            if (entryTag == tag) {
                const uint32_t id = entry.contentId.load(std::memory_order_relaxed);
                if (id != 0u && MatchesContentId(id, uavFlag, resBytes, resLen, viewBytes, viewLen)) {
                    if (!isUav) descriptor_bridge_detail::CountRawDescriptorWork(
                        descriptor_bridge_detail::RawDescriptorWork::SrvHistoryReuse);
                    return id;
                }
            }
        }
        return 0u;
    };
    {
        std::shared_lock rlock(shard.lock);
        if (const DedupEntry* tbl = shard.table) {
            const size_t mask = static_cast<size_t>(shard.slotMask);
            if (const uint32_t hit = probeTable(tbl, mask, static_cast<size_t>(h >> 6u) & mask, nullptr); hit != 0u) {
                return hit;
            }
        }
    }
    std::unique_lock wlock(shard.lock);
    DedupEntry* tbl = shard.table;
    if (!tbl) {
        tbl = new (std::nothrow) DedupEntry[kInitialShardSlots]{};
        if (!tbl) return 0u;
        shard.table = tbl;
        shard.slotMask = static_cast<uint32_t>(kInitialShardSlots - 1u);
        shard.entryCount = 0u;
    }
    size_t tableMask = static_cast<size_t>(shard.slotMask);
    size_t bucket = static_cast<size_t>(h >> 6u) & tableMask;
    size_t emptyProbe = kMaxProbe;
    if (const uint32_t hit = probeTable(tbl, tableMask, bucket, &emptyProbe); hit != 0u) return hit;

    // Allocate a fresh slot while below kMaxSlots (using per-thread 32-slot batching
    // to eliminate cache-line bouncing on nextFreshSlot_); once full, reclaim via Clock.
    uint32_t slotIdx = 0u;
    bool allocatedFresh = false;
    {
        struct TlFreshBatch {
            uint64_t ownerId = 0ull;
            uint32_t next = 0u;
            uint32_t end = 0u;
        };
        static constexpr uint32_t kFreshBatchSize = 32u;
        static thread_local TlFreshBatch tlBatch{};
        if (tlBatch.ownerId == instanceId_ && tlBatch.next < tlBatch.end) {
            slotIdx = tlBatch.next++;
            allocatedFresh = true;
        } else {
            uint32_t curFresh = nextFreshSlot_.load(std::memory_order_relaxed);
            while (curFresh < static_cast<uint32_t>(kMaxSlots)) {
                const uint32_t rem = static_cast<uint32_t>(kMaxSlots) - curFresh;
                const uint32_t take = (rem < kFreshBatchSize) ? rem : kFreshBatchSize;
                if (nextFreshSlot_.compare_exchange_weak(
                        curFresh, curFresh + take, std::memory_order_relaxed)) {
                    slotIdx = curFresh;
                    tlBatch.ownerId = instanceId_;
                    tlBatch.next = curFresh + 1u;
                    tlBatch.end = curFresh + take;
                    allocatedFresh = true;
                    break;
                }
            }
        }
    }
    if (!allocatedFresh) {
        std::atomic<uint64_t>* const bits = EnsureClockBits();
        bool foundCold = false;
        for (uint32_t probe = 0u; probe < 4096u; ++probe) {
            const uint32_t cand = clockHand_.fetch_add(1u, std::memory_order_relaxed) & static_cast<uint32_t>(kSlotMask);
            if (bits) {
                const size_t w = static_cast<size_t>(cand) >> 6u;
                const uint64_t mask = uint64_t{1} << (cand & 63u);
                if ((bits[w].load(std::memory_order_relaxed) & mask) != 0ull) {
                    bits[w].fetch_and(~mask, std::memory_order_relaxed);
                    continue;
                }
            }
            slotIdx = cand;
            foundCold = true;
            break;
        }
        if (!foundCold) slotIdx = clockHand_.fetch_add(1u, std::memory_order_relaxed) & static_cast<uint32_t>(kSlotMask);
    }
    const size_t idx = static_cast<size_t>(slotIdx);
    Heap::PendingRawSlot* chunk = EnsureChunk(idx >> kChunkShift);
    if (!chunk) return 0u;
    FastResolvedEntry* fastChunk = EnsureFastChunk(idx >> kChunkShift);
    if (allocatedFresh) static_cast<void>(EnsureClockBits());
    uint32_t newId = 0u;
    auto writeSlotPayload = [&](Heap::PendingRawSlot& dst) noexcept {
        const uint32_t prevGen = DecodeGen(static_cast<uint32_t>(dst.seq >> 32u));
        const uint32_t nextGen = (prevGen == 0u || prevGen >= kGenMask) ? 1u : (prevGen + 1u);
        newId = EncodeContentId(slotIdx, nextGen);
        if (fastChunk) {
            FastResolvedEntry& fe = fastChunk[idx & kChunkMask];
            const uint64_t v = fe.ver.load(std::memory_order_relaxed);
            fe.ver.store(v + 1ull, std::memory_order_release);
            fe.contentId.store(0u, std::memory_order_relaxed);
            fe.metaPacked.store(0u, std::memory_order_relaxed);
            fe.classPacked.store(0u, std::memory_order_relaxed);
            fe.epoch.store(0ull, std::memory_order_relaxed);
            fe.ver.store(v + 2ull, std::memory_order_release);
        }
        std::memcpy(dst.resBytes, resBytes, resLen);
        if (resLen < sizeof(dst.resBytes)) std::memset(dst.resBytes + resLen, 0, sizeof(dst.resBytes) - resLen);
        std::memcpy(dst.viewBytes, viewBytes, viewLen);
        if (viewLen < sizeof(dst.viewBytes)) std::memset(dst.viewBytes + viewLen, 0, sizeof(dst.viewBytes) - viewLen);
        dst.resLen = resLen;
        dst.viewLen = viewLen;
        dst.isUav = uavFlag;
        dst.state = Heap::kPendingStatePending;
        dst.SetMaterializedEpoch(0ull);
        dst.seq = uint64_t{newId} << 32u;
        dst.cachedMirrorToken = CpuMirrorToken{};
        if (prevGen != 0u) recycledCount_.fetch_add(1ull, std::memory_order_release);
    };
    if (allocatedFresh) {
        // Fresh slots are unreachable by any other thread until target.tag publishes
        // newId with memory_order_release below, so no entryStripe lock is needed.
        writeSlotPayload(chunk[idx & kChunkMask]);
    } else {
        std::unique_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
        writeSlotPayload(chunk[idx & kChunkMask]);
    }
    if (auto* bits = clockBits_.load(std::memory_order_acquire)) {
        const size_t w = idx >> 6u;
        const uint64_t mask = uint64_t{1} << (idx & 63u);
        if ((bits[w].load(std::memory_order_relaxed) & mask) != 0ull) {
            bits[w].fetch_and(~mask, std::memory_order_relaxed);
        }
    }
    const size_t curCap = tableMask + 1u;
    if (curCap < kShardSlots &&
        (emptyProbe == kMaxProbe || (static_cast<size_t>(shard.entryCount) + 1u) * 4u > curCap * 3u)) {
        const size_t nextCap = (std::min)(kShardSlots, curCap * 2u);
        const size_t nextMask = nextCap - 1u;
        if (DedupEntry* newTbl = new (std::nothrow) DedupEntry[nextCap]{}) {
            uint32_t newCount = 0u;
            for (size_t i = 0u; i < curCap; ++i) {
                const uint64_t et = tbl[i].tag.load(std::memory_order_relaxed);
                if (et == 0ull) continue;
                const uint32_t eid = tbl[i].contentId.load(std::memory_order_relaxed);
                const size_t nb = static_cast<size_t>(et >> 6u) & nextMask;
                size_t dstOffset = kMaxProbe;
                for (size_t p = 0u; p < kMaxProbe; ++p) {
                    if (newTbl[(nb + p) & nextMask].tag.load(std::memory_order_relaxed) == 0ull) {
                        dstOffset = p;
                        break;
                    }
                }
                const bool slotWasEmpty = (dstOffset < kMaxProbe);
                if (!slotWasEmpty) dstOffset = static_cast<size_t>(shard.evictCursor++) & (kMaxProbe - 1u);
                DedupEntry& dstEntry = newTbl[(nb + dstOffset) & nextMask];
                dstEntry.contentId.store(eid, std::memory_order_relaxed);
                dstEntry.tag.store(et, std::memory_order_relaxed);
                if (slotWasEmpty) ++newCount;
            }
            delete[] tbl;
            tbl = newTbl;
            shard.table = newTbl;
            shard.slotMask = static_cast<uint32_t>(nextMask);
            shard.entryCount = newCount;
            tableMask = nextMask;
            bucket = static_cast<size_t>(h >> 6u) & tableMask;
            emptyProbe = kMaxProbe;
            for (size_t p = 0u; p < kMaxProbe; ++p) {
                if (tbl[(bucket + p) & tableMask].tag.load(std::memory_order_relaxed) == 0ull) {
                    emptyProbe = p;
                    break;
                }
            }
        }
    }
    const bool insertingIntoEmpty = (emptyProbe < kMaxProbe);
    const size_t insertOffset = insertingIntoEmpty
        ? emptyProbe : (static_cast<size_t>(shard.evictCursor++) & (kMaxProbe - 1u));
    DedupEntry& target = tbl[(bucket + insertOffset) & tableMask];
    target.contentId.store(newId, std::memory_order_release);
    target.tag.store(tag, std::memory_order_release);
    if (insertingIntoEmpty) ++shard.entryCount;
    if (!isUav) descriptor_bridge_detail::CountRawDescriptorWork(
        descriptor_bridge_detail::RawDescriptorWork::SrvHistoryNew);
    return newId;
}

bool ScarlettDescriptorBridge::PendingRawHistoryStore::Lookup(uint64_t seq, Heap::PendingRawSlot& outSlot) const noexcept
{
    const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
    const size_t idx = DecodeSlotIdx(contentId);
    const auto* chunk = ResolvePendingChunk(chunks_, contentId, DecodeGen(contentId), idx, kChunkShift);
    if (!chunk) return false;
    std::shared_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
    const Heap::PendingRawSlot& src = chunk[idx & kChunkMask];
    if (src.state == Heap::kPendingStateEmpty || static_cast<uint32_t>(src.seq >> 32u) != contentId) return false;
    outSlot = src;
    TouchClockBit(idx);
    return true;
}

namespace {

// Coherent read-only snapshot of one FastResolvedEntry plus its decoded packed fields.
// Unavailable: no entry chunk or no published quiescent version (ver == 0).
// Raced: writer active (odd ver) or ver changed during the field reads.
// Stale: coherent snapshot definitively rejected (contentId/epoch mismatch,
// caller gate failure, or epoch no longer current).
// Valid: coherent snapshot passing the caller gate and the epoch check.
// Caller-specific token rules are still applied by the caller after Valid.
enum class FastSnapshotStatus : uint8_t {
    Unavailable,
    Raced,
    Stale,
    Valid,
};

struct FastSnapshot {
    uint64_t epoch = 0ull;
    uint32_t kindAndGen = 0u;
    uint32_t recordId = 0u;
    uint32_t encodedStride = 0u;
    uint64_t contentHash = 0ull;
    uint8_t state = 0u;
    uint16_t guardShard = 0u;
    uint8_t epochMode = 0u;
    uint8_t vaShard = 0u;
    uint8_t nullBucket = 0u;
    uint8_t fastClass = 0u;
};

inline void BuildFastSnapshotToken(const FastSnapshot& snapshot, ScarlettDescriptorBridge::CpuMirrorToken& outToken) noexcept
{
    outToken.magic = ScarlettDescriptorBridge::kCpuMirrorTokenMagic;
    outToken.kindAndGen = snapshot.kindAndGen;
    outToken.view.recordId = snapshot.recordId;
    outToken.view.encodedStride = snapshot.encodedStride;
    outToken.view.contentHash = snapshot.contentHash;
    outToken.view.reserved = 0ull;
}

// The chunk array element type is a private nested type; deduce it from the
// argument instead of naming it here. Chunk geometry is passed explicitly.
template <size_t ChunkShift, size_t ChunkMask, typename GateFn, typename EpochFn>
FastSnapshotStatus TryReadFastSnapshot(
    const auto& fastChunks,
    uint32_t contentId, size_t idx, GateFn&& gate, EpochFn&& isEpochCurrent, FastSnapshot& outSnapshot) noexcept
{
    outSnapshot = {};
    const size_t chunkIdx = idx >> ChunkShift;
    if (chunkIdx >= fastChunks.size()) return FastSnapshotStatus::Unavailable;
    const auto* const fchunk = fastChunks[chunkIdx].load(std::memory_order_acquire);
    if (!fchunk) return FastSnapshotStatus::Unavailable;
    const auto& fe = fchunk[idx & ChunkMask];
    const uint64_t v1 = fe.ver.load(std::memory_order_acquire);
    if (v1 == 0ull) return FastSnapshotStatus::Unavailable;
    if ((v1 & 1ull) != 0ull) return FastSnapshotStatus::Raced;
    const uint32_t cid = fe.contentId.load(std::memory_order_relaxed);
    const uint32_t meta = fe.metaPacked.load(std::memory_order_relaxed);
    const uint32_t cls = fe.classPacked.load(std::memory_order_relaxed);
    const uint64_t ep = fe.epoch.load(std::memory_order_relaxed);
    const uint32_t kindGen = fe.kindAndGen.load(std::memory_order_relaxed);
    const uint32_t recId = fe.recordId.load(std::memory_order_relaxed);
    const uint32_t stride = fe.encodedStride.load(std::memory_order_relaxed);
    const uint64_t cHash = fe.contentHash.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (fe.ver.load(std::memory_order_relaxed) != v1) return FastSnapshotStatus::Raced;
    if (cid != contentId || ep == 0ull) return FastSnapshotStatus::Stale;
    outSnapshot.epoch = ep;
    outSnapshot.kindAndGen = kindGen;
    outSnapshot.recordId = recId;
    outSnapshot.encodedStride = stride;
    outSnapshot.contentHash = cHash;
    outSnapshot.state = static_cast<uint8_t>((meta >> 28u) & 0xFu);
    outSnapshot.guardShard = static_cast<uint16_t>(meta & 0xFFFFu);
    outSnapshot.epochMode = static_cast<uint8_t>((meta >> 16u) & 0xFu);
    outSnapshot.vaShard = static_cast<uint8_t>((meta >> 20u) & 0xFFu);
    outSnapshot.nullBucket = static_cast<uint8_t>((cls >> 8u) & 0xFFu);
    outSnapshot.fastClass = static_cast<uint8_t>(cls & 0xFFu);
    if (!gate(outSnapshot)) return FastSnapshotStatus::Stale;
    if (!isEpochCurrent(outSnapshot)) return FastSnapshotStatus::Stale;
    return FastSnapshotStatus::Valid;
}

} // namespace

bool ScarlettDescriptorBridge::PendingRawHistoryStore::TryLookupMaterializedState(
    uint64_t seq, const ScarlettDescriptorBridge& bridge,
    uint8_t& outState, CpuMirrorToken& outToken, PendingRawEpochStamp* outStamp) const noexcept
{
    outState = Heap::kPendingStatePending;
    outToken = {};
    if (outStamp) *outStamp = {};
    const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
    const size_t idx = DecodeSlotIdx(contentId);
    if (contentId != 0u && DecodeGen(contentId) != 0u) {
        const auto hasMaterializedState = [](const FastSnapshot& snapshot) noexcept {
            return snapshot.state == Heap::kPendingStateMaterializedOk ||
                   snapshot.state == Heap::kPendingStateMaterializedNull;
        };
        const auto isEpochCurrent = [&bridge](const FastSnapshot& snapshot) noexcept {
            // IsPendingRawSlotEpochCurrent only reads the epoch fields set here.
            Heap::PendingRawSlot epochSlot{};
            epochSlot.SetMaterializedEpoch(snapshot.epoch, snapshot.epochMode, snapshot.vaShard, snapshot.nullBucket);
            return bridge.IsPendingRawSlotEpochCurrent(epochSlot);
        };
        FastSnapshot snapshot{};
        const FastSnapshotStatus snapshotStatus =
            TryReadFastSnapshot<kChunkShift, kChunkMask>(
                fastChunks_, contentId, idx, hasMaterializedState, isEpochCurrent, snapshot);
        if (snapshotStatus == FastSnapshotStatus::Stale) return false;
        if (snapshotStatus == FastSnapshotStatus::Valid) {
            if (snapshot.state == Heap::kPendingStateMaterializedOk) {
                if (snapshot.kindAndGen == 0u) return false;
                outState = Heap::kPendingStateMaterializedOk;
                BuildFastSnapshotToken(snapshot, outToken);
                if (outStamp) {
                    *outStamp = PendingRawEpochStamp{snapshot.epoch, snapshot.guardShard, snapshot.epochMode, snapshot.vaShard, snapshot.nullBucket};
                }
                TouchClockBit(idx);
                return true;
            }
            outState = Heap::kPendingStateMaterializedNull;
            if (outStamp) {
                *outStamp = PendingRawEpochStamp{snapshot.epoch, snapshot.guardShard, snapshot.epochMode, snapshot.vaShard, snapshot.nullBucket};
            }
            TouchClockBit(idx);
            return true;
        }
        // Unavailable/Raced fall through to the locked lookup below.
    }
    const auto* chunk = ResolvePendingChunk(chunks_, contentId, DecodeGen(contentId), idx, kChunkShift);
    if (!chunk) return false;
    std::shared_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
    const Heap::PendingRawSlot& src = chunk[idx & kChunkMask];
    if (static_cast<uint32_t>(src.seq >> 32u) != contentId ||
        !bridge.IsPendingRawSlotEpochCurrent(src)) {
        return false;
    }
    if (src.state == Heap::kPendingStateMaterializedOk && src.cachedMirrorToken.magic == kCpuMirrorTokenMagic) {
        outState = Heap::kPendingStateMaterializedOk;
        outToken = src.cachedMirrorToken;
        if (outStamp) *outStamp = src.MakeEpochStamp();
        TouchClockBit(idx);
        return true;
    }
    if (src.state == Heap::kPendingStateMaterializedNull) {
        outState = Heap::kPendingStateMaterializedNull;
        if (outStamp) *outStamp = src.MakeEpochStamp();
        TouchClockBit(idx);
        return true;
    }
    return false;
}

bool ScarlettDescriptorBridge::PendingRawHistoryStore::TryFastInspectBufferSrv(
    uint64_t seq, const ScarlettDescriptorBridge& bridge,
    uint8_t& outFastClass, CpuMirrorToken& outToken, PendingRawEpochStamp* outStamp) const noexcept
{
    outFastClass = kFastClassUnknown;
    outToken = {};
    if (outStamp) *outStamp = {};
    const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
    if (contentId == 0u || DecodeGen(contentId) == 0u) return false;
    const size_t idx = DecodeSlotIdx(contentId);
    const auto hasKnownFastClass = [](const FastSnapshot& snapshot) noexcept {
        return snapshot.fastClass != kFastClassUnknown;
    };
    const auto isEpochCurrent = [&bridge](const FastSnapshot& snapshot) noexcept {
        // IsPendingRawSlotEpochCurrent only reads the epoch fields set here.
        Heap::PendingRawSlot epochSlot{};
        epochSlot.SetMaterializedEpoch(snapshot.epoch, snapshot.epochMode, snapshot.vaShard, snapshot.nullBucket);
        return bridge.IsPendingRawSlotEpochCurrent(epochSlot);
    };
    FastSnapshot snapshot{};
    if (TryReadFastSnapshot<kChunkShift, kChunkMask>(
            fastChunks_, contentId, idx, hasKnownFastClass, isEpochCurrent, snapshot) != FastSnapshotStatus::Valid) {
        return false;
    }
    if (snapshot.fastClass == kFastClassBufferSrv) {
        if (snapshot.kindAndGen == 0u) return false;
        BuildFastSnapshotToken(snapshot, outToken);
    }
    outFastClass = snapshot.fastClass;
    if (outStamp) {
        *outStamp = PendingRawEpochStamp{snapshot.epoch, snapshot.guardShard, snapshot.epochMode, snapshot.vaShard, snapshot.nullBucket};
    }
    TouchClockBit(idx);
    return true;
}

bool ScarlettDescriptorBridge::PendingRawHistoryStore::UpdateMaterialized(
    uint64_t seq, bool ok, const CpuMirrorToken& realToken,
    const ScarlettDescriptorBridge& bridge, const PendingRawEpochStamp& stamp,
    uint8_t fastClass) noexcept
{
    const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
    if (contentId == 0u || DecodeGen(contentId) == 0u) {
        return bridge.IsPendingRawGuardCurrent(stamp.guardShard, stamp.epoch);
    }
    const size_t idx = DecodeSlotIdx(contentId);
    auto* chunk = ResolvePendingChunk(chunks_, contentId, DecodeGen(contentId), idx, kChunkShift);
    if (!chunk) return false;
    FastResolvedEntry* fchunk = EnsureFastChunk(idx >> kChunkShift);
    std::unique_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
    // ResetToPending uses this same stripe; a stale decode must not resurrect an invalidated entry.
    if (!bridge.IsPendingRawGuardCurrent(stamp.guardShard, stamp.epoch)) return false;
    Heap::PendingRawSlot& dst = chunk[idx & kChunkMask];
    if (static_cast<uint32_t>(dst.seq >> 32u) != contentId) return true;
    dst.cachedMirrorToken = realToken;
    dst.SetMaterializedEpoch(stamp.epoch, stamp.epochMode, stamp.vaShard, stamp.nullRetryBucket);
    const uint8_t nextState = ok ? Heap::kPendingStateMaterializedOk : Heap::kPendingStateMaterializedNull;
    dst.state = nextState;
    if (fchunk) {
        FastResolvedEntry& fe = fchunk[idx & kChunkMask];
        const bool tokenUsable = ok && realToken.magic == kCpuMirrorTokenMagic &&
            UnpackKind(realToken.kindAndGen) != kCpuMirrorKindCbv;
        const uint8_t effectiveClass = !ok
            ? kFastClassNull
            : (fastClass != kFastClassUnknown ? fastClass : kFastClassUnknown);
        const uint32_t metaPacked =
            static_cast<uint32_t>(stamp.guardShard) |
            ((static_cast<uint32_t>(stamp.epochMode) & 0xFu) << 16u) |
            (static_cast<uint32_t>(stamp.vaShard) << 20u) |
            ((static_cast<uint32_t>(nextState) & 0xFu) << 28u);
        const uint32_t classPacked =
            static_cast<uint32_t>(effectiveClass) |
            (static_cast<uint32_t>(stamp.nullRetryBucket) << 8u);
        const uint64_t v = fe.ver.load(std::memory_order_relaxed);
        fe.ver.store(v + 1ull, std::memory_order_release);
        fe.contentId.store(contentId, std::memory_order_relaxed);
        fe.epoch.store(stamp.epoch, std::memory_order_relaxed);
        fe.kindAndGen.store(tokenUsable ? realToken.kindAndGen : 0u, std::memory_order_relaxed);
        fe.recordId.store(tokenUsable ? realToken.view.recordId : 0u, std::memory_order_relaxed);
        fe.encodedStride.store(tokenUsable ? realToken.view.encodedStride : 0u, std::memory_order_relaxed);
        fe.contentHash.store(tokenUsable ? realToken.view.contentHash : 0ull, std::memory_order_relaxed);
        fe.metaPacked.store(metaPacked, std::memory_order_relaxed);
        fe.classPacked.store(classPacked, std::memory_order_relaxed);
        fe.ver.store(v + 2ull, std::memory_order_release);
    }
    TouchClockBit(idx);
    return true;
}

uint8_t* ScarlettDescriptorBridge::PendingRawHistoryStore::AcquireDecodeClaimPtr(uint64_t seq) noexcept
{
    const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
    const size_t idx = DecodeSlotIdx(contentId);
    auto* chunk = ResolvePendingChunk(chunks_, contentId, DecodeGen(contentId), idx, kChunkShift);
    return chunk ? &chunk[idx & kChunkMask].nativeCommitClaim : nullptr;
}

bool ScarlettDescriptorBridge::PendingRawHistoryStore::ResetToPending(uint64_t seq) noexcept
{
    const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
    const size_t idx = DecodeSlotIdx(contentId);
    auto* chunk = ResolvePendingChunk(chunks_, contentId, DecodeGen(contentId), idx, kChunkShift);
    if (!chunk) return false;
    FastResolvedEntry* fchunk = ((idx >> kChunkShift) < fastChunks_.size())
        ? fastChunks_[idx >> kChunkShift].load(std::memory_order_acquire) : nullptr;
    std::unique_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
    Heap::PendingRawSlot& dst = chunk[idx & kChunkMask];
    if (dst.state == Heap::kPendingStateEmpty || static_cast<uint32_t>(dst.seq >> 32u) != contentId) return false;
    if (fchunk) {
        FastResolvedEntry& fe = fchunk[idx & kChunkMask];
        const uint64_t v = fe.ver.load(std::memory_order_relaxed);
        fe.ver.store(v + 1ull, std::memory_order_release);
        fe.contentId.store(0u, std::memory_order_relaxed);
        fe.metaPacked.store(0u, std::memory_order_relaxed);
        fe.classPacked.store(0u, std::memory_order_relaxed);
        fe.epoch.store(0ull, std::memory_order_relaxed);
        fe.ver.store(v + 2ull, std::memory_order_release);
    }
    dst.cachedMirrorToken = CpuMirrorToken{};
    dst.SetMaterializedEpoch(0ull);
    dst.state = Heap::kPendingStatePending;
    return true;
}

bool ScarlettDescriptorBridge::PendingRawHistoryStore::MatchesContentId(uint32_t id, uint8_t uavFlag,
                      const void* resBytes, uint8_t resLen, const void* viewBytes, uint8_t viewLen) const noexcept
{
    const size_t idx = DecodeSlotIdx(id);
    const auto* chunk = ResolvePendingChunk(chunks_, id, DecodeGen(id), idx, kChunkShift);
    if (!chunk) return false;
    std::shared_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
    const Heap::PendingRawSlot& src = chunk[idx & kChunkMask];
    const bool matched =
        src.state != Heap::kPendingStateEmpty &&
        static_cast<uint32_t>(src.seq >> 32u) == id &&
        src.isUav == uavFlag && src.resLen == resLen && src.viewLen == viewLen &&
        std::memcmp(src.resBytes, resBytes, resLen) == 0 &&
        std::memcmp(src.viewBytes, viewBytes, viewLen) == 0;
    if (matched) TouchClockBit(idx);
    return matched;
}

auto ScarlettDescriptorBridge::PendingRawHistoryStore::EnsureChunk(size_t chunkIdx) noexcept -> Heap::PendingRawSlot*
{
    return EnsureAtomicArray(chunks_[chunkIdx], chunkAllocMutex_, kChunkSize);
}

auto ScarlettDescriptorBridge::PendingRawHistoryStore::EnsureFastChunk(size_t chunkIdx) noexcept -> FastResolvedEntry*
{
    return (chunkIdx < fastChunks_.size())
        ? EnsureAtomicArray(fastChunks_[chunkIdx], chunkAllocMutex_, kChunkSize)
        : nullptr;
}

std::atomic<uint64_t>* ScarlettDescriptorBridge::PendingRawHistoryStore::EnsureClockBits() noexcept
{
    return EnsureAtomicArray(clockBits_, chunkAllocMutex_, kClockWords);
}

void ScarlettDescriptorBridge::PendingRawHistoryStore::TouchClockBit(size_t slotIdx) const noexcept
{
    auto* bits = clockBits_.load(std::memory_order_acquire);
    if (!bits) return;
    const size_t w = slotIdx >> 6u;
    const uint64_t mask = uint64_t{1} << (slotIdx & 63u);
    if ((bits[w].load(std::memory_order_relaxed) & mask) == 0ull) {
        bits[w].fetch_or(mask, std::memory_order_relaxed);
    }
}

// --- NativeViewSlotSet and native-view resource index helpers ---

bool ScarlettDescriptorBridge::NativeViewSlotSet::Insert(const NativeViewResIndexEntry& entry)
{
    const bool inserted = SmallSetInsert(*this, entry);
    if (inserted && entry.heap && entry.slot < entry.heap->DirectVisibleCount()) {
        ++directCount;
    }
    return inserted;
}

bool ScarlettDescriptorBridge::NativeViewSlotSet::Erase(const NativeViewResIndexEntry& entry) noexcept
{
    const bool erased = SmallSetErase(*this, entry);
    if (erased && entry.heap && entry.slot < entry.heap->DirectVisibleCount() && directCount > 0u) {
        --directCount;
    }
    return erased;
}

size_t ScarlettDescriptorBridge::NativeViewSlotSet::CopyBatch(NativeViewResIndexEntry* out, size_t maxOut, bool& outMore) const noexcept
{
    return SmallSetCopyBatch(*this, out, maxOut, outMore);
}

void ScarlettDescriptorBridge::NativeViewSlotSet::CopyAll(std::vector<NativeViewResIndexEntry>& out) const
{
    if (large) {
        out.reserve(out.size() + large->size());
        for (const auto& entry : *large) {
            out.push_back(entry);
        }
        return;
    }
    out.reserve(out.size() + smallCount);
    for (uint32_t i = 0u; i < smallCount; ++i) {
        out.push_back(inlineItems[i]);
    }
}

ScarlettDescriptorBridge::NativeViewResourceMap& ScarlettDescriptorBridge::NativeViewResources(
    NativeViewResIndexShard& shard, const ID3D12Resource* resource) noexcept
{
    return IsWritableBufferUseTracked(resource) ? shard.trackedEntries : shard.entries;
}

void ScarlettDescriptorBridge::AddNativeViewIndexEntryLocked(const ID3D12Resource* res, Heap* heap, UINT slot) const
{
    if (!res || !heap) return;
    auto& shard = NativeViewResIndexShardFor(res);
    std::unique_lock idxLock(shard.lock);
    if (NativeViewResources(shard, res)[res].Insert(NativeViewResIndexEntry{heap, slot})) {
        nativeViewResIndexTotal_.fetch_add(1ull, std::memory_order_release);
    }
}

void ScarlettDescriptorBridge::RemoveNativeViewIndexEntryLocked(const ID3D12Resource* res, Heap* heap, UINT slot) const noexcept
{
    if (!res || !heap) return;
    auto& shard = NativeViewResIndexShardFor(res);
    std::unique_lock idxLock(shard.lock);
    auto& entries = NativeViewResources(shard, res);
    const auto idxIt = entries.find(res);
    if (idxIt == entries.end()) return;
    if (idxIt->second.Erase(NativeViewResIndexEntry{heap, slot})) {
        nativeViewResIndexTotal_.fetch_sub(1ull, std::memory_order_release);
    }
    if (idxIt->second.Empty()) entries.erase(idxIt);
}

void ScarlettDescriptorBridge::QueryLiveNativeViewCounts(
    const ID3D12Resource* resource,
    uint32_t& outDirectCount,
    uint32_t& outTotalCount) const noexcept
{
    outDirectCount = 0u;
    outTotalCount = 0u;
    if (!resource || nativeViewResIndexTotal_.load(std::memory_order_acquire) == 0ull) {
        return;
    }
    auto& shard = NativeViewResIndexShardFor(resource);
    std::shared_lock idxLock(shard.lock);
    const auto& entries = NativeViewResources(shard, resource);
    const auto idxIt = entries.find(resource);
    if (idxIt == entries.end()) {
        return;
    }
    outDirectCount = idxIt->second.directCount;
    outTotalCount = idxIt->second.TotalCount();
}

void ScarlettDescriptorBridge::AddNativeViewProjectionLocked(UINT64 token, Heap* heap, UINT slot) const
{
    if (!token) return;
    auto& shard = NativeViewProjectionIndexShardFor(token);
    std::unique_lock lock(shard.lock);
    if (shard.projectedEntries[token].Insert(NativeViewResIndexEntry{heap, slot})) {
        nativeViewResIndexTotal_.fetch_add(1ull, std::memory_order_release);
    }
}

void ScarlettDescriptorBridge::RemoveNativeViewProjectionLocked(UINT64 token, Heap* heap, UINT slot) const noexcept
{
    if (!token || !heap) return;
    auto& shard = NativeViewProjectionIndexShardFor(token);
    std::unique_lock lock(shard.lock);
    const auto it = shard.projectedEntries.find(token);
    if (it == shard.projectedEntries.end()) return;
    if (it->second.Erase(NativeViewResIndexEntry{heap, slot})) {
        nativeViewResIndexTotal_.fetch_sub(1ull, std::memory_order_release);
    }
    if (it->second.Empty()) shard.projectedEntries.erase(it);
}

void ScarlettDescriptorBridge::AddNativeViewUmaTitleVaLocked(const UmaBackingSpan& backing, Heap* heap, UINT slot) const
{
    if (backing.begin >= backing.end || !heap) return;
    auto& shard = nativeViewUmaBackingIndex_[UmaBackingSizeClass(backing)];
    std::unique_lock lock(shard.lock);
    if (shard.ranges[{backing.begin, backing.end}].Insert(NativeViewResIndexEntry{heap, slot})) {
        shard.count.fetch_add(1ull, std::memory_order_release);
    }
}

void ScarlettDescriptorBridge::RemoveNativeViewUmaTitleVaLocked(
    const UmaBackingSpan& backing, Heap* heap, UINT slot) const noexcept
{
    if (backing.begin >= backing.end || !heap) return;
    auto& shard = nativeViewUmaBackingIndex_[UmaBackingSizeClass(backing)];
    std::unique_lock lock(shard.lock);
    const auto it = shard.ranges.find({backing.begin, backing.end});
    if (it == shard.ranges.end()) return;
    if (it->second.Erase(NativeViewResIndexEntry{heap, slot})) {
        shard.count.fetch_sub(1ull, std::memory_order_release);
    }
    if (it->second.Empty()) shard.ranges.erase(it);
}

void ScarlettDescriptorBridge::IndexNativeViewLocked(Heap* heap, UINT slot, const NativeView& view) const
{
    const ID3D12Resource* const res = view.resource.Get();
    const ID3D12Resource* const ctr = view.counter.Get();
    const ID3D12Resource* const source = view.viewAddressSource.Get();
    AddNativeViewIndexEntryLocked(res, heap, slot);
    if (ctr && ctr != res) AddNativeViewIndexEntryLocked(ctr, heap, slot);
    // A shadow descriptor still depends on the title backing that feeds it.
    if (source && source != res && source != ctr) AddNativeViewIndexEntryLocked(source, heap, slot);
    AddNativeViewProjectionLocked(view.projection.token, heap, slot);
    if (view.projection.counterToken != view.projection.token) {
        AddNativeViewProjectionLocked(view.projection.counterToken, heap, slot);
    }
    AddNativeViewUmaTitleVaLocked(view.umaBacking, heap, slot);
}

void ScarlettDescriptorBridge::UnindexNativeViewLocked(Heap* heap, UINT slot, const NativeView& view) const noexcept
{
    const ID3D12Resource* const res = view.resource.Get();
    const ID3D12Resource* const ctr = view.counter.Get();
    const ID3D12Resource* const source = view.viewAddressSource.Get();
    RemoveNativeViewIndexEntryLocked(res, heap, slot);
    if (ctr && ctr != res) RemoveNativeViewIndexEntryLocked(ctr, heap, slot);
    if (source && source != res && source != ctr) RemoveNativeViewIndexEntryLocked(source, heap, slot);
    RemoveNativeViewProjectionLocked(view.projection.token, heap, slot);
    if (view.projection.counterToken != view.projection.token) {
        RemoveNativeViewProjectionLocked(view.projection.counterToken, heap, slot);
    }
    RemoveNativeViewUmaTitleVaLocked(view.umaBacking, heap, slot);
}

void ScarlettDescriptorBridge::Heap::UpdateDirectTextureSlot(UINT index, bool present) noexcept
{
    // Publishers already hold the bridge and a stripe. This leaf lock only
    // joins publishers on different stripes. Queue capture owns the bridge
    // exclusively and never takes this lock or a stripe lock.
    std::lock_guard lock(directTextureMutex_);
    // An identical tag can move to another resource or mip. SRV changes
    // also invalidate the overlap proof, including on an initially empty heap.
    directTextureUavEpoch_.fetch_add(1ull, std::memory_order_release);
    auto& group = directTextureGroups_[index >> 12u];
    const UINT page = (index >> 6u) & 63u;
    const uint64_t pageBit = 1ull << page;
    const uint64_t bit = 1ull << (index & 63u);
    auto& slots = group.liveSlots[page];
    if (present) {
        if (!(slots & bit)) ++directTextureCount_;
        slots |= bit;
        group.livePages |= pageBit;
    } else {
        if (slots & bit) --directTextureCount_;
        slots &= ~bit;
        if (!slots) group.livePages &= ~pageBit;
    }
    // The caller still owns the displaced view. No last resource reference
    // can be released here, even with another publisher on the same page.
    directTextureSnapshot_.Reset();
    group.published.reset();
    group.pages[page].reset();
}

auto ScarlettDescriptorBridge::CommitNativeViewSlotLocked(
    Heap& heap,
    UINT index,
    std::unordered_map<UINT, std::shared_ptr<const NativeView>>::iterator entry,
    std::shared_ptr<const NativeView> newView) const -> std::shared_ptr<const NativeView>
{
    auto& stripe = heap.ViewStripe(index);
    std::shared_ptr<const NativeView> oldView = std::move(entry->second);
    const bool isDirectSlot = (index < heap.DirectVisibleCount());
    const bool oldTexture = isDirectSlot && IsDirectTextureView(oldView.get());
    const bool newTexture = isDirectSlot && IsDirectTextureView(newView.get());
    const bool oldIsDirectCbv = isDirectSlot && oldView && oldView->cbvSnapshot;
    const bool newIsDirectCbv = isDirectSlot && newView && newView->cbvSnapshot;
    const bool oldIsDirectTitleCbv = oldIsDirectCbv && oldView->cbvTitleAddr != 0ull && oldView->cbvTitleSize != 0u;
    const bool newIsDirectTitleCbv = newIsDirectCbv && newView->cbvTitleAddr != 0ull && newView->cbvTitleSize != 0u;
    const bool oldIsDirectBufSrv = isDirectSlot && oldView && oldView->isBindlessUmaCandidate;
    const bool newIsDirectBufSrv = isDirectSlot && newView && newView->isBindlessUmaCandidate;
    const ID3D12Resource* const oldRes = oldView ? oldView->resource.Get() : nullptr;
    const ID3D12Resource* const oldCtr = oldView ? oldView->counter.Get() : nullptr;
    const ID3D12Resource* const oldSource = oldView ? oldView->viewAddressSource.Get() : nullptr;
    const ID3D12Resource* const newRes = newView ? newView->resource.Get() : nullptr;
    const ID3D12Resource* const newCtr = newView ? newView->counter.Get() : nullptr;
    const ID3D12Resource* const newSource = newView ? newView->viewAddressSource.Get() : nullptr;
    const UINT64 oldToken = oldView ? oldView->projection.token : 0ull;
    const UINT64 newToken = newView ? newView->projection.token : 0ull;
    const UINT64 oldCounterToken = oldView ? oldView->projection.counterToken : 0ull;
    const UINT64 newCounterToken = newView ? newView->projection.counterToken : 0ull;
    const auto backingRange = [](const auto& view) noexcept -> std::pair<UINT64, UINT64> {
        return view ? std::pair{view->umaBacking.begin, view->umaBacking.end}
                    : std::pair<UINT64, UINT64>{};
    };
    const auto writeLiveVa = [&](uint64_t va) noexcept {
        if (uint64_t* const mappedVa = heap.liveViewAddressMapped_.load(std::memory_order_acquire);
            mappedVa != nullptr && isDirectSlot && index < Heap::kLiveViewAddressEntries) {
            mappedVa[index] = va;
        }
    };
    if (oldRes != newRes || oldCtr != newCtr || oldSource != newSource ||
        oldToken != newToken || oldCounterToken != newCounterToken ||
        backingRange(oldView) != backingRange(newView)) {
        if (oldView) UnindexNativeViewLocked(&heap, index, *oldView);
        if (newView) {
            try {
                IndexNativeViewLocked(&heap, index, *newView);
            } catch (const std::bad_alloc&) {
                UnindexNativeViewLocked(&heap, index, *newView);
                stripe.views.erase(entry);
                if (oldTexture) heap.UpdateDirectTextureSlot(index, false);
                if (oldIsDirectCbv) stripe.cbvSnapshotCount.fetch_sub(1u, std::memory_order_release);
                if (oldIsDirectTitleCbv) {
                    for (size_t ti = 0u; ti < stripe.titleCbvSlots.size(); ++ti) {
                        if (stripe.titleCbvSlots[ti] == index) {
                            stripe.titleCbvSlots[ti] = stripe.titleCbvSlots.back();
                            stripe.titleCbvSlots.pop_back();
                            break;
                        }
                    }
                    stripe.titleCbvCount.fetch_sub(1u, std::memory_order_release);
                    heap.directTitleCbvCount_.fetch_sub(1u, std::memory_order_release);
                    heap.directTitleCbvTopologyEpoch_.fetch_add(1ull, std::memory_order_release);
                }
                if (oldIsDirectBufSrv) heap.UpdateDirectBufferSrvStripeLocked(index, stripe, false);
                heap.slotQuickKeys_[index].store(0u, std::memory_order_release);
                if (stride_layout::IsTextureUav(heap.GetSlotEncodedStride(index))) heap.SetEncodedStride(index, 0u);
                heap.SetDirty(index, false);
                writeLiveVa(0ull);
                throw;
            }
        }
    }
    if ((oldTexture || newTexture) && oldView != newView) heap.UpdateDirectTextureSlot(index, newTexture);
    const NativeView* committedView = nullptr;
    if (newView) {
        entry->second = std::move(newView);
        committedView = entry->second.get();
    } else {
        stripe.views.erase(entry);
    }
    writeLiveVa(committedView
        ? ComputeNativeViewTitleVa(*committedView, resourceRegistry_.get())
        : 0ull);
    if (oldIsDirectCbv != newIsDirectCbv) {
        if (newIsDirectCbv) stripe.cbvSnapshotCount.fetch_add(1u, std::memory_order_release);
        else stripe.cbvSnapshotCount.fetch_sub(1u, std::memory_order_release);
    }
    if (oldIsDirectTitleCbv != newIsDirectTitleCbv) {
        if (newIsDirectTitleCbv) {
            try {
                stripe.titleCbvSlots.push_back(index);
            } catch (const std::bad_alloc&) {
                // RefreshDirectTitleCbvsLocked checks size()==titleCbvCount and falls back on OOM.
            }
            stripe.titleCbvCount.fetch_add(1u, std::memory_order_release);
            heap.directTitleCbvCount_.fetch_add(1u, std::memory_order_release);
        } else {
            for (size_t ti = 0u; ti < stripe.titleCbvSlots.size(); ++ti) {
                if (stripe.titleCbvSlots[ti] == index) {
                    stripe.titleCbvSlots[ti] = stripe.titleCbvSlots.back();
                    stripe.titleCbvSlots.pop_back();
                    break;
                }
            }
            stripe.titleCbvCount.fetch_sub(1u, std::memory_order_release);
            heap.directTitleCbvCount_.fetch_sub(1u, std::memory_order_release);
        }
        heap.directTitleCbvTopologyEpoch_.fetch_add(1ull, std::memory_order_release);
    } else if (newIsDirectTitleCbv && oldView && committedView &&
               (oldView->cbvTitleAddr != committedView->cbvTitleAddr ||
                oldView->cbvTitleSize != committedView->cbvTitleSize)) {
        heap.directTitleCbvTopologyEpoch_.fetch_add(1ull, std::memory_order_release);
    }
    if (oldIsDirectBufSrv != newIsDirectBufSrv) {
        heap.UpdateDirectBufferSrvStripeLocked(index, stripe, newIsDirectBufSrv);
    }
    if (oldIsDirectBufSrv && newIsDirectBufSrv &&
        (oldRes != newRes || oldView->projection != committedView->projection ||
         oldView->viewAddressSourceOffset != committedView->viewAddressSourceOffset ||
         !SameBindlessBufferRange(oldView->srv, committedView->srv))) {
        heap.BumpBindlessDirectBufferEpoch(index);
    }
    return oldView;
}

auto ScarlettDescriptorBridge::StoreNativeViewLocked(
    Heap& heap, UINT index, std::shared_ptr<NativeView> newView) const -> std::shared_ptr<const NativeView>
{
    if (newView) {
        newView->isBindlessUmaCandidate =
            // A projected view retained in staging can be copied into a
            // direct slot. Preserve its candidacy with the shared record.
            (index < heap.DirectVisibleCount() || newView->projection.token != 0ull) &&
            IsDirectBufferSrvView(*newView) && IsBindlessUmaBufferCandidate(newView->resource.Get());
    }
    return StoreNativeViewLocked(heap, index, std::shared_ptr<const NativeView>(std::move(newView)));
}

auto ScarlettDescriptorBridge::StoreNativeViewLocked(
    Heap& heap, UINT index, std::shared_ptr<const NativeView> newView) const -> std::shared_ptr<const NativeView>
{
    heap.BumpTableMutationGen(index, 1u);
    auto& stripe = heap.ViewStripe(index);
    auto [entry, inserted] = stripe.views.try_emplace(index);
    (void)inserted;
    return CommitNativeViewSlotLocked(heap, index, entry, std::move(newView));
}

auto ScarlettDescriptorBridge::ResetNativeViewLocked(Heap& heap, UINT index) const noexcept -> std::shared_ptr<const NativeView>
{
    std::shared_ptr<const NativeView> removed;
    heap.BumpTableMutationGen(index, 1u);
    if (heap.slotQuickKeys_.empty()) return removed;
    heap.slotQuickKeys_[index].store(0u, std::memory_order_release);
    if (stride_layout::IsTextureUav(heap.GetSlotEncodedStride(index))) heap.SetEncodedStride(index, 0u);
    heap.SetDirty(index, false);
    auto& stripe = heap.ViewStripe(index);
    const bool isDirect = index < heap.DirectVisibleCount();
    if (const auto viewIt = stripe.views.find(index); viewIt != stripe.views.end()) {
        removed = std::move(viewIt->second);
        stripe.views.erase(viewIt);
        if (removed) {
            if (isDirect && IsDirectTextureView(removed.get())) heap.UpdateDirectTextureSlot(index, false);
            if (isDirect && removed->cbvSnapshot) {
                stripe.cbvSnapshotCount.fetch_sub(1u, std::memory_order_release);
                if (removed->cbvTitleAddr != 0ull && removed->cbvTitleSize != 0u) {
                    for (size_t ti = 0u; ti < stripe.titleCbvSlots.size(); ++ti) {
                        if (stripe.titleCbvSlots[ti] == index) {
                            stripe.titleCbvSlots[ti] = stripe.titleCbvSlots.back();
                            stripe.titleCbvSlots.pop_back();
                            break;
                        }
                    }
                    stripe.titleCbvCount.fetch_sub(1u, std::memory_order_release);
                    heap.directTitleCbvCount_.fetch_sub(1u, std::memory_order_release);
                    heap.directTitleCbvTopologyEpoch_.fetch_add(1ull, std::memory_order_release);
                }
            }
            if (isDirect && removed->isBindlessUmaCandidate) {
                heap.UpdateDirectBufferSrvStripeLocked(index, stripe, false);
            }
            UnindexNativeViewLocked(&heap, index, *removed);
        }
    }
    if (uint64_t* const mappedVa = heap.liveViewAddressMapped_.load(std::memory_order_acquire);
        mappedVa != nullptr && isDirect && index < Heap::kLiveViewAddressEntries) {
        mappedVa[index] = 0ull;
    }
    return removed;
}

bool ScarlettDescriptorBridge::IsBindlessUmaBufferCandidate(ID3D12Resource* res) const noexcept
{
    // GPU ownership can change while the descriptor stays bound.
    if (!res) return false;
    if (bindlessBufFilterFn_.load(std::memory_order_acquire) != nullptr) {
        BindlessBufferUmaFilterFn fn = nullptr;
        void* ctx = nullptr;
        {
            std::shared_lock lock(bindlessBufFilterLock_);
            fn = bindlessBufFilterFn_.load(std::memory_order_relaxed);
            ctx = bindlessBufFilterCtx_;
        }
        if (fn) return fn(ctx, res);
    }
    return true;
}

// --- CPU mirror token interning, pending-raw, inspection, and GPU resolution ---

auto ScarlettDescriptorBridge::EnsureCpuMirrorStore() noexcept -> CpuMirrorRecordStore*
{
    if (auto* existing = cpuMirrorStorePtr_.load(std::memory_order_acquire)) return existing;
    std::lock_guard<std::mutex> lock(cpuMirrorStoreInitMutex_);
    if (auto* existing = cpuMirrorStorePtr_.load(std::memory_order_acquire)) return existing;
    std::unique_ptr<CpuMirrorRecordStore> created(new (std::nothrow) CpuMirrorRecordStore());
    if (!created) return nullptr;
    CpuMirrorRecordStore* raw = created.get();
    cpuMirrorStore_ = std::move(created);
    cpuMirrorStorePtr_.store(raw, std::memory_order_release);
    return raw;
}

bool ScarlettDescriptorBridge::InternSrvMirrorToken(ID3D12Resource* resource,
                          const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                          UINT encodedStride, CpuMirrorToken& outToken,
                          const UavShadowEntry* uavShadow,
                          SrvMirrorTokenUsage usage,
                          UINT64 umaFallbackBufTitleVa,
                          UINT64 initialTitleVa,
                          UINT64 projectionToken,
                          const UmaBackingSpan& umaBacking,
                          UINT64 textureTitleAddr) const noexcept
{
    static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) <= 64u);
    outToken = {};
    CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store) return false;
    // Strip ephemeral read-only unaligned raw buffer shadowResource before interning
    // into the 1M-slot CpuMirrorRecordStore so transient per-frame raw SRV offsets never
    // pin thousands of shadow ID3D12Resources in VRAM; MaterializeCpuMirrorTokenIntoSlot
    // re-acquires the shadow on demand from the bounded UnalignedRawBufferShadowPool.
    ID3D12Resource* storeResource = resource;
    UavShadowEntry ephemeralShadow{};
    const UavShadowEntry* storeShadow = uavShadow;
    const bool stripEphemeralRawShadow =
        uavShadow != nullptr &&
        uavShadow->readOnly && !uavShadow->rawTwin &&
        uavShadow->shadowResource != nullptr &&
        uavShadow->sourceNativeResource != nullptr &&
        uavShadow->copyByteSize > 0ull &&
        resource == uavShadow->shadowResource.Get();
    if (stripEphemeralRawShadow) {
        storeResource = uavShadow->sourceNativeResource.Get();
        ephemeralShadow = *uavShadow;
        ephemeralShadow.shadowResource.Reset();
        storeShadow = &ephemeralShadow;
    }
    MirrorViewKey key{kCpuMirrorKindSrv, desc == nullptr, reinterpret_cast<uintptr_t>(storeResource), 0u};
    if (stripEphemeralRawShadow) {
        key.shadowSrcOffset = uavShadow->srcByteOffset;
        key.shadowCopyBytes = uavShadow->copyByteSize;
    }
    // A structured view can normalize to the same desktop RAW descriptor as
    // an explicit RAW view. Their shader-visible strides still differ.
    key.eagerEncodedStride = encodedStride;
    key.projection = {projectionToken ? initialTitleVa : textureTitleAddr, projectionToken};
    key.umaBackingRange = {umaBacking.begin, umaBacking.end};
    key.sparsePiece = umaBacking.retired.get();
    D3D12_SHADER_RESOURCE_VIEW_DESC norm{};
    PopulateMirrorViewKeyDesc(key, desc, norm, [](const auto& d) noexcept { return NormalizeSrvDesc(d); });
    const bool referencedByPendingRaw = usage != SrvMirrorTokenUsage::Title;
    // Protect ALL title-visible descriptors (textures, raw/typed/structured buffers)
    // from FIFO capacity eviction; only PendingRawCache records are evictable because
    // they can always be re-decoded from raw descriptor bytes on miss.
    const bool protectFromCapacityEviction = (usage != SrvMirrorTokenUsage::PendingRawCache);
    const auto res = store->Intern(
        key, pendingRawCacheEvictionEpoch_, storeResource, nullptr, {}, {}, desc ? &norm : nullptr, nullptr,
        encodedStride, nullptr, storeShadow, referencedByPendingRaw, umaFallbackBufTitleVa, initialTitleVa,
        protectFromCapacityEviction, umaBacking);
    return PublishInternedMirrorToken(
        PackKindAndGen(kCpuMirrorKindSrv, res.generation), encodedStride, res, outToken);
}

bool ScarlettDescriptorBridge::InternUavMirrorToken(ID3D12Resource* resource, ID3D12Resource* counter,
                          const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                          UINT encodedStride, CpuMirrorToken& outToken,
                          const UavShadowEntry* uavShadow,
                          bool referencedByPendingRaw,
                          UINT64 initialTitleVa,
                          UINT64 projectionToken, UINT64 counterProjectionToken,
                          bool protectFromCapacityEviction,
                          UINT64 textureTitleAddr) const noexcept
{
    static_assert(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) <= 64u);
    outToken = {};
    CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store) return false;
    // Pending buffer keys preserve the caller's stride, including zero.
    // Only image keys need the resolved writable tag before interning.
    if (desc && desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER)
        encodedStride = PublishedUavStride(resource, counter, desc, encodedStride, uavShadow);
    MirrorViewKey key{kCpuMirrorKindUav, desc == nullptr, reinterpret_cast<uintptr_t>(resource), reinterpret_cast<uintptr_t>(counter)};
    key.eagerEncodedStride = encodedStride;
    key.projection = {projectionToken ? initialTitleVa : textureTitleAddr, projectionToken, counterProjectionToken};
    D3D12_UNORDERED_ACCESS_VIEW_DESC norm{};
    PopulateMirrorViewKeyDesc(key, desc, norm, [](const auto& d) noexcept { return NormalizeUavDesc(d); });
    const auto res = store->Intern(
        key, pendingRawCacheEvictionEpoch_, resource, counter, {}, {}, nullptr, desc ? &norm : nullptr,
        encodedStride, nullptr, uavShadow, referencedByPendingRaw, 0ull, initialTitleVa,
        protectFromCapacityEviction);
    return PublishInternedMirrorToken(
        PackKindAndGen(kCpuMirrorKindUav, res.generation), encodedStride, res, outToken);
}

bool ScarlettDescriptorBridge::InternLazySrvMirrorToken(const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
                              const D3D12_SHADER_RESOURCE_VIEW_DESC* rawDesc,
                              UINT encodedStride, CpuMirrorToken& outToken,
                              bool protectFromCapacityEviction) const noexcept
{
    outToken = {};
    CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store || !lazyHandle) return false;
    MirrorViewKey key{kCpuMirrorKindLazySrv, rawDesc == nullptr, reinterpret_cast<uintptr_t>(lazyHandle.get()), 0u};
    D3D12_SHADER_RESOURCE_VIEW_DESC norm{};
    PopulateMirrorViewKeyDesc(key, rawDesc, norm, [](const auto& d) noexcept { return NormalizeSrvDesc(d); });
    const auto res = store->Intern(
        key, pendingRawCacheEvictionEpoch_, nullptr, nullptr, lazyHandle, {}, rawDesc ? &norm : nullptr, nullptr,
        encodedStride, nullptr, nullptr, false, 0ull, 0ull, protectFromCapacityEviction);
    return PublishInternedMirrorToken(
        PackKindAndGen(kCpuMirrorKindLazySrv, res.generation), encodedStride, res, outToken);
}

bool ScarlettDescriptorBridge::InternLazyUavMirrorToken(const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
                              const std::shared_ptr<ScarlettResourceLazyHandle>& counterLazyHandle,
                              ID3D12Resource* eagerCounter,
                              const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc,
                              UINT encodedStride, CpuMirrorToken& outToken,
                              bool protectFromCapacityEviction) const noexcept
{
    outToken = {};
    CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store || !lazyHandle) return false;
    MirrorViewKey key{
        kCpuMirrorKindLazyUav, rawDesc == nullptr, reinterpret_cast<uintptr_t>(lazyHandle.get()),
        counterLazyHandle ? reinterpret_cast<uintptr_t>(counterLazyHandle.get()) : reinterpret_cast<uintptr_t>(eagerCounter)};
    D3D12_UNORDERED_ACCESS_VIEW_DESC norm{};
    PopulateMirrorViewKeyDesc(key, rawDesc, norm, [](const auto& d) noexcept { return NormalizeUavDesc(d); });
    const auto res = store->Intern(
        key, pendingRawCacheEvictionEpoch_, nullptr, eagerCounter, lazyHandle, counterLazyHandle, nullptr,
        rawDesc ? &norm : nullptr, encodedStride, nullptr, nullptr, false, 0ull, 0ull,
        protectFromCapacityEviction);
    return PublishInternedMirrorToken(
        PackKindAndGen(kCpuMirrorKindLazyUav, res.generation), encodedStride, res, outToken);
}

bool ScarlettDescriptorBridge::InternDeferredUmaTexMirrorToken(const DeferredUmaTexMirrorDesc& deferredDesc,
                                     CpuMirrorToken& outToken,
                                     bool protectFromCapacityEviction) const noexcept
{
    static_assert(sizeof(DeferredUmaTexKeyPayload) <= sizeof(MirrorViewKey::descBytes));
    outToken = {};
    CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store || deferredDesc.titleAddr == 0ull || deferredDesc.backingBytes == 0ull) return false;
    MirrorViewKey key{kCpuMirrorKindDeferredUmaTex, false, deferredDesc.titleAddr, deferredDesc.backingBytes};
    DeferredUmaTexKeyPayload payload{};
    payload.scarlettAlignment = deferredDesc.scarlettDesc.Alignment;
    payload.scarlettWidth = deferredDesc.scarlettDesc.Width;
    payload.createFmt = static_cast<uint32_t>(deferredDesc.createFmt);
    payload.viewFmt = static_cast<uint32_t>(deferredDesc.viewFmt);
    payload.expectedDim = static_cast<uint32_t>(deferredDesc.expectedDim);
    payload.viewDim = static_cast<uint32_t>(deferredDesc.viewDim);
    payload.width = deferredDesc.width;
    payload.height = deferredDesc.height;
    payload.mostDetailedMip = deferredDesc.mostDetailedMip;
    payload.srvMipLevels = deferredDesc.srvMipLevels;
    payload.minResidentMip = deferredDesc.minResidentMip;
    const float normLod = (deferredDesc.minLodClamp == 0.0f) ? 0.0f : deferredDesc.minLodClamp;
    std::memcpy(&payload.minLodClampBits, &normLod, sizeof(payload.minLodClampBits));
    payload.shader4ComponentMapping = deferredDesc.shader4ComponentMapping;
    payload.scarlettDim = static_cast<uint32_t>(deferredDesc.scarlettDesc.Dimension);
    payload.scarlettHeight = deferredDesc.scarlettDesc.Height;
    payload.scarlettFormat = static_cast<uint32_t>(deferredDesc.scarlettDesc.Format);
    payload.scarlettSampleCount = deferredDesc.scarlettDesc.SampleDesc.Count;
    payload.scarlettSampleQuality = deferredDesc.scarlettDesc.SampleDesc.Quality;
    payload.scarlettLayout = static_cast<uint32_t>(deferredDesc.scarlettDesc.Layout);
    payload.scarlettFlags = static_cast<uint32_t>(deferredDesc.scarlettDesc.Flags);
    payload.depthOrArray = deferredDesc.depthOrArray;
    payload.mipLevels = deferredDesc.mipLevels;
    payload.scarlettDepthOrArray = deferredDesc.scarlettDesc.DepthOrArraySize;
    payload.scarlettMipLevels = deferredDesc.scarlettDesc.MipLevels;
    key.descLen = static_cast<uint32_t>(sizeof(payload));
    std::memcpy(key.descBytes.data(), &payload, sizeof(payload));
    const auto res = store->Intern(
        key, pendingRawCacheEvictionEpoch_, nullptr, nullptr, {}, {}, nullptr, nullptr, 0u, &deferredDesc,
        nullptr, false, 0ull, 0ull, protectFromCapacityEviction);
    return PublishInternedMirrorToken(
        PackKindAndGen(kCpuMirrorKindDeferredUmaTex, res.generation), 0u, res, outToken);
}

bool ScarlettDescriptorBridge::PreMaterializeDeferredUmaTexToken(const CpuMirrorToken& tok,
                                       ComPtr<ID3D12Resource>& outRes,
                                       D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc,
                                       UINT64* outTitleAddr, bool allowCreate,
                                       HRESULT* outHr, UINT64* outBackingBytes) const noexcept
{
    outRes.Reset();
    outSrvDesc = {};
    if (outTitleAddr) *outTitleAddr = 0ull;
    if (outBackingBytes) *outBackingBytes = 0ull;
    if (outHr) *outHr = E_INVALIDARG;
    if (tok.magic != kCpuMirrorTokenMagic || UnpackKind(tok.kindAndGen) != kCpuMirrorKindDeferredUmaTex) return false;
    const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    const auto rec = store ? store->Lookup(tok.view.recordId, UnpackGen(tok.kindAndGen)) : nullptr;
    if (!rec || rec->kind != kCpuMirrorKindDeferredUmaTex || !rec->deferredUmaTex) return false;
    if (outTitleAddr) *outTitleAddr = rec->deferredUmaTex->titleAddr;
    if (outBackingBytes) *outBackingBytes = rec->deferredUmaTex->backingBytes;
    return TryInvokeDeferredTexMat(
        deferredTexMatFn_, deferredTexMatLock_, deferredTexMatCtx_,
        *rec->deferredUmaTex, allowCreate, outRes, outSrvDesc, outHr);
}

ID3D12Resource* ScarlettDescriptorBridge::GetOrCreateLazyUavTagBuffer(UINT64& outMaxSlots) noexcept
{
    if (ID3D12Resource* existing = lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
        outMaxSlots = lazyUavTagMaxSlots_.load(std::memory_order_relaxed);
        return existing;
    }
    std::lock_guard<std::mutex> lock(lazyUavTagMutex_);
    if (!lazyUavTagBuffer_ && device_) {
        constexpr UINT64 kReservedBytes = 16ull << 20u;
        constexpr UINT64 kFallbackBytes = 64ull << 10u;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kReservedBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> created;
        UINT64 bytes = kReservedBytes;
        HRESULT hr = device_->CreateReservedResource(
            &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(hr) || !created) {
            created.Reset();
            desc.Width = kFallbackBytes;
            bytes = kFallbackBytes;
            const D3D12_HEAP_PROPERTIES defaultHeap{
                D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0u, 0u};
            hr = device_->CreateCommittedResource(
                &defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(created.GetAddressOf()));
        }
        if (SUCCEEDED(hr) && created) {
            static_cast<void>(created->SetName(L"Scarlett lazy UAV tag buffer"));
            lazyUavTagMaxSlots_.store(bytes / 4ull, std::memory_order_relaxed);
            lazyUavTagBuffer_ = std::move(created);
            lazyUavTagBufferPtr_.store(lazyUavTagBuffer_.Get(), std::memory_order_release);
        }
    }
    outMaxSlots = lazyUavTagMaxSlots_.load(std::memory_order_relaxed);
    return lazyUavTagBuffer_.Get();
}

auto ScarlettDescriptorBridge::LookupCpuMirrorViewRecord(const CpuMirrorToken& tok) const noexcept
    -> std::shared_ptr<const MirrorViewRecord>
{
    if (tok.magic != kCpuMirrorTokenMagic || IsPendingRawToken(tok)) return nullptr;
    const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    auto record = store ? store->Lookup(tok.view.recordId, UnpackGen(tok.kindAndGen)) : nullptr;
    return (record && record->kind == UnpackKind(tok.kindAndGen)) ? record : nullptr;
}

bool ScarlettDescriptorBridge::IsCpuMirrorTokenLive(const CpuMirrorToken& tok) const noexcept
{
    if (tok.magic != kCpuMirrorTokenMagic || UnpackGen(tok.kindAndGen) == 0u) return false;
    if (UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv) return UnpackGen(tok.kindAndGen) == CbvTokenCheck(tok);
    if (IsPendingRawToken(tok)) return false;
    const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    return store != nullptr && store->IsRecordLiveWithKind(
        tok.view.recordId, UnpackGen(tok.kindAndGen), UnpackKind(tok.kindAndGen));
}

uint64_t ScarlettDescriptorBridge::HashPendingRawBytes(bool isUav, const void* resBytes, uint8_t resLen,
                                    const void* viewBytes, uint8_t viewLen) noexcept
{
    uint64_t h = (isUav ? 0xD6E8FEB86659FD93ull : 0x9E3779B97F4A7C15ull) ^
        (uint64_t{resLen} << 8u) ^ uint64_t{viewLen};
    auto mixBuf = [&](const void* ptr, uint8_t len) noexcept {
        const auto* p = static_cast<const uint8_t*>(ptr);
        uint8_t off = 0u;
        while (off + 8u <= len) {
            uint64_t w = 0ull;
            std::memcpy(&w, p + off, 8u);
            h = (h ^ w) * 0xBF58476D1CE4E5B9ull;
            h ^= h >> 31u;
            off = static_cast<uint8_t>(off + 8u);
        }
        if (off < len) {
            uint64_t tail = 0ull;
            std::memcpy(&tail, p + off, len - off);
            h = (h ^ tail) * 0x94D049BB133111EBull;
            h ^= h >> 27u;
        }
    };
    mixBuf(resBytes, resLen);
    mixBuf(viewBytes, viewLen);
    return h;
}

ScarlettDescriptorBridge::CpuMirrorToken ScarlettDescriptorBridge::BuildPendingRawMirrorToken(uint64_t heapId, UINT slotIndex, uint64_t seq,
                                                 bool isUav, uint64_t contentHash) noexcept
{
    CpuMirrorToken tok{};
    tok.magic = kCpuMirrorTokenMagic;
    uint32_t gen28 = static_cast<uint32_t>(seq & 0x0FFFFFFFull);
    if (gen28 == 0u) gen28 = 1u;
    tok.kindAndGen = PackKindAndGen(isUav ? kCpuMirrorKindLazyUav : kCpuMirrorKindLazySrv, gen28);
    tok.view.recordId = kPendingRawRecordFlag | (slotIndex & 0x7FFFFFFFu);
    tok.view.encodedStride = static_cast<uint32_t>(heapId & 0xFFFFFFFFull);
    tok.view.contentHash = contentHash;
    tok.view.reserved = seq;
    return tok;
}

uint32_t ScarlettDescriptorBridge::AllocatePendingRawLocalSeq() const noexcept
{
    struct TlSeqBatch {
        const ScarlettDescriptorBridge* owner = nullptr;
        uint32_t next = 0u;
        uint32_t remaining = 0u;
    };
    static thread_local TlSeqBatch tlBatch{};
    constexpr uint32_t kBatch = 256u;
    if (tlBatch.owner != this || tlBatch.remaining == 0u) {
        uint32_t base = static_cast<uint32_t>(nextPendingRawSeq_.fetch_add(kBatch, std::memory_order_relaxed));
        if (base == 0u) {
            base = static_cast<uint32_t>(nextPendingRawSeq_.fetch_add(kBatch, std::memory_order_relaxed));
            if (base == 0u) base = 1u;
        }
        tlBatch = {this, base, kBatch};
    }
    const uint32_t id = tlBatch.next++;
    --tlBatch.remaining;
    return id != 0u ? id : AllocatePendingRawLocalSeq();
}

ScarlettDescriptorBridge::Heap* ScarlettDescriptorBridge::FindHeapByLowIdLocked(uint32_t heapIdLow) const noexcept
{
    if (heapIdLow == 0u) return nullptr;
    for (Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
        if (heap && static_cast<uint32_t>(heap->heapId_ & 0xFFFFFFFFull) == heapIdLow) return heap;
    }
    return nullptr;
}

ScarlettDescriptorBridge::Heap* ScarlettDescriptorBridge::FindHeapByIdLocked(uint64_t heapId) const noexcept
{
    if (heapId == 0ull) return nullptr;
    for (Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
        if (heap && heap->heapId_ == heapId) return heap;
    }
    return nullptr;
}

void ScarlettDescriptorBridge::ClearPendingRawSlot(Heap& heap, UINT index) const noexcept
{
    Heap::PendingRawSlot* slot = heap.GetPendingRawSlot(index);
    if (!slot) return;
    std::unique_lock stripeLock(heap.PendingRawStripe(index).lock);
    if (slot->state == Heap::kPendingStateEmpty && !heap.IsPendingRawDirty(index)) return;
    slot->state = Heap::kPendingStateEmpty;
    std::atomic_ref<uint64_t>(slot->seq).store(0ull, std::memory_order_release);
    slot->cachedMirrorToken = CpuMirrorToken{};
    heap.ClearPendingRawDirty(index);
    heap.ClearDeferredTexPending(index);
}

void ScarlettDescriptorBridge::ClearPendingRawRange(Heap& heap, UINT index, UINT count) const noexcept
{
    if (!heap.pendingRawPages_ || count == 0u || index >= heap.LogicalCount()) return;
    const UINT clamped = (std::min)(count, heap.LogicalCount() - index);
    for (UINT i = 0u; i < clamped; ++i) ClearPendingRawSlot(heap, index + i);
}

bool ScarlettDescriptorBridge::InternTokenFromPendingResult(const PendingRawMaterializeResult& res,
                                  CpuMirrorToken& outToken, SrvMirrorTokenUsage usage) const noexcept
{
    outToken = {};
    if (!res.ok || res.umaBacking.IsRetired()) return false;
    const auto markPendingRawRecord = [&](const CpuMirrorToken& tok) noexcept {
        if (const auto rec = LookupCpuMirrorViewRecord(tok)) {
            if (!rec->referencedByPendingRaw.load(std::memory_order_relaxed)) {
                rec->referencedByPendingRaw.store(true, std::memory_order_release);
            }
            if (res.umaFallbackBufTitleVa != 0ull &&
                rec->umaFallbackBufTitleVa.load(std::memory_order_relaxed) == 0ull) {
                rec->umaFallbackBufTitleVa.store(res.umaFallbackBufTitleVa, std::memory_order_release);
            }
        }
    };
    const bool protectFromEviction = (usage != SrvMirrorTokenUsage::PendingRawCache);
    if (res.resolvedMirrorToken.magic == kCpuMirrorTokenMagic) {
        const auto& token = res.resolvedMirrorToken;
        if (protectFromEviction) {
            auto* const store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
            if (!store || !store->ProtectTitleRecord(token)) return false;
        }
        outToken = res.resolvedMirrorToken;
        markPendingRawRecord(outToken);
        return true;
    }
    if (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) return false;
    bool interned = false;
    bool metaAlreadyApplied = false;
    if (res.isDeferredUmaTex) {
        interned = InternDeferredUmaTexMirrorToken(res.deferredUmaTex, outToken, protectFromEviction);
    } else if (res.isUav) {
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* descPtr = res.useDefaultDesc ? nullptr : &res.uavDesc;
        const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(descPtr);
        const UavShadowEntry* shadowPtr = res.uavShadow.shadowResource ? &res.uavShadow : nullptr;
        if (res.resource) {
            ComPtr<ScarlettResource> sr = res.resourceIsNativeUnwrapped
                ? ComPtr<ScarlettResource>{}
                : ScarlettResource::AcquireFromResource(res.resource.Get());
            if (sr) {
                if (!sr->IsMaterialized()) {
                    std::shared_ptr<ScarlettResourceLazyHandle> counterHandle;
                    ID3D12Resource* eagerCounter = res.counter.Get();
                    if (eagerCounter) {
                        if (ComPtr<ScarlettResource> csr = ScarlettResource::AcquireFromResource(eagerCounter)) {
                            if (!csr->IsMaterialized() || csr->HasBufferProjection()) {
                                counterHandle = csr->GetLazyHandle();
                                if (!counterHandle) return false;
                                eagerCounter = nullptr;
                            } else {
                                eagerCounter = csr->NativeResourceIfMaterialized();
                            }
                        }
                    }
                    interned = InternLazyUavMirrorToken(
                        sr->GetLazyHandle(), counterHandle, eagerCounter, descPtr, stride, outToken,
                        protectFromEviction);
                } else if (ID3D12Resource* const native = sr->NativeResourceIfMaterialized()) {
                    interned = InternUavMirrorToken(
                        native, res.counter.Get(), descPtr, stride, outToken,
                        shadowPtr, /*referencedByPendingRaw=*/true, res.knownTitleVa,
                        res.projectionToken, res.counterProjectionToken, protectFromEviction);
                    metaAlreadyApplied = true;
                }
            } else {
                interned = InternUavMirrorToken(
                    res.resource.Get(), res.counter.Get(), descPtr, stride, outToken,
                    shadowPtr, /*referencedByPendingRaw=*/true, res.knownTitleVa,
                    res.projectionToken, res.counterProjectionToken, protectFromEviction);
                metaAlreadyApplied = true;
            }
        } else if (res.isNull && descPtr && !res.counter && !shadowPtr) {
            interned = InternUavMirrorToken(
                nullptr, nullptr, descPtr, 0u, outToken, nullptr, true, 0ull, 0ull, 0ull, protectFromEviction);
            metaAlreadyApplied = true;
        }
    } else {
        const D3D12_SHADER_RESOURCE_VIEW_DESC* descPtr = res.useDefaultDesc ? nullptr : &res.srvDesc;
        const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(descPtr);
        const UavShadowEntry* shadowPtr = res.uavShadow.shadowResource ? &res.uavShadow : nullptr;
        if (res.resource) {
            ComPtr<ScarlettResource> sr = res.resourceIsNativeUnwrapped
                ? ComPtr<ScarlettResource>{}
                : ScarlettResource::AcquireFromResource(res.resource.Get());
            if (sr) {
                if (!sr->IsMaterialized()) {
                    interned = InternLazySrvMirrorToken(
                        sr->GetLazyHandle(), descPtr, stride, outToken, protectFromEviction);
                } else {
                    interned = InternSrvMirrorToken(
                        sr->NativeResourceIfMaterialized(), descPtr, stride, outToken, shadowPtr,
                        usage, res.umaFallbackBufTitleVa, res.knownTitleVa, res.projectionToken,
                        res.UmaBackingForPublish());
                    metaAlreadyApplied = true;
                }
            } else {
                interned = InternSrvMirrorToken(
                    res.resource.Get(), descPtr, stride, outToken, shadowPtr,
                    usage, res.umaFallbackBufTitleVa, res.knownTitleVa, res.projectionToken,
                    res.UmaBackingForPublish());
                metaAlreadyApplied = true;
            }
        } else if (descPtr) {
            interned = InternSrvMirrorToken(nullptr, descPtr, 0u, outToken, nullptr, usage);
            metaAlreadyApplied = true;
        }
    }
    if (interned && !metaAlreadyApplied) markPendingRawRecord(outToken);
    return interned;
}

void ScarlettDescriptorBridge::FinishPendingRawNativeSlotLocked(Heap& heap, UINT slot, uint64_t expectedSeq,
                                      uint64_t expectedGuardEpoch, uint16_t guardVaShard,
                                      const CpuMirrorToken* materializedToken,
                                      const PendingRawEpochStamp* stamp) const noexcept
{
    std::unique_lock pendingLock(heap.PendingRawStripe(slot).lock);
    auto* entry = heap.GetPendingRawSlot(slot);
    if (entry && entry->seq == expectedSeq &&
        IsPendingRawGuardCurrent(guardVaShard, expectedGuardEpoch)) {
        if (materializedToken && materializedToken->magic == kCpuMirrorTokenMagic) {
            entry->cachedMirrorToken = *materializedToken;
            if (stamp && stamp->epoch != 0ull) {
                entry->SetMaterializedEpoch(
                    stamp->epoch, stamp->epochMode, stamp->vaShard, stamp->nullRetryBucket);
            } else {
                const uint8_t mode = (guardVaShard < kPendingRawVaShardCount)
                    ? kPendingRawEpochModeShardOk
                    : (guardVaShard == kPendingRawVaShardZeroVa
                           ? kPendingRawEpochModeZeroVa
                           : (guardVaShard == kPendingRawVaShardGlobal
                                  ? kPendingRawEpochModeGlobalInv
                                  : kPendingRawEpochModeTopology));
                const uint8_t sh = (guardVaShard < kPendingRawVaShardCount)
                    ? static_cast<uint8_t>(guardVaShard) : 0u;
                entry->SetMaterializedEpoch(expectedGuardEpoch, mode, sh, 0u);
            }
            entry->state = Heap::kPendingStateMaterializedOk;
        }
        heap.ClearPendingRawDirty(slot);
        // If the active VA guard epoch advanced between validation and retirement, keep queued.
        if (!IsPendingRawGuardCurrent(guardVaShard, expectedGuardEpoch)) heap.SetPendingRawDirty(slot);
    }
}

UINT ScarlettDescriptorBridge::MaterializePendingRawRangeLocked(Heap& heap, UINT index, UINT count,
                                      bool allowDeferredTexCreate, LONGLONG qpcBudgetTicks,
                                      UINT maxDeferredCreates) const noexcept
{
    if (count == 0u || index >= heap.LogicalCount() ||
        !heap.pendingRawDirtyBits_ || heap.pendingRawDirtyCount_.load(std::memory_order_acquire) == 0ull) {
        return 0u;
    }
    const UINT clamped = (std::min)(count, heap.LogicalCount() - index);
    const UINT last = index + clamped - 1u;
    const UINT firstWord = index >> 6u;
    const UINT lastWord = (std::min)(last >> 6u, heap.pendingRawDirtyWordCount_ - 1u);
    UINT materializedCount = 0u;
    bool curAllowDeferredCreate = allowDeferredTexCreate;
    UINT deferredCreates = 0u;
    LARGE_INTEGER budgetStartQpc{};
    bool hasBudgetStart = false;
    std::array<UINT, 64u> contendedSlots{};
    size_t contendedCount = 0u;
    bool contendedOverflow = false;
    const bool useParallelSteal = (clamped > 64u);
    const bool fullDirectRange = (index == 0u && clamped == heap.DirectVisibleCount());
    const auto rangeDirtyZero = [&]() noexcept -> bool {
        return heap.pendingRawDirtyCount_.load(std::memory_order_acquire) == 0ull ||
               (fullDirectRange && heap.directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) == 0ull);
    };
    const auto handleSlot = [&](UINT slot, bool tryClaimOnly) noexcept {
        if (!heap.IsPendingRawDirty(slot)) return;
        bool attemptedTexCreate = false;
        bool visited = false;
        bool wasContended = false;
        (void)MaterializePendingRawSlotLocked(
            heap, slot, true, nullptr, nullptr, curAllowDeferredCreate, &attemptedTexCreate, 0ull, &visited,
            tryClaimOnly, tryClaimOnly ? &wasContended : nullptr);
        if (wasContended) {
            if (contendedCount < contendedSlots.size()) {
                contendedSlots[contendedCount++] = slot;
            } else {
                // Never stall mid-Pass-1 on contendedSlots overflow; finish stealing uncontended
                // slots first and let Pass 2 drain any slots still dirty after Pass 1.
                contendedOverflow = true;
            }
        }
        if (visited) ++materializedCount;
        if (attemptedTexCreate && curAllowDeferredCreate) {
            ++deferredCreates;
            if (deferredCreates >= maxDeferredCreates) {
                curAllowDeferredCreate = false;
            } else if (qpcBudgetTicks > 0LL) {
                if (!hasBudgetStart) {
                    QueryPerformanceCounter(&budgetStartQpc);
                    hasBudgetStart = true;
                } else if ((deferredCreates & 3u) == 0u) {
                    LARGE_INTEGER nowQpc{};
                    QueryPerformanceCounter(&nowQpc);
                    if (nowQpc.QuadPart - budgetStartQpc.QuadPart >= qpcBudgetTicks) {
                        curAllowDeferredCreate = false;
                    }
                }
            }
        }
    };
    const auto processWord = [&](UINT w, bool tryClaimOnly) noexcept {
        const UINT wordBase = w << 6u;
        const UINT loBit = (w == firstWord) ? (index & 63u) : 0u;
        const UINT hiBit = (w == lastWord) ? (last & 63u) : 63u;
        const uint64_t loMask = (~0ull) << loBit;
        const uint64_t hiMask = (hiBit >= 63u) ? ~0ull : ((uint64_t{1} << (hiBit + 1u)) - 1ull);
        uint64_t pending = heap.ReadPendingRawDirtyWord(w, loMask & hiMask);
        while (pending != 0ull) {
            const UINT slot = wordBase + static_cast<UINT>(std::countr_zero(pending));
            pending &= pending - 1ull;
            handleSlot(slot, tryClaimOnly);
        }
    };
    const auto scanDirtyRange = [&](bool tryClaimOnly) noexcept {
        if (heap.pendingRawDirtyL0Bits_ != nullptr && heap.pendingRawDirtyL0WordCount_ > 0u &&
            (lastWord - firstWord) >= 16u) {
            const UINT firstL0 = firstWord >> 6u;
            const UINT lastL0 = (std::min)(lastWord >> 6u, heap.pendingRawDirtyL0WordCount_ - 1u);
            const UINT l0Span = (lastL0 - firstL0) + 1u;
            const UINT l0Offset = (useParallelSteal && l0Span > 1u)
                ? static_cast<UINT>(descriptor_bridge_detail::BridgeThreadStripeSeed() % l0Span)
                : 0u;
            for (UINT step = 0u; step < l0Span; ++step) {
                if (rangeDirtyZero()) break;
                const UINT l0 = firstL0 + ((step + l0Offset) % l0Span);
                uint64_t l0Bits = heap.pendingRawDirtyL0Bits_[l0].load(std::memory_order_acquire);
                while (l0Bits != 0ull) {
                    const UINT w = (l0 << 6u) + static_cast<UINT>(std::countr_zero(l0Bits));
                    l0Bits &= l0Bits - 1ull;
                    if (w >= firstWord && w <= lastWord) processWord(w, tryClaimOnly);
                }
            }
        } else {
            for (UINT w = firstWord; w <= lastWord; ++w) {
                if (rangeDirtyZero()) break;
                processWord(w, tryClaimOnly);
            }
        }
    };
    scanDirtyRange(useParallelSteal);
    // Pass 2: drain any slots that were actively claimed by another worker during Pass 1
    // so every pre-existing dirty slot is guaranteed published before returning.
    // Stagger start index per thread so waiters do not convoy on contendedSlots[0].
    if (!rangeDirtyZero()) {
        if (contendedCount != 0u) {
            const size_t startIdx = static_cast<size_t>(
                descriptor_bridge_detail::BridgeThreadStripeSeed() % contendedCount);
            for (size_t k = 0u; k < contendedCount; ++k) {
                if (rangeDirtyZero()) break;
                handleSlot(contendedSlots[(startIdx + k) % contendedCount], false);
            }
        }
        if (contendedOverflow && !rangeDirtyZero()) {
            scanDirtyRange(false);
        }
    }
    if (materializedCount != 0u) {
        descriptor_bridge_detail::CountRawDescriptorWork(
            descriptor_bridge_detail::RawDescriptorWork::MatVisit, materializedCount);
    }
    return materializedCount;
}

void ScarlettDescriptorBridge::InspectCpuMirrorSrv(const CpuMirrorToken& token,
                         D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                         ComPtr<ID3D12Resource>& resource, UINT64* outTitleVa) const noexcept
{
    desc = {};
    resource.Reset();
    if (outTitleVa) *outTitleVa = 0ull;
    if (token.magic != kCpuMirrorTokenMagic) return;
    std::shared_ptr<const MirrorViewRecord> record;
    if (IsPendingRawToken(token)) {
        CpuMirrorToken resolved{};
        if (UnpackKind(token.kindAndGen) != kCpuMirrorKindLazySrv ||
            !ResolvePendingRawToken(token, true, resolved, nullptr, &record)) {
            return;
        }
    } else {
        record = LookupCpuMirrorViewRecord(token);
    }
    if (!record) return;
    const uint8_t kind = record->kind;
    if (kind == kCpuMirrorKindDeferredUmaTex) {
        if (!record->deferredUmaTex) return;
        ComPtr<ID3D12Resource> res;
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        if (TryInvokeDeferredTexMat(
                deferredTexMatFn_, deferredTexMatLock_, deferredTexMatCtx_,
                *record->deferredUmaTex, false, res, srvDesc)) {
            desc = srvDesc;
            resource = std::move(res);
            if (outTitleVa) *outTitleVa = record->deferredUmaTex->titleAddr;
        }
        return;
    }
    if (kind != kCpuMirrorKindSrv && kind != kCpuMirrorKindLazySrv) return;
    desc = record->srv;
    if (kind == kCpuMirrorKindLazySrv && record->lazyHandle) {
        if (const auto proxy = record->lazyHandle->AcquireStrong()) {
            const auto binding = proxy->SnapshotNativeBufferBinding();
            PendingRawMaterializeResult projected{};
            const HRESULT hr = PrepareProjectedSrv(
                binding, record->useDefaultDesc ? nullptr : &record->srv, projected);
            resource = binding.native;
            if (hr == S_OK) {
                desc = projected.srvDesc;
                resource = std::move(projected.resource);
            } else if (FAILED(hr)) {
                resource.Reset();
            }
            if (resource && outTitleVa) *outTitleVa = TextureViewTitleAddress(proxy.Get());
        }
        // Do not expose the authored descriptor as a live view on failure.
        if (!resource) desc = {};
    } else {
        resource = record->resource;
        if (resource && outTitleVa) *outTitleVa = record->projection.titleVa;
    }
}

HRESULT ScarlettDescriptorBridge::InspectLazyProjectedUav(const MirrorViewRecord& record,
    const ScarlettResource::NativeBufferBinding& binding, PendingRawMaterializeResult& result) const noexcept
{
    if (!binding.origin && !record.counterLazyHandle && !record.counter) return S_FALSE;
    auto counterProxy = record.counterLazyHandle ? record.counterLazyHandle->AcquireStrong() :
        ScarlettResource::AcquireFromResource(record.counter.Get());
    if (record.counterLazyHandle && !counterProxy) return E_PENDING;
    const auto counterBinding = counterProxy ? counterProxy->SnapshotNativeBufferBinding() :
        ScarlettResource::NativeBufferBinding{record.counter};
    if ((record.counterLazyHandle || record.counter) && !counterBinding.native) return E_PENDING;
    return PrepareProjectedUav(binding, counterBinding,
        record.useDefaultDesc ? nullptr : &record.uav, result);
}

auto ScarlettDescriptorBridge::InspectCpuMirrorUav(const CpuMirrorToken& token,
    D3D12_UNORDERED_ACCESS_VIEW_DESC& desc, ComPtr<ID3D12Resource>& resource,
    bool* mayHaveCounter) const noexcept -> UavMirrorInspection
{
    desc = {};
    resource.Reset();
    if (mayHaveCounter) *mayHaveCounter = true;
    if (token.magic != kCpuMirrorTokenMagic) return UavMirrorInspection::Unresolved;
    CpuMirrorToken effectiveToken = token;
    if (IsPendingRawToken(token)) {
        if (UnpackKind(token.kindAndGen) != kCpuMirrorKindLazyUav) return UavMirrorInspection::Unresolved;
        CpuMirrorToken resolved{};
        if (!ResolvePendingRawToken(token, true, resolved, nullptr)) return UavMirrorInspection::Unresolved;
        effectiveToken = resolved;
    }
    const auto kind = UnpackKind(effectiveToken.kindAndGen);
    if (kind != kCpuMirrorKindUav && kind != kCpuMirrorKindLazyUav) return UavMirrorInspection::Unresolved;
    const auto record = LookupCpuMirrorViewRecord(effectiveToken);
    if (!record) return UavMirrorInspection::Unresolved;
    desc = record->uav;
    // Structured views have a counter only when creation supplied a separate
    // resource, including a lazy counter whose native backing is not ready.
    if (mayHaveCounter) *mayHaveCounter = record->counter || record->counterLazyHandle;
    if (kind == kCpuMirrorKindLazyUav && record->lazyHandle) {
        const auto proxy = record->lazyHandle->AcquireStrong();
        const auto binding = proxy ? proxy->SnapshotNativeBufferBinding() : ScarlettResource::NativeBufferBinding{};
        resource = binding.native;
        if (resource) {
            PendingRawMaterializeResult projected{};
            const HRESULT hr = InspectLazyProjectedUav(*record, binding, projected);
            if (hr == S_OK) {
                desc = projected.uavDesc;
                resource = std::move(projected.resource);
            } else if (FAILED(hr)) {
                resource.Reset();
            }
        }
        if (!resource) desc = {};
    } else {
        resource = record->resource;
    }
    if (resource) return UavMirrorInspection::Resource;
    // An eager mirror record with a typed descriptor and no backing is materialized
    // with a null resource. Its reads are zero and its writes are discarded by D3D12.
    if (kind == kCpuMirrorKindUav && !record->useDefaultDesc &&
        record->uav.ViewDimension != D3D12_UAV_DIMENSION_UNKNOWN &&
        !record->lazyHandle && !record->counter && !record->counterLazyHandle &&
        !record->uavShadow.shadowResource && !record->uavShadow.sourceNativeResource) {
        return UavMirrorInspection::TypedNull;
    }
    return UavMirrorInspection::Unresolved;
}

auto ScarlettDescriptorBridge::InspectStagedGpuUav(UINT64 titleGpuHandle, ID3D12DescriptorHeap* visibleHeap,
    D3D12_UNORDERED_ACCESS_VIEW_DESC& desc, ComPtr<ID3D12Resource>& resource,
    UINT* encodedStride) const noexcept -> UavMirrorInspection
{
    if (encodedStride) *encodedStride = 0;
    CpuMirrorToken token{};
    {
        BridgeSharedLockGuard lock(*this);
        for (const Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
            if (heap->visible_.Get() != visibleHeap) continue;
            UINT slot = 0u;
            const auto matched = std::find_if(heap->gpuRanges_.begin(), heap->gpuRanges_.end(),
                [&](const auto& range) { return range.Index(titleGpuHandle, 1u, slot); });
            if (matched == heap->gpuRanges_.end() || slot >= heap->LogicalCount()) continue;

            // Read the descriptor used by staging, including projected native
            // offsets. A raw title token may have no persistent NativeView.
            auto& stripe = heap->ViewStripe(slot);
            std::lock_guard viewLock(stripe.mutex);
            const auto found = stripe.views.find(slot);
            if (found != stripe.views.end() && found->second && found->second->unordered) {
                desc = found->second->uav;
                resource = found->second->resource;
                if (encodedStride && !found->second->counter) *encodedStride = heap->GetSlotEncodedStride(slot);
                if (resource) return UavMirrorInspection::Resource;
                if (desc.ViewDimension != D3D12_UAV_DIMENSION_UNKNOWN) return UavMirrorInspection::TypedNull;
            }
            (void)ReadCpuMirrorSlotToken(*heap, slot, token);
            break;
        }
    }
    bool counter = false;
    const auto status = InspectCpuMirrorUav(token, desc, resource, &counter);
    if (encodedStride && !counter && status == UavMirrorInspection::Resource)
        *encodedStride = token.view.encodedStride;
    return status;
}

ScarlettDescriptorBridge::BufferProjectionRange ScarlettDescriptorBridge::GetBufferProjectionRange(
    const MirrorViewRecord& record) noexcept
{
    if (!record.projection.token) return {};
    BufferProjectionRange range{record.projection.titleVa, record.projection.token};
    if (!range.titleVa || record.useDefaultDesc) return range;
    if (record.uavShadow.shadowResource ||
        (record.uavShadow.readOnly && record.uavShadow.sourceNativeResource && record.uavShadow.copyByteSize > 0ull)) {
        range.spanBytes = record.uavShadow.copyByteSize;
    } else if (record.kind == kCpuMirrorKindUav && record.uav.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        const auto& buf = record.uav.Buffer;
        range.spanBytes = UINT64{buf.NumElements} * BufferViewFirstElementBytes(
            record.uav.Format, buf.StructureByteStride, (buf.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0);
    } else if (record.kind == kCpuMirrorKindSrv && record.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        range.spanBytes = BufferSrvByteLength(record.srv);
    }
    return range;
}

bool ScarlettDescriptorBridge::ResolvePendingRawTokenForExternal(
    const CpuMirrorToken& tok,
    CpuMirrorToken& outRealToken,
    PendingRawMaterializeResult* outResult,
    VerifiedMirrorRecord* outVerifiedRecord) const noexcept
{
    std::shared_ptr<const MirrorViewRecord> rec;
    const bool ok = ResolvePendingRawToken(
        tok, true, outRealToken, outResult, outVerifiedRecord ? &rec : nullptr);
    if (outVerifiedRecord) {
        *outVerifiedRecord = ok ? VerifiedMirrorRecord(std::move(rec)) : VerifiedMirrorRecord{};
    }
    return ok;
}

bool ScarlettDescriptorBridge::TryRevalidateCpuMirrorSrvResource(
    const CpuMirrorToken& token,
    const ID3D12Resource* expectedRawRes,
    D3D12_SRV_DIMENSION& outViewDimension,
    ComPtr<ID3D12Resource>& outResource, UINT64* outTitleVa) const noexcept
{
    outViewDimension = D3D12_SRV_DIMENSION_UNKNOWN;
    outResource.Reset();
    if (outTitleVa) *outTitleVa = 0ull;
    if (!expectedRawRes || token.magic != kCpuMirrorTokenMagic) return false;
    CpuMirrorToken readyTok = token;
    if (IsPendingRawToken(token)) {
        if (UnpackKind(token.kindAndGen) != kCpuMirrorKindLazySrv || token.view.reserved == 0ull) {
            return false;
        }
        uint8_t histState = Heap::kPendingStatePending;
        PendingRawEpochStamp histStamp{};
        if (!pendingRawHistory_.TryLookupMaterializedState(
                token.view.reserved, *this, histState, readyTok, &histStamp) ||
            histState != Heap::kPendingStateMaterializedOk ||
            readyTok.magic != kCpuMirrorTokenMagic ||
            IsPendingRawToken(readyTok) ||
            !IsPendingRawGuardCurrent(histStamp.guardShard, histStamp.epoch)) {
            return false;
        }
    }
    const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store) return false;
    const auto record = store->RevalidateStrong(readyTok);
    if (!record) return false;
    if (record->kind == kCpuMirrorKindSrv) {
        if (!record->resource || record->resource.Get() != expectedRawRes) return false;
        outViewDimension = record->srv.ViewDimension;
        outResource = record->resource;
        if (outTitleVa) *outTitleVa = record->projection.titleVa;
        return true;
    }
    if (record->kind == kCpuMirrorKindLazySrv) {
        if (!record->lazyHandle) return false;
        const auto proxy = record->lazyHandle->AcquireStrong();
        if (!proxy) return false;
        const auto binding = proxy->SnapshotNativeBufferBinding();
        if (binding.origin != 0ull || !binding.native || binding.native.Get() != expectedRawRes) {
            return false;
        }
        outViewDimension = record->srv.ViewDimension;
        outResource = binding.native;
        if (outTitleVa) *outTitleVa = TextureViewTitleAddress(proxy.Get());
        return true;
    }
    if (record->kind == kCpuMirrorKindDeferredUmaTex && record->deferredUmaTex) {
        // Revalidate the existing backing without triggering a deferred allocation.
        const auto evictionEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
        const auto mappingEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        ComPtr<ID3D12Resource> resource;
        if (TryInvokeDeferredTexMat(
                deferredTexMatFn_, deferredTexMatLock_, deferredTexMatCtx_,
                *record->deferredUmaTex, false, resource, desc) &&
            resource.Get() == expectedRawRes && desc.ViewDimension != D3D12_SRV_DIMENSION_UNKNOWN &&
            evictionEpoch == deferredTexEvictEpoch_.load(std::memory_order_acquire) &&
            mappingEpoch == vaTopologyEpoch_.load(std::memory_order_acquire)) {
            outViewDimension = desc.ViewDimension;
            outResource = std::move(resource);
            if (outTitleVa) *outTitleVa = record->deferredUmaTex->titleAddr;
            return true;
        }
    }
    return false;
}

bool ScarlettDescriptorBridge::InspectCpuMirrorViewFacts(
    const CpuMirrorToken& token,
    VerifiedMirrorViewFacts& outFacts,
    const VerifiedMirrorRecord* preVerified) const noexcept
{
    outFacts = {};
    if (token.magic != kCpuMirrorTokenMagic) return false;
    std::shared_ptr<const MirrorViewRecord> record;
    if (preVerified && *preVerified) {
        const auto& preRec = preVerified->record_;
        if (preRec &&
            preRec->generation == UnpackGen(token.kindAndGen) &&
            preRec->kind == UnpackKind(token.kindAndGen) &&
            !preRec->umaBacking.IsRetired()) {
            record = preRec;
        }
    }
    if (!record) {
        if (IsPendingRawToken(token)) {
            CpuMirrorToken resolved{};
            if (!ResolvePendingRawToken(token, true, resolved, nullptr, &record)) {
                return false;
            }
        } else {
            record = LookupCpuMirrorViewRecord(token);
        }
    }
    if (!record) return false;
    const uint8_t kind = record->kind;
    outFacts.isUav = (kind == kCpuMirrorKindUav || kind == kCpuMirrorKindLazyUav);
    if (const auto range = GetBufferProjectionRange(*record); range.spanBytes != 0ull) {
        outFacts.projectedTitleVa = range.titleVa;
        outFacts.projectionToken = range.token;
        outFacts.projectedSpanBytes = range.spanBytes;
        outFacts.hasProjection = true;
        return true;
    }
    switch (kind) {
    case kCpuMirrorKindDeferredUmaTex:
        if (!record->deferredUmaTex) return false;
        return TryInvokeDeferredTexMat(
            deferredTexMatFn_, deferredTexMatLock_, deferredTexMatCtx_,
            *record->deferredUmaTex, false, outFacts.resource, outFacts.srvDesc);
    case kCpuMirrorKindSrv:
        outFacts.srvDesc = record->srv;
        outFacts.resource = record->resource;
        return static_cast<bool>(outFacts.resource);
    case kCpuMirrorKindUav:
        outFacts.uavDesc = record->uav;
        outFacts.resource = record->resource;
        return static_cast<bool>(outFacts.resource);
    case kCpuMirrorKindLazySrv:
        outFacts.srvDesc = record->srv;
        if (record->lazyHandle) {
            if (const auto proxy = record->lazyHandle->AcquireStrong()) {
                const auto binding = proxy->SnapshotNativeBufferBinding();
                PendingRawMaterializeResult projected{};
                const HRESULT hr = PrepareProjectedSrv(
                    binding, record->useDefaultDesc ? nullptr : &record->srv, projected);
                if (hr == S_OK) {
                    const D3D12_SHADER_RESOURCE_VIEW_DESC projRangeDesc = projected.uavShadow.sourceNativeResource
                        ? BuildRawSrvDescFromUavShadow(projected.uavShadow)
                        : projected.srvDesc;
                    const UINT64 spanBytes = (projRangeDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER)
                        ? BufferSrvByteLength(projRangeDesc) : 0ull;
                    if (spanBytes != 0ull) {
                        outFacts.projectedTitleVa = projected.knownTitleVa;
                        outFacts.projectionToken = projected.projectionToken;
                        outFacts.projectedSpanBytes = spanBytes;
                        outFacts.hasProjection = true;
                    }
                    outFacts.srvDesc = projected.srvDesc;
                    outFacts.resource = std::move(projected.resource);
                    return outFacts.hasProjection || static_cast<bool>(outFacts.resource);
                } else if (!FAILED(hr)) {
                    outFacts.resource = binding.native;
                }
            }
        }
        return static_cast<bool>(outFacts.resource);
    case kCpuMirrorKindLazyUav:
        outFacts.uavDesc = record->uav;
        if (record->lazyHandle) {
            const auto proxy = record->lazyHandle->AcquireStrong();
            const auto binding = proxy ? proxy->SnapshotNativeBufferBinding() : ScarlettResource::NativeBufferBinding{};
            outFacts.resource = binding.native;
            if (outFacts.resource) {
                PendingRawMaterializeResult projected{};
                const HRESULT hr = InspectLazyProjectedUav(*record, binding, projected);
                if (hr == S_OK) {
                    if (binding.origin && projected.uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                        const auto& buf = projected.uavDesc.Buffer;
                        const UINT64 spanBytes = UINT64{buf.NumElements} * BufferViewFirstElementBytes(
                            projected.uavDesc.Format, buf.StructureByteStride,
                            (buf.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0);
                        if (spanBytes != 0ull) {
                            outFacts.projectedTitleVa = projected.knownTitleVa;
                            outFacts.projectionToken = projected.projectionToken;
                            outFacts.projectedSpanBytes = spanBytes;
                            outFacts.hasProjection = true;
                        }
                    }
                    outFacts.uavDesc = projected.uavDesc;
                    outFacts.resource = std::move(projected.resource);
                } else if (FAILED(hr)) {
                    outFacts.resource.Reset();
                }
            }
        }
        return outFacts.hasProjection || static_cast<bool>(outFacts.resource);
    default:
        return false;
    }
}

bool ScarlettDescriptorBridge::TryInspectCpuMirrorBufferProjection(const CpuMirrorToken& token,
    UINT64& outTitleVa, UINT64& outProjectionToken, UINT64& outSpanBytes) const noexcept
{
    const auto record = LookupCpuMirrorViewRecord(token);
    if (!record) return false;
    auto range = GetBufferProjectionRange(*record);
    if (!range.spanBytes && record->kind == kCpuMirrorKindLazySrv) {
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        ComPtr<ID3D12Resource> resource;
        (void)InspectResolvedBufferSrvRecord(record, desc, resource, nullptr, &range);
    } else if (!range.spanBytes && record->kind == kCpuMirrorKindLazyUav && record->lazyHandle) {
        const auto proxy = record->lazyHandle->AcquireStrong();
        const auto binding = proxy ? proxy->SnapshotNativeBufferBinding() : ScarlettResource::NativeBufferBinding{};
        PendingRawMaterializeResult projected{};
        if (binding.origin && InspectLazyProjectedUav(*record, binding, projected) == S_OK) {
            const auto& buf = projected.uavDesc.Buffer;
            range = {projected.knownTitleVa, projected.projectionToken,
                UINT64{buf.NumElements} * BufferViewFirstElementBytes(projected.uavDesc.Format,
                    buf.StructureByteStride, (buf.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0)};
        }
    }
    if (!range.spanBytes) return false;
    outTitleVa = range.titleVa;
    outProjectionToken = range.token;
    outSpanBytes = range.spanBytes;
    return true;
}

ScarlettDescriptorBridge::BufferSrvInspectStatus ScarlettDescriptorBridge::InspectResolvedBufferSrvRecord(
    const std::shared_ptr<const MirrorViewRecord>& record,
    D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
    ComPtr<ID3D12Resource>& resource,
    std::weak_ptr<const void>* outCacheLifetime,
    BufferProjectionRange* outProjection) const noexcept
{
    if (!record) return BufferSrvInspectStatus::UnresolvedLazy;
    if (record->srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return BufferSrvInspectStatus::NotBuffer;
    if (outProjection && record->projection.token) *outProjection = GetBufferProjectionRange(*record);
    desc = record->srv;
    const uint8_t kind = record->kind;
    if (kind == kCpuMirrorKindLazySrv && record->lazyHandle) {
        if (const auto proxy = record->lazyHandle->AcquireStrong()) {
            const auto binding = proxy->SnapshotNativeBufferBinding();
            PendingRawMaterializeResult projected{};
            const HRESULT hr = PrepareProjectedSrv(
                binding, record->useDefaultDesc ? nullptr : &record->srv, projected);
            if (hr == S_OK) {
                if (projected.uavShadow.sourceNativeResource) {
                    resource = projected.uavShadow.sourceNativeResource;
                    desc = BuildRawSrvDescFromUavShadow(projected.uavShadow);
                } else {
                    resource = std::move(projected.resource);
                    desc = projected.srvDesc;
                }
                if (outProjection) {
                    *outProjection = {projected.knownTitleVa, projected.projectionToken, BufferSrvByteLength(desc)};
                }
            } else if (hr == S_FALSE) {
                resource = binding.native;
            } else {
                resource.Reset();
            }
        }
        return resource ? BufferSrvInspectStatus::ResolvedBuffer : BufferSrvInspectStatus::UnresolvedLazy;
    }
    if (outCacheLifetime && kind == kCpuMirrorKindSrv) *outCacheLifetime = record;
    if (record->uavShadow.readOnly && record->uavShadow.sourceNativeResource && record->uavShadow.copyByteSize > 0ull) {
        resource = record->uavShadow.sourceNativeResource;
        desc = BuildRawSrvDescFromUavShadow(record->uavShadow);
        return BufferSrvInspectStatus::ResolvedBuffer;
    }
    resource = record->resource;
    return resource ? BufferSrvInspectStatus::ResolvedBuffer : BufferSrvInspectStatus::NotBuffer;
}

ScarlettDescriptorBridge::BufferSrvInspectStatus ScarlettDescriptorBridge::InspectCpuMirrorBufferSrvEx(const CpuMirrorToken& token,
                                                   D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                                                   ComPtr<ID3D12Resource>& resource,
    std::weak_ptr<const void>* outCacheLifetime, BufferProjectionRange* outProjection) const noexcept
{
    if (outCacheLifetime) outCacheLifetime->reset();
    if (outProjection) *outProjection = {};
    if (token.magic != kCpuMirrorTokenMagic) return BufferSrvInspectStatus::NotBuffer;
    CpuMirrorToken effectiveToken = token;
    std::shared_ptr<const MirrorViewRecord> record;
    if (IsPendingRawToken(token)) {
        if (UnpackKind(token.kindAndGen) != kCpuMirrorKindLazySrv) return BufferSrvInspectStatus::NotBuffer;
        // Lock-free completed-materialization classification (P0-R4):
        // already-materialized texture / deferred-tex / null entries never re-enter
        // PendingRawHistoryStore locks, CpuMirrorRecordStore lookups, or MatHistoryHit.
        uint8_t fastClass = PendingRawHistoryStore::kFastClassUnknown;
        CpuMirrorToken fastTok{};
        if (pendingRawHistory_.TryFastInspectBufferSrv(token.view.reserved, *this, fastClass, fastTok)) {
            if (fastClass == PendingRawHistoryStore::kFastClassNotBuffer) {
                cpuMirrorStats_.fastNotBufferSkips.fetch_add(1ull, std::memory_order_relaxed);
                return BufferSrvInspectStatus::NotBuffer;
            }
            if (fastClass == PendingRawHistoryStore::kFastClassNull) {
                return BufferSrvInspectStatus::UnresolvedLazy;
            }
            if (fastClass == PendingRawHistoryStore::kFastClassBufferSrv &&
                fastTok.magic == kCpuMirrorTokenMagic) {
                effectiveToken = fastTok;
            } else if (!ResolvePendingRawToken(token, false, effectiveToken, nullptr, &record)) {
                return BufferSrvInspectStatus::UnresolvedLazy;
            }
        } else if (!ResolvePendingRawToken(token, false, effectiveToken, nullptr, &record)) {
            return BufferSrvInspectStatus::UnresolvedLazy;
        }
    }
    const auto kind = UnpackKind(effectiveToken.kindAndGen);
    if (kind != kCpuMirrorKindSrv && kind != kCpuMirrorKindLazySrv) return BufferSrvInspectStatus::NotBuffer;
    if (!record) {
        record = LookupCpuMirrorViewRecord(effectiveToken);
        if (!record) return BufferSrvInspectStatus::UnresolvedLazy;
    }
    return InspectResolvedBufferSrvRecord(record, desc, resource, outCacheLifetime, outProjection);
}

ScarlettDescriptorBridge::CpuMirrorStats ScarlettDescriptorBridge::GetCpuMirrorStats() const noexcept
{
    CpuMirrorStats out{};
    #define COPY_STAT(f) out.f = cpuMirrorStats_.f.load(std::memory_order_relaxed)
    COPY_STAT(tableSyncs); COPY_STAT(cbvMirrored); COPY_STAT(srvMirrored); COPY_STAT(uavMirrored);
    COPY_STAT(lazyMirrored); COPY_STAT(nullSlots); COPY_STAT(bindlessPages); COPY_STAT(bindlessSlots);
    COPY_STAT(writeWatchActive); COPY_STAT(resolveOom); COPY_STAT(resolveInv); COPY_STAT(resolveDirectInPlace);
    COPY_STAT(resolveDynLease); COPY_STAT(srvTableReuseCandidates); COPY_STAT(srvTableReuseHits);
    COPY_STAT(pendingSrvTableCandidates); COPY_STAT(pendingSrvTableReuseHits);
    COPY_STAT(tableMutGenReuseHits); COPY_STAT(shardInvReuseHits);
    COPY_STAT(fastNotBufferSkips); COPY_STAT(touchedHeapSyncSkips); COPY_STAT(bgTexUpgradeDrains);
    COPY_STAT(drawTableSizeAnomalies); COPY_STAT(drawTableMismatchRebuilds);
    COPY_STAT(fastReuseAttempts); COPY_STAT(fastReuseCbvHits); COPY_STAT(fastReuseTokenCmpHits);
    COPY_STAT(fastReuseProbeAttempts); COPY_STAT(fastReuseProbeRoHits);
    COPY_STAT(fastReuseTokenCmpNoBufferRejects);
    COPY_STAT(fastReuseMissNoSrcWay); COPY_STAT(fastReuseMissNotEligible);
    COPY_STAT(fastReuseMissHasTitleCbv); COPY_STAT(fastReuseMissCbvChanged);
    COPY_STAT(fastReuseMissMutGen); COPY_STAT(fastReuseMissTokenMismatch);
    COPY_STAT(fastReuseMissRoUnarmed);
    COPY_STAT(fastReuseMissRoGeom); COPY_STAT(fastReuseMissRoBlockVer);
    COPY_STAT(fastReuseMissRoXmem); COPY_STAT(fastReuseMissRoPageFault);
    COPY_STAT(fastReuseMissEpoch); COPY_STAT(fastReuseMissRangeOrFlags);
    COPY_STAT(fastReuseMissLeaseRetired); COPY_STAT(fastReusePublishRoUnarmed);
    COPY_STAT(fastReusePublishHasTitleCbv); COPY_STAT(fastReuseBackfillUpgrades);
    COPY_STAT(fastReuseSelfTicks);
    COPY_STAT(bindingPlanHits); COPY_STAT(bindingPlanCbvPatchHits);
    COPY_STAT(bindingPlanMisses); COPY_STAT(bindingPlanPublishes);
    COPY_STAT(accessSummaryBuilt); COPY_STAT(accessSummaryReused);
    COPY_STAT(uavShadowRetainFailures);
    out.poolPressureDrains = DynamicTablePool::s_pressureDrainCount.load(std::memory_order_relaxed);
    COPY_STAT(profUdSetupTicks); COPY_STAT(profUdSyncTicks); COPY_STAT(profUdSyncDirTicks);
    COPY_STAT(profUdSyncCbvTicks); COPY_STAT(profUdSyncMatTicks); COPY_STAT(profUdSyncPendTicks);
    COPY_STAT(profUdSyncDefTexTicks); COPY_STAT(profUdCopyTicks); COPY_STAT(profUdPopOtherTicks);
    COPY_STAT(profUdCopyRuns); COPY_STAT(profUdStripeLocks); COPY_STAT(profUdSyncCalls);
    COPY_STAT(profUdSyncDirCalls); COPY_STAT(profUdSyncCbvCalls); COPY_STAT(profUdSyncMatCalls);
    #undef COPY_STAT
    if (PhaseProfileRuntimeEnabled()) {
        wchar_t path[1024]{};
        constexpr wchar_t kSuffix[] = L".ud_xray.txt";
        constexpr DWORD kCap = static_cast<DWORD>(std::size(path) - std::size(kSuffix));
        const DWORD len = ::GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", path, kCap);
        if (len > 0u && len < kCap) {
            static const double kInvFreqMs = []() noexcept -> double {
                LARGE_INTEGER f{};
                ::QueryPerformanceFrequency(&f);
                return (f.QuadPart > 0LL) ? (1000.0 / static_cast<double>(f.QuadPart)) : 0.0;
            }();
            const auto ms = [&](const std::atomic<UINT64>& c) noexcept -> double {
                return static_cast<double>(c.load(std::memory_order_relaxed)) * kInvFreqMs;
            };
            const auto cnt = [&](const std::atomic<UINT64>& c) noexcept -> unsigned long long {
                return static_cast<unsigned long long>(c.load(std::memory_order_relaxed));
            };
            const bool nInit = neutralTexInit_.load(std::memory_order_acquire);
            const unsigned long long minOvfRaw = cnt(cpuMirrorStats_.xrayMinOverflowSlot);
            const unsigned long long minOvfOut = (minOvfRaw == UINT64_MAX) ? 0ull : minOvfRaw;
            const auto gpuTrkDiag = GpuWrittenResourceTracker::Instance().SnapshotDiag();
            unsigned long long ovActiveSlots = 0ull;
            unsigned long long ovPendingRaw = 0ull;
            if (auto* ovCache = overflowDescriptorCachePtr_.load(std::memory_order_acquire)) {
                for (uint32_t s = 0u; s < OverflowDescriptorCache::kStripeCount; ++s) {
                    ovActiveSlots += ovCache->stripes[s].activeCount.load(std::memory_order_relaxed);
                    ovPendingRaw += ovCache->stripes[s].pendingRawCount.load(std::memory_order_relaxed);
                }
            }
            char buf[3072]{};
            const int n = std::snprintf(buf, sizeof(buf),
                "[pc_compat][ud_xray] pop(hitLk=%.2fms hitPost=%.2fms[mark=%.2fms shd=%.2fms] fill=%.2fms disp=%.2fms) "
                "mat(srv=%.2fms uav=%.2fms lazy=%.2fms[srv=%.2fms/%llu alias=%.2fms/%llu ens=%.2fms/%llu uav=%.2fms/%llu uMark=%.2fms] rawTwin=%.2fms) "
                "pend(hist=%.2fms dec=%.2fms[cnt=%llu null=%llu flock=%llu] intern=%.2fms track=%.2fms vaInv=%llu/%llu) "
                "ov(hits=%llu misses=%llu purge=%llu/%llu aborts=%llu ovHitBuf=%llu/%.2fms ovFillBuf=%llu/%.2fms ovEntMove=%llu ovEntReset=%llu ovActiveSlots=%llu ovPendingRaw=%llu) "
                "gpuTrk(roP=%llu negP=%llu excl=%llu maxR=%llu) "
                "neutral(init=%u 1d=%u 2d=%u 3d=%u) mirrorScan(pages=%llu skip=%llu loose=%llu dirCbv=%llu) "
                "mirrorBreak(cbv=%.2fms[%llu/%llu/%llu roSkip=%llu reb=%llu] rebind=%.2fms pend=%.2fms defDrain=%.2fms scan=%.2fms[f=%llu/%llu fd=%llu fdb=%llu] samp=%.2fms roArm=%llu/%llu) "
                "slots(maxDir=%llu minOvf=%llu maxOvf=%llu dirCnt=%llu ovfCnt=%llu) "
                "journal(mutGenReuse=%llu[tokCmp=%llu] cbvHits=%llu shardInvReuse=%llu fastNotBuf=%llu untouchedSkip=%llu bgTex=%llu) "
                "fastMiss(att=%llu noSrc=%llu notElig=%llu cbv=%llu cbvChg=%llu mut=%llu tokDiff=%llu ro[un=%llu gm=%llu bv=%llu xm=%llu pf=%llu] ep=%llu rng=%llu ret=%llu pub[un=%llu cbv=%llu] bf=%llu self=%.2fms probe[att=%llu ro=%llu tokNoBuf=%llu]) "
                "bplan(hit=%llu cbvPatch=%llu miss=%llu pub=%llu) accSum(built=%llu reused=%llu)\n",
                ms(cpuMirrorStats_.xrayPopHitLockTicks), ms(cpuMirrorStats_.xrayPopHitPostTicks),
                ms(cpuMirrorStats_.xrayPopHitPostMarkTicks), ms(cpuMirrorStats_.xrayPopHitPostShdTicks),
                ms(cpuMirrorStats_.xrayPopFillTicks), ms(cpuMirrorStats_.xrayPopDispTicks),
                ms(cpuMirrorStats_.xrayMatSrvTicks), ms(cpuMirrorStats_.xrayMatUavTicks),
                ms(cpuMirrorStats_.xrayMatLazyTicks),
                ms(cpuMirrorStats_.xrayMatLazySrvTicks), cnt(cpuMirrorStats_.xrayMatLazySrvCnt),
                ms(cpuMirrorStats_.xrayMatLazyAliasTicks), cnt(cpuMirrorStats_.xrayMatLazyRedirCnt),
                ms(cpuMirrorStats_.xrayMatLazyEnsureTicks), cnt(cpuMirrorStats_.xrayMatLazyEnsureCnt),
                ms(cpuMirrorStats_.xrayMatLazyUavTicks), cnt(cpuMirrorStats_.xrayMatLazyUavCnt),
                ms(cpuMirrorStats_.xrayMatLazyUavMarkTicks),
                ms(cpuMirrorStats_.xrayMatRawTwinTicks),
                ms(cpuMirrorStats_.xrayPendHistTicks), ms(cpuMirrorStats_.xrayPendDecTicks),
                cnt(cpuMirrorStats_.xrayPendDecCnt), cnt(cpuMirrorStats_.xrayPendDecNullCnt),
                cnt(cpuMirrorStats_.xrayPendFlockHits),
                ms(cpuMirrorStats_.xrayPendInternTicks), ms(cpuMirrorStats_.xrayPendTrackTicks),
                cnt(cpuMirrorStats_.xrayVaInvGlobalCnt), cnt(cpuMirrorStats_.xrayVaInvShardCnt),
                cnt(cpuMirrorStats_.xrayOvHits), cnt(cpuMirrorStats_.xrayOvMisses),
                cnt(cpuMirrorStats_.xrayOvPurgeCalls), cnt(cpuMirrorStats_.xrayOvPurgeHits),
                cnt(cpuMirrorStats_.xrayOvPurgeAborts),
                cnt(cpuMirrorStats_.xrayOvHitBufAccessCopies), ms(cpuMirrorStats_.xrayOvHitBufAccessCopyTicks),
                cnt(cpuMirrorStats_.xrayOvFillBufAccessCopies), ms(cpuMirrorStats_.xrayOvFillBufAccessCopyTicks),
                cnt(cpuMirrorStats_.xrayOvEntryMoves), cnt(cpuMirrorStats_.xrayOvEntryResets),
                ovActiveSlots, ovPendingRaw,
                static_cast<unsigned long long>(gpuTrkDiag.roProbes),
                static_cast<unsigned long long>(gpuTrkDiag.negProbes),
                static_cast<unsigned long long>(gpuTrkDiag.exclWrites),
                static_cast<unsigned long long>(gpuTrkDiag.maxRangesLen),
                nInit ? 1u : 0u, (nInit && neutralTex1D_) ? 1u : 0u,
                (nInit && neutralTex2D_ && neutralTex2DArray6_) ? 1u : 0u, (nInit && neutralTex3D_) ? 1u : 0u,
                cnt(cpuMirrorStats_.xrayMirrorPagesScanned), cnt(cpuMirrorStats_.xrayMirrorPagesHashSkipped),
                cnt(cpuMirrorStats_.xrayLooseMirrorWrites), cnt(cpuMirrorStats_.xrayDirectCbvRefreshes),
                ms(cpuMirrorStats_.xrayMirrorCbvTicks),
                cnt(cpuMirrorStats_.xrayMirrorCbvCandidates),
                cnt(cpuMirrorStats_.xrayMirrorCbvRefreshed),
                cnt(cpuMirrorStats_.xrayMirrorCbvAliasHits),
                cnt(cpuMirrorStats_.xrayMirrorCbvRoSkips),
                cnt(cpuMirrorStats_.xrayMirrorCbvRebuilds),
                ms(cpuMirrorStats_.xrayMirrorRebindTicks),
                ms(cpuMirrorStats_.xrayMirrorPendTicks), ms(cpuMirrorStats_.xrayMirrorDefDrainTicks),
                ms(cpuMirrorStats_.xrayMirrorScanTicks),
                cnt(cpuMirrorStats_.xrayMirrorScanFast), cnt(cpuMirrorStats_.xrayMirrorScanFull),
                cnt(cpuMirrorStats_.xrayMirrorScanFaultDisarms), cnt(cpuMirrorStats_.xrayMirrorScanForceDirtyBlocks),
                ms(cpuMirrorStats_.xrayMirrorSampTicks),
                cnt(cpuMirrorStats_.xrayMirrorRoBlocksSkipped), cnt(cpuMirrorStats_.xrayMirrorRoBlocksVisited),
                cnt(cpuMirrorStats_.xrayMaxDirectSlot), minOvfOut, cnt(cpuMirrorStats_.xrayMaxOverflowSlot),
                cnt(cpuMirrorStats_.xrayDirectStageCount), cnt(cpuMirrorStats_.xrayOverflowStageCount),
                cnt(cpuMirrorStats_.tableMutGenReuseHits), cnt(cpuMirrorStats_.fastReuseTokenCmpHits),
                cnt(cpuMirrorStats_.fastReuseCbvHits),
                cnt(cpuMirrorStats_.shardInvReuseHits),
                cnt(cpuMirrorStats_.fastNotBufferSkips), cnt(cpuMirrorStats_.touchedHeapSyncSkips),
                cnt(cpuMirrorStats_.bgTexUpgradeDrains),
                cnt(cpuMirrorStats_.fastReuseAttempts), cnt(cpuMirrorStats_.fastReuseMissNoSrcWay),
                cnt(cpuMirrorStats_.fastReuseMissNotEligible), cnt(cpuMirrorStats_.fastReuseMissHasTitleCbv),
                cnt(cpuMirrorStats_.fastReuseMissCbvChanged), cnt(cpuMirrorStats_.fastReuseMissMutGen),
                cnt(cpuMirrorStats_.fastReuseMissTokenMismatch),
                cnt(cpuMirrorStats_.fastReuseMissRoUnarmed), cnt(cpuMirrorStats_.fastReuseMissRoGeom),
                cnt(cpuMirrorStats_.fastReuseMissRoBlockVer), cnt(cpuMirrorStats_.fastReuseMissRoXmem),
                cnt(cpuMirrorStats_.fastReuseMissRoPageFault), cnt(cpuMirrorStats_.fastReuseMissEpoch),
                cnt(cpuMirrorStats_.fastReuseMissRangeOrFlags), cnt(cpuMirrorStats_.fastReuseMissLeaseRetired),
                cnt(cpuMirrorStats_.fastReusePublishRoUnarmed), cnt(cpuMirrorStats_.fastReusePublishHasTitleCbv),
                cnt(cpuMirrorStats_.fastReuseBackfillUpgrades), ms(cpuMirrorStats_.fastReuseSelfTicks),
                cnt(cpuMirrorStats_.fastReuseProbeAttempts), cnt(cpuMirrorStats_.fastReuseProbeRoHits),
                cnt(cpuMirrorStats_.fastReuseTokenCmpNoBufferRejects),
                cnt(cpuMirrorStats_.bindingPlanHits), cnt(cpuMirrorStats_.bindingPlanCbvPatchHits),
                cnt(cpuMirrorStats_.bindingPlanMisses), cnt(cpuMirrorStats_.bindingPlanPublishes),
                cnt(cpuMirrorStats_.accessSummaryBuilt), cnt(cpuMirrorStats_.accessSummaryReused));
            if (n > 0) {
                std::memcpy(path + len, kSuffix, sizeof(kSuffix));
                HANDLE file = ::CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file != INVALID_HANDLE_VALUE) {
                    const DWORD writeLen = static_cast<DWORD>(
                        (std::min)(static_cast<size_t>(n), sizeof(buf) - 1u));
                    DWORD written = 0u;
                    ::WriteFile(file, buf, writeLen, &written, nullptr);
                    ::CloseHandle(file);
                }
            }
        }
    }
    if (out.fastReuseAttempts != 0ull || out.bindingPlanPublishes != 0ull || out.accessSummaryBuilt != 0ull) {
        wchar_t path[1024]{};
        constexpr wchar_t kP01Suffix[] = L".desc_p01.txt";
        constexpr DWORD kCap = static_cast<DWORD>(std::size(path) - std::size(kP01Suffix));
        const DWORD len = ::GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", path, kCap);
        if (len > 0u && len < kCap) {
            char p01Buf[2048]{};
            const size_t n = FormatFastReuseDiagSummary(p01Buf, sizeof(p01Buf));
            if (n > 0u) {
                std::memcpy(path + len, kP01Suffix, sizeof(kP01Suffix));
                HANDLE file = ::CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file != INVALID_HANDLE_VALUE) {
                    DWORD written = 0u;
                    ::WriteFile(file, p01Buf, static_cast<DWORD>(n), &written, nullptr);
                    ::CloseHandle(file);
                }
            }
        }
    }
    return out;
}

size_t ScarlettDescriptorBridge::FormatFastReuseDiagSummary(char* buf, size_t cap) const noexcept
{
    if (!buf || cap == 0u) return 0u;
    const auto cnt = [](const std::atomic<UINT64>& c) noexcept -> unsigned long long {
        return static_cast<unsigned long long>(c.load(std::memory_order_relaxed));
    };
    static const double kInvFreqMs = []() noexcept -> double {
        LARGE_INTEGER f{};
        ::QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0LL) ? (1000.0 / static_cast<double>(f.QuadPart)) : 0.0;
    }();
    const unsigned long long hits = cnt(cpuMirrorStats_.tableMutGenReuseHits);
    const unsigned long long tokCmpHits = cnt(cpuMirrorStats_.fastReuseTokenCmpHits);
    const unsigned long long cbvHits = cnt(cpuMirrorStats_.fastReuseCbvHits);
    const unsigned long long attempts = cnt(cpuMirrorStats_.fastReuseAttempts);
    const unsigned long long probeAttempts = cnt(cpuMirrorStats_.fastReuseProbeAttempts);
    const unsigned long long probeRoHits = cnt(cpuMirrorStats_.fastReuseProbeRoHits);
    const unsigned long long tokNoBufRejects = cnt(cpuMirrorStats_.fastReuseTokenCmpNoBufferRejects);
    const unsigned long long noSrc = cnt(cpuMirrorStats_.fastReuseMissNoSrcWay);
    const unsigned long long notElig = cnt(cpuMirrorStats_.fastReuseMissNotEligible);
    const unsigned long long cbvLim = cnt(cpuMirrorStats_.fastReuseMissHasTitleCbv);
    const unsigned long long cbvChg = cnt(cpuMirrorStats_.fastReuseMissCbvChanged);
    const unsigned long long mutGen = cnt(cpuMirrorStats_.fastReuseMissMutGen);
    const unsigned long long tokDiff = cnt(cpuMirrorStats_.fastReuseMissTokenMismatch);
    const unsigned long long roUn = cnt(cpuMirrorStats_.fastReuseMissRoUnarmed);
    const unsigned long long roGeom = cnt(cpuMirrorStats_.fastReuseMissRoGeom);
    const unsigned long long roBlkVer = cnt(cpuMirrorStats_.fastReuseMissRoBlockVer);
    const unsigned long long roXmem = cnt(cpuMirrorStats_.fastReuseMissRoXmem);
    const unsigned long long roPf = cnt(cpuMirrorStats_.fastReuseMissRoPageFault);
    const unsigned long long ep = cnt(cpuMirrorStats_.fastReuseMissEpoch);
    const unsigned long long rng = cnt(cpuMirrorStats_.fastReuseMissRangeOrFlags);
    const unsigned long long ret = cnt(cpuMirrorStats_.fastReuseMissLeaseRetired);
    const double selfMs = static_cast<double>(cnt(cpuMirrorStats_.fastReuseSelfTicks)) * kInvFreqMs;
    const double scale1k = (attempts > 0ull) ? (1000.0 / static_cast<double>(attempts)) : 0.0;
    const double usPer1k = (attempts > 0ull) ? (selfMs * 1000.0 * scale1k) : 0.0;
    const unsigned long long roTot = roUn + roGeom + roBlkVer + roXmem + roPf;
    const int n = std::snprintf(buf, cap,
        "[pc_compat][desc_p01] mutGenReuse=%llu(tokCmp=%llu cbv=%llu) attempts=%llu probe[att=%llu ro=%llu tokNoBuf=%llu] self=%.2fms(%.2fus/1k) "
        "miss(noSrc=%llu notElig=%llu cbvLim=%llu cbvChg=%llu mutGen=%llu tokDiff=%llu "
        "ro[un=%llu geom=%llu blkVer=%llu xmem=%llu pf=%llu] epoch=%llu rng=%llu ret=%llu) "
        "pub(roUn=%llu cbvLim=%llu backfill=%llu) "
        "bplan(hit=%llu cbvPatch=%llu miss=%llu pub=%llu) "
        "accSum(built=%llu reused=%llu)\n"
        "[pc_compat][desc_p01_per1k] hit=%.1f(tokCmp=%.1f cbv=%.1f) "
        "noSrc=%.1f notElig=%.1f cbvLim=%.1f cbvChg=%.1f mutGen=%.1f tokDiff=%.1f "
        "ro=%.1f(un=%.1f geom=%.1f blkVer=%.1f xmem=%.1f pf=%.1f) epoch=%.1f rng=%.1f ret=%.1f selfUs=%.2f\n",
        hits, tokCmpHits, cbvHits, attempts, probeAttempts, probeRoHits, tokNoBufRejects, selfMs, usPer1k,
        noSrc, notElig, cbvLim, cbvChg, mutGen, tokDiff,
        roUn, roGeom, roBlkVer, roXmem, roPf, ep, rng, ret,
        cnt(cpuMirrorStats_.fastReusePublishRoUnarmed), cnt(cpuMirrorStats_.fastReusePublishHasTitleCbv),
        cnt(cpuMirrorStats_.fastReuseBackfillUpgrades),
        cnt(cpuMirrorStats_.bindingPlanHits), cnt(cpuMirrorStats_.bindingPlanCbvPatchHits),
        cnt(cpuMirrorStats_.bindingPlanMisses), cnt(cpuMirrorStats_.bindingPlanPublishes),
        cnt(cpuMirrorStats_.accessSummaryBuilt), cnt(cpuMirrorStats_.accessSummaryReused),
        static_cast<double>(hits) * scale1k, static_cast<double>(tokCmpHits) * scale1k,
        static_cast<double>(cbvHits) * scale1k,
        static_cast<double>(noSrc) * scale1k, static_cast<double>(notElig) * scale1k,
        static_cast<double>(cbvLim) * scale1k, static_cast<double>(cbvChg) * scale1k,
        static_cast<double>(mutGen) * scale1k, static_cast<double>(tokDiff) * scale1k,
        static_cast<double>(roTot) * scale1k, static_cast<double>(roUn) * scale1k,
        static_cast<double>(roGeom) * scale1k, static_cast<double>(roBlkVer) * scale1k,
        static_cast<double>(roXmem) * scale1k, static_cast<double>(roPf) * scale1k,
        static_cast<double>(ep) * scale1k, static_cast<double>(rng) * scale1k,
        static_cast<double>(ret) * scale1k, usPer1k);
    if (n <= 0) {
        buf[0] = '\0';
        return 0u;
    }
    return (std::min)(static_cast<size_t>(n), cap - 1u);
}

ScarlettDescriptorBridge::BindlessDirectBufferState::BindlessDirectBufferState() noexcept
    : identity([]() noexcept {
        static std::atomic<uint64_t> next{1ull};
        return next.fetch_add(1ull, std::memory_order_relaxed);
    }())
{
}

const std::shared_ptr<const ScarlettDescriptorBridge::BindlessDirectBufferState>&
ScarlettDescriptorBridge::FindBindlessDirectBufferState(
    ID3D12DescriptorHeap* visibleHeap) const noexcept
{
    static const std::shared_ptr<const BindlessDirectBufferState> empty;
    if (!visibleHeap) return empty;
    const uint64_t heapGen = descriptor_bridge_detail::HeapGeneration();
    struct CachedEpochPtr {
        const ScarlettDescriptorBridge* bridge = nullptr;
        ID3D12DescriptorHeap* heap = nullptr;
        uint64_t heapGen = 0ull;
        std::shared_ptr<const BindlessDirectBufferState> state;
    };
    static thread_local std::array<CachedEpochPtr, 4u> cache{};
    auto& slot = cache[(reinterpret_cast<uintptr_t>(visibleHeap) >> 4u) & 3u];
    if (slot.bridge == this && slot.heap == visibleHeap && slot.heapGen == heapGen &&
        slot.state && descriptor_bridge_detail::HeapGeneration() == heapGen) {
        return slot.state;
    }
    BridgeSharedLockGuard lock(*this);
    const Heap* matchedHeap = FindVisibleViewHeap(
        heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)], visibleHeap);
    if (!matchedHeap || !matchedHeap->visibleWorkEpochs_) return empty;
    const auto& epochs = matchedHeap->visibleWorkEpochs_;
    slot = {this, visibleHeap, heapGen, {epochs, &epochs->bindless}};
    return slot.state;
}

std::shared_ptr<const ScarlettDescriptorBridge::BindlessDirectBufferState>
ScarlettDescriptorBridge::AcquireBindlessDirectBufferState(ID3D12DescriptorHeap* visibleHeap) const noexcept
{
    return FindBindlessDirectBufferState(visibleHeap);
}

std::pair<uint64_t, uint64_t> ScarlettDescriptorBridge::BindlessDirectBufferGeneration(
    ID3D12DescriptorHeap* visibleHeap) const noexcept
{
    const auto& state = FindBindlessDirectBufferState(visibleHeap);
    return state ? std::pair{state->identity, state->structureEpoch.load(std::memory_order_acquire)}
                 : std::pair<uint64_t, uint64_t>{};
}

uint64_t ScarlettDescriptorBridge::BindlessDirectBufferEpoch(ID3D12DescriptorHeap* visibleHeap) const noexcept
{
    return BindlessDirectBufferGeneration(visibleHeap).second;
}

HRESULT ScarlettDescriptorBridge::CollectDirectBufferSrvViews(
    ID3D12DescriptorHeap* visibleHeap,
    std::vector<DirectBufferSrvEntry>& outEntries) const noexcept
try
{
    outEntries.clear();
    if (!visibleHeap) return S_FALSE;
    BridgeSharedLockGuard lock(*this);
    const Heap* matchedHeap = FindVisibleViewHeap(
        heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)], visibleHeap);
    if (!matchedHeap) return S_FALSE;
    const UINT directSlots = matchedHeap->DirectVisibleCount();
    // Exact identity is required: a hash collision must not hide a distinct buffer interval.
    constexpr size_t kDedupSize = 16384u;
    struct DedupSlot {
        uint16_t index = 0u;
        uint16_t generation = 0u;
    };
    struct DedupCache {
        std::array<DedupSlot, kDedupSize> slots{};
        uint16_t generation = 0u;
    };
    static thread_local std::unique_ptr<DedupCache> dedupPtr;
    if (!dedupPtr) dedupPtr.reset(new (std::nothrow) DedupCache{});
    DedupCache* const dedup = dedupPtr.get();
    if (dedup && ++dedup->generation == 0u) {
        dedup->slots.fill({});
        ++dedup->generation;
    }
    const auto appendCandidate = [&](UINT slot, const ComPtr<ID3D12Resource>& resource,
                                     const D3D12_SHADER_RESOURCE_VIEW_DESC& srv,
                                     BufferProjectionRange projection) {
        outEntries.push_back(DirectBufferSrvEntry{slot, resource, srv, projection});
    };
    const auto appendUnique = [&](UINT slot, const ComPtr<ID3D12Resource>& resource,
                                  const D3D12_SHADER_RESOURCE_VIEW_DESC& srv, BufferProjectionRange projection) {
        if (!dedup) {
            (void)appendCandidate(slot, resource, srv, projection);
            return;
        }
        uint64_t h = reinterpret_cast<uintptr_t>(resource.Get());
        h ^= srv.Buffer.FirstElement * 0x9E3779B97F4A7C15ull;
        h ^= (uint64_t{srv.Buffer.NumElements} << 32u) | srv.Buffer.StructureByteStride;
        h ^= (static_cast<uint64_t>(srv.Format) << 8u) | srv.Buffer.Flags;
        if (projection.token) h ^= SplitMix64(projection.titleVa) ^ projection.token;
        h = (h ^ (h >> 30u)) * 0xBF58476D1CE4E5B9ull;
        h ^= h >> 27u;
        const size_t home = static_cast<size_t>(h) & (kDedupSize - 1u);
        for (size_t probe = 0u; probe < 4u; ++probe) {
            auto& bucket = dedup->slots[(home + probe) & (kDedupSize - 1u)];
            if (bucket.generation != dedup->generation) {
                const size_t index = outEntries.size();
                // Oversized results still append every candidate. Only the
                // dedup index has a narrower representation.
                appendCandidate(slot, resource, srv, projection);
                if (index <= UINT16_MAX) {
                    bucket = {static_cast<uint16_t>(index), dedup->generation};
                }
                return;
            }
            const auto& prev = outEntries[bucket.index];
            if (prev.resource.Get() == resource.Get() && prev.projection == projection &&
                SameBindlessBufferRange(prev.srv, srv)) {
                return;
            }
        }
        (void)appendCandidate(slot, resource, srv, projection);
    };
    const auto appendView = [&](UINT slot, const NativeView& view) {
        // The immutable candidate already proved the resource and SRV shape.
        if (!view.isBindlessUmaCandidate) return;
        BufferProjectionRange projection{};
        if (view.projection.token) {
            // The shadow pass supplies the original backing and its exact byte
            // count, avoiding the padded native descriptor for a range shadow.
            if (view.viewAddressSourceOffset != UINT64_MAX) return;
            projection = {view.projection.titleVa, view.projection.token, BufferSrvByteLength(view.srv)};
        }
        appendUnique(slot, view.resource, view.srv, projection);
    };
    const auto appendShadow = [&](UINT slot, const UavShadowEntry& shadow) {
        if (!shadow.readOnly || !shadow.sourceNativeResource || !shadow.copyByteSize) return;
        const auto projection = shadow.projection.token
            ? BufferProjectionRange{shadow.projection.titleVa, shadow.projection.token, shadow.copyByteSize}
            : BufferProjectionRange{};
        appendUnique(slot, shadow.sourceNativeResource, BuildRawSrvDescFromUavShadow(shadow), projection);
    };
    // The mirror owns the descriptor records. The index contains only slot
    // identities and updates on publication or removal, independently of frames.
    for (UINT word = 0u; word < kNativeViewStripeCount / 64u; ++word) {
        uint64_t stripes = matchedHeap->directBufferSrvStripes_[word].load(std::memory_order_acquire);
        while (stripes != 0ull) {
            const UINT stripeIndex = word * 64u + static_cast<UINT>(std::countr_zero(stripes));
            stripes &= stripes - 1ull;
            auto& stripe = matchedHeap->viewStripes_[stripeIndex];
            std::lock_guard<std::recursive_mutex> stripeLock(stripe.mutex);
            if (stripe.bufferSrvSlots.size() == stripe.bufferSrvCount) {
                for (const UINT slot : stripe.bufferSrvSlots) {
                    const auto it = stripe.views.find(slot);
                    if (it != stripe.views.end() && it->second) appendView(slot, *it->second);
                }
            } else {
                // A failed index allocation does not hide a live descriptor.
                for (const auto& [slot, view] : stripe.views) {
                    if (slot < directSlots && view) appendView(slot, *view);
                }
            }
        }
    }
    if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
        std::shared_lock heapLock(matchedHeap->heapMutex_);
        const auto collectShadowMap = [&](const auto& shadowMap) {
            for (const auto& [slot, shadow] : shadowMap) {
                if (slot < directSlots) appendShadow(slot, shadow);
            }
        };
        collectShadowMap(matchedHeap->uavShadowSlots_);
        collectShadowMap(matchedHeap->rawTwinShadowSlots_);
    }
    return S_OK;
}
catch (...)
{
    outEntries.clear();
    return E_OUTOFMEMORY;
}

UINT ScarlettDescriptorBridge::DrainHeapDirectWorkLocked(
    Heap& heap,
    bool allowDeferredTexCreate,
    bool isSubmission,
    LONGLONG* outRebindTicks,
    LONGLONG* outPendTicks) const noexcept
try
{
    const UINT directCount = heap.DirectVisibleCount();
    if (directCount == 0u) return 0u;
    UINT total = 0u;

    // 1. Drain pending-raw dirty slots in the direct-visible range.
    if (heap.directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull &&
        heap.pendingRawDirtyBits_ != nullptr) {
        const LONGLONG pendProfT0 = outPendTicks ? QpcNowLocal() : 0LL;
        if (isSubmission) {
            static const LONGLONG kBindlessPendingDrainTicks = QpcTicksForTenthMsLocal(5LL); // 0.5 ms
            const LONGLONG drainStartQpc = allowDeferredTexCreate ? QpcNowLocal() : 0LL;
            const UINT lastWord = (directCount - 1u) >> 6u;
            UINT drained = 0u;
            bool drainBudgetHit = !allowDeferredTexCreate;
            const auto drainWord = [&](UINT w) noexcept {
                const UINT wordBase = w << 6u;
                if (wordBase >= directCount) return;
                const UINT rem = directCount - wordBase;
                const uint64_t mask = (rem >= 64u) ? ~0ull : ((uint64_t{1} << rem) - 1ull);
                uint64_t pending = heap.ReadPendingRawDirtyWord(w, mask);
                while (pending != 0ull) {
                    const UINT slot = wordBase + static_cast<UINT>(std::countr_zero(pending));
                    pending &= pending - 1ull;
                    if (!heap.IsPendingRawDirty(slot)) continue;
                    bool visited = false;
                    if (MaterializePendingRawSlotLocked(heap, slot, true, nullptr, nullptr,
                            !drainBudgetHit, nullptr, 0ull, &visited)) {
                        ++total;
                        cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    if (!visited) continue;
                    if (!drainBudgetHit && (++drained & 15u) == 0u &&
                        (QpcNowLocal() - drainStartQpc) >= kBindlessPendingDrainTicks) {
                        drainBudgetHit = true;
                    }
                }
            };
            if (heap.pendingRawDirtyL0Bits_ != nullptr && heap.pendingRawDirtyL0WordCount_ > 0u) {
                const UINT lastL0 = (std::min)(lastWord >> 6u, heap.pendingRawDirtyL0WordCount_ - 1u);
                for (UINT l0 = 0u; l0 <= lastL0; ++l0) {
                    uint64_t l0Bits = heap.pendingRawDirtyL0Bits_[l0].load(std::memory_order_acquire);
                    while (l0Bits != 0ull) {
                        const UINT w = (l0 << 6u) + static_cast<UINT>(std::countr_zero(l0Bits));
                        l0Bits &= l0Bits - 1ull;
                        if (w <= lastWord) drainWord(w);
                    }
                }
            } else {
                for (UINT w = 0u; w <= lastWord; ++w) drainWord(w);
            }
            if (drained != 0u) {
                descriptor_bridge_detail::CountRawDescriptorWork(
                    descriptor_bridge_detail::RawDescriptorWork::MatVisit, drained);
            }
        } else {
            total += MaterializePendingRawRangeLocked(heap, 0u, directCount, false, 0LL, 0u);
        }
        if (outPendTicks) *outPendTicks += (QpcNowLocal() - pendProfT0);
    }

    // 2. Drain deduplicated VA-rebind dirty slots.
    if (heap.vaRebindDirtyCount_.load(std::memory_order_acquire) != 0u) {
        const UINT slotStride = heap.cpuRanges_[0].increment;
        const UINT64 baseAddr = heap.cpuRanges_[0].base;
        if (heap.mirrorXboxCpu_ && slotStride >= sizeof(CpuMirrorToken) && baseAddr != 0ull) {
            const LONGLONG rebindProfT0 = outRebindTicks ? QpcNowLocal() : 0LL;
            struct ScopedRebindInFlight {
                std::atomic<uint32_t>& counter;
                explicit ScopedRebindInFlight(std::atomic<uint32_t>& c) noexcept : counter(c)
                {
                    counter.fetch_add(1u, std::memory_order_acq_rel);
                }
                ~ScopedRebindInFlight() noexcept
                {
                    counter.fetch_sub(1u, std::memory_order_release);
                }
            } inFlightGuard(heap.vaRebindInFlight_);
            static const LONGLONG kRebindTexBudgetTicks = QpcTicksForTenthMsLocal(20LL); // 2.0 ms
            const LONGLONG rebindStartQpc = (isSubmission && allowDeferredTexCreate) ? QpcNowLocal() : 0LL;
            bool rebindTexBudgetHit = !(isSubmission && allowDeferredTexCreate);
            UINT rebindSynced = 0u;
            std::vector<UINT> rebindSlots;
            heap.DrainVaRebindDirtySlots(rebindSlots);
            std::vector<UINT> requeueSlots;
            const auto isDeferredTexPending = [&](UINT slot) noexcept -> bool {
                const UINT w = slot >> 6u;
                return heap.deferredTexPendingBits_ != nullptr && w < heap.deferredTexPendingWordCount_ &&
                    (heap.deferredTexPendingBits_[w].load(std::memory_order_acquire) &
                     (uint64_t{1} << (slot & 63u))) != 0ull;
            };
            for (UINT slot : rebindSlots) {
                if (slot >= directCount) continue;
                CpuMirrorToken tok{};
                const void* srcPtr = reinterpret_cast<const void*>(
                    static_cast<SIZE_T>(heap.cpuRanges_[0].At(slot)));
                const bool readOk = heap.mirrorRangeValidated_
                    ? (std::memcpy(&tok, srcPtr, sizeof(CpuMirrorToken)), true)
                    : descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(CpuMirrorToken));
                if (!readOk) continue;
                const uint64_t sig = (tok.magic == kCpuMirrorTokenMagic)
                    ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                const bool allowTexCreate = isSubmission && allowDeferredTexCreate && !rebindTexBudgetHit;
                if (SyncDirectMirroredSlot(
                        heap, slot, tok, sig, 0ull,
                        /*rematerializeIfUninit=*/true, allowTexCreate)) {
                    ++total;
                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                } else if (sig != 0ull && !allowTexCreate) {
                    auto* const curSigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
                    const uint64_t afterSig = (curSigs && slot < heap.lastSyncedTokenSigCount_)
                        ? curSigs[slot].load(std::memory_order_acquire) : 0ull;
                    const bool publishedDeferredPlaceholder =
                        isDeferredTexPending(slot) && afterSig == ComputeDeferredPlaceholderTokenSig(sig);
                    if (!publishedDeferredPlaceholder &&
                        !IsTokenSigMatched(tok, sig, afterSig) &&
                        afterSig != ComputeFailedTokenSig(sig) &&
                        afterSig != ComputeEvictedTokenSig(sig)) {
                        try { requeueSlots.push_back(slot); } catch (...) {}
                    }
                }
                if (!rebindTexBudgetHit && (++rebindSynced & 15u) == 0u &&
                    (QpcNowLocal() - rebindStartQpc) >= kRebindTexBudgetTicks) {
                    rebindTexBudgetHit = true;
                }
            }
            for (UINT slot : requeueSlots) {
                (void)heap.EnqueueVaRebindDirtySlot(slot, /*bumpDirectEpoch=*/false);
            }
            if (outRebindTicks) *outRebindTicks += (QpcNowLocal() - rebindProfT0);
        }
    }

    // 3. Flush dirty staging-to-visible slots (O(dirty words) via L0 summary bitmap).
    if (heap.directVisibleDirtyCount_.load(std::memory_order_acquire) != 0ull) {
        total += FlushDirtySlotsInRange(heap, 0u, directCount);
    }

    // 4. Upgrade any lazy SRV/UAV slots whose backing ScarlettResource has already materialized.
    if ((heap.lazySrvCount_.load(std::memory_order_acquire) != 0u ||
         heap.lazyUavCount_.load(std::memory_order_acquire) != 0u) &&
        heap.HasAnyMetaBitInRange(0u, directCount)) {
        total += UpgradeMaterializedLazySlotsInRange(heap, 0u, directCount);
    }

    if (total != 0u && heap.visibleWorkEpochs_) {
        heap.visibleWorkEpochs_->materializedGen_.fetch_add(1ull, std::memory_order_release);
    }
    return total;
}
catch (...)
{
    return 0u;
}

UINT ScarlettDescriptorBridge::MaterializeDirtyForVisibleHeap(ID3D12DescriptorHeap* visibleHeap) const noexcept
try
{
    // GPU ResourceDescriptorHeap[] can only index direct-visible slots of shader-visible heaps.
    // Recording handles ONLY current-command direct work (never background texture upgrades
    // and never raw mirror scans of other heaps).
    if (!visibleHeap || !HasAnyShaderVisibleDirectWork()) return 0u;
    const uint64_t heapGeneration = descriptor_bridge_detail::HeapGeneration();
    const auto readLazyMaterializedCount = []() noexcept -> uint64_t {
        const uint64_t count = ScarlettResource::SnapshotStats().lazyResourcesMaterialized;
        std::atomic_thread_fence(std::memory_order_acquire);
        return count;
    };
    const uint64_t vaClearBefore = vaGlobalClearEpoch_.load(std::memory_order_acquire);
    struct CleanObservation {
        const ScarlettDescriptorBridge* bridge = nullptr;
        ID3D12DescriptorHeap* heap = nullptr;
        uint64_t epoch = 0ull;
        uint64_t vaClearEpoch = 0ull;
        uint64_t lazyMaterialized = 0ull;
        uint64_t heapGeneration = 0ull;
        bool hadLazySlots = false;
        std::shared_ptr<const Heap::VisibleWorkEpochs> epochs;
    };
    static thread_local std::array<CleanObservation, 4u> cleanObservations{};
    auto& clean = cleanObservations[(reinterpret_cast<uintptr_t>(visibleHeap) >> 4u) & 3u];
    if (clean.bridge == this && clean.heap == visibleHeap && clean.heapGeneration == heapGeneration &&
        clean.epochs != nullptr &&
        clean.epochs->directVisiblePendingRawEpoch_.load(std::memory_order_acquire) == clean.epoch &&
        clean.vaClearEpoch == vaClearBefore &&
        (!clean.hadLazySlots || clean.lazyMaterialized == readLazyMaterializedCount()) &&
        descriptor_bridge_detail::HeapGeneration() == heapGeneration) {
        return 0u;
    }
    BridgeSharedLockGuard lock(*this);
    Heap* boundHeap = FindVisibleViewHeap(
        heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)], visibleHeap);
    if (!boundHeap || !boundHeap->visibleWorkEpochs_) return 0u;
    const UINT directCount = boundHeap->DirectVisibleCount();
    if (directCount == 0u) return 0u;
    const auto& epochs = boundHeap->visibleWorkEpochs_;
    const uint64_t startEpoch = epochs->directVisiblePendingRawEpoch_.load(std::memory_order_acquire);
    const uint64_t startVaClear = vaGlobalClearEpoch_.load(std::memory_order_acquire);
    const uint64_t startLazyMat = readLazyMaterializedCount();
    const UINT total = DrainHeapDirectWorkLocked(
        *boundHeap, /*allowDeferredTexCreate=*/false, /*isSubmission=*/false);
    const bool hasLazyNow =
        boundHeap->lazySrvCount_.load(std::memory_order_acquire) != 0u ||
        boundHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u;
    if (boundHeap->directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) == 0ull &&
        boundHeap->directVisibleDirtyCount_.load(std::memory_order_acquire) == 0ull &&
        boundHeap->vaRebindInFlight_.load(std::memory_order_acquire) == 0u &&
        epochs->directVisiblePendingRawEpoch_.load(std::memory_order_acquire) == startEpoch &&
        vaGlobalClearEpoch_.load(std::memory_order_acquire) == startVaClear &&
        (!hasLazyNow || readLazyMaterializedCount() == startLazyMat) &&
        descriptor_bridge_detail::HeapGeneration() == heapGeneration) {
        clean = {this, visibleHeap, startEpoch, startVaClear, startLazyMat, heapGeneration, hasLazyNow, epochs};
    }
    return total;
}
catch (...) {
    return 0u;
}

UINT ScarlettDescriptorBridge::EnsureGpuRangeMaterialized(UINT64 gpuHandle, UINT count) const noexcept
{
    if (!gpuHandle || count == 0u) return 0u;
    BridgeSharedLockGuard lock(*this);
    for (Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
        if (!heap || !heap->visible_) continue;
        UINT index = 0u;
        for (const auto& range : heap->gpuRanges_) {
            if (range.Index(gpuHandle, 1u, index) && index < heap->LogicalCount()) {
                const UINT clamped = (std::min)(count, heap->LogicalCount() - index);
                UINT total = 0u;
                if (heap->pendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
                    total += MaterializePendingRawRangeLocked(*heap, index, clamped);
                }
                total += FlushDirtySlotsInRange(*heap, index, clamped);
                if ((heap->lazySrvCount_.load(std::memory_order_acquire) != 0u ||
                     heap->lazyUavCount_.load(std::memory_order_acquire) != 0u) &&
                    heap->HasAnyMetaBitInRange(index, clamped)) {
                    total += UpgradeMaterializedLazySlotsInRange(*heap, index, clamped);
                }
                return total;
            }
        }
    }
    return 0u;
}

HRESULT ScarlettDescriptorBridge::ResolveCpu(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T handle, UINT count,
                   D3D12_CPU_DESCRIPTOR_HANDLE& out, bool requireInitialized) const
{
    out = {};
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(type, handle, count);
    if (!span.heap) return E_INVALIDARG;
    if (requireInitialized && !Initialized(*span.heap, span.index, span.count)) return E_NOTIMPL;
    MaterializeRange(*span.heap, span.index, span.count);
    out = span.heap->CpuAt(span.index);
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::ResolveGpu(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                   ID3D12DescriptorHeap** outVisibleHeap, bool requireInitialized) const
{
    return ResolveGpuSlot(handle, count, out, outVisibleHeap, nullptr, nullptr, requireInitialized);
}

void ScarlettDescriptorBridge::SetTitleHeapOwner(
    Heap& heap, d3d12_internal::ScarlettDescriptorHeap* owner) noexcept
{
    std::unique_lock lock(mutex_);
    heap.titleOwner_ = owner;
}

Microsoft::WRL::ComPtr<IUnknown> ScarlettDescriptorBridge::AcquireTitleHeapOwner(
    ID3D12DescriptorHeap* visibleHeap) const noexcept
{
    ComPtr<IUnknown> owner;
    if (!visibleHeap) return owner;
    BridgeSharedLockGuard lock(*this);
    const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
    const Heap* heap = FindVisibleViewHeap(viewHeaps, visibleHeap);
    if (!heap || !heap->titleOwner_) return owner;

    // The registry lock keeps the wrapper allocated while we try to retain
    // it. A final Release may already have set refs to zero while waiting to
    // detach the registration, so regular AddRef would resurrect it.
    auto* title = heap->titleOwner_;
    ULONG refs = title->refs.load(std::memory_order_relaxed);
    while (refs != 0u) {
        if (title->refs.compare_exchange_weak(refs, refs + 1u, std::memory_order_relaxed)) {
            owner.Attach(reinterpret_cast<IUnknown*>(title));
            break;
        }
    }
    return owner;
}

HRESULT ScarlettDescriptorBridge::SnapshotDirectTextureUavs(ID3D12DescriptorHeap* visibleHeap,
    std::vector<DirectTextureUav>& views, UINT64& epoch) const noexcept
{
    views.clear();
    epoch = 0;
    if (!visibleHeap) return E_INVALIDARG;
    struct MipUsage { UINT reads = 0, writes = 0; };
    static_assert(D3D12_REQ_MIP_LEVELS < 32);
    std::unordered_map<ID3D12Resource*, MipUsage> usage;
    std::vector<DirectTextureUav> captured;
    try {
        std::unique_lock lock(mutex_);
        const auto* heap = FindVisibleViewHeap(
            heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)], visibleHeap);
        if (!heap) return E_INVALIDARG;
        for (size_t i = 0; i < heap->directTextureGroups_.size(); ++i) {
            const auto& group = heap->directTextureGroups_[i];
            for (uint64_t pages = group.livePages; pages; pages &= pages - 1) {
                const UINT page = std::countr_zero(pages);
                for (uint64_t bits = group.liveSlots[page]; bits; bits &= bits - 1) {
                    const UINT slot = UINT(i) * 4096u + page * 64u + std::countr_zero(bits);
                    if (slot >= heap->DirectVisibleCount()) return E_UNEXPECTED;
                    const UINT tag = heap->GetSlotEncodedStride(slot);
                    if ((tag & stride_layout::kindBitsMask) != stride_layout::texture2D) continue;
                    const auto& entries = heap->ViewStripe(slot).views;
                    const auto it = entries.find(slot);
                    if (it == entries.end() || !IsDirectTextureView(it->second.get())) return E_UNEXPECTED;
                    const NativeView& view = *it->second;
                    if (stride_layout::IsTextureUav(tag)) {
                        // PublishedUavStride already checked the device and backing.
                        // Require the same native descriptor and lifetime pin here.
                        if (!view.unordered || view.counter || view.viewAddressSource ||
                            heap->initialized_[slot].load(std::memory_order_acquire) != Heap::kSlotStateNative ||
                            !heap->slotQuickKeys_[slot].load(std::memory_order_acquire) ||
                            EncodeTextureUavStride(view.uav) != tag) return E_UNEXPECTED;
                        const UINT mip = view.uav.Texture2D.MipSlice;
                        if (mip >= D3D12_REQ_MIP_LEVELS) return E_UNEXPECTED;
                        auto& writes = usage[view.resource.Get()].writes;
                        // Reinterpreted formats share a subresource transition.
                        // Each actual store still uses its own slot's numeric tag.
                        if (!(writes & (1u << mip))) {
                            captured.push_back({view.resource, mip, view.uav.Format});
                            writes |= 1u << mip;
                        }
                        continue;
                    }
                    // Direct stores only support single-slice, plane-zero Texture2D.
                    // Such a backing can also have a one-slice array SRV.
                    const auto& srv = view.srv;
                    if (view.unordered || ViewStride(&srv) != tag) continue;
                    UINT first, count;
                    if (srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && !srv.Texture2D.PlaneSlice) {
                        first = srv.Texture2D.MostDetailedMip;
                        count = srv.Texture2D.MipLevels;
                    } else if (srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                               !srv.Texture2DArray.FirstArraySlice && !srv.Texture2DArray.PlaneSlice) {
                        first = srv.Texture2DArray.MostDetailedMip;
                        count = srv.Texture2DArray.MipLevels;
                    } else continue;
                    if (first >= D3D12_REQ_MIP_LEVELS) continue;
                    count = (std::min)(count, UINT(D3D12_REQ_MIP_LEVELS) - first);
                    usage[view.resource.Get()].reads |= ((1u << count) - 1u) << first;
                }
            }
        }
        for (auto& view : captured)
            view.overlapsSrv = (usage.at(view.resource.Get()).reads & (1u << view.mip)) != 0u;
        views.swap(captured);
        epoch = heap->directTextureUavEpoch_.load(std::memory_order_acquire);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

bool ScarlettDescriptorBridge::DirectTextureUavsCurrent(ID3D12DescriptorHeap* visibleHeap,
    UINT64 epoch) const noexcept
{
    if (!visibleHeap || !epoch) return false;
    const auto* heap = FindVisibleViewHeap(
        heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)], visibleHeap);
    return heap && epoch == heap->directTextureUavEpoch_.load(std::memory_order_acquire);
}

HRESULT ScarlettDescriptorBridge::AppendDirectHeapTextureReferences(
    ID3D12DescriptorHeap* visibleHeap,
    std::vector<ComPtr<IUnknown>>& retained) const
{
    // Called under TryLockDescriptorPublication after replay waits. An
    // immutable root spans every page of this publication through enqueue.
    auto* const heap = FindVisibleViewHeap(
        heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)], visibleHeap);
    if (!heap || !heap->directTextureCount_) return S_OK;
    if (!heap->directTextureSnapshot_) {
        struct Snapshot final : pool_core::RefCountedIUnknownBase<Snapshot> {
            std::vector<std::shared_ptr<const Heap::TextureGroup>> groups;
        };
        ComPtr<Snapshot> snapshot;
        snapshot.Attach(new Snapshot());
        for (size_t i = 0; i < heap->directTextureGroups_.size(); ++i) {
            auto& group = heap->directTextureGroups_[i];
            if (!group.livePages) continue;
            if (!group.published) {
                auto block = std::make_shared<Heap::TextureGroup>();
                block->reserve(std::popcount(group.livePages));
                for (uint64_t pages = group.livePages; pages; pages &= pages - 1) {
                    const UINT page = std::countr_zero(pages);
                    if (!group.pages[page]) {
                        auto pins = std::make_shared<Heap::TexturePage>();
                        pins->reserve(std::popcount(group.liveSlots[page]));
                        for (uint64_t bits = group.liveSlots[page]; bits; bits &= bits - 1) {
                            const UINT slot = UINT(i) * 4096u + page * 64u + std::countr_zero(bits);
                            if (slot >= heap->DirectVisibleCount()) return E_UNEXPECTED;
                            const auto& views = heap->ViewStripe(slot).views;
                            const auto it = views.find(slot);
                            if (it == views.end() || !IsDirectTextureView(it->second.get())) return E_UNEXPECTED;
                            // A NativeView also owns its counter and the source
                            // of a shadow. No extra per-submit COM AddRefs.
                            pins->push_back(it->second);
                        }
                        group.pages[page] = std::move(pins);
                    }
                    block->push_back(group.pages[page]);
                }
                group.published = std::move(block);
            }
            snapshot->groups.push_back(group.published);
        }
        heap->directTextureSnapshot_ = std::move(snapshot);
    }
    retained.push_back(heap->directTextureSnapshot_);
    return S_OK;
}

void ScarlettDescriptorBridge::AppendDirectHeapBufferReferences(
    ID3D12DescriptorHeap* visibleHeap,
    std::vector<Microsoft::WRL::ComPtr<IUnknown>>& retained) const
{
    const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
    const Heap* heap = FindVisibleViewHeap(viewHeaps, visibleHeap);
    if (!heap || !heap->viewStripes_) return;

    // The publication lock freezes both the native descriptors and their
    // reverse index. Only allocations indexed for migration can contribute
    // slots. Their shared or standalone origin does not affect volatility.
    std::unordered_set<ID3D12Resource*> seen;
    const auto keep = [&](ID3D12Resource* resource) {
        if (resource && seen.insert(resource).second) retained.emplace_back(resource);
    };
    const auto visitSlot = [&](const NativeViewResIndexEntry& entry) {
        if (entry.heap != heap || entry.slot >= heap->DirectVisibleCount() ||
            heap->initialized_[entry.slot].load(std::memory_order_acquire) != Heap::kSlotStateNative) return;
        const auto& views = heap->ViewStripe(entry.slot).views;
        const auto view = views.find(entry.slot);
        if (view == views.end() || !view->second) return;
        keep(view->second->resource.Get());
        keep(view->second->counter.Get());
        keep(view->second->viewAddressSource.Get());
        for (const auto* shadows : {&heap->uavShadowSlots_, &heap->rawTwinShadowSlots_}) {
            if (const auto shadow = shadows->find(entry.slot); shadow != shadows->end()) {
                keep(shadow->second.shadowResource.Get());
                keep(shadow->second.sourceNativeResource.Get());
            }
        }
    };
    for (const auto& shard : nativeViewResIndex_) {
        for (const auto& [resource, slots] : shard.trackedEntries) {
            if (slots.large) {
                for (const auto& slot : *slots.large) visitSlot(slot);
            } else {
                for (size_t i = 0u; i < slots.smallCount; ++i) visitSlot(slots.inlineItems[i]);
            }
        }
    }
}

bool ScarlettDescriptorBridge::PrepareDirectSamplers(ID3D12DescriptorHeap* visible,
    std::span<const translated_shader_cache::NativeSamplerUse> slots) const
{
    if (!visible) return false;
    std::shared_lock lock(mutex_);
    Heap* heap = FindVisibleViewHeap(heaps_, visible);
    if (!heap || heap->type_!=D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return false;
    // Reuse copy-source validation for stale mirror tokens. A default
    // descriptor in an uninitialized desktop slot is not a guest binding.
    for (const auto& use : slots) {
        const UINT slot=use.slot;
        if (slot>=heap->DirectVisibleCount() ||
            FAILED(PrepareCopySource({heap,slot,1},true)) || !Initialized(*heap,slot,1))
            return false;
        // Gather4_LZ requires a live level zero. The reduction mode
        // must agree with the HLSL sampler type on every dispatch.
        SamplerMirrorToken token{};
        D3D12_SAMPLER_DESC desc{};
        const auto& range=heap->cpuRanges_[0];
        if (!range.base || range.increment<sizeof(token) ||
            !ReadMirroredSamplerToken(reinterpret_cast<const uint8_t*>(range.At(slot)),false,token) ||
            !samplerMirrorStore_.Lookup(token,desc) ||
            bool(D3D12_DECODE_IS_COMPARISON_FILTER(desc.Filter))!=use.comparison ||
            (use.gather && !(desc.MinLOD<=0.f && desc.MaxLOD>=0.f))) return false;
    }
    return true;
}

bool ScarlettDescriptorBridge::SnapshotSamplerClasses(ID3D12DescriptorHeap* visible,
                                                       SamplerClasses& classes) const
{
    if (!visible) return false;
    std::shared_lock lock(mutex_);
    Heap* heap=FindVisibleViewHeap(heaps_,visible);
    if (!heap || heap->type_!=D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ||
        !CpuCopyMirrorEnabled() || !heap->mirrorXboxCpu_) return false;
    const UINT n=heap->DirectVisibleCount();
    if (!n || n>D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE) return false;
    // Synchronize raw CPU token writes first. Never trust the previous
    // dispatch's sampler classes, including for a reused native heap.
    bool complete=false;
    SyncDirectMirroredSamplerRange(*heap,0,n,&complete,false);
    if (!complete) return false;
    const auto* sigs=heap->EnsureLastSyncedTokenSigs();
    if (!sigs || heap->lastSyncedTokenSigCount_<n) return false;
    const auto& range=heap->cpuRanges_[0];
    std::lock_guard<std::mutex> syncLock(samplerSyncMutex_);
    classes.fill(0);
    for (UINT i=0;i<n;++i) {
        SamplerMirrorToken token{};
        if (!ReadMirroredSamplerToken(reinterpret_cast<const uint8_t*>(range.At(i)),false,token))
            return false;
        if (token.magic!=kSamplerMirrorTokenMagic) continue;
        D3D12_SAMPLER_DESC desc{};
        if (!Initialized(*heap,i,1) ||
            sigs[i].load(std::memory_order_acquire)!=ComputeSamplerMirrorTokenSig(token) ||
            !samplerMirrorStore_.Lookup(token,desc)) return false;
        const UINT mask=(D3D12_DECODE_IS_COMPARISON_FILTER(desc.Filter) ? 2u : 1u) |
                        (desc.MinLOD<=0.f && desc.MaxLOD>=0.f ? 4u : 0u);
        classes[i/8]|=mask<<((i%8)*4u);
    }
    return true;
}

ID3D12Resource* ScarlettDescriptorBridge::AcquireLiveStrideBufferForNativeHeap(ID3D12DescriptorHeap* nativeVisibleHeap) const noexcept
{
    if (!nativeVisibleHeap || !device_) return nullptr;
    std::shared_lock lock(mutex_);
    const Heap* heap = FindVisibleViewHeap(heaps_, nativeVisibleHeap);
    return heap ? heap->AcquireLiveStrideBuffer(device_.Get()) : nullptr;
}

uint64_t ScarlettDescriptorBridge::ComputeResourceViewTitleVa(
    ID3D12Resource* res, bool unordered,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* srv,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* uav,
    const ScarlettResourceAddressRegistry* resourceRegistry) noexcept
{
    if (!unordered && srv && srv->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
        return srv->RaytracingAccelerationStructure.Location;
    }
    if (!res) return 0ull;
    const auto computeBufferOffset = [&](auto* desc, auto bufDim, auto unknownDim, auto rawFlag, UINT64& outOff) noexcept {
        if (desc && desc->ViewDimension == bufDim) {
            const UINT64 elemBytes = BufferViewFirstElementBytes(
                desc->Format, desc->Buffer.StructureByteStride, (desc->Buffer.Flags & rawFlag) != 0);
            if (elemBytes == 0ull || desc->Buffer.FirstElement > UINT64_MAX / elemBytes) {
                return false;
            }
            outOff = desc->Buffer.FirstElement * elemBytes;
            return true;
        }
        return (!desc || desc->ViewDimension == unknownDim) &&
               res->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    };
    UINT64 byteOff = 0ull;
    const bool ok = unordered
        ? computeBufferOffset(uav, D3D12_UAV_DIMENSION_BUFFER, D3D12_UAV_DIMENSION_UNKNOWN, D3D12_BUFFER_UAV_FLAG_RAW, byteOff)
        : computeBufferOffset(srv, D3D12_SRV_DIMENSION_BUFFER, D3D12_SRV_DIMENSION_UNKNOWN, D3D12_BUFFER_SRV_FLAG_RAW, byteOff);
    if (!ok) return 0ull;
    UINT64 baseAddr = 0ull;
    if (resourceRegistry) {
        ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (resourceRegistry->TryPeekByNativeMetadata(res, meta) && meta.baseAddress != 0ull) {
            baseAddr = meta.baseAddress;
        }
    }
    if (baseAddr == 0ull) baseAddr = res->GetGPUVirtualAddress();
    return (baseAddr != 0ull && byteOff <= UINT64_MAX - baseAddr) ? (baseAddr + byteOff) : 0ull;
}

uint64_t ScarlettDescriptorBridge::ComputeBufferRangeTitleVa(
    ID3D12Resource* source, UINT64 byteOffset,
    const ScarlettResourceAddressRegistry* resourceRegistry) noexcept
{
    const uint64_t sourceBase = ComputeResourceViewTitleVa(
        source, false, nullptr, nullptr, resourceRegistry);
    return sourceBase && byteOffset <= UINT64_MAX - sourceBase ? sourceBase + byteOffset : 0ull;
}

void ScarlettDescriptorBridge::SetNativeViewShadowSource(NativeView& view, const UavShadowEntry& shadow) noexcept
{
    if (!view.resource || view.resource.Get() != shadow.shadowResource.Get() || !shadow.sourceNativeResource) return;
    // Retain the source and resolve its title address when the sidecar is built.
    // A range shadow starts at zero. A full-resource shadow keeps the view offset.
    view.viewAddressSource = shadow.sourceNativeResource;
    if (shadow.copyByteSize != 0ull) {
        view.viewAddressSourceOffset = shadow.srcByteOffset;
    }
}

uint64_t ScarlettDescriptorBridge::ComputeNativeViewTitleVa(
    const NativeView& view, const ScarlettResourceAddressRegistry* resourceRegistry) noexcept
{
    if (view.cbvSnapshot) return 0ull;
    if (view.projection.token) return view.projection.titleVa;
    if (resourceRegistry) {
        const uint64_t cached = view.cachedTitleVa.value.load(std::memory_order_acquire);
        if (cached != 0ull) return (cached == UINT64_MAX) ? 0ull : cached;
    }
    ID3D12Resource* const source = view.viewAddressSource ? view.viewAddressSource.Get() : view.resource.Get();
    const uint64_t va = view.viewAddressSourceOffset != UINT64_MAX
        ? ComputeBufferRangeTitleVa(source, view.viewAddressSourceOffset, resourceRegistry)
        : ComputeResourceViewTitleVa(source, view.unordered,
            view.unordered ? nullptr : &view.srv, view.unordered ? &view.uav : nullptr, resourceRegistry);
    if (resourceRegistry) {
        view.cachedTitleVa.value.store(
            (va == 0ull || va == UINT64_MAX) ? UINT64_MAX : va, std::memory_order_release);
    }
    return va;
}

void ScarlettDescriptorBridge::RegisterVisibleViewHeap(
    ID3D12DescriptorHeap* nativeVisibleHeap, const ScarlettDescriptorBridge* bridge, const Heap* heap) noexcept
{
    if (!nativeVisibleHeap || !bridge || !heap) return;
    auto& reg = GetVisibleViewHeapRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    try { reg.entries[nativeVisibleHeap] = VisibleViewHeapEntry{bridge, heap}; } catch (...) {}
}

void ScarlettDescriptorBridge::UnregisterVisibleViewHeap(ID3D12DescriptorHeap* nativeVisibleHeap) noexcept
{
    if (!nativeVisibleHeap) return;
    auto& reg = GetVisibleViewHeapRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    reg.entries.erase(nativeVisibleHeap);
}

void ScarlettDescriptorBridge::UnregisterVisibleViewHeapsForBridge(const ScarlettDescriptorBridge* bridge) noexcept
{
    if (!bridge) return;
    auto& reg = GetVisibleViewHeapRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    for (auto it = reg.entries.begin(); it != reg.entries.end();) {
        if (it->second.bridge == bridge) it = reg.entries.erase(it);
        else ++it;
    }
}

ID3D12Resource* ScarlettDescriptorBridge::AcquireLiveViewAddressBufferForNativeHeap(
    ID3D12DescriptorHeap* nativeVisibleHeap) const noexcept
{
    if (!nativeVisibleHeap || !device_) return nullptr;
    std::shared_lock lock(mutex_);
    const Heap* heap = FindVisibleViewHeap(heaps_, nativeVisibleHeap);
    return heap ? heap->AcquireLiveViewAddressBuffer(device_.Get(), resourceRegistry_.get()) : nullptr;
}

Microsoft::WRL::ComPtr<ID3D12Resource> ScarlettDescriptorBridge::AcquireLiveViewAddressBufferByNativeHeap(
    ID3D12DescriptorHeap* nativeVisibleHeap) noexcept
{
    if (!nativeVisibleHeap) return nullptr;
    auto& reg = GetVisibleViewHeapRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    const auto it = reg.entries.find(nativeVisibleHeap);
    if (it == reg.entries.end() || !it->second.bridge || !it->second.heap || !it->second.bridge->device_) {
        return nullptr;
    }
    return Microsoft::WRL::ComPtr<ID3D12Resource>(it->second.heap->AcquireLiveViewAddressBuffer(
        it->second.bridge->device_.Get(),
        it->second.bridge->resourceRegistry_.get()));
}

HRESULT ScarlettDescriptorBridge::AllocateReservedHeapRun(
    ID3D12DescriptorHeap* visibleHeap, UINT slotCount,
    D3D12_CPU_DESCRIPTOR_HANDLE& outCpuStart, UINT& outIncrement, UINT& outBaseSlot,
    ComPtr<IUnknown>& outKeepAlive) const noexcept
{
    outCpuStart = {};
    outIncrement = 0u;
    outBaseSlot = 0u;
    outKeepAlive.Reset();
    if (!visibleHeap || slotCount < 2u || !device_) return E_INVALIDARG;
    std::shared_ptr<DynamicTablePool> drainedPool;
    for (int attempt = 0; attempt < 2; ++attempt) {
        {
            BridgeSharedLockGuard lock(*this);
            const Heap* matchedHeap = FindVisibleViewHeap(
                heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)], visibleHeap);
            if (!matchedHeap || !matchedHeap->dynamicPool_ || !matchedHeap->cpuRanges_[2].Valid()) return E_NOTIMPL;
            // Place permanent reserved runs at the high end of the dynamic pool.
            ComPtr<DynamicTableLease> lease = LeaseDynamicViews(
                *matchedHeap, slotCount, /*fromHighEnd=*/true,
                nullptr, /*allowWideZoneSpill=*/attempt != 0);
            if (!lease || lease->Count() < slotCount) {
                if (attempt == 0 && slotCount <= matchedHeap->dynamicPool_->capacity) {
                    drainedPool = matchedHeap->dynamicPool_;
                } else {
                    if (drainedPool) drainedPool->RecordPressureDrainResult(false);
                    return E_OUTOFMEMORY;
                }
            } else {
                if (drainedPool) drainedPool->RecordPressureDrainResult(true);
                const UINT baseSlot = lease->BaseIndex();
                const UINT inc = matchedHeap->cpuRanges_[2].increment;
                outCpuStart.ptr = visibleHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T{baseSlot} * inc;
                outIncrement = inc;
                outBaseSlot = baseSlot;
                outKeepAlive = lease;
                return S_OK;
            }
        }
        if (attempt != 0 || !drainedPool) break;
        if (!DynamicTablePool::TriggerPressureDrain(slotCount, drainedPool.get(), /*fromHighEnd=*/true)) {
            drainedPool.reset();
        }
    }
    return E_OUTOFMEMORY;
}

HRESULT ScarlettDescriptorBridge::ResolveGpuSlot(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                       ID3D12DescriptorHeap** outVisibleHeap, UINT* outHeapIndex,
                       D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType, bool requireInitialized) const
{
    out = {};
    if (outVisibleHeap) *outVisibleHeap = nullptr;
    if (outHeapIndex) *outHeapIndex = 0u;
    if (outHeapType) *outHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    if (!count) return E_INVALIDARG;
    BridgeSharedLockGuard lock(*this);
    for (Heap* heap : heaps_) {
        if (!heap->visible_) continue;
        UINT index = 0u;
        for (const auto& range : heap->gpuRanges_) {
            if (range.Index(handle, count, index) && index < heap->DirectVisibleCount() &&
                count <= heap->DirectVisibleCount() - index) {
                if (requireInitialized && !GpuInitialized(*heap, index, count)) return E_NOTIMPL;
                if (heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) MaterializeRange(*heap, index, count);
                out.ptr = heap->gpuRanges_[1].At(index);
                if (outVisibleHeap) *outVisibleHeap = heap->visible_.Get();
                if (outHeapIndex) *outHeapIndex = index;
                if (outHeapType) *outHeapType = heap->type_;
                return S_OK;
            }
        }
    }
    return E_INVALIDARG;
}

bool ScarlettDescriptorBridge::TryResolveGpuToStagingCpu(UINT64 handle, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE& outStagingCpu) const noexcept
{
    outStagingCpu = {};
    if (!count || handle == 0ull) return false;
    BridgeSharedLockGuard lock(*this);
    for (Heap* heap : heaps_) {
        if (!heap->visible_) continue;
        UINT index = 0u;
        for (const auto& range : heap->gpuRanges_) {
            if (range.Index(handle, count, index)) {
                if (index >= heap->LogicalCount() || count > heap->LogicalCount() - index) return false;
                if (heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                    heap->pendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
                    (void)MaterializePendingRawRangeLocked(*heap, index, count);
                }
                outStagingCpu = heap->CpuAt(index);
                return outStagingCpu.ptr != 0u;
            }
        }
    }
    return false;
}

HRESULT ScarlettDescriptorBridge::CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                              D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                              UINT64 cbvTitleAddr, UINT cbvTitleSize, CbvSnapshotPtr snapshot)
{
    D3D12_CONSTANT_BUFFER_VIEW_DESC stagedDesc{};
    const D3D12_CONSTANT_BUFFER_VIEW_DESC* effectiveDesc = desc;
    UINT64 effectiveTitleAddr = cbvTitleAddr;
    UINT effectiveTitleSize = cbvTitleSize;
    const bool titleBacked = cbvTitleAddr != 0ull && cbvTitleSize != 0u;
    if (snapshot && (!desc || !snapshot->backing ||
        snapshot->desc.BufferLocation != desc->BufferLocation ||
        snapshot->desc.SizeInBytes != desc->SizeInBytes)) {
        return E_INVALIDARG;
    }
    if (desc && (!IsValidCbvDesc(*desc) || (titleBacked && !snapshot))) {
        if (!titleBacked && !IsStageableUnalignedCbvDesc(*desc)) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return E_INVALIDARG;
        }
        constexpr UINT kMaxCbvBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
        const UINT64 srcAddr = titleBacked ? cbvTitleAddr : desc->BufferLocation;
        const UINT srcSize = (std::min)(titleBacked ? cbvTitleSize : desc->SizeInBytes, kMaxCbvBytes);
        const HRESULT hr = RestageCbv(srcAddr, srcSize, stagedDesc, snapshot);
        if (FAILED(hr)) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return hr;
        }
        effectiveDesc = &stagedDesc;
        effectiveTitleAddr = srcAddr;
        effectiveTitleSize = srcSize;
    }
    return WriteConstantBufferViewImpl(
        effectiveDesc, dest, effectiveTitleAddr, effectiveTitleSize, std::move(snapshot));
}

} // namespace pc_compat
