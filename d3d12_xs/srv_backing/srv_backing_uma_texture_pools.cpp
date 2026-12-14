#include "../scarlett_srv_backing.h"
#include "../core/queue_state/queue_state_internal.h"
#include "srv_backing_placed_heap_order.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../../common/pc_compat_hash.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../memory/scarlett_resource_pool_core.h"
#include "../uma_upload/uma_subresource_transfer.h"
#include "../core/uma/uma_budget_trim.h"

#include <cstdio>
#include <new>
#include <string>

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
    Microsoft::WRL::ComPtr<ID3D12Resource> res;
    if (!table_.Lookup(key, res) || !res) return false;
    out = res;
    return true;
}

void UmaTextureShardedReadCache::Insert(const UmaTextureLookupKey& key,
                                         const Microsoft::WRL::ComPtr<ID3D12Resource>& resource) noexcept
{
    if (resource) table_.Insert(key, resource);
}

void UmaTextureShardedReadCache::EraseIfMatch(const UmaTextureLookupKey& key, ID3D12Resource* expectedResource) noexcept
{
    if (expectedResource) {
        table_.EraseIf(key, [expectedResource](const Microsoft::WRL::ComPtr<ID3D12Resource>& cur) noexcept {
            return cur.Get() == expectedResource;
        });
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

bool ShouldUseFullUmaTextureDigest(UINT64 totalBytes, DXGI_FORMAT scarlettFmt, bool isPinned) noexcept
{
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
    // In-place uploads invalidate the packed payload previously indexed for this resource.
    TextureContentStore::Instance().UnindexResource(res);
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

void UmaTextureCoherencyCache::MoveSource(ID3D12Resource* res, UINT64 oldVa, UINT64 newVa) noexcept
{
    auto& shard = shards_[ShardIndex(res)];
    ExclusiveSrwLockGuard guard(shard.lock);
    const auto it = shard.entries.find(res);
    if (it == shard.entries.end() || it->second.titleAddr != oldVa) return;
    auto& entry = it->second;
    // The digest describes the native content. Its last validation frame
    // and mapping generation belong to the detached VA.
    entry.titleAddr = newVa;
    entry.lastCheckedFrame = 0ull;
    entry.lastCheckedXmemGen = 0ull;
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

namespace {

// Phase-1 A05 instrumentation helpers. The cached-frequency pattern follows
// QueryPerfFreqCached in d3d12_xs_internal.h; that helper is not included here.
constexpr std::array<UINT64, StreamingRecheckHoldStats::kBucketCount> kStreamingRecheckHoldBucketUs = {
    1ull, 2ull, 4ull, 8ull, 16ull, 32ull, 64ull, 128ull, 256ull, 512ull, 1024ull, 2048ull,
    4096ull, 8192ull, 16384ull, 32768ull, 65536ull, 131072ull, 262144ull, 524288ull,
    1048576ull, UINT64_MAX};

UINT64 StreamingRecheckQpcFrequency() noexcept
{
    static const UINT64 freq = []() noexcept -> UINT64 {
        LARGE_INTEGER li{};
        return (::QueryPerformanceFrequency(&li) && li.QuadPart > 0)
            ? static_cast<UINT64>(li.QuadPart) : 10000000ull;
    }();
    return freq;
}

size_t StreamingRecheckHoldBucket(UINT64 us) noexcept
{
    for (size_t i = 0u; i < kStreamingRecheckHoldBucketUs.size(); ++i) {
        if (us <= kStreamingRecheckHoldBucketUs[i]) return i;
    }
    return kStreamingRecheckHoldBucketUs.size() - 1u;
}

void StreamingRecheckFetchMaxUs(std::atomic<UINT64>& target, UINT64 candidate) noexcept
{
    UINT64 current = target.load(std::memory_order_relaxed);
    while (candidate > current &&
           !target.compare_exchange_weak(current, candidate,
               std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

// Records the elapsed QPC interval on destruction. Declare after the SRW lock
// guard so the sample is recorded while the exclusive section is still held.
// A failed QPC read records nothing and never affects the measured section.
class StreamingRecheckHoldTimer final {
public:
    StreamingRecheckHoldTimer(StreamingRecheckHoldStats& stats, bool scanSection) noexcept
        : stats_(&stats), scanSection_(scanSection)
    {
        LARGE_INTEGER li{};
        if (::QueryPerformanceCounter(&li)) {
            startTicks_ = static_cast<UINT64>(li.QuadPart);
            started_ = true;
        }
    }
    ~StreamingRecheckHoldTimer() noexcept { Stop(); }
    StreamingRecheckHoldTimer(const StreamingRecheckHoldTimer&) = delete;
    StreamingRecheckHoldTimer& operator=(const StreamingRecheckHoldTimer&) = delete;

    void Stop() noexcept
    {
        if (!stats_ || !started_) return;
        LARGE_INTEGER li{};
        if (::QueryPerformanceCounter(&li)) {
            const UINT64 endTicks = static_cast<UINT64>(li.QuadPart);
            if (endTicks >= startTicks_) stats_->Record(scanSection_, endTicks - startTicks_);
        }
        stats_ = nullptr;
    }

private:
    StreamingRecheckHoldStats* stats_ = nullptr;
    UINT64 startTicks_ = 0ull;
    bool scanSection_ = false;
    bool started_ = false;
};

} // namespace

void StreamingRecheckHoldStats::Record(bool scanSection, UINT64 ticks) noexcept
{
    const UINT64 freq = StreamingRecheckQpcFrequency();
    UINT64 us = 0ull;
    if (freq != 0ull) {
        us = (ticks / freq) * 1000000ull + (ticks % freq) * 1000000ull / freq;
    }
    const size_t bucket = StreamingRecheckHoldBucket(us);
    if (scanSection) {
        scanTotalTicks.fetch_add(ticks, std::memory_order_relaxed);
        scanSamples.fetch_add(1ull, std::memory_order_relaxed);
        StreamingRecheckFetchMaxUs(scanMaxUs, us);
        scanBuckets[bucket].fetch_add(1ull, std::memory_order_relaxed);
    } else {
        mutationTotalTicks.fetch_add(ticks, std::memory_order_relaxed);
        mutationSamples.fetch_add(1ull, std::memory_order_relaxed);
        StreamingRecheckFetchMaxUs(mutationMaxUs, us);
        mutationBuckets[bucket].fetch_add(1ull, std::memory_order_relaxed);
    }
}

UINT64 StreamingRecheckHoldStats::TotalTicks(bool scanSection) const noexcept
{
    return scanSection ? scanTotalTicks.load(std::memory_order_relaxed)
                       : mutationTotalTicks.load(std::memory_order_relaxed);
}

UINT64 StreamingRecheckHoldStats::Samples(bool scanSection) const noexcept
{
    return scanSection ? scanSamples.load(std::memory_order_relaxed)
                       : mutationSamples.load(std::memory_order_relaxed);
}

UINT64 StreamingRecheckHoldStats::MaxUs(bool scanSection) const noexcept
{
    return scanSection ? scanMaxUs.load(std::memory_order_relaxed)
                       : mutationMaxUs.load(std::memory_order_relaxed);
}

UINT64 StreamingRecheckHoldStats::PercentileUs(bool scanSection, UINT64 pct) const noexcept
{
    const UINT64 total = Samples(scanSection);
    if (total == 0ull) return 0ull;
    const UINT64 maxUs = MaxUs(scanSection);
    UINT64 target = (total * pct + 99ull) / 100ull;
    if (target == 0ull) target = 1ull;
    UINT64 running = 0ull;
    for (size_t i = 0u; i < kBucketCount; ++i) {
        running += scanSection ? scanBuckets[i].load(std::memory_order_relaxed)
                               : mutationBuckets[i].load(std::memory_order_relaxed);
        if (running >= target) return (std::min)(kStreamingRecheckHoldBucketUs[i], maxUs);
    }
    return maxUs;
}

StreamingRecheckRegistryStats StreamingRecheckRegistryCounters::Snapshot() const noexcept
{
    StreamingRecheckRegistryStats s{};
    s.collectCalls = collectCalls.load(std::memory_order_relaxed);
    s.scannedItems = scannedItems.load(std::memory_order_relaxed);
    s.matchedItems = matchedItems.load(std::memory_order_relaxed);
    s.zeroMatchCalls = zeroMatchCalls.load(std::memory_order_relaxed);
    s.emptyFastSkips = emptyFastSkips.load(std::memory_order_relaxed);
    s.abortedBatches = abortedBatches.load(std::memory_order_relaxed);
    s.resumeCalls = resumeCalls.load(std::memory_order_relaxed);
    s.resumeRepositions = resumeRepositions.load(std::memory_order_relaxed);
    const UINT64 freq = StreamingRecheckQpcFrequency();
    const auto ticksToMs = [freq](UINT64 ticks) noexcept -> double {
        return (freq > 0ull) ? static_cast<double>(ticks) * 1000.0 / static_cast<double>(freq) : 0.0;
    };
    s.scanHoldSamples = holdStats.Samples(true);
    s.scanHoldTotalMs = ticksToMs(holdStats.TotalTicks(true));
    s.scanHoldP50Us = holdStats.PercentileUs(true, 50ull);
    s.scanHoldP95Us = holdStats.PercentileUs(true, 95ull);
    s.scanHoldP99Us = holdStats.PercentileUs(true, 99ull);
    s.scanHoldMaxUs = holdStats.MaxUs(true);
    s.mutationHoldSamples = holdStats.Samples(false);
    s.mutationHoldTotalMs = ticksToMs(holdStats.TotalTicks(false));
    s.mutationHoldP50Us = holdStats.PercentileUs(false, 50ull);
    s.mutationHoldP95Us = holdStats.PercentileUs(false, 95ull);
    s.mutationHoldP99Us = holdStats.PercentileUs(false, 99ull);
    s.mutationHoldMaxUs = holdStats.MaxUs(false);
    return s;
}

UmaStreamingRecheckRegistry& UmaStreamingRecheckRegistry::Instance() noexcept
{
    static auto* s_instance = new UmaStreamingRecheckRegistry();
    return *s_instance;
}

auto UmaStreamingRecheckRegistry::FindBindingLocked(
    ID3D12Resource* resource, const UmaTextureLookupKey& key) noexcept -> ResourceIndex::iterator
{
    const auto [first, last] = indexByRes_.equal_range(resource);
    for (auto it = first; it != last; ++it) {
        if (entries_[it->second].lookupKey == key) return it;
    }
    return indexByRes_.end();
}

void UmaStreamingRecheckRegistry::SwapEntriesLocked(size_t first, size_t second) noexcept
{
    if (first == second) return;
    auto a = FindBindingLocked(entries_[first].resource, entries_[first].lookupKey);
    auto b = FindBindingLocked(entries_[second].resource, entries_[second].lookupKey);
    std::swap(entries_[first], entries_[second]);
    a->second = second;
    b->second = first;
}

void UmaStreamingRecheckRegistry::EraseEntryLocked(ResourceIndex::iterator found) noexcept
{
    if (found->second < transientCount_) SwapEntriesLocked(found->second, --transientCount_);
    SwapEntriesLocked(found->second, entries_.size() - 1u);
    indexByRes_.erase(found);
    entries_.pop_back();
}

void UmaStreamingRecheckRegistry::RegisterOrUpdate(const StreamingRecheckEntry& entry) noexcept
{
    if (!entry.owner || !entry.resource || entry.titleAddr == 0ull || entry.totalBytes == 0ull) return;
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, false);
    if (const auto it = FindBindingLocked(entry.resource, entry.lookupKey); it != indexByRes_.end()) {
        StreamingRecheckEntry& dst = entries_[it->second];
        dst.aliasAddr = entry.aliasAddr;
        dst.totalBytes = entry.totalBytes;
        dst.minResidentMip = (std::min)(dst.minResidentMip, entry.minResidentMip);
        dst.allocatedBaseMip = entry.allocatedBaseMip; dst.isBcCreateFmt = entry.isBcCreateFmt;
        dst.heldBytes = (std::max)(dst.heldBytes, entry.heldBytes);
        if (!entry.postUploadWatch) { dst.postUploadWatch = false; dst.recheckLooks = 0u; dst.nextRecheckFrame = 0ull; }
        if (entry.sharedWriteWatch && (!dst.sharedWriteWatch || dst.bindingToken != entry.bindingToken)) {
            dst.bindingToken = entry.bindingToken;
            dst.lastProbedXcrdapiEpoch = (std::min)(dst.lastProbedXcrdapiEpoch, entry.lastProbedXcrdapiEpoch);
            // A transient native watch may describe a different source.
            // Adopt only the mapping observed for this exact shared binding.
            dst.lastProbedXmemGen = entry.lastProbedXmemGen;
            if (!dst.sharedWriteWatch) {
                dst.sharedWriteWatch = true;
                SwapEntriesLocked(it->second, --transientCount_);
            }
        }
        return;
    }
    if (!entry.sharedWriteWatch && transientCount_ >= kMaxTrackedEntries) {
        const size_t victim = evictionCursor_++ % transientCount_;
        EraseEntryLocked(FindBindingLocked(entries_[victim].resource, entries_[victim].lookupKey));
    }
    try {
        const size_t idx = entries_.size();
        entries_.push_back(entry);
        indexByRes_.emplace(entry.resource, idx);
        if (!entry.sharedWriteWatch) SwapEntriesLocked(idx, transientCount_++);
    } catch (...) {
        if (entries_.size() > indexByRes_.size()) entries_.pop_back();
    }
}

void UmaStreamingRecheckRegistry::UpdateProbedState(
    const StreamingRecheckEntry& entry, uint64_t xcrdapiEpoch, UINT64 xmemGen, UINT64 tickMs,
    UINT8 noProgressProbes) noexcept
{
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, false);
    if (const auto it = FindBindingLocked(entry.resource, entry.lookupKey); it != indexByRes_.end()) {
        auto& e = entries_[it->second];
        if (e.bindingToken != entry.bindingToken || e.lastProbedTickMs > tickMs) return;
        e.lastProbedXcrdapiEpoch = xcrdapiEpoch; e.lastProbedXmemGen = xmemGen; e.lastProbedTickMs = tickMs;
        e.noProgressProbes = noProgressProbes;
    }
}

void UmaStreamingRecheckRegistry::AdvancePostUploadWatch(
    const StreamingRecheckEntry& entry, UINT8 nextLooks, UINT64 nextFrame,
    uint64_t xcrdapiEpoch, UINT64 xmemGen, UINT64 tickMs) noexcept
{
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, false);
    if (const auto it = FindBindingLocked(entry.resource, entry.lookupKey); it != indexByRes_.end()) {
        auto& e = entries_[it->second];
        if (e.bindingToken != entry.bindingToken || e.lastProbedTickMs > tickMs) return;
        e.postUploadWatch = true; e.recheckLooks = nextLooks; e.nextRecheckFrame = nextFrame;
        e.lastProbedXcrdapiEpoch = xcrdapiEpoch; e.lastProbedXmemGen = xmemGen; e.lastProbedTickMs = tickMs;
    }
}

void UmaStreamingRecheckRegistry::EnqueuePendingRebindVa(void* owner, UINT64 titleVa, UINT64 aliasVa) noexcept
{
    if (!owner || titleVa == 0ull) return;
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, false);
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
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, false);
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

void UmaStreamingRecheckRegistry::EraseByResource(
    ID3D12Resource* resource, const UmaTextureLookupKey* expectedKey, UINT64 bindingToken) noexcept
{
    if (!resource) return;
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, false);
    if (expectedKey) {
        const auto it = FindBindingLocked(resource, *expectedKey);
        if (it != indexByRes_.end() &&
            (bindingToken == UINT64_MAX || entries_[it->second].bindingToken == bindingToken)) EraseEntryLocked(it);
    } else {
        const auto [first, last] = indexByRes_.equal_range(resource);
        for (auto it = first; it != last;) EraseEntryLocked(it++);
    }
}

void UmaStreamingRecheckRegistry::EraseByOwner(void* owner) noexcept
{
    if (!owner) return;
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, false);
    for (size_t i = 0u; i < entries_.size();) {
        if (entries_[i].owner == owner) {
            EraseEntryLocked(FindBindingLocked(entries_[i].resource, entries_[i].lookupKey));
            continue;
        }
        ++i;
    }
    scan_.Forget(owner);
    std::erase_if(pendingRebindVas_, [owner](const PendingRebindVa& p) noexcept { return p.owner == owner; });
}

UINT64 UmaStreamingRecheckRegistry::CollectBatch(
    void* owner, size_t maxCount, std::vector<StreamingRecheckEntry>& out) noexcept
{
    counters_.collectCalls.fetch_add(1ull, std::memory_order_relaxed);
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, true);
    StreamingRecheckCollectOutcome outcome{};
    const UINT64 ticket = scan_.Collect(entries_, owner, maxCount, out, &outcome);
    counters_.scannedItems.fetch_add(outcome.scannedItems, std::memory_order_relaxed);
    counters_.matchedItems.fetch_add(outcome.matchedItems, std::memory_order_relaxed);
    if (outcome.emptyRegistry && owner && maxCount != 0u) {
        counters_.emptyFastSkips.fetch_add(1ull, std::memory_order_relaxed);
    } else if (outcome.aborted) {
        counters_.abortedBatches.fetch_add(1ull, std::memory_order_relaxed);
    } else if (owner && maxCount != 0u && outcome.matchedItems == 0ull) {
        counters_.zeroMatchCalls.fetch_add(1ull, std::memory_order_relaxed);
    }
    return ticket;
}

void UmaStreamingRecheckRegistry::ResumeBatch(
    void* owner, UINT64 ticket, std::span<const StreamingRecheckEntry> unvisited) noexcept
{
    counters_.resumeCalls.fetch_add(1ull, std::memory_order_relaxed);
    if (!unvisited.empty()) counters_.abortedBatches.fetch_add(1ull, std::memory_order_relaxed);
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, true);
    bool repositioned = false;
    scan_.Resume(owner, ticket, unvisited, entries_, indexByRes_, &repositioned);
    if (repositioned) counters_.resumeRepositions.fetch_add(1ull, std::memory_order_relaxed);
}

StreamingRecheckRegistryStats UmaStreamingRecheckRegistry::SnapshotStats() noexcept
{
    return counters_.Snapshot();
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
    maxContiguousFreeBytes.store(freeList.MaxContiguousFreeBytes(), std::memory_order_release);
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
    const auto finishReservation = [&]() noexcept {
        usedBytes.fetch_add(alignedSize, std::memory_order_relaxed);
        if (streamedAccount) streamedAccount->ReserveStreamedHeapSpan(alignedSize);
        UpdateMaxFreeBytesLocked();
        return true;
    };
    // Sizes arrive pre-aligned by the caller, so congruence is trivial (mod 1).
    // Recycled classification uses this heap's retained high-water mark; the
    // list flag is not used because the list resets its mark on whole-heap free.
    bool listIsRecycled = false;
    const UINT64 highWaterBefore = highWaterOffset;
    if (!freeList.AllocateBestFit(alignedSize, 1ull, 0ull, outOffset, listIsRecycled)) {
        UpdateMaxFreeBytesLocked();
        return false;
    }
    (void)listIsRecycled;
    outIsRecycled = outOffset < highWaterBefore;
    if (outOffset + alignedSize > highWaterOffset) highWaterOffset = outOffset + alignedSize;
    return finishReservation();
}

void PlacedPoolHeap::Free(UINT64 offset, UINT64 alignedSize) noexcept
{
    if (!alignedSize || offset >= capacity || alignedSize > capacity - offset) return;
    ExclusiveSrwLockGuard guard(lock);
    const bool spanRecorded = freeList.TryFree(offset, alignedSize);
    // Only release the byte accounting once the span is actually recorded as
    // reusable. If recording failed, keeping the bytes accounted as used
    // matches the (unavailable) free span; charging them as free would let
    // budget-derived free space include a hole the allocator cannot reuse.
    UINT64 prevUsed = spanRecorded ? usedBytes.load(std::memory_order_relaxed) : 0ull;
    while (prevUsed > 0ull) {
        const UINT64 nextUsed = (prevUsed >= alignedSize) ? (prevUsed - alignedSize) : 0ull;
        if (usedBytes.compare_exchange_weak(prevUsed, nextUsed, std::memory_order_relaxed, std::memory_order_relaxed)) {
            if (streamedAccount) streamedAccount->ReleaseStreamedHeapSpan(prevUsed - nextUsed);
            break;
        }
    }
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
    if (!entry) return false;
    auto& lastTrimMs = entry->lastPanicTrimMs;
    const UINT64 nowMs = (std::max)(1ull, ::GetTickCount64());
    UINT64 prevMs = lastTrimMs.load(std::memory_order_relaxed);
    while (nowMs >= prevMs && (prevMs == 0ull || nowMs - prevMs >= kUmaOomPanicTrimCooldownMs)) {
        if (lastTrimMs.compare_exchange_weak(prevMs, nowMs, std::memory_order_relaxed, std::memory_order_relaxed)) return true;
    }
    return false;
}

namespace {
// D3D12 permits 4 KiB placement only when the top mip fits in sixteen
// 4 KiB tiles. Round individual dimensions before counting. A thin BC
// texture can exceed this limit even with very few actual payload bytes.
constexpr bool FitsSmallTileCount(UINT64 width, UINT height, UINT depth,
                                  UINT bytes, bool bc, bool volume) noexcept
{
    if (!width || !height || !depth || !std::has_single_bit(bytes) || bytes>16) return false;
    const unsigned bits = 12u - static_cast<unsigned>(std::countr_zero(bytes));
    const unsigned zBits = volume ? bits/3 : 0;
    const unsigned yBits = (bits-zBits)/2;
    const unsigned xBits = bits-yBits-zBits;
    const UINT64 tilesX = ((width-1)>>(xBits+(bc ? 2 : 0)))+1;
    const UINT tilesY = ((height-1)>>(yBits+(bc ? 2 : 0)))+1;
    const UINT tilesZ = ((depth-1)>>zBits)+1;
    return tilesX<=16 && tilesY<=16 && tilesZ<=16 && tilesX*tilesY*tilesZ<=16;
}
static_assert(FitsSmallTileCount(4,1024,1,8,true,false));
static_assert(!FitsSmallTileCount(4,1025,1,8,true,false));
static_assert(FitsSmallTileCount(32,32,16,4,false,true));
static_assert(!FitsSmallTileCount(32,32,32,4,false,true));
} // namespace

bool PlacedUmaTextureHeapPool::IsEligibleForPlacedHeap(
    ID3D12Device* device, const D3D12_RESOURCE_DESC& nativeDesc, UINT64& outAlignedSize,
    const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo,
    UINT64* outPlacementAlignment, bool allowSmall4k) noexcept
{
    outAlignedSize = 0ull;
    if (outPlacementAlignment) *outPlacementAlignment = kPlacedUmaPoolAlignment;
    if (!device || !IsValidUmaTextureNativeDesc(nativeDesc)) return false;
    const auto info = precomputedAllocInfo ? *precomputedAllocInfo : device->GetResourceAllocationInfo(0u, 1u, &nativeDesc);
    if (!info.SizeInBytes || info.SizeInBytes == UINT64_MAX || info.SizeInBytes > kMaxPlacedUmaTextureBytes ||
        !info.Alignment || info.Alignment > kPlacedUmaPoolAlignment ||
        (info.Alignment & (info.Alignment - 1ull)) || (kPlacedUmaPoolAlignment % info.Alignment)) {
        return false;
    }
    const bool dimSupportsSmall4k =
        (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
         nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    if (allowSmall4k && dimSupportsSmall4k &&
        info.SizeInBytes <= kPlacedUmaSmallEligibleMaxDefaultBytes &&
        nativeDesc.Alignment == 0ull &&
        nativeDesc.SampleDesc.Count == 1u &&
        nativeDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
        (nativeDesc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) == 0u &&
        FitsSmallTileCount(nativeDesc.Width, nativeDesc.Height, nativeDesc.DepthOrArraySize,
                           TextureFormatBlockBytes(nativeDesc.Format), IsBlockCompressedFormat(nativeDesc.Format),
                           nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
        D3D12_RESOURCE_DESC smallDesc = nativeDesc;
        smallDesc.Alignment = kPlacedUmaSmallPoolAlignment;
        const auto smallInfo = device->GetResourceAllocationInfo(0u, 1u, &smallDesc);
        if (smallInfo.SizeInBytes > 0ull &&
            smallInfo.SizeInBytes != UINT64_MAX &&
            smallInfo.Alignment == kPlacedUmaSmallPoolAlignment &&
            smallInfo.SizeInBytes < info.SizeInBytes) {
            const UINT64 smallAligned =
                (smallInfo.SizeInBytes + kPlacedUmaSmallPoolAlignment - 1ull) &
                ~(kPlacedUmaSmallPoolAlignment - 1ull);
            if (smallAligned >= smallInfo.SizeInBytes &&
                smallAligned > 0ull &&
                smallAligned <= kPlacedUmaSmallPoolHeapBytes) {
                outAlignedSize = smallAligned;
                if (outPlacementAlignment) *outPlacementAlignment = kPlacedUmaSmallPoolAlignment;
                return true;
            }
        }
    }
    const UINT64 aligned = (info.SizeInBytes + kPlacedUmaPoolAlignment - 1ull) & ~(kPlacedUmaPoolAlignment - 1ull);
    if (aligned < info.SizeInBytes || !aligned || aligned > kMaxPlacedUmaTextureBytes || aligned > kPlacedUmaPoolHeapBytes) return false;
    outAlignedSize = aligned;
    if (outPlacementAlignment) *outPlacementAlignment = kPlacedUmaPoolAlignment;
    return true;
}

HRESULT PlacedUmaTextureHeapPool::TryCreatePlacedTexture(
    ID3D12Device* device, const D3D12_RESOURCE_DESC& nativeDesc, Microsoft::WRL::ComPtr<ID3D12Resource>& outCreated,
    const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo, bool* outNeedsZeroClear,
    UINT64* outPlacedBytes) noexcept
{
    outCreated.Reset();
    if (outNeedsZeroClear) *outNeedsZeroClear = false;
    if (outPlacedBytes) *outPlacedBytes = 0ull;
    if (IsDeviceRemoved(device)) return DXGI_ERROR_DEVICE_REMOVED;
    std::shared_ptr<DevicePoolEntry> deviceEntry = FindDeviceEntry(device);
    if (deviceEntry && deviceEntry->IsFormatRejected(nativeDesc.Format)) return S_FALSE;

    const auto ensureDev = [&]() noexcept -> DevicePoolEntry* {
        if (!deviceEntry) deviceEntry = GetOrCreateDeviceEntry(device);
        return deviceEntry.get();
    };

    for (int attemptMode = 0; attemptMode < 2; ++attemptMode) {
        const bool allowSmall4k = (attemptMode == 0) &&
            !(deviceEntry && deviceEntry->small4kRejected.load(std::memory_order_acquire));
        UINT64 alignedSize = 0ull;
        UINT64 placementAlign = kPlacedUmaPoolAlignment;
        if (!IsEligibleForPlacedHeap(device, nativeDesc, alignedSize, precomputedAllocInfo, &placementAlign, allowSmall4k)) {
            return S_FALSE;
        }
        const bool useSmall4k = (placementAlign == kPlacedUmaSmallPoolAlignment);
        const PoolKind poolKind = useSmall4k ? PoolKind::Small4K : PoolKind::Std64K;
        const UINT64 heapBytes = useSmall4k ? kPlacedUmaSmallPoolHeapBytes : kPlacedUmaPoolHeapBytes;
        const size_t poolIndex = static_cast<size_t>(poolKind);

        constexpr size_t kInlineCap = 64u;
        using InlineCandidate = PlacedHeapRankCandidate<PlacedPoolHeap>;
        std::array<InlineCandidate, kInlineCap> inlineCands;
        size_t inlineCount = 0u;
        std::vector<std::shared_ptr<PlacedPoolHeap>> overflowCands;
        bool needsPrune = false;
        if (deviceEntry) {
            SharedSrwLockGuard lock(lock_);
            for (const auto& w : deviceEntry->pools[poolIndex]) {
                if (auto locked = w.lock(); locked && locked->device == device && locked->heap) {
                    if (!locked->CanPossiblyFit(alignedSize)) continue;
                    if (inlineCount < kInlineCap) inlineCands[inlineCount++].heap = std::move(locked);
                    else { try { overflowCands.push_back(std::move(locked)); } catch (...) {} }
                } else {
                    needsPrune = true;
                }
            }
        }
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

        // Rank by one occupancy sample per heap. Allocations and lease releases can
        // change live counts while sorting; only the locked allocation below decides fit.
        if (inlineCount > 1u) {
            for (size_t i = 0u; i < inlineCount; ++i) inlineCands[i].SampleOccupancy();
            std::sort(inlineCands.begin(), inlineCands.begin() + static_cast<std::ptrdiff_t>(inlineCount),
                InlineCandidate::MoreOccupied);
        }
        std::shared_ptr<PlacedPoolHeap> chosenHeap;
        UINT64 chosenOffset = 0ull;
        bool isRecycled = true;
        if (inlineCount > 0u) {
            for (int pass = (inlineCount > 1u ? 0 : 1); pass < 2 && !chosenHeap; ++pass) {
                for (size_t k = 0u; k < inlineCount; ++k) {
                    auto& cand = inlineCands[k].heap;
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
        for (size_t i = 0u; i < inlineCount; ++i) inlineCands[i].heap.reset();
        overflowCands.clear();

        bool createdNewHeap = false;
        if (!chosenHeap) {
            const UINT64 nowMs = ::GetTickCount64();
            if (deviceEntry) {
                const UINT64 until = deviceEntry->heapCreateOomCooldownUntilMs.load(std::memory_order_acquire);
                if (until != 0ull && nowMs < until) return S_FALSE;
            }
            const D3D12_HEAP_DESC hd{heapBytes,
                {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u},
                kPlacedUmaPoolAlignment, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
            Microsoft::WRL::ComPtr<ID3D12Heap> newHeap;
            const HRESULT heapHr = device->CreateHeap(&hd, IID_PPV_ARGS(newHeap.GetAddressOf()));
            if (FAILED(heapHr) || !newHeap) {
                if (d3d12_internal::queue_state_detail::IsDeviceRemovedHResult(heapHr)) MarkDeviceRemoved(device);
                else if (heapHr == E_OUTOFMEMORY) {
                    if (auto* e = ensureDev()) e->heapCreateOomCooldownUntilMs.store(nowMs + kPlacedHeapOomCooldownMs, std::memory_order_release);
                }
                return FAILED(heapHr) ? heapHr : E_FAIL;
            }
            try { chosenHeap = std::make_shared<PlacedPoolHeap>(); } catch (...) { return E_OUTOFMEMORY; }
            if (const auto budget = PhysicalMemoryAccount::GetPrimaryAccount();
                budget && SUCCEEDED(budget->TagStreamedSubHeap(newHeap.Get(), heapBytes))) {
                chosenHeap->streamedAccount = budget;
            }
            chosenHeap->device = device;
            chosenHeap->heap = std::move(newHeap);
            chosenHeap->capacity = heapBytes;
            chosenHeap->freeList.Reset(heapBytes);
            chosenHeap->maxContiguousFreeBytes.store(heapBytes, std::memory_order_relaxed);
            if (!chosenHeap->Allocate(alignedSize, chosenOffset, isRecycled)) return E_OUTOFMEMORY;
            if (auto* e = ensureDev()) {
                ExclusiveSrwLockGuard lock(lock_);
                try { e->pools[poolIndex].push_back(chosenHeap); } catch (...) {}
                if (!e->warmSpares[poolIndex]) {
                    e->warmSpares[poolIndex] = chosenHeap;
                }
            }
            createdNewHeap = true;
        }

        if (chosenOffset > chosenHeap->capacity || alignedSize > chosenHeap->capacity - chosenOffset ||
            (chosenOffset & (placementAlign - 1ull))) {
            chosenHeap->Free(chosenOffset, alignedSize);
            return S_FALSE;
        }
        D3D12_RESOURCE_DESC placedDesc = nativeDesc;
        placedDesc.Alignment = useSmall4k ? kPlacedUmaSmallPoolAlignment : 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT resHr = device->CreatePlacedResource(
            chosenHeap->heap.Get(), chosenOffset, &placedDesc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(resHr) || !created) {
            chosenHeap->Free(chosenOffset, alignedSize);
            if (d3d12_internal::queue_state_detail::IsDeviceRemovedHResult(resHr)) MarkDeviceRemoved(device);
            else if (resHr == E_INVALIDARG && useSmall4k) {
                if (auto* e = ensureDev()) e->small4kRejected.store(true, std::memory_order_release);
                continue;
            } else if (resHr == E_INVALIDARG) {
                if (auto* e = ensureDev()) e->MarkFormatRejected(nativeDesc.Format);
            } else if (resHr == E_OUTOFMEMORY) {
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
        if (outPlacedBytes) *outPlacedBytes = alignedSize;
        // Placed-pool fill counters for the periodic telemetry report.
        placements_.fetch_add(1ull, std::memory_order_relaxed);
        if (createdNewHeap) {
            newHeaps_.fetch_add(1ull, std::memory_order_relaxed);
        }
        return S_OK;
    }
    return S_FALSE;
}

void PlacedUmaTextureHeapPool::PruneExpired(ID3D12Device* device) noexcept
{
    if (!device) return;
    std::array<std::shared_ptr<PlacedPoolHeap>, static_cast<size_t>(PoolKind::Count)> droppedSpares{};
    {
        ExclusiveSrwLockGuard lock(lock_);
        auto it = devices_.find(device);
        if (it == devices_.end() || !it->second) return;
        bool pruned = false;
        bool allEmpty = true;
        for (size_t p = 0u; p < static_cast<size_t>(PoolKind::Count); ++p) {
            auto& wl = it->second->pools[p];
            const size_t before = wl.size();
            std::erase_if(wl, [](const std::weak_ptr<PlacedPoolHeap>& w) noexcept { return w.expired(); });
            pruned |= (wl.size() != before);
            // Release warm spare when another non-empty heap already exists or when the spare itself is empty
            // and excess empty heaps exist, keeping at most 1 spare per pool.
            if (it->second->warmSpares[p] &&
                it->second->warmSpares[p]->usedBytes.load(std::memory_order_acquire) == 0ull) {
                size_t emptyCount = 0u;
                for (const auto& w : wl) {
                    if (const auto h = w.lock(); h && h->usedBytes.load(std::memory_order_acquire) == 0ull) {
                        ++emptyCount;
                    }
                }
                if (physical_budget::ShouldReleaseEmptySubHeap(emptyCount)) {
                    droppedSpares[p] = std::move(it->second->warmSpares[p]);
                    pruned = true;
                }
            }
            if (!wl.empty()) allEmpty = false;
        }
        if (pruned) {
            it->second->heapCreateOomCooldownUntilMs.store(0ull, std::memory_order_release);
            it->second->l1CommittedOomCooldownUntilMs.store(0ull, std::memory_order_release);
        }
        const UINT64 nowMs = ::GetTickCount64();
        const bool cool = it->second->heapCreateOomCooldownUntilMs.load(std::memory_order_relaxed) > nowMs ||
                          it->second->l1CommittedOomCooldownUntilMs.load(std::memory_order_relaxed) > nowMs;
        if (allEmpty && !cool) devices_.erase(it);
    }
    for (auto& sp : droppedSpares) sp.reset();
}

void PlacedUmaTextureHeapPool::TrimEmptySpares(ID3D12Device* device) noexcept
{
    if (!device) return;
    std::array<std::shared_ptr<PlacedPoolHeap>, static_cast<size_t>(PoolKind::Count)> droppedSpares{};
    {
        ExclusiveSrwLockGuard lock(lock_);
        const auto it = devices_.find(device);
        if (it == devices_.end() || !it->second) return;
        for (size_t p = 0u; p < static_cast<size_t>(PoolKind::Count); ++p) {
            if (it->second->warmSpares[p] &&
                it->second->warmSpares[p]->usedBytes.load(std::memory_order_acquire) == 0ull) {
                droppedSpares[p] = std::move(it->second->warmSpares[p]);
            }
        }
    }
    for (auto& sp : droppedSpares) sp.reset();
    PruneExpired(device);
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
}

PlacedUmaTextureHeapPool::ActiveHeapCapacity PlacedUmaTextureHeapPool::SnapshotActiveHeapCapacity() noexcept
{
    const auto capacityOf = [](const HeapList& heaps) noexcept {
        UINT64 bytes = 0ull;
        for (const auto& w : heaps) {
            if (const auto h = w.lock()) bytes += h->capacity;
        }
        return bytes;
    };

    SharedSrwLockGuard lock(lock_);
    ActiveHeapCapacity snapshot{};
    for (const auto& entry : devices_) {
        if (!entry.second) continue;
        const auto& pools = entry.second->pools;
        snapshot.small4kBytes += capacityOf(pools[static_cast<size_t>(PoolKind::Small4K)]);
        snapshot.standard64kBytes += capacityOf(pools[static_cast<size_t>(PoolKind::Std64K)]);
    }
    return snapshot;
}

UINT64 PlacedUmaTextureHeapPool::LiveHeapFreeBytesFor(
    ID3D12Device* device,
    const std::shared_ptr<PhysicalMemoryAccount>& account) noexcept
{
    SharedSrwLockGuard lock(lock_);
    UINT64 freeBytes = 0ull;
    for (const auto& entry : devices_) {
        if (!entry.second) continue;
        if (device && entry.first != device) continue;
        for (const auto& pool : entry.second->pools) {
            for (const auto& w : pool) {
                if (const auto h = w.lock()) {
                    if (account && h->streamedAccount != account) continue;
                    const UINT64 used = h->usedBytes.load(std::memory_order_relaxed);
                    if (h->capacity > used) freeBytes += (h->capacity - used);
                }
            }
        }
    }
    return freeBytes;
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
    namespace uma_internal = pc_compat::d3d12_internal::cmdlist3d::uma_internal;
    {
        const UINT64 slabStart = uma_internal::UmaMaintQpcNow();
        FlushUmaBufferSlabPoolDetachedForOwner(owner, curXmemGen);
        uma_internal::UmaMaintStepSlab(slabStart);
    }
    if (const RecheckFn fn = registry_.Find(owner)) {
        const UINT64 recheckStart = uma_internal::UmaMaintQpcNow();
        fn(owner, curFrameIndex, curXmemGen, nowMs, outRebindTitleVas, outTelemetry);
        uma_internal::UmaMaintStepRecheckOrd(recheckStart);
    }
    {
        const UINT64 placedStart = uma_internal::UmaMaintQpcNow();
        PlacedUmaTextureRecheckRegistry::Instance().RunForOwner(
            owner, curFrameIndex, curXmemGen, nowMs, outTelemetry);
        uma_internal::UmaMaintStepRecheckPlaced(placedStart);
    }
}

HRESULT UploadPlacedTextureMipRangeNow(
    ScarlettUmaUploader& uploader,
    ID3D12Resource& dstTex,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const ScarlettTextureLayout& layout,
    UINT64 srcBaseVa,
    UINT startMip,
    UINT endMipExclusive,
    bool skipIfAllZero) noexcept
{
    const UINT mipLevels = layout.mipLevels;
    const UINT slices = layout.volume ? 1u : layout.slices;
    if (srcBaseVa == 0ull || mipLevels == 0u || slices == 0u ||
        startMip >= endMipExclusive || endMipExclusive > mipLevels) {
        return E_INVALIDARG;
    }
    const void* srcPtr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa));
    if (startMip == 0u && endMipExclusive == mipLevels) {
        return uploader.UploadTextureNow(
            dstTex, scarlettDesc, srcPtr, D3D12_RESOURCE_STATE_COMMON,
            skipIfAllZero, &layout, 0u, UINT_MAX);
    }
    const UINT mipCount = endMipExclusive - startMip;
    bool anyUploaded = false;
    for (UINT s = 0u; s < slices; ++s) {
        const HRESULT hr = uploader.UploadTextureNow(
            dstTex, scarlettDesc, srcPtr, D3D12_RESOURCE_STATE_COMMON,
            skipIfAllZero, &layout, s * mipLevels + startMip, mipCount);
        if (FAILED(hr)) return hr;
        if (hr == S_OK) anyUploaded = true;
    }
    return anyUploaded ? S_OK : S_FALSE;
}

namespace {

enum class SparseUploadContent : uint8_t { Unreadable, Zero, NonZero };
enum class SparseUploadPublication : uint8_t { None, NonZero, Zero };

struct SparseUploadProbe {
    SparseUploadContent content = SparseUploadContent::Unreadable;
    bool exact = false;
};

SparseUploadProbe ProbeReadableSparseSpan(UINT64 va, size_t bytes) noexcept
{
    if (!va || !bytes) return {};
    __try {
        const auto* p = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(va));
        const bool nonZero = uma_upload_detail::StreamFindFirstNonZeroUmaUnchecked(p, bytes) < bytes;
        return {nonZero ? SparseUploadContent::NonZero : SparseUploadContent::Zero, true};
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return {};
    }
}

bool SameSparseSourceLayout(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) noexcept
{
    return a.Dimension == b.Dimension && a.Alignment == b.Alignment && a.Width == b.Width &&
        a.Height == b.Height && a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels &&
        a.Format == b.Format && a.SampleDesc.Count == b.SampleDesc.Count &&
        a.SampleDesc.Quality == b.SampleDesc.Quality && a.Layout == b.Layout && a.Flags == b.Flags;
}

// The native resource owns its publication state. No pointer-keyed entry can survive native
// destruction; a different source VA/PFN/epoch/layout also starts with no published slices.
struct SparseUmaUploadHistory final : pool_core::RefCountedIUnknownBase<SparseUmaUploadHistory> {
    std::mutex mutex;
    UINT64 sourceVa = 0ull;
    mapped_identity::DirectPhysicalSpan source{};
    D3D12_RESOURCE_DESC desc{};
    uint64_t gpuWriteEpoch = 0ull;
    std::vector<SparseUploadPublication> subresources;
};

Microsoft::WRL::ComPtr<SparseUmaUploadHistory> GetSparseUmaUploadHistory(ID3D12Resource& tex) noexcept
{
    static constexpr GUID kGuid{0x61929c2bu, 0xc754u, 0x4e9bu,
        {0x88u, 0x1eu, 0xbau, 0x5cu, 0x90u, 0xf1u, 0x93u, 0x59u}};
    const auto find = [&]() noexcept {
        Microsoft::WRL::ComPtr<IUnknown> data;
        UINT size = sizeof(IUnknown*);
        Microsoft::WRL::ComPtr<SparseUmaUploadHistory> result;
        if (SUCCEEDED(tex.GetPrivateData(kGuid, &size, data.GetAddressOf())) &&
            size == sizeof(IUnknown*) && data) {
            result.Attach(static_cast<SparseUmaUploadHistory*>(data.Detach()));
        }
        return result;
    };
    if (auto result = find()) return result;
    static std::mutex createMutex;
    std::lock_guard lock(createMutex);
    auto result = find();
    if (!result) {
        result.Attach(new (std::nothrow) SparseUmaUploadHistory());
        if (result && FAILED(tex.SetPrivateDataInterface(kGuid, result.Get()))) result.Reset();
    }
    return result;
}

struct SparseZeroAdmission {
    ID3D12Resource* texture = nullptr;
    UINT64 titleVa = 0ull;
    UINT64 sourceVa = 0ull;
    mapped_identity::DirectPhysicalSpan source{};
    uint64_t gpuWriteEpoch = 0ull;

    static bool IsCurrent(const void* context) noexcept
    {
        const auto& state = *static_cast<const SparseZeroAdmission*>(context);
        const auto ownership = GpuWrittenResourceTracker::Instance().QueryOwnership(state.texture);
        if (ownership.ownership != GpuWrittenResourceTracker::ResourceOwnership::CpuOwned ||
            ownership.writeEpoch != state.gpuWriteEpoch ||
            TextureContentStore::Instance().IsResourceShared(state.texture)) return false;
        UINT64 before = 0ull, after = 0ull, pfn = 0ull;
        return mapped_identity::TryGetStableMappingGeneration(before) &&
            before == state.source.mappingGeneration &&
            mapped_identity::Query(state.titleVa, state.sourceVa, static_cast<SIZE_T>(state.source.bytes), pfn) == 1 &&
            pfn == state.source.firstPfn &&
            mapped_identity::TryGetStableMappingGeneration(after) && after == before;
    }
};

} // namespace

HRESULT UploadNonZeroSubresourcesOnly(
    ScarlettUmaUploader& uploader,
    ID3D12Resource& dstTex,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const ScarlettTextureLayout& layout,
    UINT64 srcBaseVa,
    UINT startMip,
    UINT endMipExclusive,
    UINT& outMinUploadedMip,
    bool& outUploadedAny,
    UINT64 refreshTitleVa) noexcept
{
    const UINT mipLevels = layout.mipLevels;
    const UINT slices = layout.volume ? 1u : layout.slices;
    if (srcBaseVa == 0ull || mipLevels == 0u || mipLevels > XG_MAX_MIPS || slices == 0u ||
        startMip >= endMipExclusive || endMipExclusive > mipLevels) {
        return E_INVALIDARG;
    }
    static_assert(XG_MAX_MIPS <= 32u);
    const void* srcPtr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa));
    const bool packedShared2DTail =
        !layout.volume && (layout.pattern2d != nullptr || layout.xorEquation != nullptr);

    // Untracked, fragmented or remapped CPU storage still follows the original neutral
    // policy. A dirty notification alone does not prove what happened to any one mip.
    const auto physical = !layout.volume && (mipLevels > 1u || slices > 1u)
        ? mapped_identity::QueryDirectPhysicalSpan(srcBaseVa, layout.totalSizeBytes)
        : mapped_identity::DirectPhysicalSpan{};
    SparseZeroAdmission zeroAdmission{&dstTex, refreshTitleVa, srcBaseVa, physical, 0ull};
    Microsoft::WRL::ComPtr<SparseUmaUploadHistory> history;
    std::unique_lock<std::mutex> historyLock;
    bool track = false;
    if (physical.Valid()) {
        const auto ownership = GpuWrittenResourceTracker::Instance().QueryOwnership(&dstTex);
        if (ownership.ownership == GpuWrittenResourceTracker::ResourceOwnership::CpuOwned &&
            !TextureContentStore::Instance().IsResourceShared(&dstTex)) {
            zeroAdmission.gpuWriteEpoch = ownership.writeEpoch;
            history = GetSparseUmaUploadHistory(dstTex);
        }
    }
    if (history) {
        historyLock = std::unique_lock(history->mutex);
        const size_t count = size_t(slices) * mipLevels;
        track = (history->sourceVa == srcBaseVa && history->source.SameObservation(physical) &&
                 history->gpuWriteEpoch == zeroAdmission.gpuWriteEpoch &&
                 SameSparseSourceLayout(history->desc, scarlettDesc) && history->subresources.size() == count);
        if (!track) {
            history->source = {};
            try {
                history->subresources.assign(count, SparseUploadPublication::None);
                history->sourceVa = srcBaseVa;
                history->source = physical;
                history->desc = scarlettDesc;
                history->gpuWriteEpoch = zeroAdmission.gpuWriteEpoch;
                track = true;
            } catch (...) {
                // Memory pressure must not fall back to uploading unproven zeros.
            }
        }
    }
    const auto probeMip = [&](UINT s, UINT m) noexcept -> SparseUploadProbe {
        if (packedShared2DTail && m >= layout.firstTailMip) {
            bool exact = false;
            const bool nonZero = ScanPackedTailMipHasNonZeroBytesSeh(layout, s, m, srcBaseVa, &exact);
            return {nonZero ? SparseUploadContent::NonZero :
                (exact ? SparseUploadContent::Zero : SparseUploadContent::Unreadable), exact};
        }
        const auto& mip = layout.mips[m];
        const size_t sliceOff = static_cast<size_t>(s) * layout.arrayStrideBytes;
        const size_t subBytes = layout.SubresourceBytes(mip);
        if (subBytes == 0u || mip.offsetBytes > layout.totalSizeBytes ||
            sliceOff > layout.totalSizeBytes - mip.offsetBytes) {
            return {};
        }
        const size_t subOff = sliceOff + mip.offsetBytes;
        const size_t subLen = (std::min)(subBytes, layout.totalSizeBytes - subOff);
        if (static_cast<UINT64>(subOff) > UINT64_MAX - srcBaseVa) return {};
        const UINT64 subVa = srcBaseVa + static_cast<UINT64>(subOff);
        const auto probe = QueryUmaRangeStateFastCached(subVa, subLen);
        if (!probe.readable) return {};
        const UINT64 readVa = (probe.cpuVa != 0ull) ? probe.cpuVa : subVa;
        auto result = ProbeReadableSparseSpan(readVa, subLen);
        result.exact = result.exact && subLen == subBytes && readVa == subVa;
        return result;
    };

    bool anyUploaded = false;
    UINT minMip = UINT_MAX;
    for (UINT s = 0u; s < slices; ++s) {
        const UINT firstSub = s * mipLevels;
        UINT m = startMip;
        while (m < endMipExclusive) {
            const auto current = probeMip(s, m);
            if (current.content != SparseUploadContent::NonZero) {
                if (refreshTitleVa && track && current.content == SparseUploadContent::Zero && current.exact &&
                    history->subresources[firstSub + m] == SparseUploadPublication::NonZero) {
                    const ScarlettUmaUploader::VerifiedZeroTextureUpload gate{
                        &SparseZeroAdmission::IsCurrent, &zeroAdmission};
                    const HRESULT zeroHr = uploader.UploadTextureNow(
                        dstTex, scarlettDesc, srcPtr, D3D12_RESOURCE_STATE_COMMON,
                        /*skipIfAllZero=*/false, &layout, firstSub + m, 1u, &gate);
                    if (FAILED(zeroHr)) return zeroHr; // Never publish a digest for a rejected refresh.
                    if (zeroHr == S_OK) {
                        history->subresources[firstSub + m] = SparseUploadPublication::Zero;
                        anyUploaded = true;
                        if (m < minMip) minMip = m;
                    }
                }
                ++m;
                continue;
            }
            const UINT runStart = m;
            UINT exactMask = current.exact ? 1u << m : 0u;
            ++m;
            while (m < endMipExclusive) {
                const auto next = probeMip(s, m);
                if (next.content != SparseUploadContent::NonZero) break;
                if (next.exact) exactMask |= 1u << m;
                ++m;
            }
            const auto noteNonZero = [&](UINT mip) noexcept {
                if (track && (exactMask & (1u << mip))) {
                    UINT64 gen = 0ull;
                    if (mapped_identity::TryGetStableMappingGeneration(gen) && gen == physical.mappingGeneration) {
                        history->subresources[firstSub + mip] = SparseUploadPublication::NonZero;
                    }
                }
            };
            const UINT runCount = m - runStart;
            const HRESULT hr = uploader.UploadTextureNow(
                dstTex, scarlettDesc, srcPtr, D3D12_RESOURCE_STATE_COMMON,
                /*skipIfAllZero=*/false, &layout, firstSub + runStart, runCount);
            if (hr == S_OK) {
                for (UINT uploaded = runStart; uploaded < m; ++uploaded) noteNonZero(uploaded);
                anyUploaded = true;
                if (runStart < minMip) minMip = runStart;
            } else if (hr == HRESULT_FROM_WIN32(ERROR_NOACCESS) && runCount > 1u) {
                // Concurrent unmap mid-run: fall back per-mip so readable siblings still upload.
                for (UINT subMip = runStart; subMip < runStart + runCount; ++subMip) {
                    const HRESULT subHr = uploader.UploadTextureNow(
                        dstTex, scarlettDesc, srcPtr, D3D12_RESOURCE_STATE_COMMON,
                        /*skipIfAllZero=*/true, &layout, firstSub + subMip, 1u);
                    if (subHr == S_OK) {
                        noteNonZero(subMip);
                        anyUploaded = true;
                        if (subMip < minMip) minMip = subMip;
                    } else if (subHr == S_FALSE || subHr == HRESULT_FROM_WIN32(ERROR_NOACCESS)) {
                        continue;
                    } else if (FAILED(subHr)) {
                        return subHr;
                    }
                }
            } else if (hr == S_FALSE || hr == HRESULT_FROM_WIN32(ERROR_NOACCESS)) {
                continue;
            } else if (FAILED(hr)) {
                return hr;
            }
        }
    }
    if (anyUploaded) {
        outUploadedAny = true;
        if (minMip < outMinUploadedMip) outMinUploadedMip = minMip;
        return S_OK;
    }
    return S_FALSE;
}

PlacedUmaTextureRecheckRegistry& PlacedUmaTextureRecheckRegistry::Instance() noexcept
{
    static auto* s_instance = new PlacedUmaTextureRecheckRegistry();
    return *s_instance;
}

void PlacedUmaTextureRecheckRegistry::RegisterOrUpdate(const PlacedUmaTextureRecheckEntry& entry) noexcept
{
    if (!entry.owner || !entry.resource || entry.titleAddr == 0ull || entry.totalBytes == 0ull) return;
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, false);
    if (const auto it = indexByRes_.find(entry.resource); it != indexByRes_.end()) {
        entries_[it->second] = entry;
        return;
    }
    if (entries_.size() >= kMaxTrackedEntries) {
        const size_t replaceIdx = evictionCursor_ % entries_.size();
        evictionCursor_ = (replaceIdx + 1u) % entries_.size();
        indexByRes_.erase(entries_[replaceIdx].resource);
        entries_[replaceIdx] = entry;
        try {
            indexByRes_[entry.resource] = replaceIdx;
        } catch (...) {
            entries_[replaceIdx] = entries_.back();
            if (replaceIdx < entries_.size() - 1u) indexByRes_[entries_[replaceIdx].resource] = replaceIdx;
            entries_.pop_back();
            count_.store(entries_.size(), std::memory_order_release);
        }
        return;
    }
    try {
        const size_t idx = entries_.size();
        entries_.push_back(entry);
        indexByRes_.emplace(entry.resource, idx);
        count_.store(entries_.size(), std::memory_order_release);
    } catch (...) {
        if (entries_.size() > indexByRes_.size()) entries_.pop_back();
        count_.store(entries_.size(), std::memory_order_release);
    }
}

void PlacedUmaTextureRecheckRegistry::UpdateState(
    ID3D12Resource* resource, UINT uploadedMinMip, bool uploaded,
    UINT8 postUploadLooks, UINT64 nextWatchFrame,
    uint64_t xcrdapiEpoch, UINT64 xmemGen, UINT64 tickMs, UINT8 noProgressProbes) noexcept
{
    if (!resource) return;
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, false);
    if (const auto it = indexByRes_.find(resource); it != indexByRes_.end()) {
        auto& e = entries_[it->second];
        if (e.lastProbedTickMs > tickMs) return;
        e.uploadedMinMip = uploadedMinMip;
        e.uploaded = uploaded;
        e.postUploadLooks = postUploadLooks;
        e.nextWatchFrame = nextWatchFrame;
        e.lastProbedXcrdapiEpoch = xcrdapiEpoch;
        e.lastProbedXmemGen = xmemGen;
        e.lastProbedTickMs = tickMs;
        e.noProgressProbes = noProgressProbes;
    }
}

void PlacedUmaTextureRecheckRegistry::EraseByResource(ID3D12Resource* resource) noexcept
{
    if (!resource || count_.load(std::memory_order_acquire) == 0u) return;
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, false);
    const auto it = indexByRes_.find(resource);
    if (it == indexByRes_.end()) return;
    const size_t idx = it->second;
    indexByRes_.erase(it);
    const size_t lastIdx = entries_.size() - 1u;
    if (idx != lastIdx) {
        entries_[idx] = std::move(entries_[lastIdx]);
        indexByRes_[entries_[idx].resource] = idx;
    }
    entries_.pop_back();
    count_.store(entries_.size(), std::memory_order_release);
}

void PlacedUmaTextureRecheckRegistry::EraseByOwner(void* owner) noexcept
{
    if (!owner) return;
    ExclusiveSrwLockGuard guard(lock_);
    StreamingRecheckHoldTimer holdTimer(counters_.holdStats, false);
    for (size_t i = 0u; i < entries_.size();) {
        if (entries_[i].owner == owner) {
            indexByRes_.erase(entries_[i].resource);
            const size_t lastIdx = entries_.size() - 1u;
            if (i != lastIdx) {
                entries_[i] = std::move(entries_[lastIdx]);
                indexByRes_[entries_[i].resource] = i;
            }
            entries_.pop_back();
            continue;
        }
        ++i;
    }
    scan_.Forget(owner);
    count_.store(entries_.size(), std::memory_order_release);
}

void PlacedUmaTextureRecheckRegistry::RunForOwner(
    void* owner, UINT64 curFrameIndex, UINT64 curXmemGen, UINT64 nowMs,
    StreamingRecheckTelemetry& outTelemetry) noexcept
{
    if (!owner) return;
    if (count_.load(std::memory_order_acquire) == 0u) {
        counters_.emptyFastSkips.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }
    constexpr size_t batchLimit = 512u;
    constexpr size_t maxUploadsPerRun = 96u;
    constexpr UINT64 budgetMsPerRun = 8ull;

    std::vector<PlacedUmaTextureRecheckEntry> batch;
    UINT64 batchTicket = 0ull;
    {
        counters_.collectCalls.fetch_add(1ull, std::memory_order_relaxed);
        ExclusiveSrwLockGuard guard(lock_);
        StreamingRecheckHoldTimer holdTimer(counters_.holdStats, true);
        StreamingRecheckCollectOutcome outcome{};
        batchTicket = scan_.Collect(entries_, owner, batchLimit, batch, &outcome);
        counters_.scannedItems.fetch_add(outcome.scannedItems, std::memory_order_relaxed);
        counters_.matchedItems.fetch_add(outcome.matchedItems, std::memory_order_relaxed);
        if (outcome.emptyRegistry) {
            counters_.emptyFastSkips.fetch_add(1ull, std::memory_order_relaxed);
        } else if (outcome.aborted) {
            counters_.abortedBatches.fetch_add(1ull, std::memory_order_relaxed);
        } else if (outcome.matchedItems == 0ull) {
            counters_.zeroMatchCalls.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    if (batch.empty()) return;

    auto& xcrdapiTracker = XcrdapiDirtyRangeTracker::Instance();
    xcrdapiTracker.DrainThrottled();
    const uint64_t curXcrdapiEpoch = xcrdapiTracker.CurrentEpoch();
    const UINT64 effectiveXmemGen = (curXmemGen != 0ull) ? curXmemGen : QueryXMemMappingGenerationSrv();
    const UINT64 effectiveFrame = (curFrameIndex != 0ull)
        ? curFrameIndex : UmaTextureRecencyTracker::Instance().CurrentFrame();
    const UINT64 startMs = (nowMs != 0ull) ? nowMs : ::GetTickCount64();
    static constexpr std::array<UINT64, 5u> kPostUploadDelays = {4ull, 12ull, 40ull, 120ull, 400ull};
    size_t uploadsDone = 0u;
    std::vector<ScarlettResourceAddressRegistry::ResolvedEntry> twins;

    const std::span<const PlacedUmaTextureRecheckEntry> candidates(batch);
    UINT64 candPrevTick = 0ull;
    for (size_t i = 0u; i < candidates.size(); ++i) {
        const UINT64 tickNow = pc_compat::d3d12_internal::cmdlist3d::uma_internal::UmaMaintQpcNow();
        if (candPrevTick) {
            pc_compat::d3d12_internal::cmdlist3d::uma_internal::UmaMaintNoteCandidateTicks(tickNow - candPrevTick);
        }
        candPrevTick = tickNow;
        const UINT64 curMs = ::GetTickCount64();
        if (uploadsDone >= maxUploadsPerRun ||
            (curMs >= startMs && (curMs - startMs) >= budgetMsPerRun)) {
            counters_.resumeCalls.fetch_add(1ull, std::memory_order_relaxed);
            counters_.abortedBatches.fetch_add(1ull, std::memory_order_relaxed);
            ExclusiveSrwLockGuard guard(lock_);
            StreamingRecheckHoldTimer holdTimer(counters_.holdStats, true);
            bool repositioned = false;
            scan_.Resume(owner, batchTicket, candidates.subspan(i), entries_, indexByRes_, &repositioned);
            if (repositioned) counters_.resumeRepositions.fetch_add(1ull, std::memory_order_relaxed);
            break;
        }
        const auto& entry = candidates[i];

        auto registry = entry.registryWeak.lock();
        auto uploader = entry.uploaderWeak.lock();
        if (!registry || !uploader) {
            EraseByResource(entry.resource);
            continue;
        }
        // Never overwrite pixels written by the GPU (e.g. CopyTextureRegion/CopyResource).
        if (GpuWrittenResourceTracker::Instance().IsRangeWritten(entry.resource, 0ull, UINT64_MAX)) {
            EraseByResource(entry.resource);
            continue;
        }

        const bool xcrdapiDirty =
            xcrdapiTracker.WasRangeWrittenSince(entry.titleAddr, entry.totalBytes, entry.lastProbedXcrdapiEpoch) ||
            (entry.aliasAddr != 0ull && entry.aliasAddr != entry.titleAddr &&
             xcrdapiTracker.WasRangeWrittenSince(entry.aliasAddr, entry.totalBytes, entry.lastProbedXcrdapiEpoch));
        const bool xmemChanged = effectiveXmemGen != 0ull && effectiveXmemGen != entry.lastProbedXmemGen;
        const bool sourceChanged = xcrdapiDirty || xmemChanged;
        if (entry.uploaded && entry.uploadedMinMip == 0u) {
            if (!xcrdapiDirty && effectiveFrame != 0ull && effectiveFrame < entry.nextWatchFrame) {
                continue;
            }
            if (!xcrdapiDirty) {
                const UINT8 nextLooks = static_cast<UINT8>(entry.postUploadLooks + 1u);
                if (nextLooks >= kPostUploadDelays.size()) {
                    EraseByResource(entry.resource);
                } else {
                    const UINT64 nextFrame = (effectiveFrame != 0ull)
                        ? (effectiveFrame + kPostUploadDelays[nextLooks]) : 0ull;
                    UpdateState(entry.resource, 0u, true, nextLooks, nextFrame,
                                curXcrdapiEpoch, effectiveXmemGen, curMs);
                }
                continue;
            }
        } else {
            const bool fallbackElapsed = entry.lastProbedTickMs == 0ull ||
                curMs >= entry.lastProbedTickMs + StreamingRecheckDelayMs(entry.noProgressProbes);
            if (!sourceChanged && !fallbackElapsed) continue;
        }

        ++outTelemetry.checks;

        // Resolve a live owning ComPtr<ID3D12Resource> atomically through the address registry
        // (guaranteed refcount >= 1 before ~ScarlettResource unregisters; zero COM resurrection).
        Microsoft::WRL::ComPtr<ID3D12Resource> liveRes;
        const auto findLiveAt = [&](UINT64 addr) noexcept {
            if (addr == 0ull || liveRes) return;
            registry->ResolveExactBasePlacedTwins(addr, entry.scarlettDesc.Dimension, nullptr, twins);
            for (const auto& t : twins) {
                if (t.native.Get() == entry.resource) {
                    liveRes = t.native;
                    return;
                }
            }
        };
        findLiveAt(entry.titleAddr);
        if (!liveRes && entry.aliasAddr != 0ull && entry.aliasAddr != entry.titleAddr) {
            findLiveAt(entry.aliasAddr);
        }
        if (!liveRes) {
            EraseByResource(entry.resource);
            continue;
        }

        ScarlettTextureLayout layout{};
        if (ComputeScarlettTextureLayout(entry.scarlettDesc, layout) != S_OK || layout.mipLevels == 0u) {
            EraseByResource(entry.resource);
            continue;
        }

        const bool isBcFmt = IsBlockCompressedFormat(entry.scarlettDesc.Format);
        UINT newMinMip = entry.uploadedMinMip;
        bool didUpload = false;
        bool stillHasZeroSubres = false;

        if (layout.mipLevels > 1u) {
            UINT probedBase = 0u;
            UINT64 resolvedVa = entry.titleAddr;
            bool anyMapped = false;
            ProbeMipOnDemandActiveBase(
                layout, entry.scarlettDesc.Dimension, entry.scarlettDesc.Width, entry.scarlettDesc.Height,
                isBcFmt, entry.titleAddr, 0u, probedBase, resolvedVa, anyMapped);
            if (anyMapped) {
                UINT nonZeroBase = probedBase;
                if (FindFirstNonZeroCommittedBaseMip(
                        layout, entry.scarlettDesc.Dimension, entry.scarlettDesc.Width, entry.scarlettDesc.Height,
                        isBcFmt, resolvedVa, probedBase, nonZeroBase, nullptr, /*alignBaseMipForClamp=*/false)) {
                    if (nonZeroBase < entry.uploadedMinMip || xcrdapiDirty || !entry.uploaded) {
                        const UINT uploadEndMip =
                            (!xcrdapiDirty && entry.uploaded && entry.uploadedMinMip < layout.mipLevels)
                                ? entry.uploadedMinMip : layout.mipLevels;
                        if (nonZeroBase < uploadEndMip) {
                            stillHasZeroSubres =
                                !entry.uploaded &&
                                (layout.slices > 1u || uploadEndMip > nonZeroBase + 1u) &&
                                HasAnyZeroOrUnreadableMipOrSlice(layout, resolvedVa, nonZeroBase, uploadEndMip);
                            if (stillHasZeroSubres) {
                                UINT sparseMinMip = newMinMip;
                                bool sparseAny = false;
                                const HRESULT upHr = UploadNonZeroSubresourcesOnly(
                                    *uploader.get(), *liveRes.Get(), entry.scarlettDesc, layout,
                                    resolvedVa, nonZeroBase, uploadEndMip, sparseMinMip, sparseAny);
                                if (SUCCEEDED(upHr) && sparseAny) {
                                    newMinMip = (std::min)(newMinMip, sparseMinMip);
                                    didUpload = true;
                                }
                            } else {
                                const HRESULT upHr = UploadPlacedTextureMipRangeNow(
                                    *uploader.get(), *liveRes.Get(), entry.scarlettDesc, layout,
                                    resolvedVa, nonZeroBase, uploadEndMip, /*skipIfAllZero=*/true);
                                if (upHr == S_OK) {
                                    newMinMip = (std::min)(newMinMip, nonZeroBase);
                                    didUpload = true;
                                }
                            }
                        }
                    }
                }
            }
        } else {
            UINT64 probeVa = entry.titleAddr;
            bool readable = false;
            ResolveUmaProbeAddressWithAlias(entry.titleAddr, layout.totalSizeBytes, probeVa, readable);
            if (readable) {
                stillHasZeroSubres =
                    !entry.uploaded && layout.slices > 1u &&
                    HasAnyZeroOrUnreadableMipOrSlice(layout, probeVa, 0u, 1u);
                if (stillHasZeroSubres) {
                    UINT sparseMinMip = newMinMip;
                    bool sparseAny = false;
                    const HRESULT upHr = UploadNonZeroSubresourcesOnly(
                        *uploader.get(), *liveRes.Get(), entry.scarlettDesc, layout,
                        probeVa, 0u, 1u, sparseMinMip, sparseAny);
                    if (SUCCEEDED(upHr) && sparseAny) {
                        newMinMip = 0u;
                        didUpload = true;
                    }
                } else {
                    const HRESULT upHr = uploader->UploadTextureNow(
                        *liveRes.Get(), entry.scarlettDesc,
                        reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)),
                        D3D12_RESOURCE_STATE_COMMON, /*skipIfAllZero=*/true, &layout);
                    if (upHr == S_OK) {
                        newMinMip = 0u;
                        didUpload = true;
                    }
                }
            }
        }

        if (didUpload) {
            ++outTelemetry.upgrades;
            ++uploadsDone;
        }
        const bool nowFullUploaded =
            !stillHasZeroSubres &&
            ((entry.uploaded && entry.uploadedMinMip == 0u) || (didUpload && newMinMip == 0u));
        const UINT8 nextLooks = nowFullUploaded ? 0u : entry.postUploadLooks;
        const UINT64 nextFrame = (nowFullUploaded && effectiveFrame != 0ull)
            ? (effectiveFrame + kPostUploadDelays[0]) : 0ull;
        UpdateState(entry.resource, newMinMip, nowFullUploaded, nextLooks, nextFrame,
                    curXcrdapiEpoch, effectiveXmemGen, curMs,
                    NextStreamingRecheckBackoff(entry.noProgressProbes, sourceChanged, didUpload));
    }
}

StreamingRecheckRegistryStats PlacedUmaTextureRecheckRegistry::SnapshotStats() noexcept
{
    return counters_.Snapshot();
}

HRESULT PrepareDeferredUmaTextureRequest(
    const void* owner, const DeferredUmaTextureDesc& desc, UINT maxTexDim, UINT max3dDim,
    UINT maxDepthOrArray, PreparedDeferredUmaRequest& out) noexcept
{
    out = {};
    const D3D12_RESOURCE_DIMENSION expectedDim =
        (desc.expectedDim != D3D12_RESOURCE_DIMENSION_UNKNOWN) ? desc.expectedDim : desc.scarlettDesc.Dimension;
    UINT64 resW = desc.scarlettDesc.Width ? desc.scarlettDesc.Width : static_cast<UINT64>(desc.width);
    UINT resH = desc.scarlettDesc.Height ? desc.scarlettDesc.Height : desc.height;
    if (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        resH = 1u;
    }
    const UINT16 resD = desc.scarlettDesc.DepthOrArraySize ? desc.scarlettDesc.DepthOrArraySize : desc.depthOrArray;
    const UINT16 rawMips = desc.scarlettDesc.MipLevels ? desc.scarlettDesc.MipLevels : desc.mipLevels;
    const UINT maxExt = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? max3dDim : maxTexDim;
    if (!desc.titleAddr || desc.createFmt == DXGI_FORMAT_UNKNOWN ||
        (expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE1D && expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE3D) ||
        !resW || resW > maxExt || !resH || resH > maxExt || !resD || resD > maxDepthOrArray ||
        !rawMips || rawMips > XG_MAX_MIPS) {
        return E_INVALIDARG;
    }
    const UINT ext = (std::max)({static_cast<UINT>(resW), resH,
        (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? static_cast<UINT>(resD) : 1u});
    UINT16 effMips = static_cast<UINT16>((std::min)({static_cast<UINT>(rawMips),
        static_cast<UINT>(std::bit_width(ext)), static_cast<UINT>(XG_MAX_MIPS)}));
    if (!effMips || !TryNormalizeSmallBcDimensions(expectedDim, desc.createFmt, resW, resH, effMips, maxExt)) {
        return E_INVALIDARG;
    }
    D3D12_RESOURCE_DESC resolved = desc.scarlettDesc;
    resolved.Alignment = StripDeferredSubsetViewAlignment(resolved.Alignment);
    resolved.Dimension = expectedDim; resolved.Width = resW; resolved.Height = resH;
    resolved.DepthOrArraySize = resD; resolved.MipLevels = effMips;
    if (resolved.Format == DXGI_FORMAT_UNKNOWN) resolved.Format = desc.createFmt;
    if (resolved.SampleDesc.Count == 0u) resolved.SampleDesc = {1u, 0u};
    if (resolved.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN ||
        (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
         resolved.Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE)) {
        const rdna2::Format fmtInfo = rdna2::describe(resolved.Format);
        if (fmtInfo.bytes && fmtInfo.texels) {
            const XG_SWIZZLE_MODE mode = ResolveScarlettSwizzleMode(resolved);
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
    const auto p = QueryUmaRangeStateFastCached(titleAddr, probeBytes);
    outProbeVa = p.cpuVa ? p.cpuVa : titleAddr;
    outReadable = p.readable;
    if (!outReadable) {
        if (const UINT64 aliased = TranslateScarlettUmaAliasCached(titleAddr); aliased && aliased != titleAddr) {
            const auto ap = QueryUmaRangeStateFastCached(aliased, probeBytes);
            if (ap.readable) { outProbeVa = ap.cpuVa ? ap.cpuVa : aliased; outReadable = true; }
        }
    }
}

bool ProbeInitialUmaResidencyWithAlias(UINT64 titleAddr, size_t minResidentBytes,
                                       UINT64& outReadableAddr, bool& outIsReservedStreaming) noexcept
{
    const auto p = QueryUmaRangeStateFastCached(titleAddr, minResidentBytes);
    outReadableAddr = p.cpuVa ? p.cpuVa : titleAddr;
    outIsReservedStreaming = false;
    if (p.readable) return true;
    if (p.state == MEM_RESERVE) { outIsReservedStreaming = true; return true; }
    if (const UINT64 aliased = TranslateScarlettUmaAliasCached(titleAddr); aliased && aliased != titleAddr) {
        const auto ap = QueryUmaRangeStateFastCached(aliased, minResidentBytes);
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
        UINT uploadedMinMip = 0u;
        const bool isProdUploader = (reuploadFn == &ScarlettUmaUploader::UploadTextureCallback && reuploadCtx != nullptr);
        // Keep never-published zero slices/mips neutral, but refresh verified CPU
        // zeros when the same native subresource has already been uploaded.
        if (isProdUploader && !cohEntry.uploaded &&
            (cohEntry.resolvedScarlettDesc.MipLevels > 1u || cohEntry.resolvedScarlettDesc.DepthOrArraySize > 1u)) {
            ScarlettTextureLayout sparseLayout{};
            if (ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, sparseLayout) == S_OK &&
                HasAnyZeroOrUnreadableMipOrSlice(sparseLayout, probeVa, 0u, sparseLayout.mipLevels)) {
                if (cohEntry.hasDigest && curLo == cohEntry.digestLo && curHi == cohEntry.digestHi &&
                    !forceReuploadOnDirty) {
                    if ((curCohFrame && curCohFrame != cohEntry.lastCheckedFrame) ||
                        (curXcrdapiEpoch != UINT64_MAX && curXcrdapiEpoch != cohEntry.xcrdapiWriteEpoch)) {
                        UmaTextureCoherencyCache::Instance().NoteCheckedFrame(&tex, curCohFrame, curXcrdapiEpoch);
                    }
                    return;
                }
                UINT sparseMinMip = cohEntry.minUploadedMip;
                bool sparseUploadedAny = false;
                const HRESULT sparseHr = UploadNonZeroSubresourcesOnly(
                    *static_cast<ScarlettUmaUploader*>(reuploadCtx), tex, cohEntry.resolvedScarlettDesc,
                    sparseLayout, probeVa, 0u, sparseLayout.mipLevels, sparseMinMip, sparseUploadedAny,
                    cohEntry.titleAddr);
                if (SUCCEEDED(sparseHr)) {
                    if (outReuploaded) *outReuploaded = sparseUploadedAny;
                    UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                        &tex, true, curLo, curHi, sparseMinMip,
                        /*uploaded=*/false, curCohFrame, curXcrdapiEpoch);
                }
                return;
            }
        }
        // Protect neutral-gray-seeded zero top mips on multi-mip textures whose top mips
        // have not been populated yet: upload ONLY [firstNonZeroMip .. mipLevels) and keep
        // minUploadedMip = firstNonZeroMip until mip 0 actually receives non-zero bytes.
        if (isProdUploader && cohEntry.minUploadedMip > 0u && cohEntry.resolvedScarlettDesc.MipLevels > 1u) {
            ScarlettTextureLayout fullLayout{};
            if (ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, fullLayout) == S_OK &&
                fullLayout.mipLevels > 1u) {
                UINT firstNonZero = 0u;
                const bool hasAnyNonZero = FindFirstNonZeroCommittedBaseMip(
                    fullLayout, cohEntry.resolvedScarlettDesc.Dimension,
                    cohEntry.resolvedScarlettDesc.Width, cohEntry.resolvedScarlettDesc.Height,
                    IsBlockCompressedFormat(cohEntry.resolvedScarlettDesc.Format),
                    probeVa, 0u, firstNonZero, nullptr, /*alignBaseMipForClamp=*/false);
                if (!hasAnyNonZero) {
                    if ((curCohFrame && curCohFrame != cohEntry.lastCheckedFrame) ||
                        (curXcrdapiEpoch != UINT64_MAX && curXcrdapiEpoch != cohEntry.xcrdapiWriteEpoch)) {
                        UmaTextureCoherencyCache::Instance().NoteCheckedFrame(&tex, curCohFrame, curXcrdapiEpoch);
                    }
                    return;
                }
                if (firstNonZero > 0u) {
                    if (firstNonZero < cohEntry.minUploadedMip || forceReuploadOnDirty || !cohEntry.hasDigest ||
                        curLo != cohEntry.digestLo || curHi != cohEntry.digestHi) {
                        hr = UploadPlacedTextureMipRangeNow(
                            *static_cast<ScarlettUmaUploader*>(reuploadCtx), tex, cohEntry.resolvedScarlettDesc,
                            fullLayout, probeVa, firstNonZero, fullLayout.mipLevels, !cohEntry.uploaded);
                        uploadedMinMip = firstNonZero;
                    } else {
                        if ((curCohFrame && curCohFrame != cohEntry.lastCheckedFrame) ||
                            (curXcrdapiEpoch != UINT64_MAX && curXcrdapiEpoch != cohEntry.xcrdapiWriteEpoch)) {
                            UmaTextureCoherencyCache::Instance().NoteCheckedFrame(&tex, curCohFrame, curXcrdapiEpoch);
                        }
                        return;
                    }
                }
            }
        }
        if (hr == E_FAIL && reuploadFn) {
            hr = reuploadFn(reuploadCtx, device, tex, cohEntry.resolvedScarlettDesc,
                            reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)));
            if (cohEntry.uploaded && hr == S_FALSE) {
                hr = isProdUploader
                    ? static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
                          tex, cohEntry.resolvedScarlettDesc, reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)),
                          D3D12_RESOURCE_STATE_COMMON, false)
                    : E_NOTIMPL;
            }
        }
        if (SUCCEEDED(hr)) {
            if (outReuploaded) *outReuploaded = (hr == S_OK);
            const UINT recordedMinMip = (hr == S_OK) ? uploadedMinMip : (std::max)(minResidentMip, uploadedMinMip);
            UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                &tex, true, curLo, curHi, recordedMinMip,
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
    if (reuploadFn != &ScarlettUmaUploader::UploadTextureCallback || !reuploadCtx || cohLayout.mipLevels == 0u) return;
    std::vector<std::byte> residentBuf;
    bool anyNonZero = false;
    UINT firstNonZeroMip = UINT_MAX;
    std::vector<UINT> residentSubresources;
    if (!ReadResidentMipsIntoBuffer(cohLayout, minProbeVa, minResidentMip, residentBuf, anyNonZero, &firstNonZeroMip,
                                   cohEntry.uploaded ? &residentSubresources : nullptr) ||
        (!anyNonZero && !(allowZeroWhenPreviouslyUploaded && cohEntry.uploaded))) {
        return;
    }
    const bool allRequestedResident = !cohEntry.uploaded || residentSubresources.size() ==
        size_t(cohLayout.slices) * (cohLayout.mipLevels - minResidentMip);
    const UINT64 residentVa = reinterpret_cast<UINT64>(residentBuf.data());
    uint64_t curLo = 0ull, curHi = 0ull;
    const bool hashed = allRequestedResident && SafeHashUmaBytes128(
        residentVa, static_cast<UINT64>(residentBuf.size()), fullDigest, curLo, curHi);
    if (requireDigestChangeCheck && allRequestedResident &&
        (!hashed || (cohEntry.hasDigest && curLo == cohEntry.digestLo && curHi == cohEntry.digestHi && cohEntry.minUploadedMip <= minResidentMip))) {
        return;
    }
    // Keep the existing lowest-mip selection and neutral head policy.
    const UINT uploadStartMip = (anyNonZero && firstNonZeroMip < cohLayout.mipLevels)
        ? (std::max)(minResidentMip, firstNonZeroMip)
        : (std::min)(minResidentMip, static_cast<UINT>(cohLayout.mipLevels - 1u));
    auto& uploader = *static_cast<ScarlettUmaUploader*>(reuploadCtx);
    if (cohEntry.uploaded) {
        // A mip-zero refresh originally uses the full uploader, including
        // its GPU-write guard. Wait for full coverage rather than bypass it.
        if (!allRequestedResident && uploadStartMip == 0u) return;
        // Refresh only backed subresources. The snapshot's zeros are not proof
        // of content unless the corresponding subresource was actually read.
        if (uploadStartMip > minResidentMip) {
            std::erase_if(residentSubresources, [&](UINT subresource) noexcept {
                return subresource % cohLayout.mipLevels < uploadStartMip;
            });
        }
        const bool wholeTexture = allRequestedResident && uploadStartMip == 0u;
        bool allUploaded = allRequestedResident;
        bool anyUploaded = false;
        for (size_t i = 0u; i < residentSubresources.size();) {
            const UINT first = residentSubresources[i++];
            UINT count = 1u;
            while (i < residentSubresources.size() && residentSubresources[i] == first + count) {
                ++i;
                ++count;
            }
            const HRESULT hr = uploader.UploadTextureNow(
                tex, cohEntry.resolvedScarlettDesc, residentBuf.data(), D3D12_RESOURCE_STATE_COMMON,
                /*skipIfAllZero=*/false, &cohLayout, first, wholeTexture ? UINT_MAX : count);
            if (FAILED(hr)) {
                if (anyUploaded) {
                    // Prior runs can already be queued. Drop the old digest
                    // without consuming the current refresh observation.
                    UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                        &tex, false, 0ull, 0ull, cohEntry.minUploadedMip, true);
                }
                return;
            }
            anyUploaded |= hr == S_OK;
            allUploaded &= hr == S_OK;
        }
        if (anyUploaded) {
            if (outReuploaded) *outReuploaded = true;
            const UINT minUploadedMip = allUploaded
                ? (std::max)(newMinUploadedMip, uploadStartMip) : cohEntry.minUploadedMip;
            UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                &tex, allUploaded && hashed, curLo, curHi, minUploadedMip, true, curCohFrame, curXcrdapiEpoch);
        }
        return;
    }
    const bool partialHasZeroSubres =
        (cohLayout.slices > 1u || cohLayout.mipLevels > uploadStartMip + 1u) &&
        HasAnyZeroOrUnreadableMipOrSlice(cohLayout, residentVa, uploadStartMip, cohLayout.mipLevels);
    if (partialHasZeroSubres) {
        UINT sparseMinMip = cohEntry.minUploadedMip;
        bool sparseUploadedAny = false;
        const HRESULT hr = UploadNonZeroSubresourcesOnly(
            uploader, tex, cohEntry.resolvedScarlettDesc, cohLayout,
            residentVa, uploadStartMip, cohLayout.mipLevels, sparseMinMip, sparseUploadedAny);
        if (SUCCEEDED(hr)) {
            if (outReuploaded) *outReuploaded = sparseUploadedAny;
            const UINT recordedMinMip = sparseUploadedAny
                ? (std::max)(newMinUploadedMip, sparseMinMip)
                : cohEntry.minUploadedMip;
            UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                &tex, hashed, curLo, curHi, recordedMinMip, /*uploaded=*/false, curCohFrame, curXcrdapiEpoch);
        }
        return;
    }
    const HRESULT hr = UploadPlacedTextureMipRangeNow(
        uploader, tex, cohEntry.resolvedScarlettDesc, cohLayout,
        residentVa, uploadStartMip, cohLayout.mipLevels, /*skipIfAllZero=*/true);
    if (SUCCEEDED(hr)) {
        if (outReuploaded) *outReuploaded = (hr == S_OK);
        const UINT recordedMinMip = (std::max)(newMinUploadedMip, uploadStartMip);
        UmaTextureCoherencyCache::Instance().UpdateIfPresent(
            &tex, hashed, curLo, curHi, recordedMinMip, hr == S_OK, curCohFrame, curXcrdapiEpoch);
    }
}

namespace {

struct Tex1dTraceSample {
    bool placed = false;
    bool ok = false;
    char stage[24]{};
    UINT resDim = 0u;
    UINT64 width = 0ull;
    UINT height = 0u;
    UINT16 slices = 0u;
    UINT16 mips = 0u;
    UINT resFmt = 0u;
    UINT viewFmt = 0u;
    UINT rawLayout = 0u;
    UINT resolvedLayout = 0u;
    HRESULT hr = S_OK;
};

struct Tex1dTraceState {
    static constexpr size_t kMaxSamples = 16u;
    SRWLOCK lock = SRWLOCK_INIT;
    std::atomic<UINT64> decodeSeen{0ull};
    std::atomic<UINT64> decodeOk{0ull};
    std::atomic<UINT64> decodeRej{0ull};
    std::atomic<UINT64> placedSeen{0ull};
    std::atomic<UINT64> placedOk{0ull};
    std::atomic<UINT64> placedRej{0ull};
    std::atomic<UINT32> sampleCount{0u};
    std::array<Tex1dTraceSample, kMaxSamples> samples{};
};

Tex1dTraceState& GetTex1dTraceState() noexcept
{
    static auto* s_state = new Tex1dTraceState();
    return *s_state;
}

} // namespace

void RecordTex1dTraceSample(
    bool placed, bool ok, const char* stage,
    UINT resDim, UINT64 width, UINT height, UINT16 slices, UINT16 mips,
    UINT resFmt, UINT viewFmt, UINT rawLayout, UINT resolvedLayout, HRESULT hr) noexcept
{
    auto& st = GetTex1dTraceState();
    if (placed) {
        st.placedSeen.fetch_add(1ull, std::memory_order_relaxed);
        (ok ? st.placedOk : st.placedRej).fetch_add(1ull, std::memory_order_relaxed);
    } else {
        st.decodeSeen.fetch_add(1ull, std::memory_order_relaxed);
        (ok ? st.decodeOk : st.decodeRej).fetch_add(1ull, std::memory_order_relaxed);
    }
    if (st.sampleCount.load(std::memory_order_acquire) >= Tex1dTraceState::kMaxSamples) {
        return;
    }
    const char* safeStage = (stage && stage[0]) ? stage : (ok ? "ok" : "fail");
    UINT32 slot = UINT32_MAX;
    {
        ExclusiveSrwLockGuard guard(st.lock);
        const UINT32 cur = st.sampleCount.load(std::memory_order_relaxed);
        if (cur < Tex1dTraceState::kMaxSamples) {
            auto& s = st.samples[cur];
            s.placed = placed;
            s.ok = ok;
            std::snprintf(s.stage, sizeof(s.stage), "%s", safeStage);
            s.resDim = resDim;
            s.width = width;
            s.height = height;
            s.slices = slices;
            s.mips = mips;
            s.resFmt = resFmt;
            s.viewFmt = viewFmt;
            s.rawLayout = rawLayout;
            s.resolvedLayout = resolvedLayout;
            s.hr = hr;
            slot = cur;
            st.sampleCount.store(cur + 1u, std::memory_order_release);
        }
    }
    if (slot < Tex1dTraceState::kMaxSamples) {
        char buf[320]{};
        std::snprintf(
            buf, sizeof(buf),
            "[pc_compat][tex1d_trace] #%u src=%s ok=%u stage=%s resDim=%u size=%llux%ux%u mips=%u "
            "resFmt=%u viewFmt=%u rawLay=0x%X resLay=0x%X hr=0x%08lX\n",
            static_cast<unsigned>(slot + 1u), placed ? "placed" : "decode", ok ? 1u : 0u, safeStage,
            resDim, static_cast<unsigned long long>(width), height, static_cast<unsigned>(slices),
            static_cast<unsigned>(mips), resFmt, viewFmt, rawLayout, resolvedLayout,
            static_cast<DWORD>(hr));
        ::OutputDebugStringA(buf);
    }
}

bool HashResidentMipRange128(
    const ScarlettTextureLayout& layout,
    UINT64 srcBaseVa,
    UINT startMip,
    UINT endMipExclusive,
    uint64_t& outDigestLo,
    uint64_t& outDigestHi) noexcept
{
    outDigestLo = 0ull;
    outDigestHi = 0ull;
    if (srcBaseVa == 0ull || layout.mipLevels == 0u || startMip >= endMipExclusive ||
        endMipExclusive > layout.mipLevels) {
        return false;
    }
    const UINT slices = layout.volume ? 1u : (std::max)(1u, layout.slices);
    uint64_t accLo = 0xCBF29CE484222325ull ^ (static_cast<uint64_t>(startMip) << 32u) ^
                     static_cast<uint64_t>(endMipExclusive);
    uint64_t accHi = 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(slices) << 16u) ^
                     static_cast<uint64_t>(layout.totalSizeBytes);
    bool anyNonZero = false;
    for (UINT s = 0u; s < slices; ++s) {
        if (s != 0u && layout.arrayStrideBytes > SIZE_MAX / static_cast<size_t>(s)) {
            return false;
        }
        const size_t sliceOff = static_cast<size_t>(s) * layout.arrayStrideBytes;
        for (UINT m = startMip; m < endMipExclusive; ++m) {
            const auto& mip = layout.mips[m];
            // Hash only the transfer-owned segments of this subresource. An
            // array mip is one slice tall, and volume slabs advance by the
            // storage stride instead of forming one contiguous mip range.
            const auto storage = layout.TransferStorage(mip);
            const size_t spanBytes = storage.SpanBytes();
            const size_t packedBytes = storage.PackedBytes();
            if (spanBytes == 0u || packedBytes == 0u || mip.offsetBytes > layout.totalSizeBytes ||
                sliceOff > layout.totalSizeBytes - mip.offsetBytes) {
                return false;
            }
            const size_t subOff = sliceOff + mip.offsetBytes;
            if (spanBytes > layout.totalSizeBytes - subOff ||
                static_cast<UINT64>(subOff) > UINT64_MAX - srcBaseVa) {
                return false;
            }
            const UINT64 subVa = srcBaseVa + static_cast<UINT64>(subOff);
            bool subHasNz = false;
            bool subHasSegment = false;
            uint64_t subLo = 0ull, subHi = 0ull;
            const bool complete = uma_upload_detail::VisitStorageSegments(
                storage, static_cast<uintptr_t>(subVa),
                [&](uintptr_t segVa, size_t packedOff, size_t segBytes) noexcept {
                    const UINT64 segTitleVa = static_cast<UINT64>(segVa);
                    const auto probe = QueryUmaRangeStateFastCached(segTitleVa, segBytes);
                    if (!probe.readable) return false;
                    const UINT64 readVa = probe.cpuVa ? probe.cpuVa : segTitleVa;
                    bool segHasNz = false;
                    if (!uma_upload_detail::ScanUmaBytesGuarded(
                            reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(readVa)), segBytes, segHasNz)) {
                        return false;
                    }
                    subHasNz = subHasNz || segHasNz;
                    uint64_t segLo = 0ull, segHi = 0ull;
                    if (!SafeHashUmaBytes128(readVa, static_cast<UINT64>(segBytes), /*fullDigest=*/true, segLo, segHi)) {
                        return false;
                    }
                    if (!subHasSegment) {
                        subLo = segLo;
                        subHi = segHi;
                        subHasSegment = true;
                    } else {
                        const uint64_t segIndex = static_cast<uint64_t>(packedOff / segBytes);
                        subLo = pc_compat::hash::SplitMix64(
                            subLo ^ segLo ^ ((segIndex + 1ull) * 0x9E3779B185EBCA87ull));
                        subHi = pc_compat::hash::SplitMix64(
                            subHi ^ segHi ^ (static_cast<uint64_t>(segBytes) * 0xC2B2AE3D27D4EB4Full));
                    }
                    return true;
                });
            if (!complete || !subHasSegment || !subHasNz) {
                // Any unreadable segment, or an all-zero subresource, means
                // streaming is still incomplete; keep private until populated.
                return false;
            }
            if (!layout.volume && mip.inMipTail &&
                (layout.pattern2d != nullptr || layout.xorEquation != nullptr)) {
                // XOR/pattern tail segments span the whole shared tile; the
                // segment scan above cannot prove this mip itself non-zero.
                bool exactScan = false;
                if (!ScanPackedTailMipHasNonZeroBytesSeh(layout, s, m, srcBaseVa, &exactScan) || !exactScan) {
                    return false;
                }
            }
            anyNonZero = true;
            const uint64_t tag = (static_cast<uint64_t>(s) << 32u) | static_cast<uint64_t>(m);
            accLo = pc_compat::hash::SplitMix64(accLo ^ subLo ^ (tag * 0x9E3779B185EBCA87ull));
            accHi = pc_compat::hash::SplitMix64(accHi ^ subHi ^ (static_cast<uint64_t>(packedBytes) * 0xC2B2AE3D27D4EB4Full));
        }
    }
    if (!anyNonZero) return false;
    outDigestLo = accLo;
    outDigestHi = accHi;
    return true;
}

TextureContentStoreStats SnapshotGlobalTextureContentStoreStats() noexcept
{
    const auto capacity = PlacedUmaTextureHeapPool::Instance().SnapshotActiveHeapCapacity();
    return TextureContentStore::Instance().SnapshotStats(
        nullptr, capacity.small4kBytes, capacity.standard64kBytes);
}

void AppendTex1dTelemetrySummary(std::string& out) noexcept
{
    auto& st = GetTex1dTraceState();
    const UINT64 decSeen = st.decodeSeen.load(std::memory_order_relaxed);
    const UINT64 decOk = st.decodeOk.load(std::memory_order_relaxed);
    const UINT64 decRej = st.decodeRej.load(std::memory_order_relaxed);
    const UINT64 plSeen = st.placedSeen.load(std::memory_order_relaxed);
    const UINT64 plOk = st.placedOk.load(std::memory_order_relaxed);
    const UINT64 plRej = st.placedRej.load(std::memory_order_relaxed);
    const UINT32 n = st.sampleCount.load(std::memory_order_acquire);
    try {
        char hdr[256]{};
        const int hn = std::snprintf(
            hdr, sizeof(hdr),
            "[pc_compat][tex1d_telemetry] decSeen=%llu decOk=%llu decRej=%llu "
            "placedSeen=%llu placedOk=%llu placedRej=%llu samples=%u",
            static_cast<unsigned long long>(decSeen), static_cast<unsigned long long>(decOk),
            static_cast<unsigned long long>(decRej), static_cast<unsigned long long>(plSeen),
            static_cast<unsigned long long>(plOk), static_cast<unsigned long long>(plRej),
            static_cast<unsigned>(n));
        if (hn > 0) {
            out.append(hdr, (std::min)(static_cast<size_t>(hn), sizeof(hdr) - 1u));
        }
        if (n > 0u) {
            std::array<Tex1dTraceSample, Tex1dTraceState::kMaxSamples> copy{};
            UINT32 copyCount = 0u;
            {
                SharedSrwLockGuard guard(st.lock);
                copyCount = (std::min)(n, static_cast<UINT32>(Tex1dTraceState::kMaxSamples));
                for (UINT32 i = 0u; i < copyCount; ++i) copy[i] = st.samples[i];
            }
            for (UINT32 i = 0u; i < copyCount; ++i) {
                const auto& s = copy[i];
                char item[192]{};
                const int in = std::snprintf(
                    item, sizeof(item),
                    " #%u(%s:%s d=%u %llux%ux%u m=%u f=%u/%u l=0x%X->0x%X hr=0x%lX)",
                    static_cast<unsigned>(i + 1u), s.placed ? "P" : "D", s.stage, s.resDim,
                    static_cast<unsigned long long>(s.width), s.height, static_cast<unsigned>(s.slices),
                    static_cast<unsigned>(s.mips), s.resFmt, s.viewFmt,
                    s.rawLayout, s.resolvedLayout, static_cast<DWORD>(s.hr));
                if (in > 0) {
                    out.append(item, (std::min)(static_cast<size_t>(in), sizeof(item) - 1u));
                }
            }
        }
        out.push_back('\n');
    } catch (...) {
    }
}

} // namespace srv_backing

} // namespace pc_compat
