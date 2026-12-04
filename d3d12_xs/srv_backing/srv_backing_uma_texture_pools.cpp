#include "../scarlett_srv_backing.h"
#include "../../common/pc_compat_hash.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../memory/scarlett_resource_pool_core.h"

#include <new>

namespace pc_compat {

namespace srv_backing {

size_t UmaTextureLookupKeyHash::operator()(const UmaTextureLookupKey& k) const noexcept
{
    UINT64 h = k.address ^ (static_cast<UINT64>(reinterpret_cast<uintptr_t>(k.owner)) * 0x9E3779B185EBCA87ull);
    const UINT64 d0 = (static_cast<UINT64>(k.width) << 32u) | static_cast<UINT64>(k.height);
    const UINT64 d1 = (static_cast<UINT64>(k.dimension) << 32u) | (static_cast<UINT64>(k.depthOrArray) << 16u) | k.mipLevels;
    const UINT64 d2 = (static_cast<UINT64>(k.createFormat) << 32u) |
                      static_cast<UINT64>(k.scarlettFormat) ^ (static_cast<UINT64>(k.layout) * 0xC2B2AE3D27D4EB4Full);
    h = std::rotl(h ^ d0, 27) * 0xBF58476D1CE4E5B9ull;
    h = std::rotl(h ^ d1, 31) * 0x94D049BB133111EBull;
    h = pc_compat::hash::SplitMix64(h ^ d2);
    return static_cast<size_t>(h ? h : 1ull);
}

UmaTextureShardedReadCache& UmaTextureShardedReadCache::Instance() noexcept
{
    static auto* s_instance = new UmaTextureShardedReadCache();
    return *s_instance;
}

bool UmaTextureShardedReadCache::Lookup(const UmaTextureLookupKey& key, Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    ID3D12Resource* res = nullptr;
    if (!table_.Lookup(key, res) || !res) return false;
    out = res;
    return true;
}

void UmaTextureShardedReadCache::Insert(const UmaTextureLookupKey& key, ID3D12Resource* resource) noexcept
{
    if (resource) table_.Insert(key, resource);
}

void UmaTextureShardedReadCache::EraseIfMatch(const UmaTextureLookupKey& key, ID3D12Resource* expectedResource) noexcept
{
    if (expectedResource) {
        table_.EraseIf(key, [expectedResource](ID3D12Resource* cur) noexcept { return cur == expectedResource; });
    }
}

size_t UmaTextureShardedReadCache::EraseByAddress(const void* owner, UINT64 addr) noexcept
{
    if (addr == 0ull) return 0u;
    return table_.EraseWhere([owner, addr](const UmaTextureLookupKey& k) noexcept {
        return k.address == addr && (owner == nullptr || k.owner == owner);
    });
}

UmaTextureMetaByNativeCache& UmaTextureMetaByNativeCache::Instance() noexcept
{
    static auto* s_instance = new UmaTextureMetaByNativeCache();
    return *s_instance;
}

size_t UmaTextureMetaByNativeCache::KeyHash::operator()(const Key& k) const noexcept
{
    const UINT64 h = pc_compat::hash::SplitMix64(
        static_cast<UINT64>(reinterpret_cast<uintptr_t>(k.native)) ^ (k.ownerEpoch * 0x9E3779B185EBCA87ull));
    return static_cast<size_t>(h ? h : 1ull);
}

bool UmaTextureMetaByNativeCache::Lookup(UINT64 ownerEpoch, const ID3D12Resource* native,
                                         ScarlettSrvBackingResolver::UmaTextureMeta& out) noexcept
{
    return (ownerEpoch != 0ull && native) && table_.Lookup(Key{ownerEpoch, native}, out);
}

void UmaTextureMetaByNativeCache::Insert(UINT64 ownerEpoch, const ID3D12Resource* native,
                                         const ScarlettSrvBackingResolver::UmaTextureMeta& meta) noexcept
{
    if (ownerEpoch != 0ull && native) table_.Insert(Key{ownerEpoch, native}, meta);
}

void UmaTextureMetaByNativeCache::EraseIfMatch(UINT64 ownerEpoch, const ID3D12Resource* native) noexcept
{
    if (ownerEpoch != 0ull && native) {
        table_.EraseIf(Key{ownerEpoch, native}, [](const ScarlettSrvBackingResolver::UmaTextureMeta&) noexcept { return true; });
    }
}

bool ShouldUseFullUmaTextureDigest(UINT64 totalBytes, DXGI_FORMAT scarlettFmt, bool isPinned, bool alreadyUploaded) noexcept
{
    static_cast<void>(alreadyUploaded);
    if (totalBytes <= 256ull * 1024ull) return true;
    return totalBytes <= 4ull * 1024ull * 1024ull &&
           (scarlettFmt == DXGI_FORMAT_R8_UNORM || (isPinned && scarlettFmt == DXGI_FORMAT_A8_UNORM));
}

UmaTextureCoherencyCache& UmaTextureCoherencyCache::Instance() noexcept
{
    static auto* s_instance = new UmaTextureCoherencyCache();
    return *s_instance;
}

bool UmaTextureCoherencyCache::Lookup(ID3D12Resource* res, UmaTextureCoherencyEntry& out) noexcept
{
    if (!res) return false;
    auto& shard = shards_[ShardIndex(res)];
    SharedSrwLockGuard guard(shard.lock);
    const auto it = shard.entries.find(res);
    if (it == shard.entries.end()) return false;
    out = it->second;
    return true;
}

void UmaTextureCoherencyCache::Upsert(ID3D12Resource* res, const UmaTextureCoherencyEntry& entry) noexcept
{
    if (!res) return;
    auto& shard = shards_[ShardIndex(res)];
    ExclusiveSrwLockGuard guard(shard.lock);
    try { shard.entries[res] = entry; } catch (...) { shard.entries.erase(res); }
}

void UmaTextureCoherencyCache::UpdateIfPresent(
    ID3D12Resource* res, bool hasDigest, uint64_t digestLo, uint64_t digestHi,
    UINT minUploadedMip, bool uploaded, UINT64 lastCheckedFrame, uint64_t xcrdapiWriteEpoch) noexcept
{
    if (!res) return;
    auto& shard = shards_[ShardIndex(res)];
    ExclusiveSrwLockGuard guard(shard.lock);
    const auto it = shard.entries.find(res);
    if (it == shard.entries.end()) return;
    auto& e = it->second;
    e.hasDigest = hasDigest; e.digestLo = digestLo; e.digestHi = digestHi;
    e.minUploadedMip = minUploadedMip; e.uploaded = uploaded;
    if (lastCheckedFrame != 0ull) e.lastCheckedFrame = lastCheckedFrame;
    if (xcrdapiWriteEpoch != UINT64_MAX) e.xcrdapiWriteEpoch = xcrdapiWriteEpoch;
}

void UmaTextureCoherencyCache::NoteCheckedFrame(
    ID3D12Resource* res, UINT64 frame, uint64_t xcrdapiWriteEpoch, UINT64 xmemGen) noexcept
{
    if (!res || (frame == 0ull && xcrdapiWriteEpoch == UINT64_MAX && xmemGen == UINT64_MAX)) return;
    auto& shard = shards_[ShardIndex(res)];
    ExclusiveSrwLockGuard guard(shard.lock);
    if (const auto it = shard.entries.find(res); it != shard.entries.end()) {
        if (frame != 0ull) it->second.lastCheckedFrame = frame;
        if (xcrdapiWriteEpoch != UINT64_MAX) it->second.xcrdapiWriteEpoch = xcrdapiWriteEpoch;
        if (xmemGen != UINT64_MAX) it->second.lastCheckedXmemGen = xmemGen;
    }
}

void UmaTextureCoherencyCache::LowerWantedBaseMip(ID3D12Resource* res, UINT wantedBaseMip) noexcept
{
    if (!res) return;
    auto& shard = shards_[ShardIndex(res)];
    ExclusiveSrwLockGuard guard(shard.lock);
    if (const auto it = shard.entries.find(res); it != shard.entries.end() && wantedBaseMip < it->second.wantedBaseMip) {
        it->second.wantedBaseMip = wantedBaseMip;
    }
}

void UmaTextureCoherencyCache::Erase(ID3D12Resource* res) noexcept
{
    if (!res) return;
    auto& shard = shards_[ShardIndex(res)];
    ExclusiveSrwLockGuard guard(shard.lock);
    shard.entries.erase(res);
}

size_t UmaTextureCoherencyCache::ShardIndex(ID3D12Resource* res) noexcept
{
    const uintptr_t p = reinterpret_cast<uintptr_t>(res);
    return static_cast<size_t>((p >> 6u) ^ (p >> 14u)) & (kShardCount - 1u);
}

UINT64 QueryXMemMappingGenerationSrv() noexcept { return pc_compat::mapped_identity::MappingGeneration(); }

UmaStreamingRecheckRegistry& UmaStreamingRecheckRegistry::Instance() noexcept
{
    static auto* s_instance = new UmaStreamingRecheckRegistry();
    return *s_instance;
}

void UmaStreamingRecheckRegistry::RegisterOrUpdate(const StreamingRecheckEntry& entry) noexcept
{
    if (!entry.owner || !entry.resource || entry.titleAddr == 0ull || entry.totalBytes == 0ull) return;
    ExclusiveSrwLockGuard guard(lock_);
    if (const auto it = indexByRes_.find(entry.resource); it != indexByRes_.end()) {
        StreamingRecheckEntry& dst = entries_[it->second];
        dst.owner = entry.owner; dst.titleAddr = entry.titleAddr; dst.aliasAddr = entry.aliasAddr;
        dst.totalBytes = entry.totalBytes; dst.lookupKey = entry.lookupKey;
        dst.minResidentMip = (std::min)(dst.minResidentMip, entry.minResidentMip);
        dst.allocatedBaseMip = entry.allocatedBaseMip; dst.isBcCreateFmt = entry.isBcCreateFmt;
        dst.heldBytes = (std::max)(dst.heldBytes, entry.heldBytes);
        if (!entry.postUploadWatch) { dst.postUploadWatch = false; dst.recheckLooks = 0u; dst.nextRecheckFrame = 0ull; }
        return;
    }
    if (entries_.size() >= kMaxTrackedEntries) {
        const size_t replaceIdx = cursor_ % entries_.size();
        cursor_ = (replaceIdx + 1u) % entries_.size();
        indexByRes_.erase(entries_[replaceIdx].resource);
        entries_[replaceIdx] = entry;
        try {
            indexByRes_[entry.resource] = replaceIdx;
        } catch (...) {
            entries_[replaceIdx] = entries_.back();
            if (replaceIdx < entries_.size() - 1u) indexByRes_[entries_[replaceIdx].resource] = replaceIdx;
            entries_.pop_back();
        }
        return;
    }
    try {
        const size_t idx = entries_.size();
        entries_.push_back(entry);
        indexByRes_.emplace(entry.resource, idx);
    } catch (...) {
        if (entries_.size() > indexByRes_.size()) entries_.pop_back();
    }
}

void UmaStreamingRecheckRegistry::UpdateProbedState(
    ID3D12Resource* resource, uint64_t xcrdapiEpoch, UINT64 xmemGen, UINT64 tickMs) noexcept
{
    if (!resource) return;
    ExclusiveSrwLockGuard guard(lock_);
    if (const auto it = indexByRes_.find(resource); it != indexByRes_.end()) {
        auto& e = entries_[it->second];
        e.lastProbedXcrdapiEpoch = xcrdapiEpoch; e.lastProbedXmemGen = xmemGen; e.lastProbedTickMs = tickMs;
    }
}

void UmaStreamingRecheckRegistry::AdvancePostUploadWatch(
    ID3D12Resource* resource, UINT8 nextLooks, UINT64 nextFrame,
    uint64_t xcrdapiEpoch, UINT64 xmemGen, UINT64 tickMs) noexcept
{
    if (!resource) return;
    ExclusiveSrwLockGuard guard(lock_);
    if (const auto it = indexByRes_.find(resource); it != indexByRes_.end()) {
        auto& e = entries_[it->second];
        e.postUploadWatch = true; e.recheckLooks = nextLooks; e.nextRecheckFrame = nextFrame;
        e.lastProbedXcrdapiEpoch = xcrdapiEpoch; e.lastProbedXmemGen = xmemGen; e.lastProbedTickMs = tickMs;
    }
}

void UmaStreamingRecheckRegistry::EnqueuePendingRebindVa(void* owner, UINT64 titleVa, UINT64 aliasVa) noexcept
{
    if (!owner || titleVa == 0ull) return;
    ExclusiveSrwLockGuard guard(lock_);
    constexpr size_t kMaxPendingRebinds = 4096u;
    try {
        if (pendingRebindVas_.size() < kMaxPendingRebinds) pendingRebindVas_.push_back(PendingRebindVa{owner, titleVa});
        if (aliasVa && aliasVa != titleVa && pendingRebindVas_.size() < kMaxPendingRebinds) {
            pendingRebindVas_.push_back(PendingRebindVa{owner, aliasVa});
        }
    } catch (...) {}
}

void UmaStreamingRecheckRegistry::DrainPendingRebindVas(void* owner, std::vector<UINT64>& outRebindVas) noexcept
{
    if (!owner) return;
    ExclusiveSrwLockGuard guard(lock_);
    size_t writeIdx = 0u;
    for (size_t i = 0u; i < pendingRebindVas_.size(); ++i) {
        if (pendingRebindVas_[i].owner == owner) {
            try { outRebindVas.push_back(pendingRebindVas_[i].va); } catch (...) {}
        } else {
            if (writeIdx != i) pendingRebindVas_[writeIdx] = pendingRebindVas_[i];
            ++writeIdx;
        }
    }
    pendingRebindVas_.resize(writeIdx);
}

void UmaStreamingRecheckRegistry::EraseByResource(ID3D12Resource* resource) noexcept
{
    if (!resource) return;
    ExclusiveSrwLockGuard guard(lock_);
    const auto it = indexByRes_.find(resource);
    if (it == indexByRes_.end()) return;
    const size_t idx = it->second;
    indexByRes_.erase(it);
    const size_t lastIdx = entries_.size() - 1u;
    if (idx != lastIdx) {
        entries_[idx] = entries_[lastIdx];
        indexByRes_[entries_[idx].resource] = idx;
    }
    entries_.pop_back();
    cursor_ = entries_.empty() ? 0u : (cursor_ % entries_.size());
}

void UmaStreamingRecheckRegistry::EraseByOwner(void* owner) noexcept
{
    if (!owner) return;
    ExclusiveSrwLockGuard guard(lock_);
    for (size_t i = 0u; i < entries_.size();) {
        if (entries_[i].owner == owner) {
            indexByRes_.erase(entries_[i].resource);
            const size_t lastIdx = entries_.size() - 1u;
            if (i != lastIdx) {
                entries_[i] = entries_[lastIdx];
                indexByRes_[entries_[i].resource] = i;
            }
            entries_.pop_back();
            continue;
        }
        ++i;
    }
    cursor_ = entries_.empty() ? 0u : (cursor_ % entries_.size());
    std::erase_if(pendingRebindVas_, [owner](const PendingRebindVa& p) noexcept { return p.owner == owner; });
}

void UmaStreamingRecheckRegistry::CollectBatch(void* owner, size_t maxCount, std::vector<StreamingRecheckEntry>& out) noexcept
{
    out.clear();
    if (!owner || maxCount == 0u) return;
    ExclusiveSrwLockGuard guard(lock_);
    if (entries_.empty()) return;
    const size_t total = entries_.size(), limit = (std::min)(maxCount, total);
    try { out.reserve(limit); } catch (...) { return; }
    size_t idx = cursor_ % total;
    for (size_t scanned = 0u; scanned < total && out.size() < limit; ++scanned) {
        if (entries_[idx].owner == owner) out.push_back(entries_[idx]);
        idx = (idx + 1u) % total;
    }
    cursor_ = idx;
}

UmaTextureSidecarHook::UmaTextureSidecarHook(const UmaTextureLookupKey& key, UINT64 ownerEpoch, ID3D12Resource* res) noexcept
    : key_(key), ownerEpoch_(ownerEpoch), resourcePtr_(res) {}

UmaTextureSidecarHook::~UmaTextureSidecarHook() noexcept
{
    UmaTextureShardedReadCache::Instance().EraseIfMatch(key_, resourcePtr_);
    UmaTextureMetaByNativeCache::Instance().EraseIfMatch(ownerEpoch_, resourcePtr_);
    UmaTextureCoherencyCache::Instance().Erase(resourcePtr_);
    UmaStreamingRecheckRegistry::Instance().EraseByResource(resourcePtr_);
}

UmaTextureInFlightTable& UmaTextureInFlightTable::Instance() noexcept
{
    static auto* s_instance = new UmaTextureInFlightTable();
    return *s_instance;
}

bool UmaTextureInFlightTable::AcquireOrWait(
    const UmaTextureLookupKey& key, HRESULT& outWaitHr,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outWaitRes, std::shared_ptr<Entry>& outEntry) noexcept
{
    outWaitHr = E_FAIL; outWaitRes.Reset(); outEntry.reset();
    const size_t shardIdx = UmaTextureLookupKeyHash{}(key) & (kShardCount - 1u);
    auto& shard = shards_[shardIdx];
    ExclusiveSrwLockGuard guard(shard.lock);
    for (const auto& existing : shard.entries) {
        if (existing && existing->key == key) {
            std::shared_ptr<Entry> waitEntry = existing;
            while (!waitEntry->done) SleepConditionVariableSRW(&shard.cv, &shard.lock, INFINITE, 0u);
            outWaitHr = waitEntry->hr;
            outWaitRes = waitEntry->result;
            return false;
        }
    }
    try {
        auto created = std::make_shared<Entry>();
        created->key = key; created->shardIdx = shardIdx;
        shard.entries.push_back(created);
        outEntry = std::move(created);
    } catch (...) { outEntry.reset(); }
    return true;
}

void UmaTextureInFlightTable::Complete(const std::shared_ptr<Entry>& entry, HRESULT hr,
                                       const Microsoft::WRL::ComPtr<ID3D12Resource>& res) noexcept
{
    if (!entry) return;
    auto& shard = shards_[entry->shardIdx];
    {
        ExclusiveSrwLockGuard guard(shard.lock);
        entry->hr = hr; entry->result = res; entry->done = true;
        for (size_t i = 0u; i < shard.entries.size(); ++i) {
            if (shard.entries[i].get() == entry.get()) {
                shard.entries[i] = std::move(shard.entries.back());
                shard.entries.pop_back();
                break;
            }
        }
    }
    WakeAllConditionVariable(&shard.cv);
}

bool IsDepthStencilOrPlanarOrVideoFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT: case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_AYUV: case DXGI_FORMAT_Y410: case DXGI_FORMAT_Y416:
    case DXGI_FORMAT_NV12: case DXGI_FORMAT_P010: case DXGI_FORMAT_P016:
    case DXGI_FORMAT_420_OPAQUE: case DXGI_FORMAT_YUY2: case DXGI_FORMAT_Y210:
    case DXGI_FORMAT_Y216: case DXGI_FORMAT_NV11: case DXGI_FORMAT_AI44:
    case DXGI_FORMAT_IA44: case DXGI_FORMAT_P8: case DXGI_FORMAT_A8P8:
    case DXGI_FORMAT_P208: case DXGI_FORMAT_V208: case DXGI_FORMAT_V408:
        return true;
    default: return false;
    }
}

bool IsValidUmaTextureNativeDesc(const D3D12_RESOURCE_DESC& desc) noexcept
{
    if (desc.Format == DXGI_FORMAT_UNKNOWN || IsDepthStencilOrPlanarOrVideoFormat(desc.Format) ||
        desc.SampleDesc.Count != 1u || desc.SampleDesc.Quality != 0u ||
        desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN || desc.Flags != D3D12_RESOURCE_FLAG_NONE ||
        (desc.Alignment != 0ull && desc.Alignment != kPlacedUmaPoolAlignment)) {
        return false;
    }
    UINT maxExtent = 0u;
    switch (desc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (!desc.Width || desc.Width > D3D12_REQ_TEXTURE1D_U_DIMENSION || desc.Height != 1u ||
            !desc.DepthOrArraySize || desc.DepthOrArraySize > D3D12_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION ||
            IsBlockCompressedFormat(desc.Format)) return false;
        maxExtent = static_cast<UINT>(desc.Width);
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (!desc.Width || desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            !desc.Height || desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            !desc.DepthOrArraySize || desc.DepthOrArraySize > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION) return false;
        maxExtent = (std::max)(static_cast<UINT>(desc.Width), desc.Height);
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        if (!desc.Width || desc.Width > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
            !desc.Height || desc.Height > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
            !desc.DepthOrArraySize || desc.DepthOrArraySize > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION) return false;
        maxExtent = (std::max)({static_cast<UINT>(desc.Width), desc.Height, static_cast<UINT>(desc.DepthOrArraySize)});
        break;
    default: return false;
    }
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D && IsBlockCompressedFormat(desc.Format) &&
        (desc.Width < 4ull || desc.Height < 4u || (desc.Width & 3ull) || (desc.Height & 3u))) {
        return false;
    }
    if (desc.MipLevels != 0u) {
        const UINT maxMips = (std::min)(static_cast<UINT>(std::bit_width(maxExtent)), static_cast<UINT>(D3D12_REQ_MIP_LEVELS));
        if (static_cast<UINT>(desc.MipLevels) > maxMips) return false;
    }
    return true;
}

bool PlacedPoolHeap::CanPossiblyFit(UINT64 alignedSize) const noexcept
{
    return alignedSize > 0ull && maxContiguousFreeBytes.load(std::memory_order_acquire) >= alignedSize;
}

void PlacedPoolHeap::UpdateMaxFreeBytesLocked() noexcept
{
    UINT64 maxFree = (bumpOffset <= capacity) ? (capacity - bumpOffset) : 0ull;
    for (const auto& span : freeSpans) maxFree = (std::max)(maxFree, span.size);
    maxContiguousFreeBytes.store(maxFree, std::memory_order_release);
}

bool PlacedPoolHeap::Allocate(UINT64 alignedSize, UINT64& outOffset, bool& outIsRecycled) noexcept
{
    outOffset = 0ull; outIsRecycled = true;
    if (!alignedSize || alignedSize > capacity || !CanPossiblyFit(alignedSize)) return false;
    ExclusiveSrwLockGuard guard(lock);
    return AllocateLocked(alignedSize, outOffset, outIsRecycled);
}

bool PlacedPoolHeap::TryAllocate(UINT64 alignedSize, UINT64& outOffset, bool& outIsRecycled) noexcept
{
    outOffset = 0ull; outIsRecycled = true;
    if (!alignedSize || alignedSize > capacity || !CanPossiblyFit(alignedSize) || !TryAcquireSRWLockExclusive(&lock)) return false;
    const bool ok = AllocateLocked(alignedSize, outOffset, outIsRecycled);
    ReleaseSRWLockExclusive(&lock);
    return ok;
}

bool PlacedPoolHeap::AllocateLocked(UINT64 alignedSize, UINT64& outOffset, bool& outIsRecycled) noexcept
{
    size_t bestIdx = freeSpans.size();
    UINT64 bestSize = UINT64_MAX;
    for (size_t i = 0u; i < freeSpans.size(); ++i) {
        if (freeSpans[i].size >= alignedSize && freeSpans[i].size < bestSize) {
            bestSize = freeSpans[i].size;
            bestIdx = i;
            if (bestSize == alignedSize) break;
        }
    }
    if (bestIdx < freeSpans.size()) {
        outOffset = freeSpans[bestIdx].offset;
        outIsRecycled = true;
        if (freeSpans[bestIdx].size == alignedSize) freeSpans.erase(freeSpans.begin() + static_cast<std::ptrdiff_t>(bestIdx));
        else { freeSpans[bestIdx].offset += alignedSize; freeSpans[bestIdx].size -= alignedSize; }
        UpdateMaxFreeBytesLocked();
        return true;
    }
    if (bumpOffset <= capacity && alignedSize <= capacity - bumpOffset) {
        outOffset = bumpOffset;
        outIsRecycled = (outOffset < highWaterOffset);
        bumpOffset += alignedSize;
        if (bumpOffset > highWaterOffset) highWaterOffset = bumpOffset;
        UpdateMaxFreeBytesLocked();
        return true;
    }
    UpdateMaxFreeBytesLocked();
    return false;
}

void PlacedPoolHeap::Free(UINT64 offset, UINT64 alignedSize) noexcept
{
    if (!alignedSize || offset >= capacity || alignedSize > capacity - offset) return;
    ExclusiveSrwLockGuard guard(lock);
    try {
        auto it = std::lower_bound(freeSpans.begin(), freeSpans.end(), offset,
            [](const FreeSpan& span, UINT64 val) noexcept { return span.offset < val; });
        it = freeSpans.insert(it, FreeSpan{offset, alignedSize});
        if (it != freeSpans.begin()) {
            auto prev = it - 1;
            if (prev->offset + prev->size == it->offset) { prev->size += it->size; it = freeSpans.erase(it); --it; }
        }
        auto next = it + 1;
        if (next != freeSpans.end() && it->offset + it->size == next->offset) { it->size += next->size; freeSpans.erase(next); }
        while (!freeSpans.empty() && freeSpans.back().offset + freeSpans.back().size == bumpOffset) {
            bumpOffset = freeSpans.back().offset;
            freeSpans.pop_back();
        }
    } catch (...) {}
    UpdateMaxFreeBytesLocked();
}

PlacedPoolHeap::~PlacedPoolHeap() noexcept { pool_core::SafeReleaseComOnTeardown(heap); }

PlacedHeapLeaseObject::PlacedHeapLeaseObject(std::shared_ptr<PlacedPoolHeap> poolHeap, UINT64 offset, UINT64 size) noexcept
    : poolHeap_(std::move(poolHeap)), offset_(offset), size_(size) {}

PlacedHeapLeaseObject::~PlacedHeapLeaseObject() noexcept
{
    if (poolHeap_) { poolHeap_->Free(offset_, size_); poolHeap_.reset(); }
}

PlacedUmaTextureHeapPool& PlacedUmaTextureHeapPool::Instance() noexcept
{
    static PlacedUmaTextureHeapPool pool;
    return pool;
}

bool PlacedUmaTextureHeapPool::IsDeviceRemoved(ID3D12Device* device) noexcept
{
    if (!device || lastRemovedDevice_.load(std::memory_order_acquire) != device) return false;
    if (FAILED(device->GetDeviceRemovedReason())) return true;
    ID3D12Device* expected = device;
    lastRemovedDevice_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed);
    return false;
}

void PlacedUmaTextureHeapPool::MarkDeviceRemoved(ID3D12Device* device) noexcept
{
    if (device) lastRemovedDevice_.store(device, std::memory_order_release);
}

bool PlacedUmaTextureHeapPool::IsL1CommittedOomCooldownActive(ID3D12Device* device) noexcept
{
    const auto entry = FindDeviceEntry(device);
    const UINT64 untilMs = entry ? entry->l1CommittedOomCooldownUntilMs.load(std::memory_order_acquire) : 0ull;
    return untilMs != 0ull && ::GetTickCount64() < untilMs;
}

void PlacedUmaTextureHeapPool::NoteL1CommittedOom(ID3D12Device* device) noexcept
{
    if (const auto entry = GetOrCreateDeviceEntry(device)) {
        const UINT64 nowMs = ::GetTickCount64();
        entry->l1CommittedOomCooldownUntilMs.store(nowMs + kL1CommittedOomCooldownMs, std::memory_order_release);
        entry->heapCreateOomCooldownUntilMs.store(nowMs + kPlacedHeapOomCooldownMs, std::memory_order_release);
    }
}

void PlacedUmaTextureHeapPool::ClearOomCooldownsOnFreedBytes(ID3D12Device* device, UINT64 freedBytes) noexcept
{
    if (freedBytes < kOomCooldownResetFreedBytes) return;
    if (const auto entry = FindDeviceEntry(device)) {
        entry->l1CommittedOomCooldownUntilMs.store(0ull, std::memory_order_release);
        entry->heapCreateOomCooldownUntilMs.store(0ull, std::memory_order_release);
    }
}

bool PlacedUmaTextureHeapPool::TryAcquirePanicTrimSlot(ID3D12Device* device) noexcept
{
    const auto entry = GetOrCreateDeviceEntry(device);
    return entry && TryAcquireTrimSlot(entry->lastPanicTrimMs, kUmaOomPanicTrimCooldownMs);
}

bool PlacedUmaTextureHeapPool::TryAcquireColdTrimSlot(ID3D12Device* device) noexcept
{
    const auto entry = GetOrCreateDeviceEntry(device);
    return entry && TryAcquireTrimSlot(entry->lastColdTrimMs, kUmaColdTrimCooldownMs);
}

bool PlacedUmaTextureHeapPool::TryAcquireTrimSlot(std::atomic<UINT64>& lastTrimMs, UINT64 cooldownMs) noexcept
{
    const UINT64 nowMs = (std::max)(1ull, ::GetTickCount64());
    UINT64 prevMs = lastTrimMs.load(std::memory_order_relaxed);
    while (nowMs >= prevMs && (prevMs == 0ull || nowMs - prevMs >= cooldownMs)) {
        if (lastTrimMs.compare_exchange_weak(prevMs, nowMs, std::memory_order_relaxed, std::memory_order_relaxed)) return true;
    }
    return false;
}

bool PlacedUmaTextureHeapPool::IsEligibleForPlacedHeap(
    ID3D12Device* device, const D3D12_RESOURCE_DESC& nativeDesc, UINT64& outAlignedSize,
    const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo) noexcept
{
    outAlignedSize = 0ull;
    if (!device || nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !IsValidUmaTextureNativeDesc(nativeDesc)) return false;
    const auto info = precomputedAllocInfo ? *precomputedAllocInfo : device->GetResourceAllocationInfo(0u, 1u, &nativeDesc);
    if (!info.SizeInBytes || info.SizeInBytes == UINT64_MAX || info.SizeInBytes > kMaxPlacedUmaTextureBytes ||
        !info.Alignment || info.Alignment > kPlacedUmaPoolAlignment ||
        (info.Alignment & (info.Alignment - 1ull)) || (kPlacedUmaPoolAlignment % info.Alignment)) {
        return false;
    }
    const UINT64 aligned = (info.SizeInBytes + kPlacedUmaPoolAlignment - 1ull) & ~(kPlacedUmaPoolAlignment - 1ull);
    if (aligned < info.SizeInBytes || !aligned || aligned > kMaxPlacedUmaTextureBytes || aligned > kPlacedUmaPoolHeapBytes) return false;
    outAlignedSize = aligned;
    return true;
}

HRESULT PlacedUmaTextureHeapPool::TryCreatePlacedTexture(
    ID3D12Device* device, const D3D12_RESOURCE_DESC& nativeDesc, Microsoft::WRL::ComPtr<ID3D12Resource>& outCreated,
    const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo, bool* outNeedsZeroClear) noexcept
{
    outCreated.Reset();
    if (outNeedsZeroClear) *outNeedsZeroClear = false;
    if (IsDeviceRemoved(device)) return DXGI_ERROR_DEVICE_REMOVED;
    UINT64 alignedSize = 0ull;
    if (!IsEligibleForPlacedHeap(device, nativeDesc, alignedSize, precomputedAllocInfo)) return S_FALSE;
    std::shared_ptr<DevicePoolEntry> deviceEntry = FindDeviceEntry(device);
    if (deviceEntry && deviceEntry->IsFormatRejected(nativeDesc.Format)) return S_FALSE;
    const size_t poolIndex = (nativeDesc.Format == DXGI_FORMAT_A8_UNORM) ? 1u : 0u;

    constexpr size_t kInlineCap = 64u;
    std::array<std::shared_ptr<PlacedPoolHeap>, kInlineCap> inlineCands;
    size_t inlineCount = 0u;
    std::vector<std::shared_ptr<PlacedPoolHeap>> overflowCands;
    bool needsPrune = false;
    if (deviceEntry) {
        SharedSrwLockGuard lock(lock_);
        for (const auto& w : deviceEntry->pools[poolIndex]) {
            if (auto locked = w.lock(); locked && locked->device == device && locked->heap) {
                if (!locked->CanPossiblyFit(alignedSize)) continue;
                if (inlineCount < kInlineCap) inlineCands[inlineCount++] = std::move(locked);
                else { try { overflowCands.push_back(std::move(locked)); } catch (...) {} }
            } else {
                needsPrune = true;
            }
        }
    }
    const auto ensureDev = [&]() noexcept -> DevicePoolEntry* {
        if (!deviceEntry) deviceEntry = GetOrCreateDeviceEntry(device);
        return deviceEntry.get();
    };
    if (needsPrune && deviceEntry) {
        ExclusiveSrwLockGuard lock(lock_);
        auto& wl = deviceEntry->pools[poolIndex];
        const size_t before = wl.size();
        std::erase_if(wl, [device](const std::weak_ptr<PlacedPoolHeap>& w) noexcept {
            const auto l = w.lock();
            return !l || l->device != device || !l->heap;
        });
        if (wl.size() != before) {
            deviceEntry->heapCreateOomCooldownUntilMs.store(0ull, std::memory_order_release);
            deviceEntry->l1CommittedOomCooldownUntilMs.store(0ull, std::memory_order_release);
        }
    }

    std::shared_ptr<PlacedPoolHeap> chosenHeap;
    UINT64 chosenOffset = 0ull;
    bool isRecycled = true;
    if (inlineCount > 0u) {
        static std::atomic<size_t> s_nextStart{0u};
        static thread_local const size_t tlStart = s_nextStart.fetch_add(1u, std::memory_order_relaxed);
        const size_t start = tlStart % inlineCount;
        for (int pass = (inlineCount > 1u ? 0 : 1); pass < 2 && !chosenHeap; ++pass) {
            for (size_t k = 0u; k < inlineCount; ++k) {
                auto& cand = inlineCands[(start + k) % inlineCount];
                if (cand && (pass == 0 ? cand->TryAllocate(alignedSize, chosenOffset, isRecycled)
                                       : cand->Allocate(alignedSize, chosenOffset, isRecycled))) {
                    chosenHeap = std::move(cand);
                    break;
                }
            }
        }
    }
    if (!chosenHeap) {
        for (auto& cand : overflowCands) {
            if (cand && cand->Allocate(alignedSize, chosenOffset, isRecycled)) { chosenHeap = std::move(cand); break; }
        }
    }
    for (size_t i = 0u; i < inlineCount; ++i) inlineCands[i].reset();
    overflowCands.clear();

    if (!chosenHeap) {
        const UINT64 nowMs = ::GetTickCount64();
        if (deviceEntry) {
            const UINT64 until = deviceEntry->heapCreateOomCooldownUntilMs.load(std::memory_order_acquire);
            if (until != 0ull && nowMs < until) return S_FALSE;
        }
        const D3D12_HEAP_DESC hd{kPlacedUmaPoolHeapBytes,
            {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u},
            kPlacedUmaPoolAlignment, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
        Microsoft::WRL::ComPtr<ID3D12Heap> newHeap;
        const HRESULT heapHr = device->CreateHeap(&hd, IID_PPV_ARGS(newHeap.GetAddressOf()));
        if (FAILED(heapHr) || !newHeap) {
            if (IsDeviceRemovedHr(heapHr)) MarkDeviceRemoved(device);
            else if (heapHr == E_OUTOFMEMORY) {
                if (auto* e = ensureDev()) e->heapCreateOomCooldownUntilMs.store(nowMs + kPlacedHeapOomCooldownMs, std::memory_order_release);
            }
            return FAILED(heapHr) ? heapHr : E_FAIL;
        }
        try { chosenHeap = std::make_shared<PlacedPoolHeap>(); } catch (...) { return E_OUTOFMEMORY; }
        chosenHeap->device = device;
        chosenHeap->heap = std::move(newHeap);
        chosenHeap->capacity = kPlacedUmaPoolHeapBytes;
        chosenHeap->maxContiguousFreeBytes.store(kPlacedUmaPoolHeapBytes, std::memory_order_relaxed);
        if (!chosenHeap->Allocate(alignedSize, chosenOffset, isRecycled)) return E_OUTOFMEMORY;
        if (auto* e = ensureDev()) {
            ExclusiveSrwLockGuard lock(lock_);
            try { e->pools[poolIndex].push_back(chosenHeap); } catch (...) {}
        }
    }

    if (chosenOffset > chosenHeap->capacity || alignedSize > chosenHeap->capacity - chosenOffset ||
        (chosenOffset & (kPlacedUmaPoolAlignment - 1ull))) {
        chosenHeap->Free(chosenOffset, alignedSize);
        return S_FALSE;
    }
    D3D12_RESOURCE_DESC placedDesc = nativeDesc;
    placedDesc.Alignment = 0ull;
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    const HRESULT resHr = device->CreatePlacedResource(
        chosenHeap->heap.Get(), chosenOffset, &placedDesc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(created.GetAddressOf()));
    if (FAILED(resHr) || !created) {
        chosenHeap->Free(chosenOffset, alignedSize);
        if (IsDeviceRemovedHr(resHr)) MarkDeviceRemoved(device);
        else if (resHr == E_INVALIDARG) { if (auto* e = ensureDev()) e->MarkFormatRejected(nativeDesc.Format); }
        else if (resHr == E_OUTOFMEMORY) {
            if (auto* e = ensureDev()) e->heapCreateOomCooldownUntilMs.store(::GetTickCount64() + kPlacedHeapOomCooldownMs, std::memory_order_release);
        }
        return FAILED(resHr) ? resHr : E_FAIL;
    }
    Microsoft::WRL::ComPtr<PlacedHeapLeaseObject> lease;
    lease.Attach(new (std::nothrow) PlacedHeapLeaseObject(chosenHeap, chosenOffset, alignedSize));
    if (!lease) { created.Reset(); chosenHeap->Free(chosenOffset, alignedSize); return E_OUTOFMEMORY; }
    const HRESULT privHr = created->SetPrivateDataInterface(kPlacedUmaHeapLeaseGuid, lease.Get());
    if (FAILED(privHr)) { created.Reset(); return privHr; }
    outCreated = std::move(created);
    if (outNeedsZeroClear) *outNeedsZeroClear = isRecycled;
    return S_OK;
}

void PlacedUmaTextureHeapPool::PruneExpired(ID3D12Device* device) noexcept
{
    if (!device) return;
    ExclusiveSrwLockGuard lock(lock_);
    auto it = devices_.find(device);
    if (it == devices_.end() || !it->second) return;
    bool pruned = false;
    for (auto& wl : it->second->pools) {
        const size_t before = wl.size();
        std::erase_if(wl, [](const std::weak_ptr<PlacedPoolHeap>& w) noexcept { return w.expired(); });
        pruned |= (wl.size() != before);
    }
    if (pruned) {
        it->second->heapCreateOomCooldownUntilMs.store(0ull, std::memory_order_release);
        it->second->l1CommittedOomCooldownUntilMs.store(0ull, std::memory_order_release);
    }
    const UINT64 nowMs = ::GetTickCount64();
    const bool cool = it->second->heapCreateOomCooldownUntilMs.load(std::memory_order_relaxed) > nowMs ||
                      it->second->l1CommittedOomCooldownUntilMs.load(std::memory_order_relaxed) > nowMs;
    if (it->second->pools[0].empty() && it->second->pools[1].empty() && !cool) devices_.erase(it);
}

void PlacedUmaTextureHeapPool::ReleaseForDevice(ID3D12Device* device) noexcept
{
    if (!device) return;
    ID3D12Device* expected = device;
    lastRemovedDevice_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed);
    std::shared_ptr<DevicePoolEntry> removed;
    {
        ExclusiveSrwLockGuard lock(lock_);
        if (const auto it = devices_.find(device); it != devices_.end()) {
            removed = std::move(it->second);
            devices_.erase(it);
        }
    }
    removed.reset();
    UmaReservedTilePool::Instance().ReleaseForDevice(device);
}

UINT64 PlacedUmaTextureHeapPool::LiveHeapCapacityBytes() noexcept
{
    SharedSrwLockGuard lock(lock_);
    UINT64 bytes = 0ull;
    for (const auto& entry : devices_) {
        if (!entry.second) continue;
        for (const auto& pool : entry.second->pools) {
            for (const auto& w : pool) if (const auto h = w.lock()) bytes += h->capacity;
        }
    }
    return bytes + UmaReservedTilePool::Instance().LiveHeapCapacityBytes();
}

bool PlacedUmaTextureHeapPool::DevicePoolEntry::IsFormatRejected(DXGI_FORMAT fmt) const noexcept
{
    const UINT v = static_cast<UINT>(fmt);
    return v < 256u && (rejectedPlacedFormats[v >> 6u].load(std::memory_order_acquire) & (1ull << (v & 63u))) != 0ull;
}

void PlacedUmaTextureHeapPool::DevicePoolEntry::MarkFormatRejected(DXGI_FORMAT fmt) noexcept
{
    const UINT v = static_cast<UINT>(fmt);
    if (v < 256u) rejectedPlacedFormats[v >> 6u].fetch_or(1ull << (v & 63u), std::memory_order_release);
}

std::shared_ptr<PlacedUmaTextureHeapPool::DevicePoolEntry> PlacedUmaTextureHeapPool::FindDeviceEntry(ID3D12Device* device) noexcept
{
    if (!device) return nullptr;
    SharedSrwLockGuard lock(lock_);
    const auto it = devices_.find(device);
    return (it != devices_.end()) ? it->second : nullptr;
}

std::shared_ptr<PlacedUmaTextureHeapPool::DevicePoolEntry> PlacedUmaTextureHeapPool::GetOrCreateDeviceEntry(ID3D12Device* device) noexcept
{
    if (!device) return nullptr;
    if (auto existing = FindDeviceEntry(device)) return existing;
    ExclusiveSrwLockGuard lock(lock_);
    if (const auto it = devices_.find(device); it != devices_.end() && it->second) return it->second;
    try {
        auto created = std::make_shared<DevicePoolEntry>();
        devices_[device] = created;
        return created;
    } catch (...) { return nullptr; }
}

UmaTextureRecencyTracker& UmaTextureRecencyTracker::Instance() noexcept
{
    static UmaTextureRecencyTracker tracker;
    return tracker;
}

void UmaTextureRecencyTracker::UpdateCurrentFrame(UINT64 frame) noexcept
{
    if (!frame) return;
    UINT64 cur = currentFrame_.load(std::memory_order_relaxed);
    while (frame > cur && !currentFrame_.compare_exchange_weak(cur, frame, std::memory_order_release, std::memory_order_relaxed)) {}
}

void UmaTextureRecencyTracker::NoteTouched(const ID3D12Resource* res, UINT64 frame) noexcept
{
    if (!res) return;
    const UINT64 cur = CurrentFrame();
    const UINT64 eff = frame ? frame : (cur ? cur : 1ull);
    const UINT64 h = HashPtr(res), tag = h >> 24u, f24 = eff & 0xFFFFFFull, packed = (tag << 24u) | f24;
    const size_t base = static_cast<size_t>(h & (kSets - 1u)) * kWays;
    const UINT64 v0 = entries_[base].load(std::memory_order_relaxed);
    const UINT64 v1 = entries_[base + 1u].load(std::memory_order_relaxed);
    if (v0 == packed || v1 == packed) return;
    size_t target = 0u;
    if ((v0 >> 24u) == tag || v0 == 0ull) target = 0u;
    else if ((v1 >> 24u) == tag || v1 == 0ull) target = 1u;
    else target = (((f24 - (v0 & 0xFFFFFFull)) & 0xFFFFFFull) >= ((f24 - (v1 & 0xFFFFFFull)) & 0xFFFFFFull)) ? 0u : 1u;
    entries_[base + target].store(packed, std::memory_order_relaxed);
}

bool UmaTextureRecencyTracker::IsRecentlyTouched(const ID3D12Resource* res, UINT64 curFrame, UINT64 windowFrames) const noexcept
{
    if (!res || !curFrame) return false;
    const UINT64 h = HashPtr(res), tag = h >> 24u, f24 = curFrame & 0xFFFFFFull;
    const size_t base = static_cast<size_t>(h & (kSets - 1u)) * kWays;
    for (size_t w = 0u; w < kWays; ++w) {
        const UINT64 val = entries_[base + w].load(std::memory_order_relaxed);
        if (val && (val >> 24u) == tag && ((f24 - (val & 0xFFFFFFull)) & 0xFFFFFFull) <= windowFrames) return true;
    }
    return false;
}

UINT64 UmaTextureRecencyTracker::HashPtr(const ID3D12Resource* res) noexcept
{
    return pc_compat::hash::SplitMix64(static_cast<UINT64>(reinterpret_cast<uintptr_t>(res)));
}

DXGI_FORMAT TypelessFamilyForFormat(DXGI_FORMAT fmt) noexcept
{
    return (IsDepthOrStencilResourceFormat(fmt) || IsDepthStencilSrvViewFormat(fmt))
        ? DXGI_FORMAT_UNKNOWN : GetDxgiTypelessFamily(fmt);
}

bool TryNormalizeSmallBcDimensions(D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT createFmt,
                                   UINT64& ioWidth, UINT& ioHeight, UINT effectiveMips, UINT maxDimExtent) noexcept
{
    if (!IsBlockCompressedFormat(createFmt)) return true;
    if (dim == D3D12_RESOURCE_DIMENSION_TEXTURE1D) return false;
    if (ioWidth >= 4ull && ioHeight >= 4u && !(ioWidth & 3ull) && !(ioHeight & 3u)) return true;
    const UINT64 aw = (ioWidth + 3ull) & ~3ull;
    const UINT ah = (ioHeight + 3u) & ~3u;
    if (!aw || aw > maxDimExtent || !ah || ah > maxDimExtent) return false;
    for (UINT m = 0u; m < effectiveMips; ++m) {
        if (((((std::max)(1ull, ioWidth >> m)) + 3ull) >> 2u) != ((((std::max)(1ull, aw >> m)) + 3ull) >> 2u) ||
            ((((std::max)(1u, ioHeight >> m)) + 3u) >> 2u) != ((((std::max)(1u, ah >> m)) + 3u) >> 2u)) {
            return false;
        }
    }
    ioWidth = aw; ioHeight = ah;
    return true;
}

CpuUmaPurgeRegistry& CpuUmaPurgeRegistry::Instance() noexcept
{
    static auto* s_instance = new CpuUmaPurgeRegistry();
    return *s_instance;
}

size_t CpuUmaPurgeRegistry::PurgeAtVa(UINT64 titleAddr) noexcept
{
    if (titleAddr == 0ull) return 0u;
    const UINT64 aliased = TranslateScarlettUmaAlias(titleAddr);
    const UINT64 secondary = (aliased && aliased != titleAddr) ? aliased : 0ull;
    std::vector<CpuUmaPurgePostWork> postWork;
    size_t totalPurged = 0u;
    registry_.ForEachLocked([&](const auto& entry) noexcept {
        CpuUmaPurgePostWork work{};
        const size_t purged = entry.fn(entry.owner, titleAddr, secondary, work);
        if (purged > 0u) {
            totalPurged += purged;
            try { postWork.push_back(std::move(work)); } catch (...) {}
        }
    });
    for (auto& work : postWork) {
        if (work.evictionFn && !work.evictedKeepAlive.empty()) {
            ScarlettDescriptorBridge::ScopedEvictionEpochBatch epochBatch;
            for (const auto& res : work.evictedKeepAlive) if (res) work.evictionFn(work.evictionCtx, res.Get());
        }
        for (const auto& res : work.evictedKeepAlive) if (res) UmaReservedTilePool::Instance().ReleaseTexture(res.Get(), work.budget);
        for (const auto& res : work.droppedRetired) if (res) UmaReservedTilePool::Instance().ReleaseTexture(res.Get(), work.budget);
        work.evictedKeepAlive.clear();
        work.droppedRetired.clear();
        if (work.droppedTexBytes > 0ull && work.pruneDevice) PlacedUmaTextureHeapPool::Instance().PruneExpired(work.pruneDevice);
        if (work.budget) {
            if (work.droppedTexBytes > 0ull) work.budget->RecordSrvTextureFree(work.droppedTexBytes);
            if (work.droppedBufBytes > 0ull) work.budget->RecordStagingFree(work.droppedBufBytes);
        }
    }
    return totalPurged;
}

size_t PurgeCpuUmaTextureAtVa(UINT64 titleAddr) noexcept { return CpuUmaPurgeRegistry::Instance().PurgeAtVa(titleAddr); }

StreamingRecheckResolverRegistry& StreamingRecheckResolverRegistry::Instance() noexcept
{
    static auto* s_instance = new StreamingRecheckResolverRegistry();
    return *s_instance;
}

void StreamingRecheckResolverRegistry::RunForOwner(
    void* owner, UINT64 curFrameIndex, UINT64 curXmemGen, UINT64 nowMs,
    std::vector<UINT64>& outRebindTitleVas, StreamingRecheckTelemetry& outTelemetry) noexcept
{
    if (!owner) return;
    FlushUmaBufferSlabPoolDetachedForOwner(owner);
    if (const RecheckFn fn = registry_.Find(owner)) {
        fn(owner, curFrameIndex, curXmemGen, nowMs, outRebindTitleVas, outTelemetry);
    }
}

HRESULT PrepareDeferredUmaTextureRequest(
    const void* owner, const DeferredUmaTextureDesc& desc, UINT maxTexDim, UINT max3dDim,
    UINT maxDepthOrArray, bool clampToMaxMips, bool normalizeSmallBc, PreparedDeferredUmaRequest& out) noexcept
{
    out = {};
    const D3D12_RESOURCE_DIMENSION expectedDim =
        (desc.expectedDim != D3D12_RESOURCE_DIMENSION_UNKNOWN) ? desc.expectedDim : desc.scarlettDesc.Dimension;
    UINT64 resW = desc.scarlettDesc.Width ? desc.scarlettDesc.Width : static_cast<UINT64>(desc.width);
    UINT resH = desc.scarlettDesc.Height ? desc.scarlettDesc.Height : desc.height;
    const UINT16 resD = desc.scarlettDesc.DepthOrArraySize ? desc.scarlettDesc.DepthOrArraySize : desc.depthOrArray;
    const UINT16 rawMips = desc.scarlettDesc.MipLevels ? desc.scarlettDesc.MipLevels : desc.mipLevels;
    const UINT maxExt = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? max3dDim : maxTexDim;
    if (!desc.titleAddr || desc.createFmt == DXGI_FORMAT_UNKNOWN ||
        (expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE1D && expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE3D) ||
        !resW || resW > maxExt || !resH || resH > maxExt || !resD || resD > maxDepthOrArray ||
        !rawMips || rawMips > XG_MAX_MIPS || (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D && resH != 1u)) {
        return E_INVALIDARG;
    }
    UINT16 effMips = rawMips;
    if (clampToMaxMips) {
        const UINT ext = (std::max)({static_cast<UINT>(resW), resH,
            (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? static_cast<UINT>(resD) : 1u});
        effMips = static_cast<UINT16>((std::min)({static_cast<UINT>(rawMips),
            static_cast<UINT>(std::bit_width(ext)), static_cast<UINT>(XG_MAX_MIPS)}));
        if (!effMips) return E_INVALIDARG;
    }
    if (!TryNormalizeSmallBcDimensions(expectedDim, desc.createFmt, resW, resH, effMips, maxExt) && normalizeSmallBc) {
        return E_INVALIDARG;
    }
    D3D12_RESOURCE_DESC resolved = desc.scarlettDesc;
    resolved.Alignment = StripDeferredSubsetViewAlignment(resolved.Alignment);
    resolved.Dimension = expectedDim; resolved.Width = resW; resolved.Height = resH;
    resolved.DepthOrArraySize = resD; resolved.MipLevels = effMips;
    if (resolved.Format == DXGI_FORMAT_UNKNOWN) resolved.Format = desc.createFmt;
    if (resolved.SampleDesc.Count == 0u) resolved.SampleDesc = {1u, 0u};
    if (resolved.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        const rdna2::Format fmtInfo = rdna2::describe(resolved.Format);
        if (fmtInfo.bytes && fmtInfo.texels) {
            const XG_SWIZZLE_MODE mode = ResolveScarlettSwizzleMode(resolved, fmtInfo);
            resolved.Layout = (mode == XG_SWIZZLE_MODE_LINEAR)
                ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                : static_cast<D3D12_TEXTURE_LAYOUT>(kExplicitSwizzleFlag + static_cast<UINT>(mode));
        }
    }
    out = PreparedDeferredUmaRequest{expectedDim, resW, resH, resD, effMips, resolved,
        UmaTextureLookupKey{owner, desc.titleAddr, static_cast<UINT>(expectedDim), static_cast<UINT>(resW),
                            resH, resD, effMips, static_cast<UINT>(desc.createFmt),
                            static_cast<UINT>(resolved.Format), static_cast<UINT>(resolved.Layout)}};
    return S_OK;
}

void ResolveUmaProbeAddressWithAlias(UINT64 titleAddr, size_t probeBytes, UINT64& outProbeVa, bool& outReadable) noexcept
{
    const auto p = uma_upload::QueryUmaRangeStateZeroExcept(titleAddr, probeBytes);
    outProbeVa = p.cpuVa ? p.cpuVa : titleAddr;
    outReadable = p.readable;
    if (!outReadable) {
        if (const UINT64 aliased = TranslateScarlettUmaAlias(titleAddr); aliased && aliased != titleAddr) {
            const auto ap = uma_upload::QueryUmaRangeStateZeroExcept(aliased, probeBytes);
            if (ap.readable) { outProbeVa = ap.cpuVa ? ap.cpuVa : aliased; outReadable = true; }
        }
    }
}

bool ProbeInitialUmaResidencyWithAlias(UINT64 titleAddr, size_t minResidentBytes,
                                       UINT64& outReadableAddr, bool& outIsReservedStreaming) noexcept
{
    const auto p = uma_upload::QueryUmaRangeStateZeroExcept(titleAddr, minResidentBytes);
    outReadableAddr = p.cpuVa ? p.cpuVa : titleAddr;
    outIsReservedStreaming = false;
    if (p.readable) return true;
    if (p.state == MEM_RESERVE) { outIsReservedStreaming = true; return true; }
    if (const UINT64 aliased = TranslateScarlettUmaAlias(titleAddr); aliased != titleAddr) {
        const auto ap = uma_upload::QueryUmaRangeStateZeroExcept(aliased, minResidentBytes);
        if (ap.readable) { outReadableAddr = ap.cpuVa ? ap.cpuVa : aliased; return true; }
        if (ap.state == MEM_RESERVE) { outReadableAddr = aliased; outIsReservedStreaming = true; return true; }
    }
    return false;
}

void RefreshFullRangeUmaTextureCoherency(
    ID3D12Device& device, ID3D12Resource& tex, const UmaTextureCoherencyEntry& cohEntry,
    UINT64 probeVa, UINT minResidentMip, bool fullDigest, bool forceReuploadOnDirty,
    UINT64 curCohFrame, uint64_t curXcrdapiEpoch,
    HRESULT (*reuploadFn)(void*, ID3D12Device&, ID3D12Resource&, const D3D12_RESOURCE_DESC&, const void*) noexcept,
    void* reuploadCtx, bool* outReuploaded) noexcept
{
    if (outReuploaded) *outReuploaded = false;
    uint64_t curLo = 0ull, curHi = 0ull;
    if (!SafeHashUmaBytes128(probeVa, cohEntry.totalBytes, fullDigest, curLo, curHi)) return;
    const bool needsReupload = forceReuploadOnDirty || cohEntry.minUploadedMip > 0u ||
        cohEntry.minUploadedMip > minResidentMip || !cohEntry.hasDigest ||
        curLo != cohEntry.digestLo || curHi != cohEntry.digestHi;
    if (needsReupload) {
        HRESULT hr = E_FAIL;
        if (reuploadFn) {
            hr = reuploadFn(reuploadCtx, device, tex, cohEntry.resolvedScarlettDesc,
                            reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)));
            if (cohEntry.uploaded && hr == S_FALSE) {
                hr = (reuploadFn == &ScarlettUmaUploader::UploadTextureCallback && reuploadCtx)
                    ? static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
                          tex, cohEntry.resolvedScarlettDesc, reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)),
                          D3D12_RESOURCE_STATE_COMMON, false)
                    : E_NOTIMPL;
            }
        }
        if (SUCCEEDED(hr)) {
            if (outReuploaded) *outReuploaded = (hr == S_OK);
            UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                &tex, true, curLo, curHi, (hr == S_OK) ? 0u : minResidentMip,
                (hr == S_OK || cohEntry.uploaded), curCohFrame, curXcrdapiEpoch);
        }
    } else if ((curCohFrame && curCohFrame != cohEntry.lastCheckedFrame) ||
               (curXcrdapiEpoch != UINT64_MAX && curXcrdapiEpoch != cohEntry.xcrdapiWriteEpoch)) {
        UmaTextureCoherencyCache::Instance().NoteCheckedFrame(&tex, curCohFrame, curXcrdapiEpoch);
    }
}

void UploadPartialResidentUmaMipsCoherency(
    ID3D12Resource& tex, const UmaTextureCoherencyEntry& cohEntry, const ScarlettTextureLayout& cohLayout,
    UINT64 minProbeVa, UINT minResidentMip, UINT newMinUploadedMip, bool fullDigest,
    bool allowZeroWhenPreviouslyUploaded, bool requireDigestChangeCheck,
    UINT64 curCohFrame, uint64_t curXcrdapiEpoch,
    HRESULT (*reuploadFn)(void*, ID3D12Device&, ID3D12Resource&, const D3D12_RESOURCE_DESC&, const void*) noexcept,
    void* reuploadCtx, bool* outReuploaded) noexcept
{
    if (outReuploaded) *outReuploaded = false;
    if (reuploadFn != &ScarlettUmaUploader::UploadTextureCallback || !reuploadCtx) return;
    std::vector<std::byte> residentBuf;
    bool anyNonZero = false;
    if (!ReadResidentMipsIntoBuffer(cohLayout, minProbeVa, minResidentMip, residentBuf, anyNonZero) ||
        (!anyNonZero && !(allowZeroWhenPreviouslyUploaded && cohEntry.uploaded))) {
        return;
    }
    uint64_t curLo = 0ull, curHi = 0ull;
    const bool hashed = SafeHashUmaBytes128(
        reinterpret_cast<UINT64>(residentBuf.data()), static_cast<UINT64>(residentBuf.size()), fullDigest, curLo, curHi);
    if (requireDigestChangeCheck &&
        (!hashed || (cohEntry.hasDigest && curLo == cohEntry.digestLo && curHi == cohEntry.digestHi && cohEntry.minUploadedMip <= minResidentMip))) {
        return;
    }
    const HRESULT hr = static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
        tex, cohEntry.resolvedScarlettDesc, residentBuf.data(), D3D12_RESOURCE_STATE_COMMON, !cohEntry.uploaded);
    if (SUCCEEDED(hr)) {
        if (outReuploaded) *outReuploaded = (hr == S_OK);
        UmaTextureCoherencyCache::Instance().UpdateIfPresent(
            &tex, hashed, curLo, curHi, newMinUploadedMip, (hr == S_OK || cohEntry.uploaded), curCohFrame, curXcrdapiEpoch);
    }
}

} // namespace srv_backing

size_t PurgeCpuUmaTextureAtVa(UINT64 titleAddr) noexcept { return srv_backing::PurgeCpuUmaTextureAtVa(titleAddr); }

} // namespace pc_compat
