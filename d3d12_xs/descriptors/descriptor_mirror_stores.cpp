// Out-of-line mirror stores, native-view index, pending-raw history, and GPU resolution helpers.
#include "../scarlett_descriptor_bridge.h"
#include "../scarlett_resource_registry.h"

namespace pc_compat {

namespace {

UINT64 BufferViewFirstElementBytes(DXGI_FORMAT format, UINT structuredStride, bool isRaw) noexcept
{
    if (structuredStride != 0u) {
        return static_cast<UINT64>(structuredStride);
    }
    if (isRaw || format == DXGI_FORMAT_R32_TYPELESS) {
        return 4ull;
    }
    const UINT typed = srv_backing::TypedBufferElementBytes(format);
    return typed != 0u ? static_cast<UINT64>(typed) : 4ull;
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

} // namespace

// --- SamplerMirrorStore and direct mirrored sampler sync ---

bool ScarlettDescriptorBridge::SamplerMirrorStore::Intern(const D3D12_SAMPLER_DESC& desc, SamplerMirrorToken& outTok) noexcept
{
    outTok = {};
    Key key{};
    key.desc = desc;
    // Normalize -0.0f to +0.0f so identical samplers deduplicate reliably.
    if (key.desc.MipLODBias == 0.0f) {
        key.desc.MipLODBias = 0.0f;
    }
    if (key.desc.MinLOD == 0.0f) {
        key.desc.MinLOD = 0.0f;
    }
    if (key.desc.MaxLOD == 0.0f) {
        key.desc.MaxLOD = 0.0f;
    }
    for (float& c : key.desc.BorderColor) {
        if (c == 0.0f) {
            c = 0.0f;
        }
    }
    const uint32_t h32 = HashKey32(key);
    std::unique_lock lock(lock_);
    const auto it = map_.find(key);
    if (it != map_.end()) {
        outTok.magic = kSamplerMirrorTokenMagic;
        outTok.generation = 1u;
        outTok.recordId = it->second;
        outTok.hash32 = h32;
        return true;
    }
    try {
        const uint32_t id = static_cast<uint32_t>(entries_.size()) + 1u;
        entries_.push_back(key.desc);
        map_.emplace(key, id);
        outTok.magic = kSamplerMirrorTokenMagic;
        outTok.generation = 1u;
        outTok.recordId = id;
        outTok.hash32 = h32;
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool ScarlettDescriptorBridge::SamplerMirrorStore::Lookup(const SamplerMirrorToken& tok, D3D12_SAMPLER_DESC& outDesc) const noexcept
{
    if (tok.magic != kSamplerMirrorTokenMagic || tok.generation != 1u || tok.recordId == 0u) {
        return false;
    }
    std::shared_lock lock(lock_);
    const size_t idx = static_cast<size_t>(tok.recordId - 1u);
    if (idx >= entries_.size()) {
        return false;
    }
    outDesc = entries_[idx];
    return true;
}

uint32_t ScarlettDescriptorBridge::SamplerMirrorStore::HashKey32(const Key& key) noexcept
{
    const auto* bytes = reinterpret_cast<const uint8_t*>(&key.desc);
    uint64_t h = 0x534D50549E3779B9ull;
    for (size_t i = 0u; i < sizeof(D3D12_SAMPLER_DESC); ++i) {
        h ^= bytes[i];
        h *= 0x100000001B3ull;
    }
    const uint32_t v = static_cast<uint32_t>(h ^ (h >> 32u));
    return v != 0u ? v : 1u;
}

UINT ScarlettDescriptorBridge::SyncDirectMirroredSamplerRange(Heap& heap, UINT startSlot, UINT count) const noexcept
{
    if (count == 0u || heap.type_ != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ||
        !heap.visible_ || !heap.mirrorXboxCpu_) {
        return 0u;
    }
    const UINT directSlots = heap.DirectVisibleCount();
    const UINT slotStride = heap.cpuRanges_[0].increment;
    const UINT64 baseAddr = heap.cpuRanges_[0].base;
    if (startSlot >= directSlots || slotStride < sizeof(SamplerMirrorToken) || baseAddr == 0ull) {
        return 0u;
    }
    const UINT endSlot = startSlot + (std::min)(count, directSlots - startSlot);
    std::atomic<uint64_t>* const sigs = heap.EnsureLastSyncedTokenSigs();
    const UINT sigCount = sigs ? heap.lastSyncedTokenSigCount_ : 0u;
    const uint8_t* const basePtr = reinterpret_cast<const uint8_t*>(static_cast<SIZE_T>(baseAddr));
    const bool validated = heap.mirrorRangeValidated_;
    UINT synced = 0u;
    for (UINT slot = startSlot; slot < endSlot; ++slot) {
        SamplerMirrorToken tok{};
        const uint8_t* const srcPtr = basePtr + SIZE_T{slot} * slotStride;
        if (validated) {
            std::memcpy(&tok, srcPtr, sizeof(tok));
        } else if (!descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(tok))) {
            break;
        }
        const uint64_t prevSig = (sigs && slot < sigCount)
            ? sigs[slot].load(std::memory_order_acquire)
            : 0ull;
        if (tok.magic != kSamplerMirrorTokenMagic) {
            if (prevSig != 0ull) {
                std::lock_guard<std::mutex> syncLock(samplerSyncMutex_);
                if (!sigs || slot >= sigCount || sigs[slot].load(std::memory_order_acquire) != 0ull) {
                    // Re-verify alias under samplerSyncMutex_ in case CreateSampler just wrote a token.
                    SamplerMirrorToken curTok{};
                    const bool curReadOk = validated
                        ? (std::memcpy(&curTok, srcPtr, sizeof(curTok)), true)
                        : descriptor_bridge_detail::SehCopyMemory(&curTok, srcPtr, sizeof(curTok));
                    if (curReadOk && curTok.magic == kSamplerMirrorTokenMagic) {
                        continue;
                    }
                    const D3D12_SAMPLER_DESC defSampler = DefaultSampler();
                    const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
                    const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))};
                    device_->CreateSampler(&defSampler, dstStaging);
                    device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                    heap.initialized_[slot].store(Heap::kSlotStateUninitialized, std::memory_order_release);
                    heap.StoreLastSyncedTokenSig(slot, 0ull);
                    ++synced;
                }
            }
            continue;
        }
        const uint64_t sig = ComputeSamplerMirrorTokenSig(tok);
        if (sig == prevSig) {
            continue;
        }
        D3D12_SAMPLER_DESC samplerDesc{};
        if (!samplerMirrorStore_.Lookup(tok, samplerDesc)) {
            continue;
        }
        std::lock_guard<std::mutex> syncLock(samplerSyncMutex_);
        if (sigs && slot < sigCount && sigs[slot].load(std::memory_order_acquire) == sig) {
            continue;
        }
        // Re-verify alias under samplerSyncMutex_ so ClearInitialized cannot be resurrected.
        SamplerMirrorToken curTok{};
        const bool curReadOk = validated
            ? (std::memcpy(&curTok, srcPtr, sizeof(curTok)), true)
            : descriptor_bridge_detail::SehCopyMemory(&curTok, srcPtr, sizeof(curTok));
        if (!curReadOk || curTok.magic != kSamplerMirrorTokenMagic ||
            ComputeSamplerMirrorTokenSig(curTok) != sig) {
            continue;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
        const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))};
        device_->CreateSampler(&samplerDesc, dstStaging);
        device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
        heap.StoreLastSyncedTokenSig(slot, sig);
        ++synced;
    }
    return synced;
}

// --- MirrorViewKey hashing and CpuMirrorRecordStore ---

uint64_t ScarlettDescriptorBridge::HashMirrorViewKey(const MirrorViewKey& key) noexcept
{
    uint64_t h = 0xCBF29CE484222325ull;
    auto mix = [&](uint64_t v) noexcept {
        h ^= v;
        h *= 0x100000001B3ull;
    };
    mix(static_cast<uint64_t>(key.kind) | (key.useDefaultDesc ? 0x100ull : 0ull) |
        (static_cast<uint64_t>(key.descLen) << 16u));
    mix(static_cast<uint64_t>(key.primaryPtr));
    mix(static_cast<uint64_t>(key.counterPtr));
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
    if (cbvDesc.BufferLocation == tok.cbv.gpuVa &&
        cbvDesc.SizeInBytes == tok.cbv.alignedSize) {
        return baseSig;
    }
    const uint64_t vaMix =
        SplitMix64(cbvDesc.BufferLocation ^ (uint64_t{cbvDesc.SizeInBytes} << 32u));
    uint64_t vaTag23 = (vaMix >> 41u) & ((uint64_t{1} << 23u) - 1ull);
    if (vaTag23 == 0ull) {
        vaTag23 = 1ull;
    }
    uint64_t stateSig = (baseSig & kCbvBaseSigMask) | (vaTag23 << 40u);
    if (stateSig == 0ull || stateSig == baseSig ||
        stateSig == ComputeFailedTokenSig(baseSig) || stateSig == ComputeEvictedTokenSig(baseSig)) {
        stateSig ^= (uint64_t{1} << 40u);
    }
    return stateSig;
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::SmallSlotSet::Insert(uint32_t slot)
{
    if (large) {
        large->insert(slot);
        return;
    }
    for (uint32_t i = 0u; i < smallCount; ++i) {
        if (inlineItems[i] == slot) {
            return;
        }
    }
    if (smallCount < kSmallCap) {
        inlineItems[smallCount++] = slot;
        return;
    }
    auto set = std::make_unique<std::unordered_set<uint32_t>>();
    set->reserve(kSmallCap * 2u);
    for (uint32_t i = 0u; i < smallCount; ++i) {
        set->insert(inlineItems[i]);
    }
    set->insert(slot);
    large = std::move(set);
    smallCount = 0u;
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::SmallSlotSet::Erase(uint32_t slot) noexcept
{
    if (large) {
        large->erase(slot);
        return;
    }
    for (uint32_t i = 0u; i < smallCount; ++i) {
        if (inlineItems[i] == slot) {
            inlineItems[i] = inlineItems[--smallCount];
            return;
        }
    }
}

size_t ScarlettDescriptorBridge::CpuMirrorRecordStore::SmallSlotSet::CopyBatch(uint32_t* out, size_t maxOut, bool& outMore) const noexcept
{
    size_t copied = 0u;
    if (large) {
        for (uint32_t v : *large) {
            if (copied >= maxOut) {
                outMore = true;
                break;
            }
            out[copied++] = v;
        }
        return copied;
    }
    const size_t n = static_cast<size_t>(smallCount);
    copied = (std::min)(n, maxOut);
    for (size_t i = 0u; i < copied; ++i) {
        out[i] = inlineItems[i];
    }
    if (n > copied) {
        outMore = true;
    }
    return copied;
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::AddRecordToIndicesLocked(Shard& shard, const MirrorViewRecord& rec, uint32_t localSlot)
{
    const ID3D12Resource* const res = rec.resource.Get();
    const ID3D12Resource* const ctr = rec.counter.Get();
    const ID3D12Resource* const shadowSrc = rec.uavShadow.sourceNativeResource.Get();
    AddKeySlotLocked(shard.resourceIndex, res, localSlot);
    if (ctr && ctr != res) {
        AddKeySlotLocked(shard.resourceIndex, ctr, localSlot);
    }
    if (shadowSrc && shadowSrc != res && shadowSrc != ctr) {
        AddKeySlotLocked(shard.resourceIndex, shadowSrc, localSlot);
    }
    const ScarlettResourceLazyHandle* const lazy = rec.lazyHandle.get();
    const ScarlettResourceLazyHandle* const ctrLazy = rec.counterLazyHandle.get();
    AddKeySlotLocked(shard.lazyIndex, lazy, localSlot);
    if (ctrLazy && ctrLazy != lazy) {
        AddKeySlotLocked(shard.lazyIndex, ctrLazy, localSlot);
    }
}

void ScarlettDescriptorBridge::CpuMirrorRecordStore::RemoveRecordFromIndicesLocked(Shard& shard, const MirrorViewRecord& rec, uint32_t localSlot) noexcept
{
    const ID3D12Resource* const res = rec.resource.Get();
    const ID3D12Resource* const ctr = rec.counter.Get();
    const ID3D12Resource* const shadowSrc = rec.uavShadow.sourceNativeResource.Get();
    RemoveKeySlotLocked(shard.resourceIndex, res, localSlot);
    if (ctr && ctr != res) {
        RemoveKeySlotLocked(shard.resourceIndex, ctr, localSlot);
    }
    if (shadowSrc && shadowSrc != res && shadowSrc != ctr) {
        RemoveKeySlotLocked(shard.resourceIndex, shadowSrc, localSlot);
    }
    const ScarlettResourceLazyHandle* const lazy = rec.lazyHandle.get();
    const ScarlettResourceLazyHandle* const ctrLazy = rec.counterLazyHandle.get();
    RemoveKeySlotLocked(shard.lazyIndex, lazy, localSlot);
    if (ctrLazy && ctrLazy != lazy) {
        RemoveKeySlotLocked(shard.lazyIndex, ctrLazy, localSlot);
    }
}

bool ScarlettDescriptorBridge::CpuMirrorRecordStore::ShardHasMatchLocked(const Shard& shard,
                                const ID3D12Resource* resource,
                                const ID3D12Resource* unwrapped,
                                const ScarlettResourceLazyHandle* lazyPtr) noexcept
{
    if (!shard.resourceIndex.empty()) {
        if (shard.resourceIndex.find(resource) != shard.resourceIndex.end()) {
            return true;
        }
        if (unwrapped && unwrapped != resource &&
            shard.resourceIndex.find(unwrapped) != shard.resourceIndex.end()) {
            return true;
        }
    }
    if (lazyPtr && !shard.lazyIndex.empty() &&
        shard.lazyIndex.find(lazyPtr) != shard.lazyIndex.end()) {
        return true;
    }
    return false;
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
                    const UavShadowEntry* uavShadow) noexcept -> InternResult
{
    InternResult out{};
    const uint64_t hash = HashMirrorViewKey(key);
    const uint32_t shardIdx = static_cast<uint32_t>(hash & (kShardCount - 1u));
    Shard& shard = shards_[shardIdx];
    // Interning an already published immutable record only reads the shard.
    // Concurrent producers of the same descriptor need not serialize against
    // each other. Recheck under the exclusive lock before allocating on a miss.
    const auto findLive = [&]() noexcept {
        const auto it = shard.dedupMap.find(key);
        if (it == shard.dedupMap.end()) return false;
        const uint32_t localSlot = it->second;
        if (localSlot >= shard.slots.size() || !shard.slots[localSlot].record) return false;
        const auto& existing = shard.slots[localSlot].record;
        out.recordId = EncodeRecordId(shardIdx, localSlot);
        out.generation = existing->generation;
        out.contentHash = existing->contentHash;
        out.ok = true;
        return true;
    };
    {
        std::shared_lock lock(shard.lock);
        if (findLive()) return out;
    }
    std::shared_ptr<const MirrorViewRecord> evicted;
    std::shared_ptr<MirrorViewRecord> rec;
    {
        std::unique_lock lock(shard.lock);
        if (findLive()) return out;
        shard.dedupMap.erase(key);
        uint32_t localSlot = kNoFreeSlot;
        try {
            if (shard.freeHead != kNoFreeSlot) {
                localSlot = shard.freeHead;
                shard.freeHead = shard.slots[localSlot].nextFree;
                shard.slots[localSlot].nextFree = kNoFreeSlot;
            } else if (shard.slots.size() < kShardCapacity) {
                if (shard.slots.size() == shard.slots.capacity()) {
                    const size_t nextCapacity = (std::min)(size_t{kShardCapacity},
                        (std::max)(size_t{16u}, shard.slots.size() * 2u));
                    shard.slots.reserve(nextCapacity);
                }
                shard.slots.emplace_back();
                localSlot = static_cast<uint32_t>(shard.slots.size() - 1u);
            } else {
                localSlot = shard.evictCursor;
                shard.evictCursor = (shard.evictCursor + 1u) % kShardCapacity;
                auto& victim = shard.slots[localSlot];
                if (victim.record) {
                    RemoveRecordFromIndicesLocked(shard, *victim.record, localSlot);
                    shard.dedupMap.erase(victim.key);
                    evicted = std::move(victim.record);
                    evictionEpoch.fetch_add(1ull, std::memory_order_release);
                    victim.key = {};
                    shard.liveCount.fetch_sub(1u, std::memory_order_release);
                }
            }
            auto& slot = shard.slots[localSlot];
            uint32_t gen = (slot.generation + 1u) & 0x0FFFFFFFu;
            if (gen == 0u) {
                gen = 1u;
            }
            rec = std::make_shared<MirrorViewRecord>();
            rec->resource = resource;
            rec->counter = counter;
            rec->lazyHandle = lazyHandle;
            rec->counterLazyHandle = counterLazyHandle;
            if (srvDesc) {
                rec->srv = *srvDesc;
            }
            if (uavDesc) {
                rec->uav = *uavDesc;
            }
            if (uavShadow && uavShadow->shadowResource) {
                rec->uavShadow = *uavShadow;
            }
            if (deferredUmaTex) {
                rec->deferredUmaTex = std::make_shared<DeferredUmaTexMirrorDesc>(*deferredUmaTex);
            }
            rec->contentHash = hash;
            rec->generation = gen;
            rec->encodedStride = encodedStride;
            rec->kind = key.kind;
            rec->useDefaultDesc = key.useDefaultDesc;

            try {
                AddRecordToIndicesLocked(shard, *rec, localSlot);
                shard.dedupMap.emplace(key, localSlot);
            } catch (const std::bad_alloc&) {
                RemoveRecordFromIndicesLocked(shard, *rec, localSlot);
                shard.dedupMap.erase(key);
                throw;
            }
            slot.generation = gen;
            slot.key = key;
            slot.record = std::move(rec);
            shard.liveCount.fetch_add(1u, std::memory_order_release);

            out.recordId = EncodeRecordId(shardIdx, localSlot);
            out.generation = gen;
            out.contentHash = hash;
            out.ok = true;
            out.evicted = (evicted != nullptr);
        } catch (const std::bad_alloc&) {
            if (localSlot != kNoFreeSlot) {
                shard.ReleaseSlot(localSlot);
            }
            out = {};
        }
    }
    rec.reset();
    evicted.reset();
    return out;
}

auto ScarlettDescriptorBridge::CpuMirrorRecordStore::Lookup(uint32_t recordId, uint32_t expectedGen) const noexcept -> std::shared_ptr<const MirrorViewRecord>
{
    if (recordId == 0u || expectedGen == 0u) {
        return nullptr;
    }
    const uint32_t raw = recordId - 1u;
    const uint32_t shardIdx = raw & (kShardCount - 1u);
    const uint32_t localSlot = raw >> 6u;
    if (localSlot >= kShardCapacity) {
        return nullptr;
    }
    const Shard& shard = shards_[shardIdx];
    std::shared_lock lock(shard.lock);
    if (localSlot >= shard.slots.size()) {
        return nullptr;
    }
    const auto& rec = shard.slots[localSlot].record;
    if (!rec || rec->generation != expectedGen) {
        return nullptr;
    }
    return rec;
}

bool ScarlettDescriptorBridge::CpuMirrorRecordStore::IsRecordLive(
    uint32_t recordId, uint32_t expectedGen) const noexcept
{
    if (recordId == 0u || expectedGen == 0u) {
        return false;
    }
    const uint32_t raw = recordId - 1u;
    const uint32_t shardIdx = raw & (kShardCount - 1u);
    const uint32_t localSlot = raw >> 6u;
    if (localSlot >= kShardCapacity) {
        return false;
    }
    const Shard& shard = shards_[shardIdx];
    std::shared_lock lock(shard.lock);
    if (localSlot >= shard.slots.size()) {
        return false;
    }
    const auto& rec = shard.slots[localSlot].record;
    return rec && rec->generation == expectedGen;
}

bool ScarlettDescriptorBridge::CpuMirrorRecordStore::IsRecordLiveWithKind(
    uint32_t recordId, uint32_t expectedGen, uint8_t expectedKind) const noexcept
{
    if (recordId == 0u || expectedGen == 0u) {
        return false;
    }
    const uint32_t raw = recordId - 1u;
    const uint32_t shardIdx = raw & (kShardCount - 1u);
    const uint32_t localSlot = raw >> 6u;
    if (localSlot >= kShardCapacity) {
        return false;
    }
    const Shard& shard = shards_[shardIdx];
    std::shared_lock lock(shard.lock);
    if (localSlot >= shard.slots.size()) {
        return false;
    }
    const auto& rec = shard.slots[localSlot].record;
    return rec && rec->generation == expectedGen && rec->kind == expectedKind;
}

size_t ScarlettDescriptorBridge::CpuMirrorRecordStore::SlotCapacity() const noexcept
{
    size_t capacity = 0u;
    for (const auto& shard : shards_) {
        std::shared_lock lock(shard.lock);
        capacity += shard.slots.capacity();
    }
    return capacity;
}

size_t ScarlettDescriptorBridge::CpuMirrorRecordSlotCapacity() const noexcept
{
    const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    return store ? store->SlotCapacity() : 0u;
}

bool ScarlettDescriptorBridge::CpuMirrorRecordStore::ForgetResource(
    ID3D12Resource* resource,
    bool allowComDeref,
    bool* outRemovedPendingRaw) noexcept
{
    if (outRemovedPendingRaw) {
        *outRemovedPendingRaw = false;
    }
    if (!resource) {
        return false;
    }
    bool removedAny = false;
    bool removedPendingRaw = false;
    ID3D12Resource* const unwrapped =
        allowComDeref ? ScarlettResource::UnwrapIfMaterialized(resource) : nullptr;
    std::shared_ptr<ScarlettResourceLazyHandle> targetLazy;
    if (allowComDeref) {
        if (auto* sr = ScarlettResource::TryFromResource(resource)) {
        targetLazy = sr->GetLazyHandle();
        }
    }
    const ScarlettResourceLazyHandle* const lazyPtr = targetLazy.get();
    for (uint32_t shardIdx = 0u; shardIdx < kShardCount; ++shardIdx) {
        Shard& shard = shards_[shardIdx];
        if (shard.liveCount.load(std::memory_order_acquire) == 0u) {
            continue;
        }
        bool hasMatch = false;
        {
            std::shared_lock readLock(shard.lock);
            hasMatch = ShardHasMatchLocked(shard, resource, unwrapped, lazyPtr);
        }
        if (!hasMatch) {
            continue;
        }
        for (;;) {
            std::array<std::shared_ptr<const MirrorViewRecord>, 64u> dropped{};
            size_t droppedCount = 0u;
            bool more = false;
            {
                std::unique_lock writeLock(shard.lock);
                std::array<uint32_t, 64u> matchedSlots{};
                size_t matchedCount = 0u;
                auto collectFrom = [&](const auto& indexMap, const auto* keyPtr) noexcept {
                    if (!keyPtr) {
                        return;
                    }
                    const auto idxIt = indexMap.find(keyPtr);
                    if (idxIt == indexMap.end()) {
                        return;
                    }
                    if (matchedCount >= matchedSlots.size()) {
                        more = true;
                        return;
                    }
                    const size_t avail = matchedSlots.size() - matchedCount;
                    matchedCount += idxIt->second.CopyBatch(
                        matchedSlots.data() + matchedCount, avail, more);
                };
                collectFrom(shard.resourceIndex, resource);
                if (unwrapped && unwrapped != resource) {
                    collectFrom(shard.resourceIndex, unwrapped);
                }
                if (lazyPtr) {
                    collectFrom(shard.lazyIndex, lazyPtr);
                }
                bool madeProgress = false;
                for (size_t i = 0u; i < matchedCount; ++i) {
                    const uint32_t slot = matchedSlots[i];
                    if (slot >= shard.slots.size() || !shard.slots[slot].record) {
                        RemoveKeySlotLocked(shard.resourceIndex, resource, slot);
                        if (unwrapped && unwrapped != resource) {
                            RemoveKeySlotLocked(shard.resourceIndex, unwrapped, slot);
                        }
                        if (lazyPtr) {
                            RemoveKeySlotLocked(shard.lazyIndex, lazyPtr, slot);
                        }
                        madeProgress = true;
                        continue;
                    }
                    auto& entry = shard.slots[slot];
                    const auto& rec = entry.record;
                    if (rec->referencedByPendingRaw.load(std::memory_order_acquire)) {
                        removedPendingRaw = true;
                    }
                    RemoveRecordFromIndicesLocked(shard, *rec, slot);
                    shard.dedupMap.erase(entry.key);
                    dropped[droppedCount++] = std::move(entry.record);
                    entry.key = {};
                    uint32_t gen = (entry.generation + 1u) & 0x0FFFFFFFu;
                    if (gen == 0u) {
                        gen = 1u;
                    }
                    entry.generation = gen;
                    shard.liveCount.fetch_sub(1u, std::memory_order_release);
                    shard.ReleaseSlot(slot);
                    madeProgress = true;
                }
                if (!madeProgress) {
                    more = false;
                }
            }
            for (size_t i = 0u; i < droppedCount; ++i) {
                dropped[i].reset();
            }
            if (droppedCount > 0u) {
                removedAny = true;
            }
            if (!more) {
                break;
            }
        }
    }
    if (outRemovedPendingRaw) {
        *outRemovedPendingRaw = removedPendingRaw;
    }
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
    for (auto& chunk : chunks_) {
        delete[] chunk.exchange(nullptr, std::memory_order_relaxed);
    }
    delete[] clockBits_.exchange(nullptr, std::memory_order_relaxed);
}

uint32_t ScarlettDescriptorBridge::PendingRawHistoryStore::InternContent(bool isUav, const void* resBytes, uint8_t resLen,
                       const void* viewBytes, uint8_t viewLen,
                       uint64_t precomputedHash) noexcept
{
    if (!resBytes || !viewBytes || resLen == 0u || resLen > 56u ||
        viewLen == 0u || viewLen > 64u) {
        return 0u;
    }
    const uint8_t uavFlag = isUav ? 1u : 0u;
    const uint64_t h = (precomputedHash != 0ull)
        ? precomputedHash
        : HashPendingRawBytes(isUav, resBytes, resLen, viewBytes, viewLen);
    const uint64_t tag = (h != 0ull) ? h : 1ull;
    DedupShard& shard = dedupShards_[static_cast<size_t>(h) & (kShardCount - 1u)];

    // Shared-lock fast path: probe geometrically sized open-addressed shard table.
    // MatchesContentId validates the packed generation under the entry stripe lock.
    {
        std::shared_lock rlock(shard.lock);
        if (const DedupEntry* tbl = shard.table) {
            const size_t mask = static_cast<size_t>(shard.slotMask);
            const size_t bucket = static_cast<size_t>(h >> 6u) & mask;
            for (size_t p = 0u; p < kMaxProbe; ++p) {
                const DedupEntry& entry = tbl[(bucket + p) & mask];
                const uint64_t entryTag = entry.tag.load(std::memory_order_relaxed);
                if (entryTag == 0ull) {
                    break;
                }
                if (entryTag == tag) {
                    const uint32_t id = entry.contentId.load(std::memory_order_relaxed);
                    if (id != 0u &&
                        MatchesContentId(id, uavFlag, resBytes, resLen, viewBytes, viewLen)) {
                        if (!isUav) descriptor_bridge_detail::CountRawDescriptorWork(
                            descriptor_bridge_detail::RawDescriptorWork::SrvHistoryReuse);
                        return id;
                    }
                }
            }
        }
    }

    std::unique_lock wlock(shard.lock);
    DedupEntry* tbl = shard.table;
    if (!tbl) {
        tbl = new (std::nothrow) DedupEntry[kInitialShardSlots]{};
        if (!tbl) {
            return 0u;
        }
        shard.table = tbl;
        shard.slotMask = static_cast<uint32_t>(kInitialShardSlots - 1u);
        shard.entryCount = 0u;
    }
    size_t tableMask = static_cast<size_t>(shard.slotMask);
    size_t bucket = static_cast<size_t>(h >> 6u) & tableMask;
    size_t emptyProbe = kMaxProbe;
    for (size_t p = 0u; p < kMaxProbe; ++p) {
        const DedupEntry& entry = tbl[(bucket + p) & tableMask];
        const uint64_t entryTag = entry.tag.load(std::memory_order_relaxed);
        if (entryTag == 0ull) {
            emptyProbe = p;
            break;
        }
        if (entryTag == tag) {
            const uint32_t id = entry.contentId.load(std::memory_order_relaxed);
            if (id != 0u &&
                MatchesContentId(id, uavFlag, resBytes, resLen, viewBytes, viewLen)) {
                if (!isUav) descriptor_bridge_detail::CountRawDescriptorWork(
                    descriptor_bridge_detail::RawDescriptorWork::SrvHistoryReuse);
                return id;
            }
        }
    }
    // Allocate a fresh slot while below kMaxSlots; once full, reclaim a cold slot
    // via bounded second-chance Clock eviction and bump its 11-bit generation.
    uint32_t slotIdx = 0u;
    bool allocatedFresh = false;
    uint32_t curFresh = nextFreshSlot_.load(std::memory_order_relaxed);
    while (curFresh < static_cast<uint32_t>(kMaxSlots)) {
        if (nextFreshSlot_.compare_exchange_weak(
                curFresh, curFresh + 1u, std::memory_order_relaxed)) {
            slotIdx = curFresh;
            allocatedFresh = true;
            break;
        }
    }
    if (!allocatedFresh) {
        std::atomic<uint64_t>* const bits = EnsureClockBits();
        constexpr uint32_t kMaxClockProbes = 4096u;
        bool foundCold = false;
        for (uint32_t probe = 0u; probe < kMaxClockProbes; ++probe) {
            const uint32_t cand =
                clockHand_.fetch_add(1u, std::memory_order_relaxed) & static_cast<uint32_t>(kSlotMask);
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
        if (!foundCold) {
            slotIdx = clockHand_.fetch_add(1u, std::memory_order_relaxed) & static_cast<uint32_t>(kSlotMask);
        }
    }
    const size_t idx = static_cast<size_t>(slotIdx);
    const size_t chunkIdx = idx >> kChunkShift;
    Heap::PendingRawSlot* chunk = EnsureChunk(chunkIdx);
    if (!chunk) {
        return 0u;
    }
    if (allocatedFresh) {
        static_cast<void>(EnsureClockBits());
    }
    uint32_t newId = 0u;
    {
        std::unique_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
        Heap::PendingRawSlot& dst = chunk[idx & kChunkMask];
        const uint32_t prevGen = DecodeGen(static_cast<uint32_t>(dst.seq >> 32u));
        const uint32_t nextGen = (prevGen == 0u || prevGen >= kGenMask) ? 1u : (prevGen + 1u);
        newId = EncodeContentId(slotIdx, nextGen);
        std::memcpy(dst.resBytes, resBytes, resLen);
        if (resLen < sizeof(dst.resBytes)) {
            std::memset(dst.resBytes + resLen, 0, sizeof(dst.resBytes) - resLen);
        }
        std::memcpy(dst.viewBytes, viewBytes, viewLen);
        if (viewLen < sizeof(dst.viewBytes)) {
            std::memset(dst.viewBytes + viewLen, 0, sizeof(dst.viewBytes) - viewLen);
        }
        dst.resLen = resLen;
        dst.viewLen = viewLen;
        dst.isUav = uavFlag;
        dst.state = Heap::kPendingStatePending;
        dst.SetMaterializedEpoch(0ull);
        dst.seq = uint64_t{newId} << 32u;
        dst.cachedMirrorToken = CpuMirrorToken{};
        if (prevGen != 0u) {
            recycledCount_.fetch_add(1ull, std::memory_order_release);
        }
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
        (emptyProbe == kMaxProbe ||
         (static_cast<size_t>(shard.entryCount) + 1u) * 4u > curCap * 3u)) {
        const size_t nextCap = (std::min)(kShardSlots, curCap * 2u);
        const size_t nextMask = nextCap - 1u;
        if (DedupEntry* newTbl = new (std::nothrow) DedupEntry[nextCap]{}) {
            uint32_t newCount = 0u;
            for (size_t i = 0u; i < curCap; ++i) {
                const uint64_t et = tbl[i].tag.load(std::memory_order_relaxed);
                if (et == 0ull) {
                    continue;
                }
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
                if (!slotWasEmpty) {
                    dstOffset = static_cast<size_t>(shard.evictCursor++) & (kMaxProbe - 1u);
                }
                DedupEntry& dstEntry = newTbl[(nb + dstOffset) & nextMask];
                dstEntry.contentId.store(eid, std::memory_order_relaxed);
                dstEntry.tag.store(et, std::memory_order_relaxed);
                if (slotWasEmpty) {
                    ++newCount;
                }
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
        ? emptyProbe
        : (static_cast<size_t>(shard.evictCursor++) & (kMaxProbe - 1u));
    DedupEntry& target = tbl[(bucket + insertOffset) & tableMask];
    target.contentId.store(newId, std::memory_order_release);
    target.tag.store(tag, std::memory_order_release);
    if (insertingIntoEmpty) {
        ++shard.entryCount;
    }
    if (!isUav) descriptor_bridge_detail::CountRawDescriptorWork(
        descriptor_bridge_detail::RawDescriptorWork::SrvHistoryNew);
    return newId;
}

bool ScarlettDescriptorBridge::PendingRawHistoryStore::Lookup(uint64_t seq, Heap::PendingRawSlot& outSlot) const noexcept
{
    const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
    if (contentId == 0u || DecodeGen(contentId) == 0u) {
        return false;
    }
    const size_t idx = DecodeSlotIdx(contentId);
    const size_t chunkIdx = idx >> kChunkShift;
    if (chunkIdx >= kMaxChunks) {
        return false;
    }
    const Heap::PendingRawSlot* chunk = chunks_[chunkIdx].load(std::memory_order_acquire);
    if (!chunk) {
        return false;
    }
    std::shared_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
    const Heap::PendingRawSlot& src = chunk[idx & kChunkMask];
    if (src.state == Heap::kPendingStateEmpty ||
        static_cast<uint32_t>(src.seq >> 32u) != contentId) {
        return false;
    }
    outSlot = src;
    TouchClockBit(idx);
    return true;
}

bool ScarlettDescriptorBridge::PendingRawHistoryStore::TryLookupMaterializedState(uint64_t seq, uint64_t topologyEpoch,
                        uint64_t invalidationEpoch,
                                uint8_t& outState, CpuMirrorToken& outToken) const noexcept
{
    outState = Heap::kPendingStatePending;
    outToken = {};
    const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
    if (contentId == 0u || DecodeGen(contentId) == 0u) {
        return false;
    }
    const size_t idx = DecodeSlotIdx(contentId);
    const size_t chunkIdx = idx >> kChunkShift;
    if (chunkIdx >= kMaxChunks) {
        return false;
    }
    const Heap::PendingRawSlot* chunk = chunks_[chunkIdx].load(std::memory_order_acquire);
    if (!chunk) {
        return false;
    }
    std::shared_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
    const Heap::PendingRawSlot& src = chunk[idx & kChunkMask];
    if (static_cast<uint32_t>(src.seq >> 32u) != contentId ||
        !src.HasCurrentMaterializedState(topologyEpoch, invalidationEpoch)) {
        return false;
    }
    if (src.state == Heap::kPendingStateMaterializedOk &&
        src.cachedMirrorToken.magic == kCpuMirrorTokenMagic) {
        outState = Heap::kPendingStateMaterializedOk;
        outToken = src.cachedMirrorToken;
        TouchClockBit(idx);
        return true;
    }
    if (src.state == Heap::kPendingStateMaterializedNull) {
        outState = Heap::kPendingStateMaterializedNull;
        TouchClockBit(idx);
        return true;
    }
    return false;
}

bool ScarlettDescriptorBridge::PendingRawHistoryStore::UpdateMaterialized(uint64_t seq, bool ok, const CpuMirrorToken& realToken,
                        const std::atomic<uint64_t>& topologyEpoch,
                        uint64_t expectedTopology, uint64_t materializedEpoch) noexcept
{
    const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
    if (contentId == 0u) {
        return topologyEpoch.load(std::memory_order_acquire) == expectedTopology;
    }
    if (DecodeGen(contentId) == 0u) {
        return topologyEpoch.load(std::memory_order_acquire) == expectedTopology;
    }
    const size_t idx = DecodeSlotIdx(contentId);
    const size_t chunkIdx = idx >> kChunkShift;
    if (chunkIdx >= kMaxChunks) {
        return false;
    }
    Heap::PendingRawSlot* chunk = chunks_[chunkIdx].load(std::memory_order_acquire);
    if (!chunk) {
        return false;
    }
    std::unique_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
    // ResetToPending uses this same stripe. A decode that started before
    // the VA notification must not resurrect an invalidated history entry.
    if (topologyEpoch.load(std::memory_order_acquire) != expectedTopology) {
        return false;
    }
    Heap::PendingRawSlot& dst = chunk[idx & kChunkMask];
    if (static_cast<uint32_t>(dst.seq >> 32u) != contentId) {
        // Slot was recycled while this decode was in flight; skip writing to
        // the newer entry without failing the caller's local slot commit.
        return true;
    }
    dst.cachedMirrorToken = realToken;
    dst.SetMaterializedEpoch(materializedEpoch);
    dst.state = ok ? Heap::kPendingStateMaterializedOk
                   : Heap::kPendingStateMaterializedNull;
    TouchClockBit(idx);
    return true;
}

bool ScarlettDescriptorBridge::PendingRawHistoryStore::ResetToPending(uint64_t seq) noexcept
{
    const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
    if (contentId == 0u || DecodeGen(contentId) == 0u) {
        return false;
    }
    const size_t idx = DecodeSlotIdx(contentId);
    const size_t chunkIdx = idx >> kChunkShift;
    if (chunkIdx >= kMaxChunks) {
        return false;
    }
    Heap::PendingRawSlot* chunk = chunks_[chunkIdx].load(std::memory_order_acquire);
    if (!chunk) {
        return false;
    }
    std::unique_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
    Heap::PendingRawSlot& dst = chunk[idx & kChunkMask];
    if (dst.state == Heap::kPendingStateEmpty ||
        static_cast<uint32_t>(dst.seq >> 32u) != contentId) {
        return false;
    }
    dst.cachedMirrorToken = CpuMirrorToken{};
    dst.SetMaterializedEpoch(0ull);
    dst.state = Heap::kPendingStatePending;
    return true;
}

bool ScarlettDescriptorBridge::PendingRawHistoryStore::MatchesContentId(uint32_t id, uint8_t uavFlag,
                      const void* resBytes, uint8_t resLen,
                      const void* viewBytes, uint8_t viewLen) const noexcept
{
    if (id == 0u || DecodeGen(id) == 0u) {
        return false;
    }
    const size_t idx = DecodeSlotIdx(id);
    const size_t chunkIdx = idx >> kChunkShift;
    if (chunkIdx >= kMaxChunks) {
        return false;
    }
    const Heap::PendingRawSlot* chunk = chunks_[chunkIdx].load(std::memory_order_acquire);
    if (!chunk) {
        return false;
    }
    std::shared_lock elock(entryStripes_[idx & (kEntryStripes - 1u)].lock);
    const Heap::PendingRawSlot& src = chunk[idx & kChunkMask];
    const bool matched =
        src.state != Heap::kPendingStateEmpty &&
        static_cast<uint32_t>(src.seq >> 32u) == id &&
        src.isUav == uavFlag &&
        src.resLen == resLen &&
        src.viewLen == viewLen &&
        std::memcmp(src.resBytes, resBytes, resLen) == 0 &&
        std::memcmp(src.viewBytes, viewBytes, viewLen) == 0;
    if (matched) {
        TouchClockBit(idx);
    }
    return matched;
}

auto ScarlettDescriptorBridge::PendingRawHistoryStore::EnsureChunk(size_t chunkIdx) noexcept -> Heap::PendingRawSlot*
{
    Heap::PendingRawSlot* existing = chunks_[chunkIdx].load(std::memory_order_acquire);
    if (existing) {
        return existing;
    }
    std::lock_guard<std::mutex> lock(chunkAllocMutex_);
    existing = chunks_[chunkIdx].load(std::memory_order_relaxed);
    if (existing) {
        return existing;
    }
    auto* created = new (std::nothrow) Heap::PendingRawSlot[kChunkSize]{};
    if (!created) {
        return nullptr;
    }
    chunks_[chunkIdx].store(created, std::memory_order_release);
    return created;
}

std::atomic<uint64_t>* ScarlettDescriptorBridge::PendingRawHistoryStore::EnsureClockBits() noexcept
{
    auto* existing = clockBits_.load(std::memory_order_acquire);
    if (existing) {
        return existing;
    }
    std::lock_guard<std::mutex> lock(chunkAllocMutex_);
    existing = clockBits_.load(std::memory_order_relaxed);
    if (existing) {
        return existing;
    }
    auto* created = new (std::nothrow) std::atomic<uint64_t>[kClockWords]{};
    if (!created) {
        return nullptr;
    }
    clockBits_.store(created, std::memory_order_release);
    return created;
}

void ScarlettDescriptorBridge::PendingRawHistoryStore::TouchClockBit(size_t slotIdx) const noexcept
{
    auto* bits = clockBits_.load(std::memory_order_acquire);
    if (!bits) {
        return;
    }
    const size_t w = slotIdx >> 6u;
    const uint64_t mask = uint64_t{1} << (slotIdx & 63u);
    if ((bits[w].load(std::memory_order_relaxed) & mask) == 0ull) {
        bits[w].fetch_or(mask, std::memory_order_relaxed);
    }
}

// --- NativeViewSlotSet and native-view resource index helpers ---

bool ScarlettDescriptorBridge::NativeViewSlotSet::Insert(const NativeViewResIndexEntry& entry)
{
    if (large) {
        return large->insert(entry).second;
    }
    for (uint32_t i = 0u; i < smallCount; ++i) {
        if (inlineItems[i] == entry) {
            return false;
        }
    }
    if (smallCount < kSmallCap) {
        inlineItems[smallCount++] = entry;
        return true;
    }
    auto set = std::make_unique<
        std::unordered_set<NativeViewResIndexEntry, NativeViewResIndexEntryHash>>();
    set->reserve(kSmallCap * 2u);
    for (uint32_t i = 0u; i < smallCount; ++i) {
        set->insert(inlineItems[i]);
    }
    const bool inserted = set->insert(entry).second;
    large = std::move(set);
    smallCount = 0u;
    return inserted;
}

bool ScarlettDescriptorBridge::NativeViewSlotSet::Erase(const NativeViewResIndexEntry& entry) noexcept
{
    if (large) {
        return large->erase(entry) != 0u;
    }
    for (uint32_t i = 0u; i < smallCount; ++i) {
        if (inlineItems[i] == entry) {
            inlineItems[i] = inlineItems[--smallCount];
            return true;
        }
    }
    return false;
}

size_t ScarlettDescriptorBridge::NativeViewSlotSet::CopyBatch(NativeViewResIndexEntry* out, size_t maxOut, bool& outMore) const noexcept
{
    size_t copied = 0u;
    if (large) {
        for (const NativeViewResIndexEntry& entry : *large) {
            if (copied >= maxOut) {
                outMore = true;
                break;
            }
            out[copied++] = entry;
        }
        return copied;
    }
    const size_t n = static_cast<size_t>(smallCount);
    copied = (std::min)(n, maxOut);
    for (size_t i = 0u; i < copied; ++i) {
        out[i] = inlineItems[i];
    }
    if (n > copied) {
        outMore = true;
    }
    return copied;
}

void ScarlettDescriptorBridge::AddNativeViewIndexEntryLocked(const ID3D12Resource* res, Heap* heap, UINT slot) const
{
    if (!res || !heap) {
        return;
    }
    auto& shard = NativeViewResIndexShardFor(res);
    std::unique_lock idxLock(shard.lock);
    if (shard.entries[res].Insert(NativeViewResIndexEntry{heap, slot})) {
        nativeViewResIndexTotal_.fetch_add(1ull, std::memory_order_release);
    }
}

void ScarlettDescriptorBridge::RemoveNativeViewIndexEntryLocked(const ID3D12Resource* res, Heap* heap, UINT slot) const noexcept
{
    if (!res || !heap) {
        return;
    }
    auto& shard = NativeViewResIndexShardFor(res);
    std::unique_lock idxLock(shard.lock);
    const auto idxIt = shard.entries.find(res);
    if (idxIt == shard.entries.end()) {
        return;
    }
    if (idxIt->second.Erase(NativeViewResIndexEntry{heap, slot})) {
        nativeViewResIndexTotal_.fetch_sub(1ull, std::memory_order_release);
    }
    if (idxIt->second.Empty()) {
        shard.entries.erase(idxIt);
    }
}

void ScarlettDescriptorBridge::IndexNativeViewLocked(Heap* heap, UINT slot, const NativeView& view) const
{
    const ID3D12Resource* const res = view.resource.Get();
    const ID3D12Resource* const ctr = view.counter.Get();
    AddNativeViewIndexEntryLocked(res, heap, slot);
    if (ctr && ctr != res) {
        try {
            AddNativeViewIndexEntryLocked(ctr, heap, slot);
        } catch (const std::bad_alloc&) {
            RemoveNativeViewIndexEntryLocked(res, heap, slot);
            throw;
        }
    }
}

void ScarlettDescriptorBridge::UnindexNativeViewLocked(Heap* heap, UINT slot, const NativeView& view) const noexcept
{
    const ID3D12Resource* const res = view.resource.Get();
    const ID3D12Resource* const ctr = view.counter.Get();
    RemoveNativeViewIndexEntryLocked(res, heap, slot);
    if (ctr && ctr != res) {
        RemoveNativeViewIndexEntryLocked(ctr, heap, slot);
    }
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
    const bool oldIsDirectCbv = isDirectSlot && oldView && oldView->cbvSnapshot;
    const bool newIsDirectCbv = isDirectSlot && newView && newView->cbvSnapshot;
    const bool oldIsDirectBufSrv = isDirectSlot && oldView && oldView->isBindlessUmaCandidate;
    const bool newIsDirectBufSrv = isDirectSlot && newView && newView->isBindlessUmaCandidate;
    const ID3D12Resource* const oldRes = oldView ? oldView->resource.Get() : nullptr;
    const ID3D12Resource* const oldCtr = oldView ? oldView->counter.Get() : nullptr;
    const ID3D12Resource* const newRes = newView ? newView->resource.Get() : nullptr;
    const ID3D12Resource* const newCtr = newView ? newView->counter.Get() : nullptr;
    if (oldRes != newRes || oldCtr != newCtr) {
        if (oldView) {
            UnindexNativeViewLocked(&heap, index, *oldView);
        }
        if (newView) {
            try {
                IndexNativeViewLocked(&heap, index, *newView);
            } catch (const std::bad_alloc&) {
                UnindexNativeViewLocked(&heap, index, *newView);
                stripe.views.erase(entry);
                if (oldIsDirectCbv) stripe.cbvSnapshotCount.fetch_sub(1u, std::memory_order_release);
                if (oldIsDirectBufSrv) {
                    stripe.bufferSrvCount.fetch_sub(1u, std::memory_order_release);
                }
                heap.slotQuickKeys_[index].store(0u, std::memory_order_release);
                heap.SetDirty(index, false);
                if (uint64_t* const mappedVa = heap.liveViewAddressMapped_.load(std::memory_order_acquire);
                    mappedVa != nullptr && isDirectSlot && index < Heap::kLiveViewAddressEntries) {
                    mappedVa[index] = 0ull;
                }
                throw;
            }
        }
    }
    const NativeView* committedView = nullptr;
    if (newView) {
        entry->second = std::move(newView);
        committedView = entry->second.get();
    } else {
        stripe.views.erase(entry);
    }
    if (uint64_t* const mappedVa = heap.liveViewAddressMapped_.load(std::memory_order_acquire);
        mappedVa != nullptr && isDirectSlot && index < Heap::kLiveViewAddressEntries) {
        mappedVa[index] = committedView
            ? ComputeNativeViewTitleVa(*committedView, resourceRegistry_.load(std::memory_order_acquire))
            : 0ull;
    }
    if (oldIsDirectCbv != newIsDirectCbv) {
        if (newIsDirectCbv) stripe.cbvSnapshotCount.fetch_add(1u, std::memory_order_release);
        else stripe.cbvSnapshotCount.fetch_sub(1u, std::memory_order_release);
    }
    if (oldIsDirectBufSrv != newIsDirectBufSrv) {
        if (newIsDirectBufSrv) {
            stripe.bufferSrvCount.fetch_add(1u, std::memory_order_release);
        } else {
            stripe.bufferSrvCount.fetch_sub(1u, std::memory_order_release);
        }
    }
    if (newIsDirectBufSrv) {
        const bool sameDirectBufSrv =
            oldIsDirectBufSrv &&
            oldRes == newRes &&
            oldView &&
            entry->second &&
            std::memcmp(&oldView->srv, &entry->second->srv, sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)) == 0;
        if (!sameDirectBufSrv &&
            !GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(newRes)) {
            bool shouldEnqueue = true;
            const uint64_t curFrameKey =
                heap.lastBindlessBufferRefreshFrame_.load(std::memory_order_acquire);
            if (curFrameKey != 0ull && entry->second && newRes != nullptr) {
                auto* dedup = heap.bindlessBufDedupKeys_.get();
                if (dedup) {
                    uint64_t h = reinterpret_cast<uintptr_t>(newRes);
                    h ^= entry->second->srv.Buffer.FirstElement * 0x9E3779B97F4A7C15ull;
                    h ^= (static_cast<uint64_t>(entry->second->srv.Buffer.NumElements) << 32u) |
                         static_cast<uint64_t>(entry->second->srv.Buffer.StructureByteStride);
                    h ^= curFrameKey * 0xBF58476D1CE4E5B9ull;
                    h ^= h >> 30u;
                    h *= 0xBF58476D1CE4E5B9ull;
                    h ^= h >> 27u;
                    h *= 0x94D049BB133111EBull;
                    h ^= h >> 31u;
                    if (h == 0ull) {
                        h = 1ull;
                    }
                    const size_t bucket =
                        static_cast<size_t>(h) & (Heap::kBindlessBufDedupSlots - 1u);
                    const uint64_t prev = dedup[bucket].load(std::memory_order_relaxed);
                    if (prev == h) {
                        shouldEnqueue = false;
                    } else {
                        dedup[bucket].store(h, std::memory_order_relaxed);
                    }
                }
            }
            if (shouldEnqueue) {
                heap.EnqueueDirectBufferRefreshSlot(index);
            }
        }
    }
    return oldView;
}

auto ScarlettDescriptorBridge::StoreNativeViewLocked(
    Heap& heap, UINT index, std::shared_ptr<NativeView> newView) const -> std::shared_ptr<const NativeView>
{
    if (newView) {
        newView->isBindlessUmaCandidate =
            IsDirectBufferSrvView(*newView) &&
            IsBindlessUmaBufferCandidate(newView->resource.Get());
    }
    auto& stripe = heap.ViewStripe(index);
    auto [entry, inserted] = stripe.views.try_emplace(index);
    (void)inserted;
    return CommitNativeViewSlotLocked(heap, index, entry, std::move(newView));
}

auto ScarlettDescriptorBridge::StoreNativeViewLocked(
    Heap& heap, UINT index, std::shared_ptr<const NativeView> newView) const -> std::shared_ptr<const NativeView>
{
    auto& stripe = heap.ViewStripe(index);
    auto [entry, inserted] = stripe.views.try_emplace(index);
    (void)inserted;
    return CommitNativeViewSlotLocked(heap, index, entry, std::move(newView));
}

auto ScarlettDescriptorBridge::ResetNativeViewLocked(Heap& heap, UINT index) const noexcept -> std::shared_ptr<const NativeView>
{
    std::shared_ptr<const NativeView> removed;
    if (!heap.slotQuickKeys_.empty()) {
        heap.slotQuickKeys_[index].store(0u, std::memory_order_release);
        heap.SetDirty(index, false);
        auto& stripe = heap.ViewStripe(index);
        const auto viewIt = stripe.views.find(index);
        if (viewIt != stripe.views.end()) {
            removed = std::move(viewIt->second);
            stripe.views.erase(viewIt);
            if (removed) {
                if (index < heap.DirectVisibleCount() && removed->cbvSnapshot) {
                    stripe.cbvSnapshotCount.fetch_sub(1u, std::memory_order_release);
                }
                if (index < heap.DirectVisibleCount() && removed->isBindlessUmaCandidate) {
                    stripe.bufferSrvCount.fetch_sub(1u, std::memory_order_release);
                }
                UnindexNativeViewLocked(&heap, index, *removed);
            }
        }
        if (uint64_t* const mappedVa = heap.liveViewAddressMapped_.load(std::memory_order_acquire);
            mappedVa != nullptr && index < heap.DirectVisibleCount() &&
            index < Heap::kLiveViewAddressEntries) {
            mappedVa[index] = 0ull;
        }
    }
    return removed;
}

bool ScarlettDescriptorBridge::IsBindlessUmaBufferCandidate(ID3D12Resource* res) const noexcept
{
    if (!res) {
        return false;
    }
    if (GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(res)) {
        return false;
    }
    if (bindlessBufFilterFn_.load(std::memory_order_acquire) != nullptr) {
        BindlessBufferUmaFilterFn fn = nullptr;
        void* ctx = nullptr;
        {
            std::shared_lock lock(bindlessBufFilterLock_);
            fn = bindlessBufFilterFn_.load(std::memory_order_relaxed);
            ctx = bindlessBufFilterCtx_;
        }
        if (fn) {
            return fn(ctx, res);
        }
    }
    return true;
}

// --- CPU mirror token interning, pending-raw, inspection, and GPU resolution ---

auto ScarlettDescriptorBridge::EnsureCpuMirrorStore() noexcept -> CpuMirrorRecordStore*
{
    if (auto* existing = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
        return existing;
    }
    std::lock_guard<std::mutex> lock(cpuMirrorStoreInitMutex_);
    if (auto* existing = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
        return existing;
    }
    std::unique_ptr<CpuMirrorRecordStore> created(new (std::nothrow) CpuMirrorRecordStore());
    if (!created) {
        return nullptr;
    }
    CpuMirrorRecordStore* raw = created.get();
    cpuMirrorStore_ = std::move(created);
    cpuMirrorStorePtr_.store(raw, std::memory_order_release);
    return raw;
}

bool ScarlettDescriptorBridge::InternSrvMirrorToken(ID3D12Resource* resource,
                          const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                          UINT encodedStride,
                          CpuMirrorToken& outToken,
                          const UavShadowEntry* uavShadow) const noexcept
{
    static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) <= 64u);
    outToken = {};
    CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store) {
        return false;
    }
    MirrorViewKey key{};
    key.kind = kCpuMirrorKindSrv;
    key.useDefaultDesc = (desc == nullptr);
    key.primaryPtr = reinterpret_cast<uintptr_t>(resource);
    key.counterPtr = 0u;
    D3D12_SHADER_RESOURCE_VIEW_DESC norm{};
    if (desc) {
        norm = NormalizeSrvDesc(*desc);
        key.descLen = static_cast<uint32_t>(sizeof(norm));
        std::memcpy(key.descBytes.data(), &norm, sizeof(norm));
    }
    const auto res = store->Intern(
        key, cpuMirrorRecordEvictionEpoch_, resource, nullptr, {}, {}, desc ? &norm : nullptr, nullptr, encodedStride, nullptr, uavShadow);
    if (!res.ok) {
        return false;
    }
    if (res.evicted) {
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
    }
    outToken.magic = kCpuMirrorTokenMagic;
    outToken.kindAndGen = PackKindAndGen(kCpuMirrorKindSrv, res.generation);
    outToken.view.recordId = res.recordId;
    outToken.view.encodedStride = encodedStride;
    outToken.view.contentHash = res.contentHash;
    outToken.view.reserved = 0ull;
    return true;
}

bool ScarlettDescriptorBridge::InternUavMirrorToken(ID3D12Resource* resource,
                          ID3D12Resource* counter,
                          const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                          UINT encodedStride,
                          CpuMirrorToken& outToken,
                          const UavShadowEntry* uavShadow) const noexcept
{
    static_assert(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) <= 64u);
    outToken = {};
    CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store) {
        return false;
    }
    MirrorViewKey key{};
    key.kind = kCpuMirrorKindUav;
    key.useDefaultDesc = (desc == nullptr);
    key.primaryPtr = reinterpret_cast<uintptr_t>(resource);
    key.counterPtr = reinterpret_cast<uintptr_t>(counter);
    D3D12_UNORDERED_ACCESS_VIEW_DESC norm{};
    if (desc) {
        norm = NormalizeUavDesc(*desc);
        key.descLen = static_cast<uint32_t>(sizeof(norm));
        std::memcpy(key.descBytes.data(), &norm, sizeof(norm));
    }
    const auto res = store->Intern(
        key, cpuMirrorRecordEvictionEpoch_, resource, counter, {}, {}, nullptr, desc ? &norm : nullptr, encodedStride, nullptr, uavShadow);
    if (!res.ok) {
        return false;
    }
    if (res.evicted) {
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
    }
    outToken.magic = kCpuMirrorTokenMagic;
    outToken.kindAndGen = PackKindAndGen(kCpuMirrorKindUav, res.generation);
    outToken.view.recordId = res.recordId;
    outToken.view.encodedStride = encodedStride;
    outToken.view.contentHash = res.contentHash;
    outToken.view.reserved = 0ull;
    return true;
}

bool ScarlettDescriptorBridge::InternLazySrvMirrorToken(const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
                              const D3D12_SHADER_RESOURCE_VIEW_DESC* rawDesc,
                              UINT encodedStride,
                              CpuMirrorToken& outToken) const noexcept
{
    outToken = {};
    CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store || !lazyHandle) {
        return false;
    }
    MirrorViewKey key{};
    key.kind = kCpuMirrorKindLazySrv;
    key.useDefaultDesc = (rawDesc == nullptr);
    key.primaryPtr = reinterpret_cast<uintptr_t>(lazyHandle.get());
    key.counterPtr = 0u;
    D3D12_SHADER_RESOURCE_VIEW_DESC norm{};
    if (rawDesc) {
        norm = NormalizeSrvDesc(*rawDesc);
        key.descLen = static_cast<uint32_t>(sizeof(norm));
        std::memcpy(key.descBytes.data(), &norm, sizeof(norm));
    }
    const auto res = store->Intern(
        key, cpuMirrorRecordEvictionEpoch_, nullptr, nullptr, lazyHandle, {}, rawDesc ? &norm : nullptr, nullptr, encodedStride);
    if (!res.ok) {
        return false;
    }
    if (res.evicted) {
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
    }
    outToken.magic = kCpuMirrorTokenMagic;
    outToken.kindAndGen = PackKindAndGen(kCpuMirrorKindLazySrv, res.generation);
    outToken.view.recordId = res.recordId;
    outToken.view.encodedStride = encodedStride;
    outToken.view.contentHash = res.contentHash;
    outToken.view.reserved = 0ull;
    return true;
}

bool ScarlettDescriptorBridge::InternLazyUavMirrorToken(const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
                              const std::shared_ptr<ScarlettResourceLazyHandle>& counterLazyHandle,
                              ID3D12Resource* eagerCounter,
                              const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc,
                              UINT encodedStride,
                              CpuMirrorToken& outToken) const noexcept
{
    outToken = {};
    CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store || !lazyHandle) {
        return false;
    }
    MirrorViewKey key{};
    key.kind = kCpuMirrorKindLazyUav;
    key.useDefaultDesc = (rawDesc == nullptr);
    key.primaryPtr = reinterpret_cast<uintptr_t>(lazyHandle.get());
    key.counterPtr = counterLazyHandle
        ? reinterpret_cast<uintptr_t>(counterLazyHandle.get())
        : reinterpret_cast<uintptr_t>(eagerCounter);
    D3D12_UNORDERED_ACCESS_VIEW_DESC norm{};
    if (rawDesc) {
        norm = NormalizeUavDesc(*rawDesc);
        key.descLen = static_cast<uint32_t>(sizeof(norm));
        std::memcpy(key.descBytes.data(), &norm, sizeof(norm));
    }
    const auto res = store->Intern(
        key, cpuMirrorRecordEvictionEpoch_, nullptr, eagerCounter, lazyHandle, counterLazyHandle, nullptr,
        rawDesc ? &norm : nullptr, encodedStride);
    if (!res.ok) {
        return false;
    }
    if (res.evicted) {
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
    }
    outToken.magic = kCpuMirrorTokenMagic;
    outToken.kindAndGen = PackKindAndGen(kCpuMirrorKindLazyUav, res.generation);
    outToken.view.recordId = res.recordId;
    outToken.view.encodedStride = encodedStride;
    outToken.view.contentHash = res.contentHash;
    outToken.view.reserved = 0ull;
    return true;
}

bool ScarlettDescriptorBridge::InternDeferredUmaTexMirrorToken(const DeferredUmaTexMirrorDesc& deferredDesc,
                                     CpuMirrorToken& outToken) const noexcept
{
    static_assert(sizeof(DeferredUmaTexKeyPayload) <= sizeof(MirrorViewKey::descBytes));
    outToken = {};
    CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store || deferredDesc.titleAddr == 0ull || deferredDesc.backingBytes == 0ull) {
        return false;
    }
    MirrorViewKey key{};
    key.kind = kCpuMirrorKindDeferredUmaTex;
    key.useDefaultDesc = false;
    key.primaryPtr = deferredDesc.titleAddr;
    key.counterPtr = deferredDesc.backingBytes;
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
        key, cpuMirrorRecordEvictionEpoch_, nullptr, nullptr, {}, {}, nullptr, nullptr, 0u, &deferredDesc);
    if (!res.ok) {
        return false;
    }
    if (res.evicted) {
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
    }
    outToken.magic = kCpuMirrorTokenMagic;
    outToken.kindAndGen = PackKindAndGen(kCpuMirrorKindDeferredUmaTex, res.generation);
    outToken.view.recordId = res.recordId;
    outToken.view.encodedStride = 0u;
    outToken.view.contentHash = res.contentHash;
    outToken.view.reserved = 0ull;
    return true;
}

bool ScarlettDescriptorBridge::PreMaterializeDeferredUmaTexToken(const CpuMirrorToken& tok,
                                       ComPtr<ID3D12Resource>& outRes,
                                       D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc,
                                       UINT64* outTitleAddr,
                                       bool allowCreate) const noexcept
{
    outRes.Reset();
    outSrvDesc = {};
    if (outTitleAddr) {
        *outTitleAddr = 0ull;
    }
    if (tok.magic != kCpuMirrorTokenMagic ||
        UnpackKind(tok.kindAndGen) != kCpuMirrorKindDeferredUmaTex) {
        return false;
    }
    const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store) {
        return false;
    }
    const auto rec = store->Lookup(tok.view.recordId, UnpackGen(tok.kindAndGen));
    if (!rec || rec->kind != kCpuMirrorKindDeferredUmaTex || !rec->deferredUmaTex) {
        return false;
    }
    if (outTitleAddr) {
        *outTitleAddr = rec->deferredUmaTex->titleAddr;
    }
    DeferredUmaTexMaterializeFn fn = nullptr;
    void* ctx = nullptr;
    if (deferredTexMatFn_.load(std::memory_order_acquire) != nullptr) {
        std::shared_lock texLock(deferredTexMatLock_);
        fn = deferredTexMatFn_.load(std::memory_order_relaxed);
        ctx = deferredTexMatCtx_;
    }
    if (!fn) {
        return false;
    }
    if (FAILED(fn(ctx, *rec->deferredUmaTex, allowCreate, outRes, outSrvDesc)) || !outRes) {
        outRes.Reset();
        return false;
    }
    return true;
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
        desc.Alignment = 0ull;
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
            &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(hr) || !created) {
            created.Reset();
            desc.Width = kFallbackBytes;
            bytes = kFallbackBytes;
            const D3D12_HEAP_PROPERTIES defaultHeap{
                D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                D3D12_MEMORY_POOL_UNKNOWN, 0u, 0u};
            hr = device_->CreateCommittedResource(
                &defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(created.GetAddressOf()));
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
    if (tok.magic != kCpuMirrorTokenMagic || IsPendingRawToken(tok)) {
        return nullptr;
    }
    const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    auto record = store ? store->Lookup(tok.view.recordId, UnpackGen(tok.kindAndGen)) : nullptr;
    if (!record || record->kind != UnpackKind(tok.kindAndGen)) {
        return nullptr;
    }
    return record;
}

bool ScarlettDescriptorBridge::IsCpuMirrorTokenLive(const CpuMirrorToken& tok) const noexcept
{
    if (tok.magic != kCpuMirrorTokenMagic || UnpackGen(tok.kindAndGen) == 0u) {
        return false;
    }
    if (UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv) {
        return UnpackGen(tok.kindAndGen) == CbvTokenCheck(tok);
    }
    if (IsPendingRawToken(tok)) {
        return false;
    }
    const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    return store != nullptr &&
        store->IsRecordLiveWithKind(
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
            h ^= w;
            h *= 0xBF58476D1CE4E5B9ull;
            h ^= h >> 31u;
            off = static_cast<uint8_t>(off + 8u);
        }
        if (off < len) {
            uint64_t tail = 0ull;
            std::memcpy(&tail, p + off, len - off);
            h ^= tail;
            h *= 0x94D049BB133111EBull;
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
    if (gen28 == 0u) {
        gen28 = 1u;
    }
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
        uint32_t base = static_cast<uint32_t>(
            nextPendingRawSeq_.fetch_add(kBatch, std::memory_order_relaxed));
        if (base == 0u) {
            base = static_cast<uint32_t>(
                nextPendingRawSeq_.fetch_add(kBatch, std::memory_order_relaxed));
            if (base == 0u) {
                base = 1u;
            }
        }
        tlBatch.owner = this;
        tlBatch.next = base;
        tlBatch.remaining = kBatch;
    }
    const uint32_t id = tlBatch.next++;
    --tlBatch.remaining;
    if (id == 0u) {
        return AllocatePendingRawLocalSeq();
    }
    return id;
}

ScarlettDescriptorBridge::Heap* ScarlettDescriptorBridge::FindHeapByLowIdLocked(uint32_t heapIdLow) const noexcept
{
    if (heapIdLow == 0u) {
        return nullptr;
    }
    for (Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
        if (heap && static_cast<uint32_t>(heap->heapId_ & 0xFFFFFFFFull) == heapIdLow) {
            return heap;
        }
    }
    return nullptr;
}

ScarlettDescriptorBridge::Heap* ScarlettDescriptorBridge::FindHeapByIdLocked(uint64_t heapId) const noexcept
{
    if (heapId == 0ull) {
        return nullptr;
    }
    for (Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
        if (heap && heap->heapId_ == heapId) {
            return heap;
        }
    }
    return nullptr;
}

void ScarlettDescriptorBridge::ClearPendingRawSlot(Heap& heap, UINT index) const noexcept
{
    Heap::PendingRawSlot* slot = heap.GetPendingRawSlot(index);
    if (!slot) {
        return;
    }
    {
        std::unique_lock stripeLock(heap.PendingRawStripe(index).lock);
        if (slot->state == Heap::kPendingStateEmpty && !heap.IsPendingRawDirty(index)) {
            return;
        }
        // History is published by the decoder, not by overwriting a slot.
        slot->state = Heap::kPendingStateEmpty;
        std::atomic_ref<uint64_t>(slot->seq).store(0ull, std::memory_order_release);
        slot->cachedMirrorToken = CpuMirrorToken{};
        heap.ClearPendingRawDirty(index);
        heap.ClearDeferredTexPending(index);
    }
}

void ScarlettDescriptorBridge::ClearPendingRawRange(Heap& heap, UINT index, UINT count) const noexcept
{
    if (!heap.pendingRawPages_ || count == 0u || index >= heap.LogicalCount()) {
        return;
    }
    const UINT clamped = (std::min)(count, heap.LogicalCount() - index);
    for (UINT i = 0u; i < clamped; ++i) {
        ClearPendingRawSlot(heap, index + i);
    }
}

bool ScarlettDescriptorBridge::InternTokenFromPendingResult(const PendingRawMaterializeResult& res,
                                  CpuMirrorToken& outToken) const noexcept
{
    outToken = {};
    if (!res.ok) {
        return false;
    }
    const auto markPendingRawRecord = [&](const CpuMirrorToken& tok) noexcept {
        if (const auto rec = LookupCpuMirrorViewRecord(tok)) {
            if (!rec->referencedByPendingRaw.load(std::memory_order_relaxed)) {
                rec->referencedByPendingRaw.store(true, std::memory_order_release);
            }
        }
    };
    if (res.resolvedMirrorToken.magic == kCpuMirrorTokenMagic) {
        outToken = res.resolvedMirrorToken;
        markPendingRawRecord(outToken);
        return true;
    }
    if (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
        return false;
    }
    bool interned = false;
    if (res.isDeferredUmaTex) {
        interned = InternDeferredUmaTexMirrorToken(res.deferredUmaTex, outToken);
    } else if (res.isUav) {
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* descPtr = res.useDefaultDesc ? nullptr : &res.uavDesc;
        const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(descPtr);
        const UavShadowEntry* shadowPtr = res.uavShadow.shadowResource ? &res.uavShadow : nullptr;
        if (res.resource) {
            if (ComPtr<ScarlettResource> sr = ScarlettResource::AcquireFromResource(res.resource.Get())) {
                if (!sr->IsMaterialized()) {
                    std::shared_ptr<ScarlettResourceLazyHandle> counterHandle;
                    ID3D12Resource* eagerCounter = res.counter.Get();
                    if (eagerCounter) {
                        if (ComPtr<ScarlettResource> csr = ScarlettResource::AcquireFromResource(eagerCounter)) {
                            if (!csr->IsMaterialized()) {
                                counterHandle = csr->GetLazyHandle();
                                eagerCounter = nullptr;
                            } else {
                                eagerCounter = csr->NativeResourceIfMaterialized();
                            }
                        }
                    }
                    interned = InternLazyUavMirrorToken(
                        sr->GetLazyHandle(), counterHandle, eagerCounter, descPtr, stride, outToken);
                } else {
                    ID3D12Resource* nat = sr->NativeResourceIfMaterialized();
                    interned = InternUavMirrorToken(nat, res.counter.Get(), descPtr, stride, outToken, shadowPtr);
                }
            } else {
                interned = InternUavMirrorToken(res.resource.Get(), res.counter.Get(), descPtr, stride, outToken, shadowPtr);
            }
        } else if (res.isNull && descPtr) {
            interned = InternUavMirrorToken(nullptr, nullptr, descPtr, 0u, outToken);
        }
    } else {
        const D3D12_SHADER_RESOURCE_VIEW_DESC* descPtr = res.useDefaultDesc ? nullptr : &res.srvDesc;
        const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(descPtr);
        const UavShadowEntry* shadowPtr = res.uavShadow.shadowResource ? &res.uavShadow : nullptr;
        if (res.resource) {
            if (ComPtr<ScarlettResource> sr = ScarlettResource::AcquireFromResource(res.resource.Get())) {
                if (!sr->IsMaterialized()) {
                    interned = InternLazySrvMirrorToken(sr->GetLazyHandle(), descPtr, stride, outToken);
                } else {
                    ID3D12Resource* nat = sr->NativeResourceIfMaterialized();
                    interned = InternSrvMirrorToken(nat, descPtr, stride, outToken, shadowPtr);
                }
            } else {
                interned = InternSrvMirrorToken(res.resource.Get(), descPtr, stride, outToken, shadowPtr);
            }
        } else if (descPtr) {
            interned = InternSrvMirrorToken(nullptr, descPtr, 0u, outToken);
        }
    }
    if (interned) {
        markPendingRawRecord(outToken);
    }
    return interned;
}

void ScarlettDescriptorBridge::FinishPendingRawNativeSlotLocked(Heap& heap, UINT slot, uint64_t expectedSeq,
                                      uint64_t expectedGuardEpoch,
                                      bool usesInvalidation,
                                      const CpuMirrorToken* materializedToken) const noexcept
{
    const auto& guardEpoch = usesInvalidation ? vaInvalidationEpoch_ : vaTopologyEpoch_;
    std::unique_lock pendingLock(heap.PendingRawStripe(slot).lock);
    auto* entry = heap.GetPendingRawSlot(slot);
    if (entry && entry->seq == expectedSeq &&
        guardEpoch.load(std::memory_order_acquire) == expectedGuardEpoch) {
        if (materializedToken && materializedToken->magic == kCpuMirrorTokenMagic) {
            entry->cachedMirrorToken = *materializedToken;
            entry->SetMaterializedEpoch(expectedGuardEpoch);
            entry->state = Heap::kPendingStateMaterializedOk;
        }
        heap.ClearPendingRawDirty(slot);
        if (guardEpoch.load(std::memory_order_acquire) != expectedGuardEpoch) {
            // The active VA guard epoch may advance between validation and retirement.
            // Keep the slot queued until a commit observes the new topology.
            heap.SetPendingRawDirty(slot);
        }
    }
}

UINT ScarlettDescriptorBridge::MaterializePendingRawRangeLocked(Heap& heap, UINT index, UINT count,
                                      bool allowDeferredTexCreate,
                                      LONGLONG qpcBudgetTicks,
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
    const auto processWord = [&](UINT w) noexcept {
        const UINT wordBase = w << 6u;
        const UINT loBit = (w == firstWord) ? (index & 63u) : 0u;
        const UINT hiBit = (w == lastWord) ? (last & 63u) : 63u;
        const uint64_t loMask = (~0ull) << loBit;
        const uint64_t hiMask = (hiBit >= 63u) ? ~0ull : ((uint64_t{1} << (hiBit + 1u)) - 1ull);
        uint64_t pending = heap.ReadPendingRawDirtyWord(w, loMask & hiMask);
        while (pending != 0ull) {
            const UINT slot = wordBase + static_cast<UINT>(std::countr_zero(pending));
            pending &= pending - 1ull;
            // Another recorder can retire this bit after the word snapshot.
            if (!heap.IsPendingRawDirty(slot)) {
                continue;
            }
            bool attemptedTexCreate = false;
            bool visited = false;
            (void)MaterializePendingRawSlotLocked(
                heap, slot, true, nullptr, nullptr, curAllowDeferredCreate,
                &attemptedTexCreate, 0ull, &visited);
            if (visited) {
                ++materializedCount;
            }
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
        }
    };
    if (heap.pendingRawDirtyL0Bits_ != nullptr && heap.pendingRawDirtyL0WordCount_ > 0u &&
        (lastWord - firstWord) >= 16u) {
        const UINT firstL0 = firstWord >> 6u;
        const UINT lastL0 = (std::min)(lastWord >> 6u, heap.pendingRawDirtyL0WordCount_ - 1u);
        for (UINT l0 = firstL0; l0 <= lastL0; ++l0) {
            uint64_t l0Bits = heap.pendingRawDirtyL0Bits_[l0].load(std::memory_order_acquire);
            while (l0Bits != 0ull) {
                const UINT w = (l0 << 6u) + static_cast<UINT>(std::countr_zero(l0Bits));
                l0Bits &= l0Bits - 1ull;
                if (w >= firstWord && w <= lastWord) {
                    processWord(w);
                }
            }
        }
    } else {
        for (UINT w = firstWord; w <= lastWord; ++w) {
            processWord(w);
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
                         ComPtr<ID3D12Resource>& resource) const noexcept
{
    if (token.magic != kCpuMirrorTokenMagic) {
        return;
    }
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
    if (!record) {
        return;
    }
    const uint8_t kind = record->kind;
    if (kind != kCpuMirrorKindSrv && kind != kCpuMirrorKindLazySrv &&
        kind != kCpuMirrorKindDeferredUmaTex) {
        return;
    }
    if (kind == kCpuMirrorKindDeferredUmaTex) {
        if (!record->deferredUmaTex) {
            return;
        }
        DeferredUmaTexMaterializeFn fn = nullptr;
        void* ctx = nullptr;
        if (deferredTexMatFn_.load(std::memory_order_acquire) != nullptr) {
            std::shared_lock texLock(deferredTexMatLock_);
            fn = deferredTexMatFn_.load(std::memory_order_relaxed);
            ctx = deferredTexMatCtx_;
        }
        if (!fn) {
            return;
        }
        ComPtr<ID3D12Resource> res;
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        if (SUCCEEDED(fn(ctx, *record->deferredUmaTex, false, res, srvDesc)) && res) {
            desc = srvDesc;
            resource = std::move(res);
        }
        return;
    }
    desc = record->srv;
    if (kind == kCpuMirrorKindLazySrv && record->lazyHandle) {
        if (const auto proxy = record->lazyHandle->AcquireStrong()) {
            resource = proxy->NativeResourceIfMaterialized();
        }
    } else {
        resource = record->resource;
    }
}

void ScarlettDescriptorBridge::InspectCpuMirrorUav(const CpuMirrorToken& token,
                         D3D12_UNORDERED_ACCESS_VIEW_DESC& desc,
                         ComPtr<ID3D12Resource>& resource) const noexcept
{
    if (token.magic != kCpuMirrorTokenMagic) {
        return;
    }
    CpuMirrorToken effectiveToken = token;
    if (IsPendingRawToken(token)) {
        if (UnpackKind(token.kindAndGen) != kCpuMirrorKindLazyUav) {
            return;
        }
        CpuMirrorToken resolved{};
        if (!ResolvePendingRawToken(token, true, resolved, nullptr)) {
            return;
        }
        effectiveToken = resolved;
    }
    const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    const auto kind = UnpackKind(effectiveToken.kindAndGen);
    if (!store || (kind != kCpuMirrorKindUav && kind != kCpuMirrorKindLazyUav)) {
        return;
    }
    const auto record = store->Lookup(effectiveToken.view.recordId, UnpackGen(effectiveToken.kindAndGen));
    if (!record || record->kind != kind) {
        return;
    }
    desc = record->uav;
    if (kind == kCpuMirrorKindLazyUav && record->lazyHandle) {
        if (const auto proxy = record->lazyHandle->AcquireStrong()) {
            resource = proxy->NativeResourceIfMaterialized();
        }
    } else {
        resource = record->resource;
    }
}

ScarlettDescriptorBridge::BufferSrvInspectStatus ScarlettDescriptorBridge::InspectCpuMirrorBufferSrvEx(const CpuMirrorToken& token,
                                                   D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                                                   ComPtr<ID3D12Resource>& resource,
                                                   std::weak_ptr<const void>* outCacheLifetime) const noexcept
{
    if (outCacheLifetime) {
        outCacheLifetime->reset();
    }
    if (token.magic != kCpuMirrorTokenMagic) {
        return BufferSrvInspectStatus::NotBuffer;
    }
    CpuMirrorToken effectiveToken = token;
    std::shared_ptr<const MirrorViewRecord> record;
    if (IsPendingRawToken(token)) {
        if (UnpackKind(token.kindAndGen) != kCpuMirrorKindLazySrv) {
            return BufferSrvInspectStatus::NotBuffer;
        }
        if (!ResolvePendingRawToken(token, false, effectiveToken, nullptr, &record)) {
            return BufferSrvInspectStatus::UnresolvedLazy;
        }
    }
    const auto kind = UnpackKind(effectiveToken.kindAndGen);
    if (kind != kCpuMirrorKindSrv && kind != kCpuMirrorKindLazySrv) {
        return BufferSrvInspectStatus::NotBuffer;
    }
    if (!record) {
        record = LookupCpuMirrorViewRecord(effectiveToken);
        if (!record) {
            return BufferSrvInspectStatus::UnresolvedLazy;
        }
    }
    if (record->srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
        return BufferSrvInspectStatus::NotBuffer;
    }
    desc = record->srv;
    if (kind == kCpuMirrorKindLazySrv && record->lazyHandle) {
        if (const auto proxy = record->lazyHandle->AcquireStrong()) {
            resource = proxy->NativeResourceIfMaterialized();
        }
        return resource ? BufferSrvInspectStatus::ResolvedBuffer
                        : BufferSrvInspectStatus::UnresolvedLazy;
    }
    // A normal record owns its resource and any read-only shadow source.
    if (outCacheLifetime && kind == kCpuMirrorKindSrv) {
        *outCacheLifetime = record;
    }
    if (record->uavShadow.readOnly && record->uavShadow.sourceNativeResource &&
        record->uavShadow.copyByteSize > 0ull) {
        resource = record->uavShadow.sourceNativeResource;
        D3D12_SHADER_RESOURCE_VIEW_DESC srcDesc{};
        srcDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        srcDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srcDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        const UINT64 startDword = record->uavShadow.srcByteOffset / 4ull;
        const UINT64 endByte =
            (record->uavShadow.srcByteOffset <= (UINT64_MAX - record->uavShadow.copyByteSize))
                ? (record->uavShadow.srcByteOffset + record->uavShadow.copyByteSize)
                : UINT64_MAX;
        const UINT64 endDword = (endByte <= (UINT64_MAX - 3ull))
            ? ((endByte + 3ull) / 4ull)
            : (UINT64_MAX / 4ull);
        const UINT64 numDwords = (endDword > startDword) ? (endDword - startDword) : 1ull;
        srcDesc.Buffer.FirstElement = startDword;
        srcDesc.Buffer.NumElements = static_cast<UINT>(
            (std::min<UINT64>)(numDwords, static_cast<UINT64>(UINT_MAX)));
        srcDesc.Buffer.StructureByteStride = 0u;
        srcDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        desc = srcDesc;
        return BufferSrvInspectStatus::ResolvedBuffer;
    }
    resource = record->resource;
    return resource ? BufferSrvInspectStatus::ResolvedBuffer
                    : BufferSrvInspectStatus::NotBuffer;
}

ScarlettDescriptorBridge::CpuMirrorStats ScarlettDescriptorBridge::GetCpuMirrorStats() const noexcept
{
    CpuMirrorStats out{};
    out.tableSyncs = cpuMirrorStats_.tableSyncs.load(std::memory_order_relaxed);
    out.cbvMirrored = cpuMirrorStats_.cbvMirrored.load(std::memory_order_relaxed);
    out.srvMirrored = cpuMirrorStats_.srvMirrored.load(std::memory_order_relaxed);
    out.uavMirrored = cpuMirrorStats_.uavMirrored.load(std::memory_order_relaxed);
    out.lazyMirrored = cpuMirrorStats_.lazyMirrored.load(std::memory_order_relaxed);
    out.nullSlots = cpuMirrorStats_.nullSlots.load(std::memory_order_relaxed);
    out.bindlessPages = cpuMirrorStats_.bindlessPages.load(std::memory_order_relaxed);
    out.bindlessSlots = cpuMirrorStats_.bindlessSlots.load(std::memory_order_relaxed);
    out.writeWatchActive = cpuMirrorStats_.writeWatchActive.load(std::memory_order_relaxed);
    out.resolveOom = cpuMirrorStats_.resolveOom.load(std::memory_order_relaxed);
    out.resolveInv = cpuMirrorStats_.resolveInv.load(std::memory_order_relaxed);
    out.resolveDirectInPlace = cpuMirrorStats_.resolveDirectInPlace.load(std::memory_order_relaxed);
    out.resolveDynLease = cpuMirrorStats_.resolveDynLease.load(std::memory_order_relaxed);
    out.srvTableReuseCandidates = cpuMirrorStats_.srvTableReuseCandidates.load(std::memory_order_relaxed);
    out.srvTableReuseHits = cpuMirrorStats_.srvTableReuseHits.load(std::memory_order_relaxed);
    out.pendingSrvTableCandidates = cpuMirrorStats_.pendingSrvTableCandidates.load(std::memory_order_relaxed);
    out.pendingSrvTableReuseHits = cpuMirrorStats_.pendingSrvTableReuseHits.load(std::memory_order_relaxed);
    out.bindlessSweepOverflow = cpuMirrorStats_.bindlessSweepOverflow.load(std::memory_order_relaxed);
    out.bindlessSweepFrame = cpuMirrorStats_.bindlessSweepFrame.load(std::memory_order_relaxed);
    out.bindlessSweepZero = cpuMirrorStats_.bindlessSweepZero.load(std::memory_order_relaxed);
    out.bindlessIncDrains = cpuMirrorStats_.bindlessIncDrains.load(std::memory_order_relaxed);
    // Drain pressure is process-global (registered once by the queue layer).
    out.poolPressureDrains = DynamicTablePool::s_pressureDrainCount.load(std::memory_order_relaxed);
    out.profUdSetupTicks = cpuMirrorStats_.profUdSetupTicks.load(std::memory_order_relaxed);
    out.profUdSyncTicks = cpuMirrorStats_.profUdSyncTicks.load(std::memory_order_relaxed);
    out.profUdSyncDirTicks = cpuMirrorStats_.profUdSyncDirTicks.load(std::memory_order_relaxed);
    out.profUdSyncCbvTicks = cpuMirrorStats_.profUdSyncCbvTicks.load(std::memory_order_relaxed);
    out.profUdSyncMatTicks = cpuMirrorStats_.profUdSyncMatTicks.load(std::memory_order_relaxed);
    out.profUdSyncPendTicks = cpuMirrorStats_.profUdSyncPendTicks.load(std::memory_order_relaxed);
    out.profUdSyncDefTexTicks = cpuMirrorStats_.profUdSyncDefTexTicks.load(std::memory_order_relaxed);
    out.profUdCopyTicks = cpuMirrorStats_.profUdCopyTicks.load(std::memory_order_relaxed);
    out.profUdPopOtherTicks = cpuMirrorStats_.profUdPopOtherTicks.load(std::memory_order_relaxed);
    out.profUdCopyRuns = cpuMirrorStats_.profUdCopyRuns.load(std::memory_order_relaxed);
    out.profUdStripeLocks = cpuMirrorStats_.profUdStripeLocks.load(std::memory_order_relaxed);
    out.profUdSyncCalls = cpuMirrorStats_.profUdSyncCalls.load(std::memory_order_relaxed);
    out.profUdSyncDirCalls = cpuMirrorStats_.profUdSyncDirCalls.load(std::memory_order_relaxed);
    out.profUdSyncCbvCalls = cpuMirrorStats_.profUdSyncCbvCalls.load(std::memory_order_relaxed);
    out.profUdSyncMatCalls = cpuMirrorStats_.profUdSyncMatCalls.load(std::memory_order_relaxed);
    return out;
}

UINT ScarlettDescriptorBridge::CollectDirectBufferSrvViewsForFrame(
    ID3D12DescriptorHeap* visibleHeap,
    UINT64 frameKey,
    std::vector<DirectBufferSrvEntry>& outEntries) const noexcept
try
{
    outEntries.clear();
    if (!visibleHeap) {
        return 0u;
    }
    const uint64_t heapGeneration = descriptor_bridge_detail::HeapGeneration();
    struct CleanObservation {
        const ScarlettDescriptorBridge* bridge = nullptr;
        ID3D12DescriptorHeap* heap = nullptr;
        uint64_t frame = 0ull;
        uint64_t epoch = 0ull;
        uint64_t generation = 0ull;
        std::shared_ptr<const Heap::VisibleWorkEpochs> epochs;
    };
    static thread_local std::array<CleanObservation, 4u> observations{};
    auto& clean = observations[(reinterpret_cast<uintptr_t>(visibleHeap) >> 4u) & 3u];
    if (frameKey && clean.bridge == this && clean.heap == visibleHeap &&
        clean.frame == frameKey && clean.generation == heapGeneration &&
        clean.epochs->bindlessDirectBufferEpoch_.load(std::memory_order_acquire) == clean.epoch &&
        descriptor_bridge_detail::HeapGeneration() == heapGeneration) {
        return 0u;
    }
    BridgeSharedLockGuard lock(*this);
    const Heap* matchedHeap = nullptr;
    for (const Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
        if (heap && heap->visible_.Get() == visibleHeap) {
            matchedHeap = heap;
            break;
        }
    }
    if (!matchedHeap || !matchedHeap->visibleWorkEpochs_) {
        return 0u;
    }
    const UINT directSlots = matchedHeap->DirectVisibleCount();
    const auto& epochs = matchedHeap->visibleWorkEpochs_;
    const uint64_t startBindlessEpoch = epochs->bindlessDirectBufferEpoch_.load(std::memory_order_acquire);
    const auto rememberClean = [&]() noexcept {
        if (frameKey && matchedHeap->dirtyDirectBufferCount_.load(std::memory_order_acquire) == 0u &&
            !matchedHeap->dirtyDirectBufferOverflow_.load(std::memory_order_acquire) &&
            epochs->bindlessDirectBufferEpoch_.load(std::memory_order_acquire) == startBindlessEpoch &&
            descriptor_bridge_detail::HeapGeneration() == heapGeneration) {
            clean = {this, visibleHeap, frameKey, startBindlessEpoch, heapGeneration, epochs};
        }
    };
    if (frameKey && matchedHeap->lastBindlessBufferRefreshFrame_.load(std::memory_order_acquire) == frameKey &&
        matchedHeap->dirtyDirectBufferCount_.load(std::memory_order_acquire) == 0u &&
        !matchedHeap->dirtyDirectBufferOverflow_.load(std::memory_order_acquire)) {
        rememberClean();
        return 0u;
    }
    // Exact identity is required: a hash collision must not hide a
    // distinct buffer interval. Reuse one cache for full and delta scans.
    constexpr size_t kDedupSize = 16384u;
    struct DedupCache {
        std::array<size_t, kDedupSize> indices{};
        std::array<uint32_t, kDedupSize> generations{};
        uint32_t generation = 0;
    };
    static thread_local std::unique_ptr<DedupCache> dedupPtr;
    if (!dedupPtr) {
        dedupPtr.reset(new (std::nothrow) DedupCache{});
    }
    DedupCache* const dedup = dedupPtr.get();
    if (dedup && ++dedup->generation == 0u) {
        dedup->generations.fill(0u);
        ++dedup->generation;
    }
    const auto appendUnique = [&](UINT slot, const ComPtr<ID3D12Resource>& resource,
                                  const D3D12_SHADER_RESOURCE_VIEW_DESC& srv) {
        if (!dedup) {
            outEntries.push_back(DirectBufferSrvEntry{slot, resource, srv});
            return;
        }
        uint64_t h = reinterpret_cast<uintptr_t>(resource.Get());
        h ^= srv.Buffer.FirstElement * 0x9E3779B97F4A7C15ull;
        h ^= (uint64_t{srv.Buffer.NumElements} << 32u) | srv.Buffer.StructureByteStride;
        h ^= (static_cast<uint64_t>(srv.Format) << 8u) | srv.Buffer.Flags;
        h ^= h >> 30u;
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= h >> 27u;
        const size_t home = static_cast<size_t>(h) & (kDedupSize - 1u);
        for (size_t probe = 0u; probe < 4u; ++probe) {
            const size_t bucket = (home + probe) & (kDedupSize - 1u);
            if (dedup->generations[bucket] != dedup->generation) {
                const size_t index = outEntries.size();
                outEntries.push_back(DirectBufferSrvEntry{slot, resource, srv});
                dedup->indices[bucket] = index;
                dedup->generations[bucket] = dedup->generation;
                return;
            }
            const auto& prev = outEntries[dedup->indices[bucket]];
            if (prev.resource.Get() == resource.Get() && prev.srv.Format == srv.Format &&
                prev.srv.Buffer.FirstElement == srv.Buffer.FirstElement &&
                prev.srv.Buffer.NumElements == srv.Buffer.NumElements &&
                prev.srv.Buffer.StructureByteStride == srv.Buffer.StructureByteStride &&
                prev.srv.Buffer.Flags == srv.Buffer.Flags) {
                return;
            }
        }
        // A saturated probe window can cost a redundant refresh, but cannot
        // suppress a distinct resource or range.
        outEntries.push_back(DirectBufferSrvEntry{slot, resource, srv});
    };
    bool runFullSweep = false;
    if (matchedHeap->dirtyDirectBufferOverflow_.exchange(false, std::memory_order_acq_rel)) {
        runFullSweep = true;
        cpuMirrorStats_.bindlessSweepOverflow.fetch_add(1ull, std::memory_order_relaxed);
        if (frameKey != 0ull) {
            matchedHeap->lastBindlessBufferRefreshFrame_.store(frameKey, std::memory_order_release);
        }
    } else if (frameKey == 0ull) {
        runFullSweep = true;
        cpuMirrorStats_.bindlessSweepZero.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        const uint64_t prevFrame =
            matchedHeap->lastBindlessBufferRefreshFrame_.load(std::memory_order_acquire);
        if (prevFrame != frameKey &&
            matchedHeap->lastBindlessBufferRefreshFrame_.exchange(
                frameKey, std::memory_order_acq_rel) != frameKey) {
            runFullSweep = true;
            cpuMirrorStats_.bindlessSweepFrame.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    if (runFullSweep) {
        {
            std::lock_guard<std::mutex> dirtyLock(matchedHeap->dirtyDirectBufferMutex_);
            matchedHeap->ClearQueuedDirectBufferSlots();
            matchedHeap->dirtyDirectBufferSlots_.clear();
        }
        for (UINT s = 0u; s < kNativeViewStripeCount; ++s) {
            auto& stripe = matchedHeap->viewStripes_[s];
            if (stripe.bufferSrvCount.load(std::memory_order_acquire) == 0u) {
                continue;
            }
            std::lock_guard<std::recursive_mutex> stripeLock(stripe.mutex);
            for (const auto& kv : stripe.views) {
                if (kv.first >= directSlots || !kv.second) {
                    continue;
                }
                const NativeView& view = *kv.second;
                if (view.isBindlessUmaCandidate && IsDirectBufferSrvView(view) &&
                    !GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(view.resource.Get())) {
                    appendUnique(kv.first, view.resource, view.srv);
                }
            }
        }
        if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
            std::shared_lock heapLock(matchedHeap->heapMutex_);
            for (const auto& kv : matchedHeap->uavShadowSlots_) {
                if (kv.first >= directSlots) {
                    continue;
                }
                const UavShadowEntry& sh = kv.second;
                if (!sh.readOnly || !sh.sourceNativeResource || sh.copyByteSize == 0ull ||
                    GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(
                        sh.sourceNativeResource.Get())) {
                    continue;
                }
                D3D12_SHADER_RESOURCE_VIEW_DESC srcDesc{};
                srcDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                srcDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                srcDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                const UINT64 startDword = sh.srcByteOffset / 4ull;
                const UINT64 endByte = (sh.srcByteOffset <= (UINT64_MAX - sh.copyByteSize))
                    ? (sh.srcByteOffset + sh.copyByteSize)
                    : UINT64_MAX;
                const UINT64 endDword = (endByte <= (UINT64_MAX - 3ull))
                    ? ((endByte + 3ull) / 4ull)
                    : (UINT64_MAX / 4ull);
                const UINT64 numDwords = (endDword > startDword) ? (endDword - startDword) : 1ull;
                srcDesc.Buffer.FirstElement = startDword;
                srcDesc.Buffer.NumElements = static_cast<UINT>(
                    (std::min<UINT64>)(numDwords, static_cast<UINT64>(UINT_MAX)));
                srcDesc.Buffer.StructureByteStride = 0u;
                srcDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                appendUnique(kv.first, sh.sourceNativeResource, srcDesc);
            }
        }
        rememberClean();
        return static_cast<UINT>(outEntries.size());
    }
    if (matchedHeap->dirtyDirectBufferCount_.load(std::memory_order_acquire) == 0u) {
        rememberClean();
        return 0u;
    }
    thread_local std::vector<UINT> dirtySlots;
    dirtySlots.clear();
    {
        std::lock_guard<std::mutex> dirtyLock(matchedHeap->dirtyDirectBufferMutex_);
        matchedHeap->ClearQueuedDirectBufferSlots();
        dirtySlots.swap(matchedHeap->dirtyDirectBufferSlots_);
    }
    if (dirtySlots.empty()) {
        return 0u;
    }
    cpuMirrorStats_.bindlessIncDrains.fetch_add(1ull, std::memory_order_relaxed);
    for (UINT slot : dirtySlots) {
        if (slot >= directSlots) {
            continue;
        }
        auto& stripe = matchedHeap->ViewStripe(slot);
        if (stripe.bufferSrvCount.load(std::memory_order_acquire) == 0u) {
            continue;
        }
        std::lock_guard<std::recursive_mutex> stripeLock(stripe.mutex);
        const auto it = stripe.views.find(slot);
        if (it != stripe.views.end() && it->second &&
            it->second->isBindlessUmaCandidate && IsDirectBufferSrvView(*it->second) &&
            !GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(it->second->resource.Get())) {
            const NativeView& view = *it->second;
            appendUnique(slot, view.resource, view.srv);
        }
    }
    rememberClean();
    return static_cast<UINT>(outEntries.size());
}
catch (...)
{
    outEntries.clear();
    return 0u;
}

UINT ScarlettDescriptorBridge::MaterializeDirtyForVisibleHeap(ID3D12DescriptorHeap* visibleHeap) const noexcept
try
{
    // Lock-free fast path: GPU ResourceDescriptorHeap[] can only index direct-visible
    // slots of shader-visible heaps; never scan or materialize CPU-staging heaps here.
    const bool hasPendingRaw =
        shaderVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull;
    if (!visibleHeap || !hasPendingRaw) {
        return 0u;
    }
    const uint64_t heapGeneration = descriptor_bridge_detail::HeapGeneration();
    struct CleanObservation {
        const ScarlettDescriptorBridge* bridge = nullptr;
        ID3D12DescriptorHeap* heap = nullptr;
        uint64_t epoch = 0ull;
        uint64_t heapGeneration = 0ull;
        std::shared_ptr<const Heap::VisibleWorkEpochs> epochs;
    };
    static thread_local std::array<CleanObservation, 4u> cleanObservations{};
    auto& clean = cleanObservations[(reinterpret_cast<uintptr_t>(visibleHeap) >> 4u) & 3u];
    if (clean.bridge == this && clean.heap == visibleHeap && clean.heapGeneration == heapGeneration &&
        clean.epochs->directVisiblePendingRawEpoch_.load(std::memory_order_acquire) == clean.epoch &&
        descriptor_bridge_detail::HeapGeneration() == heapGeneration) {
        return 0u;
    }
    // Buffers, UAVs, and already-cached textures materialize immediately from
    // pendingRawDirtyBits_. Uncreated deferred UMA textures stay queued in
    // deferredTexPendingBits_ and are drained by SyncPlacedMirroredHeaps at
    // submission time so compute/draw recording threads never stall on
    // synchronous D3D12 texture creation and detile submission.
    BridgeSharedLockGuard lock(*this);
    Heap* boundHeap = nullptr;
    for (Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
        if (heap && heap->visible_.Get() == visibleHeap) {
            boundHeap = heap;
            break;
        }
    }
    if (!boundHeap || !boundHeap->visibleWorkEpochs_) {
        return 0u;
    }
    const auto& epochs = boundHeap->visibleWorkEpochs_;
    uint64_t startEpoch = epochs->directVisiblePendingRawEpoch_.load(std::memory_order_acquire);
    UINT total = 0u;
    if (boundHeap->directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
        std::lock_guard<std::mutex> matLock(boundHeap->materializeDirtyMutex_);
        startEpoch = epochs->directVisiblePendingRawEpoch_.load(std::memory_order_acquire);
        if (boundHeap->directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
            total += MaterializePendingRawRangeLocked(
                *boundHeap, 0u, boundHeap->DirectVisibleCount(), false, 0LL, 0u);
        }
    }
    if (boundHeap->directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) == 0ull &&
        epochs->directVisiblePendingRawEpoch_.load(std::memory_order_acquire) == startEpoch &&
        descriptor_bridge_detail::HeapGeneration() == heapGeneration) {
        clean = {this, visibleHeap, startEpoch, heapGeneration, epochs};
    }
    return total;
}
catch (...) {
    return 0u;
}

UINT ScarlettDescriptorBridge::EnsureGpuRangeMaterialized(UINT64 gpuHandle, UINT count) const noexcept
{
    if (!gpuHandle || count == 0u) {
        return 0u;
    }
    BridgeSharedLockGuard lock(*this);
    for (Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
        if (!heap || !heap->visible_) {
            continue;
        }
        UINT index = 0u;
        for (const auto& range : heap->gpuRanges_) {
            if (range.Index(gpuHandle, 1u, index) && index < heap->LogicalCount()) {
                const UINT clamped = (std::min)(count, heap->LogicalCount() - index);
                return MaterializePendingRawRangeLocked(*heap, index, clamped);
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
    if (!span.heap) {
        return E_INVALIDARG;
    }
    if (requireInitialized && !Initialized(*span.heap, span.index, span.count)) {
        return E_NOTIMPL;
    }
    MaterializeRange(*span.heap, span.index, span.count);
    out = span.heap->CpuAt(span.index);
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::ResolveGpu(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                   ID3D12DescriptorHeap** outVisibleHeap,
                   bool requireInitialized) const
{
    return ResolveGpuSlot(handle, count, out, outVisibleHeap, nullptr, nullptr, requireInitialized);
}

ID3D12Resource* ScarlettDescriptorBridge::AcquireLiveStrideBufferForNativeHeap(ID3D12DescriptorHeap* nativeVisibleHeap) const noexcept
{
    if (!nativeVisibleHeap || !device_) {
        return nullptr;
    }
    std::shared_lock lock(mutex_);
    for (const Heap* heap : heaps_) {
        if (heap && heap->NativeVisibleHeap() == nativeVisibleHeap) {
            return heap->AcquireLiveStrideBuffer(device_.Get());
        }
    }
    return nullptr;
}

uint64_t ScarlettDescriptorBridge::ComputeResourceViewTitleVa(
    ID3D12Resource* res,
    bool unordered,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* srv,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* uav,
    const ScarlettResourceAddressRegistry* resourceRegistry) noexcept
{
    if (!unordered && srv &&
        srv->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
        return srv->RaytracingAccelerationStructure.Location;
    }
    if (!res) {
        return 0ull;
    }
    UINT64 byteOff = 0ull;
    if (unordered) {
        if (uav && uav->ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            const bool isRaw = (uav->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
            const UINT64 elemBytes = BufferViewFirstElementBytes(
                uav->Format, uav->Buffer.StructureByteStride, isRaw);
            byteOff = uav->Buffer.FirstElement * elemBytes;
        } else if (!uav || uav->ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN) {
            if (res->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                return 0ull;
            }
        } else {
            return 0ull;
        }
    } else {
        if (srv && srv->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
            const bool isRaw = (srv->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
            const UINT64 elemBytes = BufferViewFirstElementBytes(
                srv->Format, srv->Buffer.StructureByteStride, isRaw);
            byteOff = srv->Buffer.FirstElement * elemBytes;
        } else if (!srv || srv->ViewDimension == D3D12_SRV_DIMENSION_UNKNOWN) {
            if (res->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                return 0ull;
            }
        } else {
            return 0ull;
        }
    }
    UINT64 baseAddr = 0ull;
    if (resourceRegistry) {
        ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (resourceRegistry->TryPeekByNativeMetadata(res, meta) && meta.baseAddress != 0ull) {
            baseAddr = meta.baseAddress;
        }
    }
    if (baseAddr == 0ull) {
        baseAddr = res->GetGPUVirtualAddress();
    }
    if (baseAddr == 0ull || byteOff > UINT64_MAX - baseAddr) {
        return 0ull;
    }
    return baseAddr + byteOff;
}

uint64_t ScarlettDescriptorBridge::ComputeNativeViewTitleVa(
    const NativeView& view,
    const ScarlettResourceAddressRegistry* resourceRegistry) noexcept
{
    if (view.cbvSnapshot) {
        return 0ull;
    }
    return ComputeResourceViewTitleVa(
        view.resource.Get(), view.unordered,
        view.unordered ? nullptr : &view.srv,
        view.unordered ? &view.uav : nullptr,
        resourceRegistry);
}

void ScarlettDescriptorBridge::RegisterVisibleViewHeap(
    ID3D12DescriptorHeap* nativeVisibleHeap,
    const ScarlettDescriptorBridge* bridge,
    const Heap* heap) noexcept
{
    if (!nativeVisibleHeap || !bridge || !heap) {
        return;
    }
    auto& reg = GetVisibleViewHeapRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    try {
        reg.entries[nativeVisibleHeap] = VisibleViewHeapEntry{bridge, heap};
    } catch (...) {
    }
}

void ScarlettDescriptorBridge::UnregisterVisibleViewHeap(
    ID3D12DescriptorHeap* nativeVisibleHeap) noexcept
{
    if (!nativeVisibleHeap) {
        return;
    }
    auto& reg = GetVisibleViewHeapRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    reg.entries.erase(nativeVisibleHeap);
}

void ScarlettDescriptorBridge::UnregisterVisibleViewHeapsForBridge(
    const ScarlettDescriptorBridge* bridge) noexcept
{
    if (!bridge) {
        return;
    }
    auto& reg = GetVisibleViewHeapRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    for (auto it = reg.entries.begin(); it != reg.entries.end();) {
        if (it->second.bridge == bridge) {
            it = reg.entries.erase(it);
        } else {
            ++it;
        }
    }
}

ID3D12Resource* ScarlettDescriptorBridge::AcquireLiveViewAddressBufferForNativeHeap(
    ID3D12DescriptorHeap* nativeVisibleHeap,
    const ScarlettResourceAddressRegistry* resourceRegistry) const noexcept
{
    if (!nativeVisibleHeap || !device_) {
        return nullptr;
    }
    const ScarlettResourceAddressRegistry* effectiveRegistry = resourceRegistry;
    if (effectiveRegistry) {
        resourceRegistry_.store(effectiveRegistry, std::memory_order_release);
    } else {
        effectiveRegistry = resourceRegistry_.load(std::memory_order_acquire);
    }
    std::shared_lock lock(mutex_);
    for (const Heap* heap : heaps_) {
        if (heap && heap->NativeVisibleHeap() == nativeVisibleHeap) {
            return heap->AcquireLiveViewAddressBuffer(device_.Get(), effectiveRegistry);
        }
    }
    return nullptr;
}

Microsoft::WRL::ComPtr<ID3D12Resource> ScarlettDescriptorBridge::AcquireLiveViewAddressBufferByNativeHeap(
    ID3D12DescriptorHeap* nativeVisibleHeap) noexcept
{
    if (!nativeVisibleHeap) {
        return nullptr;
    }
    auto& reg = GetVisibleViewHeapRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    const auto it = reg.entries.find(nativeVisibleHeap);
    if (it == reg.entries.end() || !it->second.bridge || !it->second.heap ||
        !it->second.bridge->device_) {
        return nullptr;
    }
    ID3D12Resource* const buf = it->second.heap->AcquireLiveViewAddressBuffer(
        it->second.bridge->device_.Get(),
        it->second.bridge->resourceRegistry_.load(std::memory_order_acquire));
    return Microsoft::WRL::ComPtr<ID3D12Resource>(buf);
}

HRESULT ScarlettDescriptorBridge::AllocateReservedHeapRun(
    ID3D12DescriptorHeap* visibleHeap,
    UINT slotCount,
    D3D12_CPU_DESCRIPTOR_HANDLE& outCpuStart,
    UINT& outIncrement,
    UINT& outBaseSlot,
    ComPtr<IUnknown>& outKeepAlive) const noexcept
{
    outCpuStart = {};
    outIncrement = 0u;
    outBaseSlot = 0u;
    outKeepAlive.Reset();
    if (!visibleHeap || slotCount < 2u || !device_) {
        return E_INVALIDARG;
    }
    std::shared_ptr<DynamicTablePool> drainedPool;
    for (int attempt = 0; attempt < 2; ++attempt) {
        {
            BridgeSharedLockGuard lock(*this);
            const Heap* matchedHeap = nullptr;
            for (const Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
                if (heap && heap->visible_.Get() == visibleHeap) {
                    matchedHeap = heap;
                    break;
                }
            }
            if (!matchedHeap || !matchedHeap->dynamicPool_ || !matchedHeap->cpuRanges_[2].Valid()) {
                return E_NOTIMPL;
            }
            // Place permanent reserved runs at the high end of the dynamic pool so they
            // never pin the interior of wide transient table coalescing ranges.
            ComPtr<DynamicTableLease> lease = LeaseDynamicViews(
                *matchedHeap, slotCount, /*allowPressureDrain=*/false, /*fromHighEnd=*/true);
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
                outCpuStart.ptr = visibleHeap->GetCPUDescriptorHandleForHeapStart().ptr +
                    SIZE_T{baseSlot} * inc;
                outIncrement = inc;
                outBaseSlot = baseSlot;
                outKeepAlive = lease;
                return S_OK;
            }
        }
        if (attempt != 0 || !drainedPool) break;
        if (!DynamicTablePool::TriggerPressureDrain(slotCount, drainedPool.get())) drainedPool.reset();
    }
    return E_OUTOFMEMORY;
}

HRESULT ScarlettDescriptorBridge::ResolveGpuSlot(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                       ID3D12DescriptorHeap** outVisibleHeap,
                       UINT* outHeapIndex,
                       D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
                       bool requireInitialized) const
{
    out = {};
    if (outVisibleHeap) {
        *outVisibleHeap = nullptr;
    }
    if (outHeapIndex) {
        *outHeapIndex = 0u;
    }
    if (outHeapType) {
        *outHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    }
    if (!count) {
        return E_INVALIDARG;
    }
    BridgeSharedLockGuard lock(*this);
    for (Heap* heap : heaps_) {
        if (!heap->visible_) {
            continue;
        }
        UINT index = 0;
        for (const auto& range : heap->gpuRanges_) {
            if (range.Index(handle, count, index) && index < heap->DirectVisibleCount() &&
                count <= heap->DirectVisibleCount() - index) {
                if (requireInitialized && !GpuInitialized(*heap, index, count)) {
                    return E_NOTIMPL;
                }
                if (heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                    MaterializeRange(*heap, index, count);
                }
                out.ptr = heap->gpuRanges_[1].At(index);
                if (outVisibleHeap) {
                    *outVisibleHeap = heap->visible_.Get();
                }
                if (outHeapIndex) {
                    *outHeapIndex = index;
                }
                if (outHeapType) {
                    *outHeapType = heap->type_;
                }
                return S_OK;
            }
        }
    }
    return E_INVALIDARG;
}

bool ScarlettDescriptorBridge::TryResolveGpuToStagingCpu(UINT64 handle, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE& outStagingCpu) const noexcept
{
    outStagingCpu = {};
    if (!count || handle == 0ull) {
        return false;
    }
    BridgeSharedLockGuard lock(*this);
    for (Heap* heap : heaps_) {
        if (!heap->visible_) {
            continue;
        }
        UINT index = 0;
        for (const auto& range : heap->gpuRanges_) {
            if (range.Index(handle, count, index)) {
                if (index < heap->LogicalCount() && count <= heap->LogicalCount() - index) {
                    if (heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                        heap->pendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
                        (void)MaterializePendingRawRangeLocked(*heap, index, count);
                    }
                    outStagingCpu = heap->CpuAt(index);
                    return outStagingCpu.ptr != 0u;
                }
                return false;
            }
        }
    }
    return false;
}

HRESULT ScarlettDescriptorBridge::CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                              D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                              UINT64 cbvTitleAddr,
                                              UINT cbvTitleSize,
                                              CbvSnapshotPtr snapshot)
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
