// Per-command-list side-state registry, GPU active-time query pool,
// pending-barrier queue, staging pools, and UMA/readback copy helpers.

#include "cmdlist_core_internal.h"
#include "../queue_state/queue_execution_metrics.h"
#include "../uma/uma_budget_trim.h"
#include "../uma/uma_buffer_refresh.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../../xmem/xmem_region_metadata.h"
#include "../../memory/scarlett_resource_pool_core.h"
#include "../../memory/scarlett_translated_page_directory.h"
#include "../../memory/scarlett_upload_policy.h"
#include "../../memory/scarlett_writable_buffer_publication.h"
#include "../../memory/scarlett_writable_buffer_tiles.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../scarlett_native_transfers.h"
#include "../../scarlett_resource_proxy.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::scarlett_compute {
void SnapshotUmaRootPoolGlobalDiag(
    UINT64& activeEntries,
    UINT64& activeBytes,
    UINT64& retiredEntries,
    UINT64& retiredBytes,
    UINT64& misses,
    UINT64& evictions,
    UINT64& inFlightEvictions) noexcept;
} // namespace pc_compat::scarlett_compute

namespace pc_compat::d3d12_internal {

using namespace cmdlist_telemetry;
using namespace cmdlist_support;
using namespace cmdlist_core_detail;

namespace {

SRWLOCK g_cmdListGpuActivePoolLock = SRWLOCK_INIT;
// Cache identity without keeping the native device alive forever.
std::vector<std::weak_ptr<CmdListGpuActivePool>> g_cmdListGpuActivePools;

std::atomic<uint64_t> g_sideStateDestroyEpoch{1ull};

struct SideStateShard {
    using MapType = std::unordered_map<const ScarlettCommandList*, std::unique_ptr<CommandListCoreSideState>>;
    SRWLOCK lock = SRWLOCK_INIT;
    MapType map;
    static constexpr size_t kBodyBytes = sizeof(SRWLOCK) + sizeof(MapType);
    static constexpr size_t kPadBytes = (64u - (kBodyBytes % 64u)) % 64u;
    std::byte pad_[kPadBytes ? kPadBytes : 64u]{};
};
static_assert((sizeof(SideStateShard) % 64u) == 0u);

constexpr size_t kSideStateShardCount = 64u;

SideStateShard& GetSideStateShard(const ScarlettCommandList* list) noexcept
{
    alignas(64) static std::array<SideStateShard, kSideStateShardCount> s_shards{};
    const uintptr_t bits = reinterpret_cast<uintptr_t>(list);
    const size_t idx = static_cast<size_t>((bits * 11400714819323198485ull) >> 58u);
    return s_shards[idx];
}

struct SideStateTlsCache {
    static constexpr size_t kSlots = 64u;
    struct Entry {
        const ScarlettCommandList* key = nullptr;
        CommandListCoreSideState* state = nullptr;
        uint64_t epoch = 0ull;
    };
    const ScarlettCommandList* lastKey = nullptr;
    CommandListCoreSideState* lastState = nullptr;
    uint64_t lastEpoch = 0ull;
    std::array<Entry, kSlots> entries{};

    static size_t SlotIndex(const ScarlettCommandList* list) noexcept
    {
        const uintptr_t bits = reinterpret_cast<uintptr_t>(list);
        return static_cast<size_t>((bits * 11400714819323198485ull) >> 58u);
    }

    inline CommandListCoreSideState* Lookup(const ScarlettCommandList* list, uint64_t curEpoch) noexcept
    {
        if (lastKey == list && lastEpoch == curEpoch) {
            return lastState;
        }
        const Entry& slot = entries[SlotIndex(list)];
        if (slot.key == list && slot.epoch == curEpoch) {
            lastKey = list;
            lastState = slot.state;
            lastEpoch = curEpoch;
            return slot.state;
        }
        return nullptr;
    }

    inline void Insert(const ScarlettCommandList* list, CommandListCoreSideState* state, uint64_t curEpoch) noexcept
    {
        entries[SlotIndex(list)] = Entry{list, state, curEpoch};
        lastKey = list;
        lastState = state;
        lastEpoch = curEpoch;
    }
};

SideStateTlsCache& GetSideStateTls() noexcept
{
    thread_local SideStateTlsCache tlCache{};
    return tlCache;
}

bool BarrierTouchesResource(const D3D12_RESOURCE_BARRIER& b, ID3D12Resource* res) noexcept
{
    switch (b.Type) {
    case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
        return b.Transition.pResource == res;
    case D3D12_RESOURCE_BARRIER_TYPE_UAV:
        return b.UAV.pResource == nullptr || b.UAV.pResource == res;
    case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
        return b.Aliasing.pResourceBefore == nullptr || b.Aliasing.pResourceAfter == nullptr ||
               b.Aliasing.pResourceBefore == res || b.Aliasing.pResourceAfter == res;
    default:
        return true;
    }
}

void AppendPendingBarrierUnchecked(CommandListCoreSideState& side, const D3D12_RESOURCE_BARRIER& barrier) noexcept
{
    if (!side.pendingRegistered) {
        side.pendingRegistered = true;
        g_listsWithPendingBarriers.fetch_add(1u, std::memory_order_relaxed);
    }
    side.pendingBarriers[side.pendingBarrierCount++] = barrier;
}

constexpr uint32_t kValidDesktopDirectResourceStateMask =
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDEX_BUFFER) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RENDER_TARGET) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_DEPTH_WRITE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_DEPTH_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_STREAM_OUT) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RESOLVE_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RESOLVE_SOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE);

constexpr uint32_t kValidDesktopVideoResourceStateMask =
    kValidDesktopDirectResourceStateMask |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_DECODE_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE);

constexpr uint32_t kValidDesktopComputeResourceStateMask =
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);

constexpr uint32_t kValidDesktopCopyResourceStateMask =
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE);

bool IsOriginalProtectWritableOrUnrestricted(DWORD originalProtect) noexcept
{
    const DWORD baseProt = originalProtect & 0xFFu;
    if (baseProt == 0u) {
        return true;
    }
    return baseProt == PAGE_READWRITE ||
           baseProt == PAGE_WRITECOPY ||
           baseProt == PAGE_EXECUTE_READWRITE ||
           baseProt == PAGE_EXECUTE_WRITECOPY;
}

struct FastXMemReadbackProbe {
    pc_compat::ScarlettXMemSemantics sem{};
    pc_compat::ScarlettPhysicalMappingCategory mappingCategory =
        pc_compat::ScarlettPhysicalMappingCategory::Unknown;
    bool hasMetadata = false;
    bool coversFullRange = false;
    bool fullRangeGpuWritable = false;
    bool confirmedCommittedWritable = false;
    bool protAllowsWrite = false;
    bool isDemandCommit = false;
    bool singlePage4k = false;
    bool isPrivateCommitted = false;
    bool isNonStreamingCategory = false;
    bool gpuOptimalFromReservation = false;
};

struct CmdXMemSectionEpochToken {
    UINT32 sectionSlotId = 0u;
    UINT32 firstChunk = 0u;
    UINT32 chunkCount = 0u;
    UINT32 reserved = 0u;
    UINT64 expectedEpochSum = 0ull;
    UINT64 mappingGen = 0ull;
};
static_assert(sizeof(CmdXMemSectionEpochToken) == 32u);

struct CmdXMemSectionEpochApi {
    using PfnQuery = BOOL(WINAPI*)(UINT64, SIZE_T, CmdXMemSectionEpochToken*);
    using PfnIsUnchanged = BOOL(WINAPI*)(const CmdXMemSectionEpochToken*);
    PfnQuery query = nullptr;
    PfnIsUnchanged isUnchanged = nullptr;
};

inline CmdXMemSectionEpochApi ResolveCmdXMemSectionEpochApi() noexcept
{
    static std::atomic<CmdXMemSectionEpochApi::PfnQuery> s_query{nullptr};
    static std::atomic<CmdXMemSectionEpochApi::PfnIsUnchanged> s_isUnchanged{nullptr};
    static std::atomic<HMODULE> s_checkedMod{nullptr};
    auto q = s_query.load(std::memory_order_acquire);
    auto u = s_isUnchanged.load(std::memory_order_acquire);
    if (!q || !u) {
        if (const HMODULE mod = ::GetModuleHandleW(L"xmem.dll")) {
            if (mod != s_checkedMod.load(std::memory_order_acquire)) {
                if (!q) {
                    q = reinterpret_cast<CmdXMemSectionEpochApi::PfnQuery>(
                        ::GetProcAddress(mod, "XMemCompatQuerySectionRangeEpoch"));
                    if (q) {
                        s_query.store(q, std::memory_order_release);
                    }
                }
                if (!u) {
                    u = reinterpret_cast<CmdXMemSectionEpochApi::PfnIsUnchanged>(
                        ::GetProcAddress(mod, "XMemCompatIsSectionRangeUnchanged"));
                    if (u) {
                        s_isUnchanged.store(u, std::memory_order_release);
                    }
                }
                s_checkedMod.store(mod, std::memory_order_release);
            } else {
                q = s_query.load(std::memory_order_acquire);
                u = s_isUnchanged.load(std::memory_order_acquire);
            }
        }
    }
    return {q, u};
}

inline bool QueryCmdXMemSectionEpoch(
    UINT64 startVa, UINT64 byteSize, CmdXMemSectionEpochToken& outToken) noexcept
{
    outToken = {};
    if (startVa < 0x10000ull || byteSize == 0ull || byteSize > SIZE_MAX) {
        return false;
    }
    const auto api = ResolveCmdXMemSectionEpochApi();
    return api.query && api.query(startVa, static_cast<SIZE_T>(byteSize), &outToken) != FALSE;
}

inline bool IsCmdXMemSectionUnchanged(const CmdXMemSectionEpochToken& token) noexcept
{
    if (token.sectionSlotId == 0u || token.chunkCount == 0u) {
        return false;
    }
    const auto api = ResolveCmdXMemSectionEpochApi();
    return api.isUnchanged && api.isUnchanged(&token) != FALSE;
}

struct CmdXMemPeerPoolGuard {
    UINT64 address = 0ull;
    UINT64 poolSize = 0ull;
    UINT64 peerGen = 0ull;
};

// Multi-section/multi-range XMem epoch token set (up to 8 distinct tokens) plus optional
// lock-free logical placeholder-pool peer guards (up to 6 distinct pools).
// Certifies cross-section 4 MiB chunks, cross-section physical aliases across all 4
// title XMem sections, managed placeholder-pool direct mappings + their same-size peer
// logical aliases (invalidated only when own section epochs change OR a same-size peer
// pool/topology mutates), and contiguous >256 MiB..2 GiB buffers completely lock-free.
struct CmdXMemSectionEpochSet {
    static constexpr size_t kMaxTokens = 8u;
    static constexpr size_t kMaxPeerGuards = 6u;
    std::array<CmdXMemSectionEpochToken, kMaxTokens> tokens{};
    std::array<CmdXMemPeerPoolGuard, kMaxPeerGuards> peerGuards{};
    uint8_t count = 0u;
    uint8_t peerGuardCount = 0u;
    // Set when a non-pool range (MEM_PRIVATE or DirectNoPool with zero physical aliases)
    // is certified lock-free via a LogicalPoolPeerGeneration(0) alias-topology guard.
    bool privateNoAliasGuard = false;
    // Set when a solitary fast placeholder pool (HAS_LOGICAL_POOL_PEER == 0) with zero
    // observed physical aliases is certified lock-free via PeerGuard(poolBase): any new
    // peer pool bumps g_placeholderPoolTopoGen and any new overlapping section/external
    // view bumps g_aliasTopologyMutationGen.
    bool solitaryNoAliasGuard = false;
    // Set when two distinct same-size fast placeholder pools guard each other via
    // LogicalPoolPeerGeneration (each watches the other's poolMapGen + all same-size
    // peers + g_placeholderPoolTopoGen + g_nonFastPoolMapGen + g_aliasTopologyMutationGen).
    bool peerPairGuard = false;

    bool Empty() const noexcept
    {
        return count == 0u && !privateNoAliasGuard && !solitaryNoAliasGuard && !peerPairGuard;
    }

    bool TryAdd(const CmdXMemSectionEpochToken& tok) noexcept
    {
        if (tok.sectionSlotId == 0u || tok.chunkCount == 0u) {
            return false;
        }
        for (uint8_t i = 0u; i < count; ++i) {
            if (tokens[i].sectionSlotId == tok.sectionSlotId &&
                tokens[i].firstChunk == tok.firstChunk &&
                tokens[i].chunkCount == tok.chunkCount) {
                return tokens[i].expectedEpochSum == tok.expectedEpochSum;
            }
        }
        if (count >= kMaxTokens) {
            return false;
        }
        tokens[count++] = tok;
        return true;
    }

    bool TryAddPeerGuard(UINT64 address, UINT64 poolSize, UINT64 peerGen) noexcept
    {
        const bool isGlobalNonPoolGuard = (address == 0ull && poolSize == 0ull);
        if ((!isGlobalNonPoolGuard && (address < 0x10000ull || poolSize == 0ull)) || peerGen == 0ull) {
            return false;
        }
        for (uint8_t i = 0u; i < peerGuardCount; ++i) {
            if (peerGuards[i].address == address) {
                return peerGuards[i].poolSize == poolSize && peerGuards[i].peerGen == peerGen;
            }
        }
        if (peerGuardCount >= kMaxPeerGuards) {
            return false;
        }
        peerGuards[peerGuardCount++] = CmdXMemPeerPoolGuard{address, poolSize, peerGen};
        return true;
    }

    bool TryMergeFrom(const CmdXMemSectionEpochSet& other) noexcept
    {
        CmdXMemSectionEpochSet merged = *this;
        for (uint8_t i = 0u; i < other.count; ++i) {
            if (!merged.TryAdd(other.tokens[i])) {
                return false;
            }
        }
        for (uint8_t i = 0u; i < other.peerGuardCount; ++i) {
            if (!merged.TryAddPeerGuard(
                    other.peerGuards[i].address, other.peerGuards[i].poolSize, other.peerGuards[i].peerGen)) {
                return false;
            }
        }
        merged.privateNoAliasGuard = merged.privateNoAliasGuard || other.privateNoAliasGuard;
        merged.solitaryNoAliasGuard = merged.solitaryNoAliasGuard || other.solitaryNoAliasGuard;
        merged.peerPairGuard = merged.peerPairGuard || other.peerPairGuard;
        *this = merged;
        return true;
    }

    bool AllUnchanged() const noexcept
    {
        if (count == 0u && !privateNoAliasGuard && !solitaryNoAliasGuard && !peerPairGuard) {
            return false;
        }
        if ((privateNoAliasGuard || solitaryNoAliasGuard) && peerGuardCount == 0u) {
            return false;
        }
        if (peerPairGuard && peerGuardCount < 2u) {
            return false;
        }
        for (uint8_t i = 0u; i < count; ++i) {
            if (!IsCmdXMemSectionUnchanged(tokens[i])) {
                return false;
            }
        }
        for (uint8_t i = 0u; i < peerGuardCount; ++i) {
            const UINT64 curPeerGen =
                pc_compat::mapped_identity::LogicalPoolPeerGeneration(peerGuards[i].address);
            if (curPeerGen == 0ull || curPeerGen != peerGuards[i].peerGen) {
                return false;
            }
        }
        return true;
    }
};

// Region-scoped + demand-commit 64 KiB page cache for XMemCompatQueryRegionMetadata.
// Eliminates tens of thousands of contended XMem mappingLock region queries across
// shifting ring-buffer offsets inside the same XMem region (zero COM refs).
class FastXMemRegionMetaCache final {
public:
    static constexpr size_t kRegionSlots = 64u;
    static constexpr size_t kPageShards = 64u;
    static constexpr size_t kPageSets = 64u; // 16,384 x 64 KiB pages = 1 GiB coverage
    static constexpr size_t kPageWays = 4u;

    static FastXMemRegionMetaCache& Instance() noexcept
    {
        static auto* s_inst = new FastXMemRegionMetaCache();
        return *s_inst;
    }

    bool Lookup(
        UINT64 address, UINT64 bytes, UINT64 curMapGen,
        XMEM_COMPAT_REGION_METADATA& outMeta,
        CmdXMemSectionEpochToken* outSecTok = nullptr,
        bool* outHasSecTok = nullptr) const noexcept
    {
        if (outHasSecTok) *outHasSecTok = false;
        if (address < 0x10000ull || bytes == 0ull || bytes > UINT64_MAX - address) {
            return false;
        }
        const UINT64 endAddr = address + bytes;
        // 1. Check non-demand-commit full regions (covers whole [regionBase, regionEnd)).
        {
            SrwSharedGuard lock(regionLock_);
            for (const auto& e : regions_) {
                if (!e.valid || address < e.regionBase || address >= e.regionEnd) {
                    continue;
                }
                const bool ok = e.hasSectionEpoch
                    ? IsCmdXMemSectionUnchanged(e.sectionEpoch)
                    : (e.xmemMapGen == curMapGen && curMapGen != 0ull);
                if (ok) {
                    outMeta = e.meta;
                    if (outSecTok && outHasSecTok && e.hasSectionEpoch && endAddr <= e.regionEnd) {
                        *outSecTok = e.sectionEpoch;
                        *outHasSecTok = true;
                    }
                    return true;
                }
            }
        }
        // 2. Check 64 KiB page cache for demand-commit regions.
        const UINT64 pageBase = address & ~0xFFFFull;
        const bool singlePage64k = ((endAddr - 1ull) & ~0xFFFFull) == pageBase;
        const uint64_t h = (pageBase >> 16u) * 11400714819323198485ull;
        auto& shard = pageShards_[static_cast<size_t>(h >> 58u) & (kPageShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 52u) & (kPageSets - 1u);
        SrwSharedGuard lock(shard.lock);
        for (const auto& e : shard.sets[setIdx]) {
            if (!e.valid || e.pageBase != pageBase) {
                continue;
            }
            const bool ok = (e.liveCommitted && e.hasSectionEpoch)
                ? IsCmdXMemSectionUnchanged(e.sectionEpoch)
                : (e.xmemMapGen == curMapGen && curMapGen != 0ull);
            if (ok) {
                outMeta = e.meta;
                if (outSecTok && outHasSecTok && e.liveCommitted && e.hasSectionEpoch && singlePage64k) {
                    *outSecTok = e.sectionEpoch;
                    *outHasSecTok = true;
                }
                return true;
            }
        }
        return false;
    }

    void Store(
        UINT64 address, UINT64 bytes, UINT64 curMapGen,
        const XMEM_COMPAT_REGION_METADATA& meta,
        CmdXMemSectionEpochToken* outSecTok = nullptr,
        bool* outHasSecTok = nullptr) noexcept
    {
        if (outHasSecTok) *outHasSecTok = false;
        if (address < 0x10000ull || bytes == 0ull || bytes > UINT64_MAX - address ||
            meta.regionSize == 0ull || meta.regionBase > address ||
            meta.regionSize > UINT64_MAX - meta.regionBase) {
            return;
        }
        const UINT64 endAddr = address + bytes;
        const bool isDemandCommit = (meta.flags & XMEM_COMPAT_REGION_FLAG_DEMAND_COMMIT) != 0u;
        const bool isPlaceholderPool =
            meta.mappingCategory == XMEM_COMPAT_MAPPING_MANAGED_POOL_DIRECT ||
            meta.mappingCategory == XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS ||
            meta.mappingCategory == XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED;
        const bool liveCommitted =
            (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
            (meta.flags & XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP) == 0u;
        if (!isDemandCommit && !isPlaceholderPool) {
            const UINT64 rBegin = meta.regionBase;
            const UINT64 rEnd = meta.regionBase + meta.regionSize;
            CmdXMemSectionEpochToken secTok{};
            const bool hasSec = (meta.regionSize <= (256ull * 1024ull * 1024ull)) &&
                QueryCmdXMemSectionEpoch(rBegin, meta.regionSize, secTok);
            if (outSecTok && outHasSecTok && hasSec && endAddr <= rEnd) {
                *outSecTok = secTok;
                *outHasSecTok = true;
            }
            SrwExclusiveGuard lock(regionLock_);
            size_t slot = kRegionSlots;
            for (size_t i = 0u; i < kRegionSlots; ++i) {
                if (regions_[i].valid && regions_[i].regionBase == rBegin && regions_[i].regionEnd == rEnd) {
                    slot = i;
                    break;
                }
                if (!regions_[i].valid && slot == kRegionSlots) {
                    slot = i;
                }
            }
            if (slot == kRegionSlots) {
                slot = nextRegionVictim_++ & (kRegionSlots - 1u);
            }
            regions_[slot] = RegionEntry{rBegin, rEnd, curMapGen, secTok, meta, hasSec, true};
            return;
        }
        if (!liveCommitted) {
            // Demand-commit pages can be lazily committed via SectionBlock::CommitViewRange
            // without bumping XMem mapping generation or section epoch, so never cache
            // negative uncommitted state for demand-commit pages.
            return;
        }
        const UINT64 pageBase = address & ~0xFFFFull;
        const bool singlePage64k = ((endAddr - 1ull) & ~0xFFFFull) == pageBase;
        CmdXMemSectionEpochToken secTok{};
        const bool canHaveDirectSection =
            meta.mappingCategory != XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS &&
            meta.mappingCategory != XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED;
        const bool hasSec = canHaveDirectSection && QueryCmdXMemSectionEpoch(pageBase, 0x10000ull, secTok);
        if (outSecTok && outHasSecTok && hasSec && singlePage64k) {
            *outSecTok = secTok;
            *outHasSecTok = true;
        }
        const uint64_t h = (pageBase >> 16u) * 11400714819323198485ull;
        auto& shard = pageShards_[static_cast<size_t>(h >> 58u) & (kPageShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 52u) & (kPageSets - 1u);
        SrwExclusiveGuard lock(shard.lock);
        auto& ways = shard.sets[setIdx];
        for (size_t w = 0u; w < kPageWays; ++w) {
            if (ways[w].valid && ways[w].pageBase == pageBase) {
                ways[w] = PageEntry{pageBase, curMapGen, secTok, meta, hasSec, liveCommitted, true};
                return;
            }
        }
        const size_t victim = static_cast<size_t>(shard.nextWay[setIdx]++ & (kPageWays - 1u));
        ways[victim] = PageEntry{pageBase, curMapGen, secTok, meta, hasSec, liveCommitted, true};
    }

private:
    struct RegionEntry {
        UINT64 regionBase = 0ull;
        UINT64 regionEnd = 0ull;
        UINT64 xmemMapGen = 0ull;
        CmdXMemSectionEpochToken sectionEpoch{};
        XMEM_COMPAT_REGION_METADATA meta{};
        bool hasSectionEpoch = false;
        bool valid = false;
    };
    struct PageEntry {
        UINT64 pageBase = 0ull;
        UINT64 xmemMapGen = 0ull;
        CmdXMemSectionEpochToken sectionEpoch{};
        XMEM_COMPAT_REGION_METADATA meta{};
        bool hasSectionEpoch = false;
        bool liveCommitted = false;
        bool valid = false;
    };
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) PageShard {
        mutable SRWLOCK lock = SRWLOCK_INIT;
        std::array<std::array<PageEntry, kPageWays>, kPageSets> sets{};
        std::array<uint8_t, kPageSets> nextWay{};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    mutable SRWLOCK regionLock_ = SRWLOCK_INIT;
    std::array<RegionEntry, kRegionSlots> regions_{};
    size_t nextRegionVictim_ = 0u;
    mutable std::array<PageShard, kPageShards> pageShards_{};
};

// Logical placeholder pool aliases (VisitLogicalPoolAliasesLocked in xmem) can appear
// when a same-size PEER placeholder pool is created, mapped, or unmapped, which bumps
// LogicalPoolPeerGeneration(poolBase) WITHOUT touching this range's physical section
// epoch. Managed placeholder-pool direct ranges are therefore section-epoch-certifiable
// when paired with a CmdXMemPeerPoolGuard on meta.regionBase; alias/unmapped/unknown
// ranges continue to validate against global xmemMapGen.
enum class AliasRangeSafety : uint8_t {
    Unsafe = 0u,
    DirectNoPool = 1u,
    ManagedPoolDirect = 2u,
    ManagedPoolAlias = 3u,
    PrivateVirtualNoAlias = 4u,
    ManagedPoolUnmapped = 5u,
};

// Lock-free table of observed fast placeholder pools (32 slots = kMaxFastPlaceholderPools in xmem).
// Validates pool bounds and peer metadata lock-free via LogicalPoolPeerGeneration(poolBase)
// (falling back to xmemMapGen when peerGen is unavailable), avoiding repeated contended
// XMemCompatQueryRegionMetadata + VirtualQuery calls across 4 MiB chunks and multi-span aliases.
class ObservedManagedPoolRegistry {
public:
    static constexpr size_t kSlots = 32u;

    static ObservedManagedPoolRegistry& Instance() noexcept
    {
        static ObservedManagedPoolRegistry s_instance;
        return s_instance;
    }

    void Observe(UINT64 poolBase, UINT64 poolSize, bool hasLogicalPeer, UINT64 curMapGen) noexcept
    {
        if (poolBase < 0x10000ull || poolSize == 0ull) {
            return;
        }
        const UINT64 rawPeerGen = pc_compat::mapped_identity::LogicalPoolPeerGeneration(poolBase);
        const UINT64 validPeerGen =
            (rawPeerGen != 0ull && (rawPeerGen & 0x8000000000000000ull) == 0ull) ? rawPeerGen : 0ull;
        const uint32_t peerFlag = hasLogicalPeer ? 1u : 0u;
        for (size_t i = 0u; i < kSlots; ++i) {
            if (slots_[i].state.load(std::memory_order_acquire) != 2u) {
                continue;
            }
            if (slots_[i].base.load(std::memory_order_relaxed) == poolBase &&
                slots_[i].size.load(std::memory_order_relaxed) == poolSize) {
                if (slots_[i].hasLogicalPeer.load(std::memory_order_relaxed) == peerFlag &&
                    slots_[i].peerGen.load(std::memory_order_relaxed) == validPeerGen &&
                    (validPeerGen != 0ull || slots_[i].mapGen.load(std::memory_order_relaxed) == curMapGen)) {
                    return;
                }
                uint32_t expected = 2u;
                if (slots_[i].state.compare_exchange_strong(
                        expected, 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    slots_[i].hasLogicalPeer.store(peerFlag, std::memory_order_relaxed);
                    slots_[i].peerGen.store(validPeerGen, std::memory_order_relaxed);
                    slots_[i].mapGen.store(curMapGen, std::memory_order_relaxed);
                    slots_[i].state.store(2u, std::memory_order_release);
                }
                return;
            }
        }
        for (size_t i = 0u; i < kSlots; ++i) {
            uint32_t expected = 0u;
            if (slots_[i].state.compare_exchange_strong(
                    expected, 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                slots_[i].base.store(poolBase, std::memory_order_relaxed);
                slots_[i].size.store(poolSize, std::memory_order_relaxed);
                slots_[i].hasLogicalPeer.store(peerFlag, std::memory_order_relaxed);
                slots_[i].peerGen.store(validPeerGen, std::memory_order_relaxed);
                slots_[i].mapGen.store(curMapGen, std::memory_order_relaxed);
                slots_[i].state.store(2u, std::memory_order_release);
                return;
            }
        }
        const size_t victim = nextOverwrite_.fetch_add(1u, std::memory_order_relaxed) & (kSlots - 1u);
        uint32_t expected = 2u;
        if (slots_[victim].state.compare_exchange_strong(
                expected, 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            slots_[victim].base.store(poolBase, std::memory_order_relaxed);
            slots_[victim].size.store(poolSize, std::memory_order_relaxed);
            slots_[victim].hasLogicalPeer.store(peerFlag, std::memory_order_relaxed);
            slots_[victim].peerGen.store(validPeerGen, std::memory_order_relaxed);
            slots_[victim].mapGen.store(curMapGen, std::memory_order_relaxed);
            slots_[victim].state.store(2u, std::memory_order_release);
        }
    }

    bool TryFindContainingPool(
        UINT64 va, UINT64 byteSize, UINT64 curMapGen,
        UINT64& outBase, UINT64& outSize, bool& outHasLogicalPeer, UINT64& outPeerGen) const noexcept
    {
        outBase = 0ull;
        outSize = 0ull;
        outHasLogicalPeer = false;
        outPeerGen = 0ull;
        if (va < 0x10000ull || byteSize == 0ull || byteSize > UINT64_MAX - va) {
            return false;
        }
        for (size_t i = 0u; i < kSlots; ++i) {
            if (slots_[i].state.load(std::memory_order_acquire) != 2u) {
                continue;
            }
            const UINT64 b = slots_[i].base.load(std::memory_order_relaxed);
            const UINT64 s = slots_[i].size.load(std::memory_order_relaxed);
            const uint32_t hp = slots_[i].hasLogicalPeer.load(std::memory_order_relaxed);
            const UINT64 pg = slots_[i].peerGen.load(std::memory_order_relaxed);
            const UINT64 mg = slots_[i].mapGen.load(std::memory_order_relaxed);
            if (slots_[i].state.load(std::memory_order_acquire) != 2u) {
                continue;
            }
            if (b < 0x10000ull || s == 0ull || va < b || (va - b) >= s || byteSize > (s - (va - b))) {
                continue;
            }
            if (pg != 0ull) {
                const UINT64 curPg = pc_compat::mapped_identity::LogicalPoolPeerGeneration(b);
                if (curPg != pg) {
                    continue;
                }
                outBase = b;
                outSize = s;
                outHasLogicalPeer = (hp != 0u);
                outPeerGen = curPg;
                return true;
            }
            if (curMapGen != 0ull && mg == curMapGen) {
                outBase = b;
                outSize = s;
                outHasLogicalPeer = (hp != 0u);
                outPeerGen = 0ull;
                return true;
            }
        }
        return false;
    }

    bool TryFindSameSizePeer(
        UINT64 srcBase, UINT64 srcSize, UINT64 curMapGen,
        UINT64& outPeerBase, UINT64* outVerifiedPeerGen = nullptr) const noexcept
    {
        outPeerBase = 0ull;
        if (outVerifiedPeerGen) *outVerifiedPeerGen = 0ull;
        if (srcBase < 0x10000ull || srcSize == 0ull) {
            return false;
        }
        for (size_t i = 0u; i < kSlots; ++i) {
            if (slots_[i].state.load(std::memory_order_acquire) != 2u) {
                continue;
            }
            const UINT64 b = slots_[i].base.load(std::memory_order_relaxed);
            const UINT64 s = slots_[i].size.load(std::memory_order_relaxed);
            const UINT64 pg = slots_[i].peerGen.load(std::memory_order_relaxed);
            const UINT64 mg = slots_[i].mapGen.load(std::memory_order_relaxed);
            if (slots_[i].state.load(std::memory_order_acquire) != 2u) {
                continue;
            }
            if (b >= 0x10000ull && b != srcBase && s == srcSize) {
                if (pg != 0ull) {
                    const UINT64 curPg = pc_compat::mapped_identity::LogicalPoolPeerGeneration(b);
                    if (curPg == pg) {
                        outPeerBase = b;
                        if (outVerifiedPeerGen) *outVerifiedPeerGen = curPg;
                        return true;
                    }
                    // Peer pool's own peerGen may have moved due to srcBase's poolMapGen;
                    // caller falls back to live ClassifyAliasRange verification.
                    outPeerBase = b;
                    return true;
                }
                if (curMapGen != 0ull && mg == curMapGen) {
                    outPeerBase = b;
                    return true;
                }
            }
        }
        return false;
    }

private:
    struct Slot {
        std::atomic<uint32_t> state{0u};
        std::atomic<uint32_t> hasLogicalPeer{0u};
        std::atomic<UINT64> base{0ull};
        std::atomic<UINT64> size{0ull};
        std::atomic<UINT64> peerGen{0ull};
        std::atomic<UINT64> mapGen{0ull};
    };
    std::array<Slot, kSlots> slots_{};
    std::atomic<size_t> nextOverwrite_{0u};
};

inline AliasRangeSafety ClassifyAliasRange(
    UINT64 startVa, UINT64 byteSize, UINT64& outPeerPoolBase, UINT64& outPeerPoolSize,
    bool* outHasLogicalPeer = nullptr, UINT64* outRegionEnd = nullptr,
    bool* outFromWin32Private = nullptr) noexcept
{
    outPeerPoolBase = 0ull;
    outPeerPoolSize = 0ull;
    if (outHasLogicalPeer) *outHasLogicalPeer = false;
    if (outRegionEnd) *outRegionEnd = 0ull;
    if (outFromWin32Private) *outFromWin32Private = false;
    if (startVa < 0x10000ull || byteSize == 0ull || byteSize > UINT64_MAX - startVa) {
        return AliasRangeSafety::Unsafe;
    }
    const UINT64 curMapGen = pc_compat::mapped_identity::MappingGeneration();
    XMEM_COMPAT_REGION_METADATA meta{};
    if (!FastXMemRegionMetaCache::Instance().Lookup(startVa, byteSize, curMapGen, meta)) {
        static std::atomic<PfnXMemCompatQueryRegionMetadata> s_query{nullptr};
        auto fn = s_query.load(std::memory_order_acquire);
        if (!fn) {
            if (const HMODULE mod = ::GetModuleHandleW(L"xmem.dll")) {
                fn = reinterpret_cast<PfnXMemCompatQueryRegionMetadata>(
                    ::GetProcAddress(mod, "XMemCompatQueryRegionMetadata"));
                if (fn) {
                    s_query.store(fn, std::memory_order_release);
                }
            }
        }
        if (!fn) {
            return AliasRangeSafety::Unsafe;
        }
        if (!fn(startVa, &meta)) {
            // Ordinary Win32 MEM_COMMIT | MEM_PRIVATE memory (not tracked in XMem's
            // virtualRegions, placeholderRegions, or activeMappings) has zero XMem
            // physical aliases until a placeholder pool or external mapping is created.
            MEMORY_BASIC_INFORMATION mbi{};
            if (::VirtualQuery(reinterpret_cast<LPCVOID>(static_cast<UINT_PTR>(startVa)), &mbi, sizeof(mbi)) != 0u &&
                mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE) {
                const UINT64 mbiBase = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(mbi.BaseAddress));
                const UINT64 mbiSize = static_cast<UINT64>(mbi.RegionSize);
                if (mbiBase >= 0x10000ull && mbiBase <= startVa && mbiSize > (startVa - mbiBase)) {
                    if (outRegionEnd) {
                        *outRegionEnd = (mbiSize <= UINT64_MAX - mbiBase) ? (mbiBase + mbiSize) : UINT64_MAX;
                    }
                    if (outFromWin32Private) {
                        *outFromWin32Private = true;
                    }
                    if (byteSize <= (mbiSize - (startVa - mbiBase))) {
                        outPeerPoolBase = mbiBase;
                        outPeerPoolSize = mbiSize;
                        return AliasRangeSafety::PrivateVirtualNoAlias;
                    }
                }
            }
            return AliasRangeSafety::Unsafe;
        }
        const UINT64 postMapGen = pc_compat::mapped_identity::MappingGeneration();
        if (postMapGen == curMapGen && curMapGen != 0ull) {
            FastXMemRegionMetaCache::Instance().Store(startVa, byteSize, curMapGen, meta);
        }
    }
    if (meta.mappingCategory == XMEM_COMPAT_MAPPING_UNKNOWN) {
        return AliasRangeSafety::Unsafe;
    }
    if (outRegionEnd && meta.regionBase <= startVa && meta.regionSize > (startVa - meta.regionBase)) {
        *outRegionEnd = (meta.regionSize <= UINT64_MAX - meta.regionBase)
            ? (meta.regionBase + meta.regionSize) : UINT64_MAX;
    }
    const bool coversFull =
        meta.regionBase <= startVa &&
        meta.regionSize > (startVa - meta.regionBase) &&
        byteSize <= (meta.regionSize - (startVa - meta.regionBase));
    if (!coversFull) {
        return AliasRangeSafety::Unsafe;
    }
    const bool hasLogicalPeer = (meta.flags & XMEM_COMPAT_REGION_FLAG_HAS_LOGICAL_POOL_PEER) != 0u;
    if (outHasLogicalPeer) {
        *outHasLogicalPeer = hasLogicalPeer;
    }
    if (meta.mappingCategory == XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED) {
        if (meta.regionBase >= 0x10000ull && meta.regionSize != 0ull) {
            outPeerPoolBase = meta.regionBase;
            outPeerPoolSize = meta.regionSize;
            ObservedManagedPoolRegistry::Instance().Observe(
                meta.regionBase, meta.regionSize, hasLogicalPeer, curMapGen);
            return AliasRangeSafety::ManagedPoolUnmapped;
        }
        return AliasRangeSafety::Unsafe;
    }
    if (meta.mappingCategory == XMEM_COMPAT_MAPPING_MANAGED_POOL_DIRECT) {
        outPeerPoolBase = meta.regionBase;
        outPeerPoolSize = meta.regionSize;
        ObservedManagedPoolRegistry::Instance().Observe(
            meta.regionBase, meta.regionSize, hasLogicalPeer, curMapGen);
        return AliasRangeSafety::ManagedPoolDirect;
    }
    if (meta.mappingCategory == XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS) {
        outPeerPoolBase = meta.regionBase;
        outPeerPoolSize = meta.regionSize;
        ObservedManagedPoolRegistry::Instance().Observe(
            meta.regionBase, meta.regionSize, hasLogicalPeer, curMapGen);
        return AliasRangeSafety::ManagedPoolAlias;
    }
    if (meta.mappingCategory == XMEM_COMPAT_MAPPING_PRIVATE_VIRTUAL ||
        meta.mappingCategory == XMEM_COMPAT_MAPPING_XMEM_ALLOC_VIRTUAL) {
        outPeerPoolBase = meta.regionBase;
        outPeerPoolSize = meta.regionSize;
        return AliasRangeSafety::PrivateVirtualNoAlias;
    }
    return AliasRangeSafety::DirectNoPool;
}

inline bool QueryCmdXMemSectionEpochSetSubrange(
    UINT64 startVa, UINT64 byteSize, CmdXMemSectionEpochSet& ioSet, unsigned depth) noexcept
{
    if (byteSize == 0ull || startVa < 0x10000ull || byteSize > UINT64_MAX - startVa) {
        return false;
    }
    CmdXMemSectionEpochToken tok{};
    if (QueryCmdXMemSectionEpoch(startVa, byteSize, tok)) {
        return ioSet.TryAdd(tok);
    }
    if (depth == 0u || byteSize <= 65536ull || ioSet.count >= CmdXMemSectionEpochSet::kMaxTokens) {
        return false;
    }
    const UINT64 half = (byteSize >> 1u) & ~65535ull;
    if (half == 0ull || half >= byteSize) {
        return false;
    }
    return QueryCmdXMemSectionEpochSetSubrange(startVa, half, ioSet, depth - 1u) &&
           QueryCmdXMemSectionEpochSetSubrange(startVa + half, byteSize - half, ioSet, depth - 1u);
}

inline bool QueryCmdXMemSectionEpochSet(
    UINT64 startVa, UINT64 byteSize, CmdXMemSectionEpochSet& outSet) noexcept
{
    outSet = {};
    if (startVa < 0x10000ull || byteSize == 0ull || byteSize > UINT64_MAX - startVa) {
        return false;
    }
    UINT64 peerPoolBase = 0ull;
    UINT64 peerPoolSize = 0ull;
    const AliasRangeSafety safety =
        ClassifyAliasRange(startVa, byteSize, peerPoolBase, peerPoolSize);
    if (safety == AliasRangeSafety::Unsafe ||
        safety == AliasRangeSafety::ManagedPoolAlias ||
        safety == AliasRangeSafety::ManagedPoolUnmapped) {
        return false;
    }
    if (safety == AliasRangeSafety::PrivateVirtualNoAlias) {
        // A live MEM_PRIVATE range has zero section backing and is disjoint from all
        // existing fast placeholder pools; any future alias after VirtualFree must either
        // register a new placeholder pool (g_placeholderPoolTopoGen) or map an external/
        // non-fast view (g_nonFastPoolMapGen / g_aliasTopologyMutationGen), all covered
        // lock-free by LogicalPoolPeerGeneration(0) (deduplicated across multi-chunk spans).
        const UINT64 prePeerGen = pc_compat::mapped_identity::LogicalPoolPeerGeneration(0ull);
        if (prePeerGen == 0ull || (prePeerGen & 0x8000000000000000ull) != 0ull) {
            return false;
        }
        if (!outSet.TryAddPeerGuard(0ull, 0ull, prePeerGen)) {
            outSet = {};
            return false;
        }
        outSet.privateNoAliasGuard = true;
        if (pc_compat::mapped_identity::LogicalPoolPeerGeneration(0ull) != prePeerGen) {
            outSet = {};
            return false;
        }
        return true;
    }
    UINT64 prePeerGen = 0ull;
    if (safety == AliasRangeSafety::ManagedPoolDirect) {
        prePeerGen = pc_compat::mapped_identity::LogicalPoolPeerGeneration(peerPoolBase);
        // Zero indicates an active mapping batch or topology contention; bit 63 indicates
        // fallback to global stable mapping generation (no benefit over xmemMapGen).
        if (prePeerGen == 0ull || (prePeerGen & 0x8000000000000000ull) != 0ull) {
            return false;
        }
    }
    const auto finalizePeerGuard = [&]() noexcept -> bool {
        if (outSet.Empty()) {
            return false;
        }
        if (safety == AliasRangeSafety::ManagedPoolDirect) {
            const UINT64 postPeerGen =
                pc_compat::mapped_identity::LogicalPoolPeerGeneration(peerPoolBase);
            if (postPeerGen != prePeerGen ||
                !outSet.TryAddPeerGuard(peerPoolBase, peerPoolSize, prePeerGen)) {
                outSet = {};
                return false;
            }
        }
        return true;
    };
    constexpr UINT64 kMaxSingleTokenBytes = 256ull * 1024ull * 1024ull;
    if (byteSize <= kMaxSingleTokenBytes) {
        CmdXMemSectionEpochToken tok{};
        if (QueryCmdXMemSectionEpoch(startVa, byteSize, tok)) {
            if (!outSet.TryAdd(tok)) {
                outSet = {};
                return false;
            }
            return finalizePeerGuard();
        }
        // Only split across section boundaries when the first 4 KiB page IS directly mapped
        // in XMem (avoids extra mappingLock probes on MEM_PRIVATE or unmapped placeholder VAs).
        if (byteSize <= (4ull * 1024ull * 1024ull) && byteSize > 65536ull) {
            CmdXMemSectionEpochToken headProbe{};
            if (QueryCmdXMemSectionEpoch(startVa, 4096ull, headProbe)) {
                const UINT64 half = (byteSize >> 1u) & ~65535ull;
                if (half > 0ull && half < byteSize &&
                    QueryCmdXMemSectionEpochSetSubrange(startVa, half, outSet, 2u) &&
                    QueryCmdXMemSectionEpochSetSubrange(startVa + half, byteSize - half, outSet, 2u)) {
                    return finalizePeerGuard();
                }
                outSet = {};
            }
        }
        return false;
    }
    // Support contiguous >256 MiB..1 GiB direct-mapped buffers using up to 4 x 256 MiB tokens.
    if (byteSize > kMaxSingleTokenBytes * CmdXMemSectionEpochSet::kMaxTokens) {
        return false;
    }
    UINT64 cur = startVa;
    UINT64 rem = byteSize;
    while (rem > 0ull) {
        const UINT64 step = (std::min)(rem, kMaxSingleTokenBytes);
        CmdXMemSectionEpochToken tok{};
        if (!QueryCmdXMemSectionEpoch(cur, step, tok) || !outSet.TryAdd(tok)) {
            outSet = {};
            return false;
        }
        cur += step;
        rem -= step;
    }
    return finalizePeerGuard();
}

// Sharded 64 KiB page writability cache (zero COM refs) to eliminate repeated
// TranslateScarlettUmaAlias + VirtualQuery calls across shifting ring offsets
// inside multi-page demand-commit sections.
class VerifiedWritablePageCache final {
public:
    static constexpr size_t kShards = 64u;
    static constexpr size_t kSets = 16u;
    static constexpr size_t kWays = 4u;

    static VerifiedWritablePageCache& Instance() noexcept
    {
        static auto* s_inst = new VerifiedWritablePageCache();
        return *s_inst;
    }

    bool IsRangeVerified(UINT64 startVa, UINT64 len, UINT64 curMapGen) const noexcept
    {
        if (startVa < 0x10000ull || len == 0ull || len > UINT64_MAX - startVa) {
            return false;
        }
        const UINT64 firstPage = startVa & ~0xFFFFull;
        const UINT64 lastPage = (startVa + len - 1ull) & ~0xFFFFull;
        if (((lastPage - firstPage) >> 16u) >= 64u) {
            return false;
        }
        for (UINT64 p = firstPage; ; p += 0x10000ull) {
            const uint64_t h = (p >> 16u) * 11400714819323198485ull;
            auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
            const size_t setIdx = static_cast<size_t>(h >> 54u) & (kSets - 1u);
            bool hit = false;
            {
                SrwSharedGuard lock(shard.lock);
                for (const auto& e : shard.sets[setIdx]) {
                    if (!e.valid || e.pageBase != p) continue;
                    const bool ok = e.hasSectionEpoch
                        ? IsCmdXMemSectionUnchanged(e.sectionEpoch)
                        : (e.xmemMapGen == curMapGen && curMapGen != 0ull);
                    if (ok) {
                        hit = true;
                        break;
                    }
                }
            }
            if (!hit) {
                return false;
            }
            if (p == lastPage) {
                break;
            }
        }
        return true;
    }

    void InvalidateRange(UINT64 startVa, UINT64 len) noexcept
    {
        if (startVa < 0x10000ull || len == 0ull || len > UINT64_MAX - startVa) {
            return;
        }
        const UINT64 firstPage = startVa & ~0xFFFFull;
        const UINT64 lastPage = (startVa + len - 1ull) & ~0xFFFFull;
        if (((lastPage - firstPage) >> 16u) >= 64u) {
            return;
        }
        for (UINT64 p = firstPage; ; p += 0x10000ull) {
            const uint64_t h = (p >> 16u) * 11400714819323198485ull;
            auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
            const size_t setIdx = static_cast<size_t>(h >> 54u) & (kSets - 1u);
            SrwExclusiveGuard lock(shard.lock);
            for (auto& e : shard.sets[setIdx]) {
                if (e.valid && e.pageBase == p) {
                    e.valid = false;
                }
            }
            if (p == lastPage) {
                break;
            }
        }
    }

    void MarkPageVerified(UINT64 pageBase, UINT64 curMapGen, const CmdXMemSectionEpochToken* secTok) noexcept
    {
        if (pageBase < 0x10000ull) return;
        pageBase &= ~0xFFFFull;
        CmdXMemSectionEpochToken tok{};
        bool hasTok = false;
        if (secTok && secTok->sectionSlotId != 0u && secTok->chunkCount != 0u) {
            tok = *secTok;
            hasTok = true;
        } else {
            hasTok = QueryCmdXMemSectionEpoch(pageBase, 0x10000ull, tok);
        }
        // Only cache XMem section-epoch-backed pages: ordinary MEM_PRIVATE pages can
        // be VirtualFree(MEM_DECOMMIT)'d without bumping xmemMapGen.
        if (!hasTok) {
            return;
        }
        const uint64_t h = (pageBase >> 16u) * 11400714819323198485ull;
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 54u) & (kSets - 1u);
        SrwExclusiveGuard lock(shard.lock);
        auto& ways = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].valid && ways[w].pageBase == pageBase) {
                ways[w] = Entry{pageBase, curMapGen, tok, hasTok, true};
                return;
            }
        }
        const size_t victim = static_cast<size_t>(shard.nextWay[setIdx]++ & (kWays - 1u));
        ways[victim] = Entry{pageBase, curMapGen, tok, hasTok, true};
    }

private:
    struct Entry {
        UINT64 pageBase = 0ull;
        UINT64 xmemMapGen = 0ull;
        CmdXMemSectionEpochToken sectionEpoch{};
        bool hasSectionEpoch = false;
        bool valid = false;
    };
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) Shard {
        mutable SRWLOCK lock = SRWLOCK_INIT;
        std::array<std::array<Entry, kWays>, kSets> sets{};
        std::array<uint8_t, kSets> nextWay{};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    mutable std::array<Shard, kShards> shards_{};
};

// Fast single-call XMem metadata lookup for readback eligibility/accessibility.
// Uses FastXMemRegionMetaCache to avoid repeated contended XMem mappingLock lookups
// across ring-buffer offsets in the same XMem region.
FastXMemReadbackProbe ProbeFastXMemRegionForReadback(
    UINT64 address, UINT64 bytes,
    CmdXMemSectionEpochToken* outSecTok = nullptr,
    bool* outHasSecTok = nullptr) noexcept
{
    if (outHasSecTok) *outHasSecTok = false;
    FastXMemReadbackProbe out{};
    if (address < 0x10000ull || bytes == 0ull || bytes > UINT64_MAX - address) {
        return out;
    }
    const UINT64 curMapGen = pc_compat::mapped_identity::MappingGeneration();
    XMEM_COMPAT_REGION_METADATA first{};
    if (!FastXMemRegionMetaCache::Instance().Lookup(
            address, bytes, curMapGen, first, outSecTok, outHasSecTok)) {
        static std::atomic<PfnXMemCompatQueryRegionMetadata> s_cachedQuery{nullptr};
        PfnXMemCompatQueryRegionMetadata query = s_cachedQuery.load(std::memory_order_acquire);
        if (!query) {
            if (const HMODULE mod = GetModuleHandleW(L"xmem.dll")) {
                query = reinterpret_cast<PfnXMemCompatQueryRegionMetadata>(
                    GetProcAddress(mod, "XMemCompatQueryRegionMetadata"));
                if (query) {
                    s_cachedQuery.store(query, std::memory_order_release);
                }
            }
        }
        if (!query) {
            return out;
        }
        if (!query(address, &first)) {
            return out;
        }
        const UINT64 postMapGen = pc_compat::mapped_identity::MappingGeneration();
        if (postMapGen == curMapGen && curMapGen != 0ull) {
            FastXMemRegionMetaCache::Instance().Store(
                address, bytes, curMapGen, first, outSecTok, outHasSecTok);
        }
    }
    const auto category = pc_compat::ConvertXMemCompatMappingCategory(first.mappingCategory);
    pc_compat::ScarlettXMemRegionMetadata meta{};
    meta.hasXMemFlags = first.xmemFlags != 0ull;
    meta.xmemFlags = first.xmemFlags;
    meta.hasPhysicalFlags = first.physicalFlags != 0ull;
    meta.physicalFlags = first.physicalFlags;
    meta.hasOriginalProtect = first.originalProtect != 0u;
    meta.originalProtect = first.originalProtect;
    meta.hasOriginalAllocType = first.originalAllocType != 0u;
    meta.originalAllocType = first.originalAllocType;
    meta.hasMemoryType = first.memoryType != XMEM_COMPAT_MEMORY_TYPE_NONE;
    meta.memoryType = static_cast<pc_compat::ScarlettXAllocMemoryType>(first.memoryType);
    meta.regionFlags = first.flags;
    meta.regionBase = first.regionBase;
    meta.regionSize = first.regionSize;
    meta.mappingCategory = category;
    out.sem = pc_compat::DecodeScarlettXMemSemantics(meta);
    out.mappingCategory = category;
    out.hasMetadata = true;
    out.isPrivateCommitted =
        (category == pc_compat::ScarlettPhysicalMappingCategory::PrivateCommitted);
    out.isNonStreamingCategory =
        out.isPrivateCommitted ||
        (category == pc_compat::ScarlettPhysicalMappingCategory::StaticGraphicsSection);
    out.gpuOptimalFromReservation =
        (first.xmemFlags != 0ull) || (first.memoryType != XMEM_COMPAT_MEMORY_TYPE_NONE);

    const bool coversFullRange =
        first.regionBase <= address &&
        first.regionSize > (address - first.regionBase) &&
        bytes <= (first.regionSize - (address - first.regionBase));
    out.coversFullRange = coversFullRange;
    const bool liveCommitted =
        (first.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
        (first.flags & XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP) == 0u;
    const bool validCategory =
        category == pc_compat::ScarlettPhysicalMappingCategory::PrivateCommitted ||
        category == pc_compat::ScarlettPhysicalMappingCategory::StaticGraphicsSection ||
        category == pc_compat::ScarlettPhysicalMappingCategory::DynamicPhysicalPool ||
        category == pc_compat::ScarlettPhysicalMappingCategory::AliasedPhysicalSection;
    const bool isPhysicalDirectMap =
        category == pc_compat::ScarlettPhysicalMappingCategory::StaticGraphicsSection ||
        category == pc_compat::ScarlettPhysicalMappingCategory::DynamicPhysicalPool ||
        category == pc_compat::ScarlettPhysicalMappingCategory::AliasedPhysicalSection;
    constexpr DWORD kGpuRoOrExecMask = 0x00001000u | 0x00004000u | 0x00008000u;
    constexpr DWORD kGpuRwMask = 0x00002000u | 0x00010000u;
    const bool explicitGpuRoOrExec =
        ((first.originalProtect & kGpuRoOrExecMask) != 0u) &&
        ((first.originalProtect & kGpuRwMask) == 0u);
    const bool gpuWritable =
        !explicitGpuRoOrExec &&
        !(out.sem.gpuReadOnlyKnown && !out.sem.gpuWriteAllowedKnown) &&
        !out.sem.gpuNoAccessKnown;
    out.fullRangeGpuWritable = coversFullRange && gpuWritable;
    // Managed placeholder pools store the placeholder's PAGE_NOACCESS in originalProtect
    // even when a live committed directMap is mapped PAGE_READWRITE; only reject explicit
    // CPU read-only protections on physical direct maps.
    const bool protAllowsWrite =
        IsOriginalProtectWritableOrUnrestricted(first.originalProtect) ||
        (isPhysicalDirectMap && ((first.originalProtect & 0xFFu) == PAGE_NOACCESS));
    // Demand-commit sections only check the first page in XMemCompatQueryRegionMetadata;
    // multi-page spans verify all pages on first slow-path capture and cache the template.
    const bool isDemandCommit =
        (first.flags & XMEM_COMPAT_REGION_FLAG_DEMAND_COMMIT) != 0u;
    const bool singlePage4k =
        ((address >> 12u) == ((address + (bytes - 1ull)) >> 12u));
    out.protAllowsWrite = protAllowsWrite;
    out.isDemandCommit = isDemandCommit;
    out.singlePage4k = singlePage4k;
    // XMemCompatQueryRegionMetadata only probes the first byte (address) while
    // returning the enclosing virtual/placeholder regionSize; only confirm full
    // committed writability without page-walk when the span stays within one 4 KiB page.
    out.confirmedCommittedWritable =
        coversFullRange &&
        liveCommitted &&
        validCategory &&
        gpuWritable &&
        protAllowsWrite &&
        singlePage4k;
    return out;
}

bool IsUmaCopyRangeAccessible(UINT64 base, UINT64 len, bool needWrite) noexcept
{
    if (pc_compat::mapped_identity::VerifyCpuRangeAccess(base, len, needWrite)) {
        return true;
    }
    if (!needWrite || !pc_compat::ScarlettReadOnlyPageGuard::IsEnabled() ||
        base < 0x10000ull || len == 0ull || len > UINTPTR_MAX - base) {
        return false;
    }
    // A page temporarily armed PAGE_READONLY by our own ScarlettReadOnlyPageGuard is
    // logically PAGE_READWRITE (the VEH restores PAGE_READWRITE on CPU writes, and
    // PlacedBufferReadback::Publish explicitly disarms before writing back GPU data).
    const auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    const UINT64 end = base + len;
    for (UINT64 cur = base; cur < end; ) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!::VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(cur)), &mbi, sizeof(mbi)) ||
            mbi.State != MEM_COMMIT) {
            return false;
        }
        const UINT64 mbiBase = reinterpret_cast<UINT_PTR>(mbi.BaseAddress);
        if (mbi.RegionSize > UINTPTR_MAX - mbiBase || mbiBase + mbi.RegionSize <= cur) {
            return false;
        }
        const UINT64 stepEnd = (std::min)(end, mbiBase + mbi.RegionSize);
        if (!pc_compat::mapped_identity::IsProtectionWritable(mbi.Protect)) {
            if ((mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) != 0u ||
                (mbi.Protect & 0xFFu) != PAGE_READONLY) {
                return false;
            }
            const UINT64 firstPg = cur & ~0xFFFFull;
            const UINT64 lastPg = (stepEnd - 1ull) & ~0xFFFFull;
            for (UINT64 pg = firstPg; ; pg += 0x10000ull) {
                if (!roGuard.QueryPageState(pg).armed) {
                    MEMORY_BASIC_INFORMATION retryMbi{};
                    if (!::VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(pg)), &retryMbi, sizeof(retryMbi)) ||
                        retryMbi.State != MEM_COMMIT ||
                        !pc_compat::mapped_identity::IsProtectionWritable(retryMbi.Protect)) {
                        return false;
                    }
                }
                if (pg == lastPg) {
                    break;
                }
            }
        }
        cur = stepEnd;
    }
    return true;
}

bool IsScarlettUmaRangeAccessible(UINT64 rawBase, UINT64 offset, UINT64 len, bool needWrite) noexcept
{
    if (rawBase == 0ull || len == 0ull ||
        offset > UINTPTR_MAX - rawBase || len > UINTPTR_MAX - (rawBase + offset)) {
        return false;
    }
    const UINT64 rawStart = rawBase + offset;
    const UINT64 rawEndLast = rawStart + (len - 1ull);
    if ((rawStart >> 16) == (rawEndLast >> 16)) {
        const UINT64 tAddr = pc_compat::TranslateScarlettUmaAlias(rawStart);
        return tAddr != 0ull && len <= UINTPTR_MAX - tAddr &&
               IsUmaCopyRangeAccessible(tAddr, len, needWrite);
    }
    UINT64 curRaw = rawStart;
    UINT64 rem = len;
    while (rem > 0ull) {
        const UINT64 pageRem = 0x10000ull - (curRaw & 0xFFFFull);
        const UINT64 chunk = (rem < pageRem) ? rem : pageRem;
        const UINT64 tChunk = pc_compat::TranslateScarlettUmaAlias(curRaw);
        if (tChunk == 0ull || chunk > UINTPTR_MAX - tChunk ||
            !IsUmaCopyRangeAccessible(tChunk, chunk, needWrite)) {
            return false;
        }
        curRaw += chunk;
        rem -= chunk;
    }
    return true;
}

bool IsScarlettUmaRangeAccessibleCached(
    UINT64 rawBase,
    UINT64 offset,
    UINT64 len,
    UINT64 curMapGen,
    const CmdXMemSectionEpochToken* secTok) noexcept
{
    if (rawBase == 0ull || len == 0ull ||
        offset > UINTPTR_MAX - rawBase || len > UINTPTR_MAX - (rawBase + offset)) {
        return false;
    }
    const UINT64 rawStart = rawBase + offset;
    auto& cache = VerifiedWritablePageCache::Instance();
    if (cache.IsRangeVerified(rawStart, len, curMapGen)) {
        return true;
    }
    if (!IsScarlettUmaRangeAccessible(rawBase, offset, len, true)) {
        return false;
    }
    const UINT64 rawEnd = rawStart + len;
    const UINT64 firstPage = rawStart & ~0xFFFFull;
    const UINT64 lastPage = (rawEnd - 1ull) & ~0xFFFFull;
    if (((lastPage - firstPage) >> 16u) < 64u) {
        for (UINT64 p = firstPage; ; p += 0x10000ull) {
            const bool fullPageAlreadyChecked = (p >= rawStart) && (p + 0x10000ull <= rawEnd);
            if (fullPageAlreadyChecked || IsScarlettUmaRangeAccessible(p, 0ull, 0x10000ull, true)) {
                cache.MarkPageVerified(p, curMapGen, (firstPage == lastPage) ? secTok : nullptr);
            }
            if (p == lastPage) {
                break;
            }
        }
    }
    return true;
}

// 4 MiB chunk-scoped cache proving that a live binding's canonical guest VA chunks
// have ZERO XMem physical aliases (and optionally zero overlapping D3D12 registry buffers).
// Works for BOTH single-binding and multi-binding/projected buffers across bounded ring
// offsets AND full-buffer unbounded writes (up to 1 GiB) with zero COM refs.
class XMemNoPhysicalAliasChunkCache final {
public:
    static constexpr UINT64 kChunkBytes = 4ull * 1024ull * 1024ull;
    static constexpr size_t kMaxChunksPerQuery = 1024u; // 4 GiB
    static constexpr size_t kMaxCachedSpansPerChunk = 512u;
    static constexpr size_t kShards = 64u;
    static constexpr size_t kSetsPerShard = 64u;
    static constexpr size_t kWays = 4u;

    using SpanList = std::vector<XMemCompatPhysicalAliasSpan>;
    using SpanListPtr = std::shared_ptr<const SpanList>;

    struct CheckResult {
        bool allXmemCached = false;
        bool xmemUnaliased = false;
        bool hasKnownAlias = false;
        bool hasCachedAliases = false;
        bool registryUnaliased = false;
        bool usedSectionEpoch = false;
        bool sectionEpochsComplete = false;
        CmdXMemSectionEpochSet sectionEpochs{};
        SpanListPtr aliasSpans{};
    };

    static constexpr uint8_t kChunkEmpty = 0u;
    static constexpr uint8_t kChunkUnaliased = 1u;
    static constexpr uint8_t kChunkHasAlias = 2u;

    static XMemNoPhysicalAliasChunkCache& Instance() noexcept
    {
        static auto* s_inst = new XMemNoPhysicalAliasChunkCache();
        return *s_inst;
    }

    static bool AppendClippedChunkSpans(
        UINT64 chunkBegin,
        const SpanList& chunkSpans,
        UINT64 queryStart,
        UINT64 queryEnd,
        SpanList& outSpans) noexcept
    {
        if (queryEnd <= queryStart) {
            return true;
        }
        try {
            for (const auto& s : chunkSpans) {
                const UINT64 sLo = chunkBegin + s.sourceOffset;
                const UINT64 sHi = sLo + s.bytes;
                const UINT64 ovLo = (std::max)(sLo, queryStart);
                const UINT64 ovHi = (std::min)(sHi, queryEnd);
                if (ovLo < ovHi) {
                    outSpans.push_back(XMemCompatPhysicalAliasSpan{
                        ovLo - queryStart,
                        s.aliasVa + (ovLo - sLo),
                        ovHi - ovLo});
                }
            }
            return true;
        } catch (...) {
            return false;
        }
    }

    static bool ExtractChunkLocalSpans(
        UINT64 chunkBegin,
        UINT64 chunkEnd,
        UINT64 queryStart,
        std::span<const XMemCompatPhysicalAliasSpan> querySpans,
        SpanList& outChunkSpans) noexcept
    {
        outChunkSpans.clear();
        if (chunkEnd <= chunkBegin) {
            return true;
        }
        try {
            for (const auto& s : querySpans) {
                const UINT64 sLo = queryStart + s.sourceOffset;
                const UINT64 sHi = sLo + s.bytes;
                const UINT64 ovLo = (std::max)(sLo, chunkBegin);
                const UINT64 ovHi = (std::min)(sHi, chunkEnd);
                if (ovLo < ovHi) {
                    if (outChunkSpans.size() >= kMaxCachedSpansPerChunk) {
                        outChunkSpans.clear();
                        return false;
                    }
                    outChunkSpans.push_back(XMemCompatPhysicalAliasSpan{
                        ovLo - chunkBegin,
                        s.aliasVa + (ovLo - sLo),
                        ovHi - ovLo});
                }
            }
            return true;
        } catch (...) {
            outChunkSpans.clear();
            return false;
        }
    }

    static bool CollectAliasSectionEpochs(
        std::span<const XMemCompatPhysicalAliasSpan> chunkSpans,
        const CmdXMemSectionEpochSet& srcSecEpochs,
        CmdXMemSectionEpochSet& outEpochs) noexcept
    {
        outEpochs = srcSecEpochs;
        if (outEpochs.Empty()) {
            return false;
        }
        const UINT64 curMapGen = pc_compat::mapped_identity::MappingGeneration();
        auto& poolReg = ObservedManagedPoolRegistry::Instance();
        for (const auto& s : chunkSpans) {
            // Fast path: logical peer alias inside a same-size fast placeholder pool
            // (ManagedPoolAlias or ManagedPoolDirect) is already covered by srcSecEpochs'
            // own section tokens + PeerPoolGuard on the source pool (which sums every
            // same-size peer's poolMapGen + topology + non-fast + alias-topology gens),
            // avoiding kMaxTokens overflow on multi-tile 4 MiB chunks.
            if (srcSecEpochs.peerGuardCount > 0u) {
                UINT64 aliasPoolBase = 0ull;
                UINT64 aliasPoolSize = 0ull;
                bool aliasHasPeer = false;
                UINT64 aliasPeerGen = 0ull;
                bool isManagedAliasPool = poolReg.TryFindContainingPool(
                    s.aliasVa, s.bytes, curMapGen, aliasPoolBase, aliasPoolSize, aliasHasPeer, aliasPeerGen);
                if (!isManagedAliasPool) {
                    const AliasRangeSafety aliasSafety =
                        ClassifyAliasRange(s.aliasVa, s.bytes, aliasPoolBase, aliasPoolSize);
                    isManagedAliasPool =
                        (aliasSafety == AliasRangeSafety::ManagedPoolAlias ||
                         aliasSafety == AliasRangeSafety::ManagedPoolDirect ||
                         aliasSafety == AliasRangeSafety::ManagedPoolUnmapped);
                }
                if (isManagedAliasPool) {
                    bool coveredBySrcPeerGuard = false;
                    for (uint8_t gi = 0u; gi < srcSecEpochs.peerGuardCount; ++gi) {
                        const auto& g = srcSecEpochs.peerGuards[gi];
                        if (g.address != 0ull && g.address != aliasPoolBase && g.poolSize == aliasPoolSize) {
                            coveredBySrcPeerGuard = true;
                            break;
                        }
                    }
                    if (coveredBySrcPeerGuard) {
                        continue;
                    }
                }
            }
            CmdXMemSectionEpochSet aliasSet{};
            if (QueryCmdXMemSectionEpochSet(s.aliasVa, s.bytes, aliasSet)) {
                if (!outEpochs.TryMergeFrom(aliasSet)) {
                    outEpochs = {};
                    return false;
                }
                continue;
            }
            outEpochs = {};
            return false;
        }
        return !outEpochs.Empty();
    }

    // Failure reason codes for TryCertifyAliasRange profiling diagnostics.
    static constexpr uint8_t kCertFailNone = 0u;
    static constexpr uint8_t kCertFailUnsafe = 1u;
    static constexpr uint8_t kCertFailPeerGen = 2u;
    static constexpr uint8_t kCertFailNoPeer = 3u;
    static constexpr uint8_t kCertFailSpanOrPost = 4u;

    // Certify [rangeBegin, rangeEnd) together with its observed physical alias spans using
    // lock-free section epoch tokens + peer-pool / alias-topology guards. Supports:
    //  - PrivateVirtualNoAlias (including Win32 MEM_PRIVATE split by RO page guards)
    //  - DirectNoPool (single or multi-view non-placeholder mappings with 0 aliases)
    //  - Solitary ManagedPool* (HAS_LOGICAL_POOL_PEER == 0 with 0 aliases; guarded by
    //    PeerGuard(srcPoolBase) covering g_placeholderPoolTopoGen + g_aliasTopologyMutationGen)
    //  - Paired ManagedPoolDirect / ManagedPoolAlias / ManagedPoolUnmapped via peerPairGuard
    static bool TryCertifyAliasRange(
        UINT64 rangeBegin,
        UINT64 rangeEnd,
        std::span<const XMemCompatPhysicalAliasSpan> localSpans,
        const CmdXMemSectionEpochSet* preQueriedSrcSecSet,
        bool preQueriedAttempted,
        CmdXMemSectionEpochSet& outCombinedSecSet,
        uint8_t* outFailReason = nullptr) noexcept
    {
        outCombinedSecSet = {};
        if (outFailReason) *outFailReason = kCertFailNone;
        const auto failWith = [&](uint8_t reason) noexcept -> bool {
            if (outFailReason) *outFailReason = reason;
            return false;
        };
        if (rangeEnd <= rangeBegin) {
            return failWith(kCertFailUnsafe);
        }
        const UINT64 rangeBytes = rangeEnd - rangeBegin;
        CmdXMemSectionEpochSet srcSecSet{};
        bool hasSrcSec = false;
        if (preQueriedSrcSecSet && !preQueriedSrcSecSet->Empty()) {
            srcSecSet = *preQueriedSrcSecSet;
            hasSrcSec = true;
        } else if (!preQueriedAttempted) {
            hasSrcSec = QueryCmdXMemSectionEpochSet(rangeBegin, rangeBytes, srcSecSet);
        }
        if (hasSrcSec) {
            if (localSpans.empty()) {
                outCombinedSecSet = srcSecSet;
                return true;
            }
            if (srcSecSet.privateNoAliasGuard || srcSecSet.solitaryNoAliasGuard) {
                return failWith(kCertFailSpanOrPost);
            }
            if (CollectAliasSectionEpochs(localSpans, srcSecSet, outCombinedSecSet)) {
                return true;
            }
            return failWith(kCertFailSpanOrPost);
        }

        const auto certifyNonPoolZeroAlias = [&]() noexcept -> bool {
            const UINT64 preBaseGen = pc_compat::mapped_identity::LogicalPoolPeerGeneration(0ull);
            if (preBaseGen == 0ull || (preBaseGen & 0x8000000000000000ull) != 0ull) {
                return failWith(kCertFailPeerGen);
            }
            CmdXMemSectionEpochSet nonPoolSet{};
            if (!nonPoolSet.TryAddPeerGuard(0ull, 0ull, preBaseGen)) {
                return failWith(kCertFailSpanOrPost);
            }
            nonPoolSet.privateNoAliasGuard = true;
            if (pc_compat::mapped_identity::LogicalPoolPeerGeneration(0ull) != preBaseGen) {
                return failWith(kCertFailSpanOrPost);
            }
            outCombinedSecSet = nonPoolSet;
            return true;
        };

        const UINT64 curMapGen = pc_compat::mapped_identity::MappingGeneration();
        auto& poolReg = ObservedManagedPoolRegistry::Instance();
        UINT64 srcPoolBase = 0ull;
        UINT64 srcPoolSize = 0ull;
        bool srcHasLogicalPeer = false;
        UINT64 cachedSrcPeerGen = 0ull;
        AliasRangeSafety srcSafety = AliasRangeSafety::Unsafe;
        bool srcInManagedPool = poolReg.TryFindContainingPool(
            rangeBegin, rangeBytes, curMapGen, srcPoolBase, srcPoolSize, srcHasLogicalPeer, cachedSrcPeerGen);

        const auto isManagedPoolSafety = [](AliasRangeSafety safety) noexcept {
            return safety == AliasRangeSafety::ManagedPoolAlias ||
                   safety == AliasRangeSafety::ManagedPoolDirect ||
                   safety == AliasRangeSafety::ManagedPoolUnmapped;
        };

        if (!srcInManagedPool) {
            UINT64 firstRegionEnd = 0ull;
            bool firstWin32Priv = false;
            srcSafety = ClassifyAliasRange(
                rangeBegin, rangeBytes, srcPoolBase, srcPoolSize,
                &srcHasLogicalPeer, &firstRegionEnd, &firstWin32Priv);
            srcInManagedPool = isManagedPoolSafety(srcSafety);

            if (!srcInManagedPool && localSpans.empty()) {
                if (srcSafety == AliasRangeSafety::PrivateVirtualNoAlias ||
                    srcSafety == AliasRangeSafety::DirectNoPool) {
                    return certifyNonPoolZeroAlias();
                }
                // Handle multi-subregion non-pool spans:
                // (a) Win32 MEM_COMMIT | MEM_PRIVATE split by RO page guards (VirtualQuery walk), or
                // (b) adjacent < 4 MiB DirectNoPool / PrivateVirtual regions (up to 16 regions).
                if (firstWin32Priv && firstRegionEnd > rangeBegin && firstRegionEnd < rangeEnd) {
                    UINT64 cursor = firstRegionEnd;
                    bool allWin32Priv = true;
                    for (unsigned step = 0u; step < 64u && cursor < rangeEnd; ++step) {
                        MEMORY_BASIC_INFORMATION mbi{};
                        if (::VirtualQuery(reinterpret_cast<LPCVOID>(static_cast<UINT_PTR>(cursor)),
                                           &mbi, sizeof(mbi)) == 0u ||
                            mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE) {
                            allWin32Priv = false;
                            break;
                        }
                        const UINT64 mbiBase = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(mbi.BaseAddress));
                        const UINT64 mbiSize = static_cast<UINT64>(mbi.RegionSize);
                        if (mbiBase > cursor || mbiSize == 0ull || mbiSize <= (cursor - mbiBase)) {
                            allWin32Priv = false;
                            break;
                        }
                        const UINT64 stepEnd = (mbiSize <= UINT64_MAX - mbiBase) ? (mbiBase + mbiSize) : UINT64_MAX;
                        if (stepEnd <= cursor) {
                            allWin32Priv = false;
                            break;
                        }
                        cursor = stepEnd;
                    }
                    if (allWin32Priv && cursor >= rangeEnd) {
                        return certifyNonPoolZeroAlias();
                    }
                } else if (firstRegionEnd > rangeBegin && firstRegionEnd < rangeEnd) {
                    UINT64 subBase = 0ull;
                    UINT64 subSize = 0ull;
                    UINT64 subEnd = 0ull;
                    const AliasRangeSafety headSafety = ClassifyAliasRange(
                        rangeBegin, (std::min)(rangeEnd - rangeBegin, firstRegionEnd - rangeBegin),
                        subBase, subSize, nullptr, &subEnd);
                    if (headSafety == AliasRangeSafety::DirectNoPool ||
                        headSafety == AliasRangeSafety::PrivateVirtualNoAlias) {
                        UINT64 cursor = firstRegionEnd;
                        bool allNonPool = true;
                        for (unsigned step = 0u; step < 16u && cursor < rangeEnd; ++step) {
                            UINT64 sB = 0ull, sS = 0ull, sE = 0ull;
                            const AliasRangeSafety st = ClassifyAliasRange(
                                cursor, 4096ull, sB, sS, nullptr, &sE);
                            if ((st != AliasRangeSafety::DirectNoPool &&
                                 st != AliasRangeSafety::PrivateVirtualNoAlias) ||
                                sE <= cursor) {
                                allNonPool = false;
                                break;
                            }
                            cursor = sE;
                        }
                        if (allNonPool && cursor >= rangeEnd) {
                            return certifyNonPoolZeroAlias();
                        }
                    }
                }
                return failWith(kCertFailUnsafe);
            }

            if (!srcInManagedPool) {
                // Sparse managed-pool buffers whose leading page is unmapped outside
                // ObservedManagedPoolRegistry can still be certified when their first live
                // alias span sits inside an enclosing fast placeholder pool.
                const UINT64 probeVa = rangeBegin + localSpans[0].sourceOffset;
                srcInManagedPool = poolReg.TryFindContainingPool(
                    probeVa, 4096ull, curMapGen, srcPoolBase, srcPoolSize, srcHasLogicalPeer, cachedSrcPeerGen);
                if (!srcInManagedPool) {
                    srcSafety = ClassifyAliasRange(probeVa, 4096ull, srcPoolBase, srcPoolSize, &srcHasLogicalPeer);
                    srcInManagedPool = isManagedPoolSafety(srcSafety);
                }
                if (!srcInManagedPool ||
                    srcPoolBase > rangeBegin ||
                    rangeBytes > srcPoolSize ||
                    (rangeBegin - srcPoolBase) > (srcPoolSize - rangeBytes)) {
                    return failWith(kCertFailUnsafe);
                }
            }
        }

        const UINT64 preSrcPeerGen = (cachedSrcPeerGen != 0ull)
            ? cachedSrcPeerGen
            : pc_compat::mapped_identity::LogicalPoolPeerGeneration(srcPoolBase);
        if (preSrcPeerGen == 0ull || (preSrcPeerGen & 0x8000000000000000ull) != 0ull) {
            return failWith(kCertFailPeerGen);
        }

        // Fast solitary placeholder pool with 0 physical aliases: no same-size peer pool
        // exists, so any future alias MUST create a placeholder pool (g_placeholderPoolTopoGen)
        // or map an overlapping section/external view (g_aliasTopologyMutationGen) or non-fast
        // pool (g_nonFastPoolMapGen) -- all guarded lock-free by PeerGuard(srcPoolBase).
        if (localSpans.empty() && !srcHasLogicalPeer) {
            CmdXMemSectionEpochSet solitarySet{};
            if (!solitarySet.TryAddPeerGuard(srcPoolBase, srcPoolSize, preSrcPeerGen)) {
                return failWith(kCertFailSpanOrPost);
            }
            solitarySet.solitaryNoAliasGuard = true;
            if (pc_compat::mapped_identity::LogicalPoolPeerGeneration(srcPoolBase) != preSrcPeerGen) {
                return failWith(kCertFailSpanOrPost);
            }
            outCombinedSecSet = solitarySet;
            return true;
        }

        CmdXMemSectionEpochSet combined{};
        if (!combined.TryAddPeerGuard(srcPoolBase, srcPoolSize, preSrcPeerGen)) {
            return failWith(kCertFailSpanOrPost);
        }
        bool hasOwnPoolMonitor = false;
        for (const auto& s : localSpans) {
            // Pair PeerGuard(srcPoolBase) with PeerGuard(aliasPoolBase) whenever s.aliasVa
            // sits inside a distinct same-size fast placeholder pool. Together those two
            // guards monitor srcPoolBase.poolMapGen, aliasPoolBase.poolMapGen, every other
            // same-size peer pool, pool topology, non-fast pools, and all cross-pool or
            // external aliases (g_aliasTopologyMutationGen) without exhausting kMaxTokens.
            UINT64 aliasPoolBase = 0ull;
            UINT64 aliasPoolSize = 0ull;
            bool aliasHasPeer = false;
            UINT64 aliasCachedPeerGen = 0ull;
            bool aliasInManagedPool = poolReg.TryFindContainingPool(
                s.aliasVa, s.bytes, curMapGen, aliasPoolBase, aliasPoolSize, aliasHasPeer, aliasCachedPeerGen);
            if (!aliasInManagedPool) {
                aliasInManagedPool = isManagedPoolSafety(
                    ClassifyAliasRange(s.aliasVa, s.bytes, aliasPoolBase, aliasPoolSize));
            }
            if (aliasInManagedPool && aliasPoolSize == srcPoolSize) {
                if (aliasPoolBase != srcPoolBase) {
                    if (!hasOwnPoolMonitor) {
                        const UINT64 peerGen = (aliasCachedPeerGen != 0ull)
                            ? aliasCachedPeerGen
                            : pc_compat::mapped_identity::LogicalPoolPeerGeneration(aliasPoolBase);
                        if (peerGen == 0ull || (peerGen & 0x8000000000000000ull) != 0ull ||
                            !combined.TryAddPeerGuard(aliasPoolBase, aliasPoolSize, peerGen)) {
                            return failWith((peerGen == 0ull || (peerGen & 0x8000000000000000ull) != 0ull)
                                ? kCertFailPeerGen : kCertFailSpanOrPost);
                        }
                        hasOwnPoolMonitor = true;
                    }
                    continue;
                }
                // Same-pool alias inside a paired pool is also covered once a same-size
                // peer pool guard watches srcPoolBase.poolMapGen + g_aliasTopologyMutationGen.
                if (srcHasLogicalPeer) {
                    continue;
                }
            }
            CmdXMemSectionEpochSet aliasSet{};
            if (QueryCmdXMemSectionEpochSet(s.aliasVa, s.bytes, aliasSet)) {
                if (!combined.TryMergeFrom(aliasSet)) {
                    return failWith(kCertFailSpanOrPost);
                }
                for (uint8_t gi = 0u; gi < aliasSet.peerGuardCount; ++gi) {
                    const auto& g = aliasSet.peerGuards[gi];
                    if (g.address != 0ull && g.address != srcPoolBase && g.poolSize == srcPoolSize) {
                        hasOwnPoolMonitor = true;
                    }
                }
                continue;
            }
            return failWith(kCertFailSpanOrPost);
        }
        if (!hasOwnPoolMonitor) {
            // 0-alias or same-pool paired ManagedPool range: pair PeerGuard(srcPoolBase) with a
            // live-verified same-size peer fast placeholder pool so all mappings/unmappings
            // in srcPoolBase, the peer pool, all other same-size peers, pool topology, and
            // non-fast/external alias mutations invalidate AllUnchanged().
            UINT64 candidatePeerBase = 0ull;
            UINT64 verifiedPeerGen = 0ull;
            if (!poolReg.TryFindSameSizePeer(
                    srcPoolBase, srcPoolSize, curMapGen, candidatePeerBase, &verifiedPeerGen) &&
                srcSafety == AliasRangeSafety::ManagedPoolAlias) {
                const UINT64 translatedVa = pc_compat::TranslateScarlettUmaAlias(rangeBegin);
                if (translatedVa >= 0x10000ull && translatedVa != rangeBegin) {
                    UINT64 tBase = 0ull;
                    UINT64 tSize = 0ull;
                    if (isManagedPoolSafety(ClassifyAliasRange(translatedVa, 4096ull, tBase, tSize)) &&
                        tBase != srcPoolBase && tSize == srcPoolSize) {
                        candidatePeerBase = tBase;
                    }
                }
            }
            if (candidatePeerBase >= 0x10000ull && candidatePeerBase != srcPoolBase) {
                if (verifiedPeerGen != 0ull && (verifiedPeerGen & 0x8000000000000000ull) == 0ull) {
                    if (combined.TryAddPeerGuard(candidatePeerBase, srcPoolSize, verifiedPeerGen)) {
                        hasOwnPoolMonitor = true;
                    }
                } else {
                    UINT64 verifiedBase = 0ull;
                    UINT64 verifiedSize = 0ull;
                    if (isManagedPoolSafety(ClassifyAliasRange(candidatePeerBase, 4096ull, verifiedBase, verifiedSize)) &&
                        verifiedBase == candidatePeerBase && verifiedSize == srcPoolSize) {
                        const UINT64 peerGen =
                            pc_compat::mapped_identity::LogicalPoolPeerGeneration(candidatePeerBase);
                        if (peerGen != 0ull && (peerGen & 0x8000000000000000ull) == 0ull &&
                            combined.TryAddPeerGuard(candidatePeerBase, srcPoolSize, peerGen)) {
                            hasOwnPoolMonitor = true;
                        }
                    }
                }
            }
        }
        if (hasOwnPoolMonitor && combined.peerGuardCount >= 2u) {
            combined.peerPairGuard = true;
        }
        if (combined.Empty() || !hasOwnPoolMonitor) {
            return failWith(kCertFailNoPeer);
        }
        const UINT64 postSrcPeerGen =
            pc_compat::mapped_identity::LogicalPoolPeerGeneration(srcPoolBase);
        if (postSrcPeerGen != preSrcPeerGen || !combined.AllUnchanged()) {
            return failWith(kCertFailSpanOrPost);
        }
        outCombinedSecSet = combined;
        return true;
    }

    static bool ComputeSingleClampedChunk(
        UINT64 titleStart, UINT64 bytes,
        UINT64 bindingBase, UINT64 bindingWidth,
        UINT64& outChunkBegin, UINT64& outChunkEnd) noexcept
    {
        if (bytes == 0ull || bytes > kChunkBytes || titleStart < bindingBase ||
            bindingWidth == 0ull || bindingWidth > UINT64_MAX - bindingBase ||
            bytes > UINT64_MAX - titleStart) {
            return false;
        }
        const UINT64 titleEnd = titleStart + bytes;
        const UINT64 bindEnd = bindingBase + bindingWidth;
        if (titleEnd > bindEnd) {
            return false;
        }
        const UINT64 alignedBegin = titleStart & ~(kChunkBytes - 1ull);
        if (titleEnd - 1ull >= alignedBegin + kChunkBytes) {
            return false;
        }
        outChunkBegin = (std::max)(alignedBegin, bindingBase);
        outChunkEnd = (std::min)(alignedBegin + kChunkBytes, bindEnd);
        return outChunkEnd > outChunkBegin && (outChunkEnd - outChunkBegin) <= kChunkBytes;
    }

    static bool ComputeChunkBounds(
        UINT64 titleStart, UINT64 bytes,
        UINT64 bindingBase, UINT64 bindingWidth,
        UINT64& outFirstAligned, UINT64& outLastAligned,
        UINT64& outBindEnd, size_t& outChunkCount) noexcept
    {
        if (bytes == 0ull || titleStart < bindingBase ||
            bindingWidth == 0ull || bindingWidth > UINT64_MAX - bindingBase ||
            bytes > UINT64_MAX - titleStart) {
            return false;
        }
        const UINT64 titleEnd = titleStart + bytes;
        const UINT64 bindEnd = bindingBase + bindingWidth;
        if (titleEnd > bindEnd) {
            return false;
        }
        const UINT64 firstAligned = titleStart & ~(kChunkBytes - 1ull);
        const UINT64 lastAligned = (titleEnd - 1ull) & ~(kChunkBytes - 1ull);
        const UINT64 spanChunks = ((lastAligned - firstAligned) / kChunkBytes) + 1ull;
        if (spanChunks == 0ull || spanChunks > kMaxChunksPerQuery) {
            return false;
        }
        outFirstAligned = firstAligned;
        outLastAligned = lastAligned;
        outBindEnd = bindEnd;
        outChunkCount = static_cast<size_t>(spanChunks);
        return true;
    }

    CheckResult LookupChunk(
        UINT64 chunkBegin, UINT64 chunkEnd,
        UINT64 bufMutEpoch, UINT64 curXmemMapGen,
        const ID3D12Resource* excludeNative) const noexcept
    {
        CheckResult out{};
        if (chunkEnd <= chunkBegin) {
            return out;
        }
        const uint64_t h = HashKey(chunkBegin, chunkEnd);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 52u) & (kSetsPerShard - 1u);
        SrwSharedGuard lock(shard.lock);
        for (const auto& e : shard.sets[setIdx]) {
            if (e.status == kChunkEmpty || e.chunkBegin != chunkBegin || e.chunkEnd != chunkEnd) {
                continue;
            }
            const bool xmemOk = e.hasSectionEpoch
                ? e.sectionEpochs.AllUnchanged()
                : (curXmemMapGen != 0ull && e.xmemMapGen == curXmemMapGen);
            if (!xmemOk) {
                continue;
            }
            out.usedSectionEpoch = e.hasSectionEpoch;
            if (e.hasSectionEpoch) {
                out.sectionEpochs = e.sectionEpochs;
                out.sectionEpochsComplete = true;
            }
            if (e.status == kChunkHasAlias) {
                out.hasKnownAlias = true;
                if (e.hasCachedAliasSpans && e.aliasSpans) {
                    out.allXmemCached = true;
                    out.hasCachedAliases = true;
                    out.aliasSpans = e.aliasSpans;
                    if (excludeNative != nullptr &&
                        e.noRegistryOverlap &&
                        e.regBufMutEpoch == bufMutEpoch &&
                        e.regExcludeNative == excludeNative) {
                        out.registryUnaliased = true;
                    }
                }
                return out;
            }
            out.allXmemCached = true;
            out.xmemUnaliased = true;
            if (excludeNative != nullptr &&
                e.noRegistryOverlap &&
                e.regBufMutEpoch == bufMutEpoch &&
                e.regExcludeNative == excludeNative) {
                out.registryUnaliased = true;
            }
            return out;
        }
        return out;
    }

    CheckResult LookupRange(
        UINT64 firstAligned, UINT64 lastAligned,
        UINT64 bindingBase, UINT64 bindEnd,
        UINT64 bufMutEpoch, UINT64 curXmemMapGen,
        const ID3D12Resource* excludeNative,
        UINT64 queryStart = 0ull, UINT64 queryEnd = 0ull,
        SpanList* outClippedSpans = nullptr) const noexcept
    {
        if (outClippedSpans) {
            outClippedSpans->clear();
        }
        CheckResult agg{};
        agg.allXmemCached = true;
        agg.xmemUnaliased = true;
        agg.registryUnaliased = (excludeNative != nullptr);
        agg.usedSectionEpoch = true;
        agg.sectionEpochsComplete = true;
        for (UINT64 a = firstAligned; ; a += XMemNoPhysicalAliasChunkCache::kChunkBytes) {
            const UINT64 cBegin = (std::max)(a, bindingBase);
            const UINT64 cEnd = (std::min)(a + kChunkBytes, bindEnd);
            UINT64 spanOrigin = cBegin;
            auto hit = LookupChunk(cBegin, cEnd, bufMutEpoch, curXmemMapGen, excludeNative);
            if (!hit.allXmemCached && (cBegin != a || cEnd != a + kChunkBytes) &&
                a >= 0x10000ull && a <= UINT64_MAX - kChunkBytes) {
                auto alignedHit = LookupChunk(a, a + kChunkBytes, 0ull, curXmemMapGen, nullptr);
                if (alignedHit.allXmemCached) {
                    hit = std::move(alignedHit);
                    hit.registryUnaliased = false;
                    spanOrigin = a;
                }
            }
            if (!hit.allXmemCached) {
                if (outClippedSpans) {
                    outClippedSpans->clear();
                }
                CheckResult miss{};
                miss.hasKnownAlias = hit.hasKnownAlias;
                return miss;
            }
            if (hit.hasCachedAliases) {
                agg.xmemUnaliased = false;
                agg.hasKnownAlias = true;
                agg.hasCachedAliases = true;
                if (outClippedSpans && hit.aliasSpans &&
                    !AppendClippedChunkSpans(spanOrigin, *hit.aliasSpans, queryStart, queryEnd, *outClippedSpans)) {
                    outClippedSpans->clear();
                    CheckResult miss{};
                    miss.hasKnownAlias = true;
                    return miss;
                }
            }
            if (!hit.registryUnaliased) {
                agg.registryUnaliased = false;
            }
            if (!hit.usedSectionEpoch) {
                agg.usedSectionEpoch = false;
                agg.sectionEpochsComplete = false;
                agg.sectionEpochs = {};
            } else if (agg.sectionEpochsComplete && !agg.sectionEpochs.TryMergeFrom(hit.sectionEpochs)) {
                agg.sectionEpochsComplete = false;
                agg.sectionEpochs = {};
            }
            if (a == lastAligned) {
                break;
            }
        }
        return agg;
    }

    void StoreChunk(
        UINT64 chunkBegin, UINT64 chunkEnd,
        UINT64 curXmemMapGen,
        const CmdXMemSectionEpochSet* secEpochs,
        UINT64 regBufMutEpoch,
        const ID3D12Resource* regExcludeNative,
        bool noRegistryOverlap) noexcept
    {
        StoreChunkInternal(
            chunkBegin, chunkEnd, kChunkUnaliased, curXmemMapGen, secEpochs,
            regBufMutEpoch, regExcludeNative, noRegistryOverlap, {});
    }

    void StoreChunkHasAlias(
        UINT64 chunkBegin, UINT64 chunkEnd,
        UINT64 curXmemMapGen,
        const CmdXMemSectionEpochSet* secEpochs) noexcept
    {
        StoreChunkInternal(
            chunkBegin, chunkEnd, kChunkHasAlias, curXmemMapGen, secEpochs,
            0ull, nullptr, false, {});
    }

    void StoreChunkWithAliases(
        UINT64 chunkBegin, UINT64 chunkEnd,
        UINT64 curXmemMapGen,
        const CmdXMemSectionEpochSet* secEpochs,
        UINT64 regBufMutEpoch,
        const ID3D12Resource* regExcludeNative,
        bool noRegistryOverlap,
        SpanList&& chunkSpans) noexcept
    {
        if (chunkSpans.empty() || chunkSpans.size() > kMaxCachedSpansPerChunk) {
            StoreChunkHasAlias(chunkBegin, chunkEnd, curXmemMapGen, secEpochs);
            return;
        }
        SpanListPtr ptr;
        try {
            ptr = std::make_shared<const SpanList>(std::move(chunkSpans));
        } catch (...) {
            StoreChunkHasAlias(chunkBegin, chunkEnd, curXmemMapGen, secEpochs);
            return;
        }
        StoreChunkInternal(
            chunkBegin, chunkEnd, kChunkHasAlias, curXmemMapGen, secEpochs,
            regBufMutEpoch, regExcludeNative, noRegistryOverlap, std::move(ptr));
    }

private:
    void StoreChunkInternal(
        UINT64 chunkBegin, UINT64 chunkEnd,
        uint8_t status,
        UINT64 curXmemMapGen,
        const CmdXMemSectionEpochSet* secEpochs,
        UINT64 regBufMutEpoch,
        const ID3D12Resource* regExcludeNative,
        bool noRegistryOverlap,
        SpanListPtr aliasSpans) noexcept
    {
        if (chunkEnd <= chunkBegin || status == kChunkEmpty) {
            return;
        }
        const bool hasSec = secEpochs && !secEpochs->Empty();
        if (!hasSec && curXmemMapGen == 0ull) {
            return;
        }
        const uint64_t h = HashKey(chunkBegin, chunkEnd);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 52u) & (kSetsPerShard - 1u);
        Entry entry{};
        entry.chunkBegin = chunkBegin;
        entry.chunkEnd = chunkEnd;
        entry.xmemMapGen = curXmemMapGen;
        if (hasSec) {
            entry.sectionEpochs = *secEpochs;
            entry.hasSectionEpoch = true;
        }
        entry.regBufMutEpoch = regBufMutEpoch;
        entry.regExcludeNative = regExcludeNative;
        const bool canCacheNoReg = (status == kChunkUnaliased) || (status == kChunkHasAlias && aliasSpans != nullptr);
        entry.noRegistryOverlap = canCacheNoReg && (regExcludeNative != nullptr) && noRegistryOverlap;
        entry.hasCachedAliasSpans = (status == kChunkHasAlias) && (aliasSpans != nullptr);
        entry.aliasSpans = std::move(aliasSpans);
        entry.status = status;

        SrwExclusiveGuard lock(shard.lock);
        auto& ways = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].status != kChunkEmpty && ways[w].chunkBegin == chunkBegin && ways[w].chunkEnd == chunkEnd) {
                ways[w] = std::move(entry);
                return;
            }
        }
        const size_t victim = static_cast<size_t>(shard.nextWay[setIdx]++ & (kWays - 1u));
        ways[victim] = std::move(entry);
    }

    struct Entry {
        UINT64 chunkBegin = 0ull;
        UINT64 chunkEnd = 0ull;
        UINT64 xmemMapGen = 0ull;
        CmdXMemSectionEpochSet sectionEpochs{};
        UINT64 regBufMutEpoch = 0ull;
        const ID3D12Resource* regExcludeNative = nullptr;
        SpanListPtr aliasSpans{};
        bool hasSectionEpoch = false;
        bool noRegistryOverlap = false;
        bool hasCachedAliasSpans = false;
        uint8_t status = kChunkEmpty;
    };
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) Shard {
        mutable SRWLOCK lock = SRWLOCK_INIT;
        std::array<std::array<Entry, kWays>, kSetsPerShard> sets{};
        std::array<uint8_t, kSetsPerShard> nextWay{};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    static uint64_t HashKey(UINT64 chunkBegin, UINT64 chunkEnd) noexcept
    {
        return ((chunkBegin >> 16u) * 11400714819323198485ull) ^
               ((chunkEnd >> 16u) * 14029467366897019727ull);
    }
    mutable std::array<Shard, kShards> shards_{};
};

struct PlacedTexReadbackDiagCounters {
    std::atomic<UINT64> calls{0ull};
    std::atomic<UINT64> ok{0ull};
    std::atomic<UINT64> rejNoProxy{0ull};
    std::atomic<UINT64> rejPrelimHeap{0ull};
    std::atomic<UINT64> rejUploadOrHeap{0ull};
    std::atomic<UINT64> rejTooLarge{0ull};
    std::atomic<UINT64> rejPrepare{0ull};
};
PlacedTexReadbackDiagCounters g_placedTexRbDiag{};

bool TryRecordPlacedBufferReadback(
    ScarlettCommandList* list, CommandListCoreSideState* side,
    const D3D12_TEXTURE_COPY_LOCATION& destination,
    UINT dstX, UINT dstY, UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION& source, const D3D12_BOX* sourceBox,
    HRESULT& hr) noexcept
{
    if (!side || destination.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ||
        destination.PlacedFootprint.Footprint.Format == DXGI_FORMAT_UNKNOWN ||
        source.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        return false;
    }
    g_placedTexRbDiag.calls.fetch_add(1ull, std::memory_order_relaxed);
    auto* const titleBuffer = pc_compat::ScarlettResource::TryFromResource(destination.pResource);
    if (!titleBuffer || !titleBuffer->ActiveCpuAddress()) {
        g_placedTexRbDiag.rejNoProxy.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    if (!titleBuffer->IsDefaultHeap()) {
        D3D12_HEAP_PROPERTIES prelimDstHeap{};
        if (FAILED(titleBuffer->GetHeapProperties(&prelimDstHeap, nullptr)) ||
            prelimDstHeap.Type != D3D12_HEAP_TYPE_READBACK) {
            g_placedTexRbDiag.rejPrelimHeap.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
    }
    auto* const dstNative = pc_compat::ScarlettResource::Unwrap(destination.pResource);
    auto* const srcNative = pc_compat::ScarlettResource::Unwrap(source.pResource);
    if (!srcNative || !dstNative || srcNative == dstNative || !list->cachedDesktopDevice) {
        hr = E_INVALIDARG;
        return true;
    }
    const bool projected = titleBuffer->HasBufferProjection();
    // Gen9 footprints are placed on 256-byte title offsets even when their
    // native projection requires a scratch copy to satisfy desktop alignment.
    constexpr UINT64 kScarlettTexturePlacementAlignment = 256ull;
    if (projected && destination.PlacedFootprint.Offset % kScarlettTexturePlacementAlignment != 0ull) {
        hr = E_INVALIDARG;
        return true;
    }
    ComPtr<ID3D12Device> srcDevice;
    ComPtr<ID3D12Device> dstDevice;
    if (FAILED(srcNative->GetDevice(IID_PPV_ARGS(srcDevice.GetAddressOf()))) ||
        FAILED(dstNative->GetDevice(IID_PPV_ARGS(dstDevice.GetAddressOf()))) ||
        srcDevice.Get() != list->cachedDesktopDevice.Get() || srcDevice.Get() != dstDevice.Get()) {
        hr = E_INVALIDARG;
        return true;
    }

    D3D12_HEAP_PROPERTIES dstHeap{};
    D3D12_HEAP_PROPERTIES srcHeap{};
    if (FAILED(GetBufferBackingHeapProperties(*dstNative, &dstHeap, nullptr)) ||
        FAILED(GetBufferBackingHeapProperties(*srcNative, &srcHeap, nullptr)) ||
        IsUploadHeapType(dstHeap.Type) ||
        (!titleBuffer->IsDefaultHeap() && dstHeap.Type != D3D12_HEAP_TYPE_READBACK) ||
        srcHeap.Type == D3D12_HEAP_TYPE_READBACK) {
        g_placedTexRbDiag.rejUploadOrHeap.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    // Guard against over-allocating readback staging for large >= 1 MiB DEFAULT/WC buffers.
    if (dstHeap.Type != D3D12_HEAP_TYPE_READBACK) {
        constexpr UINT64 kMaxDefaultPlacedTexReadbackBytes = 512ull * 1024ull;
        const auto& fp = destination.PlacedFootprint.Footprint;
        const UINT64 estHeight = sourceBox && sourceBox->bottom > sourceBox->top
            ? static_cast<UINT64>(sourceBox->bottom - sourceBox->top)
            : static_cast<UINT64>(fp.Height);
        if (estHeight > 0ull && fp.RowPitch > 0u &&
            (estHeight > kMaxDefaultPlacedTexReadbackBytes / static_cast<UINT64>(fp.RowPitch))) {
            pc_compat::NotePlacedBufferReadbackRejectedTooLarge();
            g_placedTexRbDiag.rejTooLarge.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
    }

    pc_compat::PlacedBufferReadback readback;
    hr = pc_compat::PreparePlacedBufferReadback(
        *srcDevice.Get(), *titleBuffer, *dstNative, *srcNative, destination.PlacedFootprint,
        dstX, dstY, dstZ, source.SubresourceIndex, sourceBox, readback);
    if (hr == S_FALSE) {
        g_placedTexRbDiag.rejPrepare.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    if (FAILED(hr)) {
        return true;
    }
    auto nativeDestination = destination;
    nativeDestination.pResource = dstNative;
    UINT64 nativeDataOffset = readback.destinationOffset;
    if (projected) {
        const UINT64 nativeWidth = dstNative->GetDesc().Width;
        const UINT64 dataSpan = readback.DestinationSpan();
        if (!titleBuffer->TranslateBufferRange(nativeDataOffset, dataSpan) ||
            nativeDataOffset > nativeWidth || dataSpan > nativeWidth - nativeDataOffset) {
            hr = E_INVALIDARG;
            return true;
        }
        const auto& fp = destination.PlacedFootprint.Footprint;
        const UINT pixelBytes = readback.rowBytes / (readback.sourceBox.right - readback.sourceBox.left);
        const UINT64 footprintSpan = static_cast<UINT64>(fp.Height - 1u) * fp.RowPitch +
            static_cast<UINT64>(fp.Width) * pixelBytes;
        UINT64 nativeFootprintOffset = destination.PlacedFootprint.Offset;
        const UINT64 logicalWidth = titleBuffer->ScarlettDesc().Width;
        const bool directlyAddressable =
            nativeFootprintOffset <= logicalWidth && footprintSpan <= logicalWidth - nativeFootprintOffset &&
            titleBuffer->TranslateBufferRange(nativeFootprintOffset, footprintSpan) &&
            nativeFootprintOffset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0ull &&
            nativeFootprintOffset <= nativeWidth && footprintSpan <= nativeWidth - nativeFootprintOffset;
        if (!readback.scratch && !directlyAddressable) {
            // Preparation checked the title-relative footprint. A native
            // projection may require row copies even when that offset aligned.
            const auto scratchDesc = readback.readback->GetDesc();
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            hr = srcDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &scratchDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(readback.scratch.GetAddressOf()));
            if (FAILED(hr)) return true;
        }
        nativeDestination.PlacedFootprint.Offset = nativeFootprintOffset;
    }
    if (!IsScarlettUmaRangeAccessible(reinterpret_cast<UINT_PTR>(readback.titleBacking),
                                     readback.destinationOffset, readback.DestinationSpan(), true)) {
        return false;
    }
    if (!readback.CaptureMappingGeneration()) return false;
    readback.notifyUmaDirtyOnPublish = true;
    try {
        side->placedBufferReadbacks.push_back(std::move(readback));
    } catch (const std::bad_alloc&) {
        hr = E_OUTOFMEMORY;
        return true;
    }
    pc_compat::NotePlacedBufferReadbackQueued();

    const auto& recorded = side->placedBufferReadbacks.back();
    CommonCopyBarrierContext barriers{};
    if (dstHeap.Type != D3D12_HEAP_TYPE_READBACK) {
        barriers.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_DEST, side,
                               list->computeRecording.UmaPoolStateBeforeCopy(dstNative));
    }
    if (HasClearRestoreCommonTag(srcNative, side)) {
        barriers.AddTransition(srcNative, source.SubresourceIndex, D3D12_RESOURCE_STATE_COPY_SOURCE, side);
    }
    CommonCopyBarrierContext::PreSync(list->desktop.Get(), srcNative, true, &barriers);
    if (projected && recorded.scratch) {
        // The queued copy keeps its title offset for CPU publication. The
        // scratch recorder addresses the projected native rows instead.
        auto nativeReadback = recorded;
        nativeReadback.destinationOffset = nativeDataOffset;
        pc_compat::RecordPlacedBufferReadback(
            *list->desktop.Get(), nativeReadback, nativeDestination, dstX, dstY, source.SubresourceIndex);
    } else {
        pc_compat::RecordPlacedBufferReadback(
            *list->desktop.Get(), recorded, nativeDestination, dstX, dstY, source.SubresourceIndex);
    }
    barriers.Restore(list->desktop.Get());
    auto& ownership = pc_compat::GpuWrittenResourceTracker::Instance();
    if (projected && recorded.rowBytes != recorded.titlePitch) {
        for (UINT row = 0u; row < recorded.hostFootprint.Footprint.Height; ++row) {
            const UINT64 rowOffset = nativeDataOffset + static_cast<UINT64>(row) * recorded.titlePitch;
            ownership.MarkWritten(dstNative, rowOffset, rowOffset + recorded.rowBytes);
        }
    } else {
        ownership.MarkWritten(dstNative, nativeDataOffset, nativeDataOffset + recorded.DestinationSpan());
    }
    side->placedBufferReadbacks.back().destinationWriteEpoch = ownership.QueryWriteEpoch(dstNative);
    if (projected) list->NotifyIndirectClampBarrierOrWrite(dstNative);
    g_placedTexRbDiag.ok.fetch_add(1ull, std::memory_order_relaxed);
    g_umaCopySyncTelemetry.texSubSrc.fetch_add(1ull, std::memory_order_relaxed);
    return true;
}

bool CopyFromScarlettUmaCpu(void* dstHost, UINT64 rawSrcBase, UINT64 srcOffset, UINT64 bytes) noexcept
{
    if (!dstHost || rawSrcBase == 0ull || bytes == 0ull ||
        srcOffset > UINTPTR_MAX - rawSrcBase || bytes > UINTPTR_MAX - (rawSrcBase + srcOffset)) {
        return false;
    }
    const UINT64 rawStart = rawSrcBase + srcOffset;
    const UINT64 rawEndLast = rawStart + (bytes - 1ull);
    if ((rawStart >> 16) == (rawEndLast >> 16)) {
        const UINT64 tAddr = pc_compat::TranslateScarlettUmaAlias(rawStart);
        if (tAddr == 0ull || bytes > UINTPTR_MAX - tAddr) {
            return false;
        }
        return FastSehCopyCurrentProcessMemory(
            dstHost,
            reinterpret_cast<const void*>(static_cast<UINT_PTR>(tAddr)),
            static_cast<SIZE_T>(bytes));
    }
    auto* outBytes = static_cast<std::byte*>(dstHost);
    UINT64 curRaw = rawStart;
    UINT64 rem = bytes;
    while (rem > 0ull) {
        const UINT64 pageRem = 0x10000ull - (curRaw & 0xFFFFull);
        const UINT64 chunk = (rem < pageRem) ? rem : pageRem;
        const UINT64 tChunk = pc_compat::TranslateScarlettUmaAlias(curRaw);
        if (tChunk == 0ull || chunk > UINTPTR_MAX - tChunk ||
            !FastSehCopyCurrentProcessMemory(
                outBytes,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(tChunk)),
                static_cast<SIZE_T>(chunk))) {
            return false;
        }
        outBytes += chunk;
        curRaw += chunk;
        rem -= chunk;
    }
    return true;
}

struct SmallReadbackSlab {
    ID3D12Device* deviceKey = nullptr;
    ComPtr<ID3D12Resource> buffer;
    UINT64 capacity = 0ull;
    UINT64 cursor = 0ull;
    UINT64 lastUsedSeq = 0ull;

    ~SmallReadbackSlab() noexcept { pc_compat::pool_core::SafeReleaseComOnTeardown(buffer); }
};

class SmallReadbackStagingPool final {
public:
    static constexpr UINT64 kInitialSlabBytes = 1ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxSlabBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kSlabGranularityBytes = 64ull * 1024ull;
    static constexpr UINT64 kSliceAlignBytes = 256ull;
    static constexpr size_t kMaxIdleSlabsToKeep = 16u;
    static constexpr size_t kMaxTotalSlabs = 32u;

    static SmallReadbackStagingPool& Instance() noexcept
    {
        static SmallReadbackStagingPool s_pool;
        return s_pool;
    }

    UINT64 OneShotFallbackCount() const noexcept
    {
        return oneShotFallbacks_.load(std::memory_order_relaxed);
    }

    UINT64 SlabCreateCount() const noexcept
    {
        return slabCreates_.load(std::memory_order_relaxed);
    }

    bool AcquireSlice(
        ID3D12Device* device,
        UINT64 sizeBytes,
        ComPtr<ID3D12Resource>& outBuf,
        UINT64& outOffset) noexcept
    {
        outBuf.Reset();
        outOffset = 0ull;
        if (!device || sizeBytes == 0ull) {
            return false;
        }
        if (sizeBytes > kMaxSlabBytes) {
            if (sizeBytes > UINT64_MAX - 4095ull) {
                return false;
            }
            const UINT64 allocBytes = (sizeBytes + 4095ull) & ~4095ull;
            return SUCCEEDED(CreateReadbackBuffer(device, allocBytes, outBuf)) && outBuf != nullptr;
        }

        std::vector<std::unique_ptr<SmallReadbackSlab>> dropped;
        bool needCreateSlab = false;
        bool needOneShot = false;
        UINT64 targetSlabBytes = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++useSeq_;

            // O(1) fast path: bump-allocate from the most recently used slab
            // without running per-slab IsComExclusivelyOwned COM refcount probes.
            if (activeHint_ < slabs_.size()) {
                auto& hinted = slabs_[activeHint_];
                if (hinted && hinted->buffer && hinted->deviceKey == device) {
                    const UINT64 alignedOff =
                        (hinted->cursor + (kSliceAlignBytes - 1ull)) & ~(kSliceAlignBytes - 1ull);
                    if (alignedOff <= hinted->capacity && sizeBytes <= hinted->capacity - alignedOff) {
                        outBuf = hinted->buffer;
                        outOffset = alignedOff;
                        hinted->cursor = alignedOff + sizeBytes;
                        hinted->lastUsedSeq = useSeq_;
                        return true;
                    }
                }
            }

            size_t chosenIdx = SIZE_MAX;
            SmallReadbackSlab* chosen = nullptr;
            UINT64 chosenOffset = 0ull;
            size_t idleCount = 0u;

            for (size_t idx = 0u; idx < slabs_.size(); ++idx) {
                auto& slab = slabs_[idx];
                if (!slab || !slab->buffer) {
                    continue;
                }
                const bool idle = pc_compat::pool_core::IsComExclusivelyOwned(slab->buffer.Get());
                if (idle) {
                    slab->cursor = 0ull;
                    ++idleCount;
                }
                if (slab->deviceKey != device) {
                    continue;
                }
                const UINT64 alignedOff =
                    (slab->cursor + (kSliceAlignBytes - 1ull)) & ~(kSliceAlignBytes - 1ull);
                if (alignedOff <= slab->capacity && sizeBytes <= slab->capacity - alignedOff) {
                    if (!chosen || (slab->cursor > 0ull && chosen->cursor == 0ull) ||
                        (slab->cursor > 0ull && slab->lastUsedSeq > chosen->lastUsedSeq)) {
                        chosen = slab.get();
                        chosenIdx = idx;
                        chosenOffset = alignedOff;
                    }
                }
            }

            if (!chosen) {
                if (slabs_.size() >= kMaxTotalSlabs) {
                    needOneShot = true;
                } else {
                    const UINT64 roundedSize =
                        (sizeBytes + (kSlabGranularityBytes - 1ull)) & ~(kSlabGranularityBytes - 1ull);
                    targetSlabBytes =
                        (std::min)(kMaxSlabBytes, (std::max)(roundedSize, nextSlabBytes_));
                    needCreateSlab = true;
                }
            } else {
                outBuf = chosen->buffer;
                outOffset = chosenOffset;
                chosen->cursor = chosenOffset + sizeBytes;
                chosen->lastUsedSeq = useSeq_;
                activeHint_ = chosenIdx;

                if (idleCount > kMaxIdleSlabsToKeep) {
                    size_t toDrop = idleCount - kMaxIdleSlabsToKeep;
                    for (auto it = slabs_.begin(); it != slabs_.end() && toDrop > 0u;) {
                        const auto& s = *it;
                        if (s && s.get() != chosen && s->buffer && s->cursor == 0ull &&
                            pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get())) {
                            try {
                                dropped.push_back(std::move(*it));
                                it = slabs_.erase(it);
                                --toDrop;
                            } catch (...) {
                                break;
                            }
                        } else {
                            ++it;
                        }
                    }
                    activeHint_ = 0u;
                    for (size_t idx = 0u; idx < slabs_.size(); ++idx) {
                        if (slabs_[idx].get() == chosen) {
                            activeHint_ = idx;
                            break;
                        }
                    }
                }
            }
        }
        dropped.clear();

        if (needCreateSlab) {
            // Allocate new readback slab outside mutex_ so other recording threads never stall.
            auto created = CreateSlab(device, targetSlabBytes);
            if (!created || !created->buffer) {
                return false;
            }
            slabCreates_.fetch_add(1ull, std::memory_order_relaxed);
            outBuf = created->buffer;
            outOffset = 0ull;
            created->cursor = sizeBytes;
            std::unique_ptr<SmallReadbackSlab> overflowDrop;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ++useSeq_;
                created->lastUsedSeq = useSeq_;
                if (nextSlabBytes_ < kMaxSlabBytes) {
                    const UINT64 grown = (std::max)(nextSlabBytes_, targetSlabBytes);
                    nextSlabBytes_ = (grown <= (kMaxSlabBytes / 2ull)) ? (grown * 2ull) : kMaxSlabBytes;
                }
                if (slabs_.size() < kMaxTotalSlabs) {
                    try {
                        slabs_.push_back(std::move(created));
                        activeHint_ = slabs_.size() - 1u;
                    } catch (...) {
                        overflowDrop = std::move(created);
                    }
                } else {
                    overflowDrop = std::move(created);
                }
            }
            overflowDrop.reset();
            return outBuf != nullptr;
        }
        if (needOneShot) {
            if (sizeBytes > UINT64_MAX - 4095ull) {
                return false;
            }
            oneShotFallbacks_.fetch_add(1ull, std::memory_order_relaxed);
            const UINT64 allocBytes = (sizeBytes + 4095ull) & ~4095ull;
            return SUCCEEDED(CreateReadbackBuffer(device, allocBytes, outBuf)) && outBuf != nullptr;
        }
        return outBuf != nullptr;
    }

    UINT64 TrimToBytes(UINT64 targetIdleBytes) noexcept
    {
        std::vector<std::unique_ptr<SmallReadbackSlab>> dropped;
        UINT64 freedBytes = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            UINT64 idleBytes = 0ull;
            for (const auto& s : slabs_) {
                if (s && s->buffer && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get())) {
                    idleBytes += s->capacity;
                }
            }
            while (idleBytes > targetIdleBytes) {
                auto victimIt = slabs_.end();
                UINT64 oldestSeq = UINT64_MAX;
                for (auto it = slabs_.begin(); it != slabs_.end(); ++it) {
                    const auto& s = *it;
                    if (s && s->buffer && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get()) &&
                        s->lastUsedSeq < oldestSeq) {
                        oldestSeq = s->lastUsedSeq;
                        victimIt = it;
                    }
                }
                if (victimIt == slabs_.end()) {
                    break;
                }
                const UINT64 bytes = (*victimIt)->capacity;
                idleBytes = (idleBytes >= bytes) ? (idleBytes - bytes) : 0ull;
                freedBytes += bytes;
                try {
                    dropped.push_back(std::move(*victimIt));
                } catch (...) {
                    freedBytes -= bytes;
                    break;
                }
                slabs_.erase(victimIt);
            }
            activeHint_ = 0u;
            if (slabs_.empty()) {
                nextSlabBytes_ = kInitialSlabBytes;
            }
        }
        dropped.clear();
        return freedBytes;
    }

    void ReleaseForDevice(ID3D12Device* device) noexcept
    {
        if (!device) {
            return;
        }
        std::vector<std::unique_ptr<SmallReadbackSlab>> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = slabs_.begin(); it != slabs_.end();) {
                if (*it && (*it)->deviceKey == device) {
                    try {
                        dropped.push_back(std::move(*it));
                    } catch (...) {
                    }
                    it = slabs_.erase(it);
                } else {
                    ++it;
                }
            }
            activeHint_ = 0u;
            if (slabs_.empty()) {
                nextSlabBytes_ = kInitialSlabBytes;
            }
        }
        dropped.clear();
    }

private:
    static HRESULT CreateReadbackBuffer(
        ID3D12Device* device, UINT64 widthBytes, ComPtr<ID3D12Resource>& outBuf) noexcept
    {
        outBuf.Reset();
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = widthBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;
        const HRESULT hr = device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(outBuf.GetAddressOf()));
        if (SUCCEEDED(hr) && outBuf) {
            if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
                // Keep the existing host staging budget bucket for both pooled and
                // standalone READBACK resources. The last native ref owns the charge.
                (void)pc_compat::PhysicalAllocationLeaseTag::TagCommittedResource(
                    budget->Account(), device, outBuf.Get(), heap, pc_compat::PhysicalMemoryPool::Upload);
            }
        }
        return hr;
    }

    static std::unique_ptr<SmallReadbackSlab> CreateSlab(
        ID3D12Device* device, UINT64 slabBytes) noexcept
    {
        ComPtr<ID3D12Resource> buffer;
        if (FAILED(CreateReadbackBuffer(device, slabBytes, buffer)) || !buffer) {
            return nullptr;
        }
        auto slab = std::unique_ptr<SmallReadbackSlab>(new (std::nothrow) SmallReadbackSlab());
        if (!slab) {
            return nullptr;
        }
        slab->deviceKey = device;
        slab->buffer = std::move(buffer);
        slab->capacity = slabBytes;
        slab->cursor = 0ull;
        return slab;
    }

    std::mutex mutex_;
    std::vector<std::unique_ptr<SmallReadbackSlab>> slabs_;
    UINT64 useSeq_ = 0ull;
    UINT64 nextSlabBytes_ = kInitialSlabBytes;
    std::atomic<UINT64> oneShotFallbacks_{0ull};
    std::atomic<UINT64> slabCreates_{0ull};
    size_t activeHint_ = 0u;
};

__declspec(noinline) bool SehMemmove(void* dst, const void* src, SIZE_T bytes) noexcept
{
    __try {
        std::memmove(dst, src, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool IsPrivateUmaCopyRange(UINT64 address, SIZE_T bytes, bool needWrite) noexcept
{
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) ||
        info.State != MEM_COMMIT || info.Type != MEM_PRIVATE) {
        return false;
    }
    const UINT64 offset = address - reinterpret_cast<UINT64>(info.BaseAddress);
    return offset < info.RegionSize && bytes <= info.RegionSize - offset &&
        (needWrite ? mapped_identity::IsProtectionWritable(info.Protect) :
                     mapped_identity::IsProtectionReadable(info.Protect));
}

struct UmaCpuCopySpan {
    UINT64 address;
    SIZE_T bytes;
};

HRESULT CaptureUmaCpuCopySpans(
    UINT64 address, SIZE_T bytes, bool needWrite, std::vector<UmaCpuCopySpan>& spans)
{
    UINT64 resolved = address;
    const DWORD state = mapped_identity::QueryUmaRange(address, bytes, &resolved);
    if (state != MEM_RESERVE && IsUmaCopyRangeAccessible(resolved, bytes, needWrite)) {
        spans.push_back({resolved, bytes});
        return S_OK;
    }
    if (state == MEM_COMMIT) {
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }

    // A sparse logical pool can change its translation within a 64 KiB
    // page. Resolve and validate all the 4 KiB pieces before touching bytes.
    const UINT64 end = address + bytes;
    for (UINT64 cursor = address; cursor < end;) {
        const SIZE_T len = (std::min)(end - cursor, 4096ull - (cursor & 4095ull));
        resolved = cursor;
        if (mapped_identity::QueryUmaRange(cursor, len, &resolved) == MEM_RESERVE ||
            !IsUmaCopyRangeAccessible(resolved, len, needWrite)) {
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        if (!spans.empty() && spans.back().address + spans.back().bytes == resolved) {
            spans.back().bytes += len;
        } else {
            spans.push_back({resolved, len});
        }
        cursor += len;
    }
    return S_OK;
}

HRESULT MirrorScarlettUmaCpuToCpu(
    UINT64 rawDstBase, UINT64 dstOffset, UINT64 rawSrcBase, UINT64 srcOffset, UINT64 bytes) noexcept
{
    if (bytes == 0ull) {
        return S_OK;
    }
    if (rawDstBase == 0ull || rawSrcBase == 0ull ||
        dstOffset > UINTPTR_MAX - rawDstBase || bytes > UINTPTR_MAX - (rawDstBase + dstOffset) ||
        srcOffset > UINTPTR_MAX - rawSrcBase || bytes > UINTPTR_MAX - (rawSrcBase + srcOffset)) {
        return E_INVALIDARG;
    }
    const UINT64 rawDstStart = rawDstBase + dstOffset;
    const UINT64 rawSrcStart = rawSrcBase + srcOffset;
    if (IsPrivateUmaCopyRange(rawSrcStart, bytes, /*needWrite=*/false) &&
        IsPrivateUmaCopyRange(rawDstStart, bytes, /*needWrite=*/true)) {
        return SehMemmove(
            reinterpret_cast<void*>(rawDstStart), reinterpret_cast<const void*>(rawSrcStart), bytes)
            ? S_OK : HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }

    const bool observeXmem = mapped_identity::Resolve().mappingGen != nullptr;
    UINT64 mappingGeneration = 0ull;
    if (observeXmem && !mapped_identity::TryGetStableMappingGeneration(mappingGeneration)) {
        return HRESULT_FROM_WIN32(ERROR_RETRY);
    }
    try {
        std::vector<UmaCpuCopySpan> sourceSpans;
        std::vector<UmaCpuCopySpan> destinationSpans;
        HRESULT hr = CaptureUmaCpuCopySpans(rawSrcStart, bytes, /*needWrite=*/false, sourceSpans);
        if (SUCCEEDED(hr)) {
            hr = CaptureUmaCpuCopySpans(rawDstStart, bytes, /*needWrite=*/true, destinationSpans);
        }
        if (FAILED(hr)) {
            return hr;
        }
        // Disjoint virtual addresses can still refer to overlapping physical
        // bytes. Snapshot the source across all views before any stores.
        const std::unique_ptr<std::byte[]> snapshot(new (std::nothrow) std::byte[bytes]);
        if (!snapshot) {
            return E_OUTOFMEMORY;
        }
        SIZE_T offset = 0u;
        for (const auto& span : sourceSpans) {
            if (!SehMemmove(snapshot.get() + offset, reinterpret_cast<const void*>(span.address), span.bytes)) {
                return HRESULT_FROM_WIN32(ERROR_NOACCESS);
            }
            offset += span.bytes;
        }
        UINT64 currentGeneration = 0ull;
        if (observeXmem && (!mapped_identity::TryGetStableMappingGeneration(currentGeneration) ||
            currentGeneration != mappingGeneration)) {
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        }
        offset = 0u;
        for (const auto& span : destinationSpans) {
            if (!SehMemmove(reinterpret_cast<void*>(span.address), snapshot.get() + offset, span.bytes)) {
                return HRESULT_FROM_WIN32(ERROR_NOACCESS);
            }
            offset += span.bytes;
        }
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

struct UmaCopyStagingSlab {
    ID3D12Device* deviceKey = nullptr;
    ComPtr<ID3D12Resource> buffer;
    std::byte* mapped = nullptr;
    UINT64 capacity = 0ull;
    UINT64 cursor = 0ull;
    UINT64 lastUsedSeq = 0ull;
    bool isGpuUploadHeap = false;
    std::weak_ptr<pc_compat::ScarlettVramBudget> budgetWeak;
    bool accountedInBudget = false;

    ~UmaCopyStagingSlab() noexcept
    {
        if (pc_compat::pool_core::IsProcessShuttingDown()) {
            mapped = nullptr;
            static_cast<void>(buffer.Detach());
            return;
        }
        pc_compat::pool_core::SafeUnmapIfSoleOwner(buffer.Get(), mapped);
        mapped = nullptr;
        buffer.Reset();
        if (accountedInBudget && capacity > 0ull) {
            if (auto budget = budgetWeak.lock()) {
                if (isGpuUploadHeap) {
                    budget->RecordPooledGpuUploadFree(capacity);
                } else {
                    budget->RecordStagingFree(capacity);
                }
            }
            accountedInBudget = false;
        }
    }
};

class UmaCopyStagingPool final {
public:
    static constexpr UINT64 kInitialSlabBytes = 1ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxSlabBytes = 8ull * 1024ull * 1024ull;
    static constexpr UINT64 kSlabGranularityBytes = 64ull * 1024ull;
    static constexpr UINT64 kFallbackBarCopyBytes = 64ull * 1024ull;
    static constexpr UINT64 kMaxOneShotBarCopyBytes = 64ull * 1024ull * 1024ull;
    static constexpr UINT64 kFallbackMaxBarBudgetBytes = 16ull * 1024ull * 1024ull;
    static constexpr size_t kMaxIdleSlabsToKeep = 2u;

    static UmaCopyStagingPool& Instance() noexcept
    {
        static UmaCopyStagingPool s_pool;
        return s_pool;
    }

    bool AcquireSlice(
        ID3D12Device* device,
        UINT64 sizeBytes,
        UINT64 alignment,
        bool allowBar,
        ComPtr<ID3D12Resource>& outResource,
        std::byte*& outMapped,
        UINT64& outOffset,
        bool& outNeedsUnmap) noexcept
    {
        outResource.Reset();
        outMapped = nullptr;
        outOffset = 0ull;
        outNeedsUnmap = false;
        if (!device || sizeBytes == 0ull) {
            return false;
        }
        const auto headroom = pc_compat::QueryDynamicGpuUploadHeadroom(device, nullptr, kMaxSlabBytes);
        const UINT64 effectiveAlign = (alignment > 16ull) ? alignment : 16ull;
        if (sizeBytes > kMaxSlabBytes) {
            const bool tryOneShotBar =
                allowBar &&
                headroom.hardwareSupported &&
                headroom.hasBudget &&
                !headroom.localVramUnderPressure &&
                sizeBytes <= kMaxOneShotBarCopyBytes &&
                sizeBytes <= headroom.maxSingleDirectUploadBytes &&
                sizeBytes <= headroom.availableLocalUploadHeadroomBytes;
            bool usedOneShotBar = false;
            if (!CreateOneShotStaging(device, sizeBytes, tryOneShotBar,
                                      outResource, outMapped, outNeedsUnmap, usedOneShotBar)) {
                return false;
            }
            auto& stagedBytes = usedOneShotBar ? g_umaCopySyncTelemetry.barCopyBytes
                                               : g_umaCopySyncTelemetry.systemCopyBytes;
            stagedBytes.fetch_add(sizeBytes, std::memory_order_relaxed);
            return true;
        }

        const UINT64 dynamicMaxBarCopyBytes =
            headroom.hasBudget ? headroom.maxBarCopyBytes : kFallbackBarCopyBytes;
        const UINT64 dynamicMaxBarBudgetBytes =
            headroom.hasBudget ? headroom.maxBarStagingBudgetBytes : kFallbackMaxBarBudgetBytes;
        const bool preferBar =
            allowBar &&
            headroom.hardwareSupported &&
            !headroom.localVramUnderPressure &&
            dynamicMaxBarBudgetBytes >= kInitialSlabBytes &&
            sizeBytes <= dynamicMaxBarCopyBytes;
        std::lock_guard<std::mutex> lock(mutex_);
        ++useSeq_;

        UmaCopyStagingSlab* chosen = nullptr;
        UINT64 chosenOffset = 0ull;
        UmaCopyStagingSlab* systemFallback = nullptr;
        UINT64 systemOffset = 0ull;
        UINT64 barBytes = 0ull;
        size_t idleCount = 0u;

        for (auto& slab : slabs_) {
            if (!slab || !slab->buffer || !slab->mapped) {
                continue;
            }
            const bool idle = pc_compat::pool_core::IsComExclusivelyOwned(slab->buffer.Get());
            if (idle) {
                slab->cursor = 0ull;
                ++idleCount;
            }
            if (slab->deviceKey != device) {
                continue;
            }
            if (slab->isGpuUploadHeap) {
                barBytes += slab->capacity;
            }
            const UINT64 alignedOff = (slab->cursor + (effectiveAlign - 1ull)) & ~(effectiveAlign - 1ull);
            if (alignedOff <= slab->capacity && sizeBytes <= slab->capacity - alignedOff) {
                if (slab->isGpuUploadHeap != preferBar) {
                    if (!slab->isGpuUploadHeap) {
                        systemFallback = slab.get();
                        systemOffset = alignedOff;
                    }
                    continue;
                }
                if (!chosen || (slab->cursor > 0ull && chosen->cursor == 0ull) ||
                    (slab->lastUsedSeq > chosen->lastUsedSeq && slab->cursor > 0ull)) {
                    chosen = slab.get();
                    chosenOffset = alignedOff;
                }
            }
        }

        // Grow pooled slabs geometrically (1 MiB -> 8 MiB) so light UMA copy workloads
        // do not commit 8-16 MiB upfront.
        const UINT64 roundedSize =
            (sizeBytes + (kSlabGranularityBytes - 1ull)) & ~(kSlabGranularityBytes - 1ull);
        const UINT64 targetSlabBytes =
            (std::min)(kMaxSlabBytes, (std::max)(roundedSize, nextSlabBytes_));

        bool canCreateBar = false;
        if (!chosen && preferBar &&
            targetSlabBytes <= dynamicMaxBarBudgetBytes &&
            barBytes <= dynamicMaxBarBudgetBytes - targetSlabBytes) {
            if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
                canCreateBar = budget->HasLocalUploadRoom(targetSlabBytes);
            } else if (!headroom.hasBudget) {
                canCreateBar = true;
            }
        }
        if (!chosen && !canCreateBar && systemFallback) {
            chosen = systemFallback;
            chosenOffset = systemOffset;
        }
        if (!chosen) {
            auto created = CreateSlab(device, targetSlabBytes, canCreateBar);
            if (!created) {
                return false;
            }
            if (created->isGpuUploadHeap) {
                barBytes += created->capacity;
            }
            if (nextSlabBytes_ < kMaxSlabBytes) {
                const UINT64 grown = (std::max)(nextSlabBytes_, targetSlabBytes);
                nextSlabBytes_ = (grown <= (kMaxSlabBytes / 2ull)) ? (grown * 2ull) : kMaxSlabBytes;
            }
            try {
                slabs_.push_back(std::move(created));
            } catch (...) {
                return false;
            }
            chosen = slabs_.back().get();
            chosenOffset = 0ull;
        }

        outResource = chosen->buffer;
        outMapped = chosen->mapped + chosenOffset;
        outOffset = chosenOffset;
        chosen->cursor = chosenOffset + sizeBytes;
        chosen->lastUsedSeq = useSeq_;
        auto& stagedBytes = chosen->isGpuUploadHeap ? g_umaCopySyncTelemetry.barCopyBytes
                                                   : g_umaCopySyncTelemetry.systemCopyBytes;
        stagedBytes.fetch_add(sizeBytes, std::memory_order_relaxed);

        if (barBytes > dynamicMaxBarBudgetBytes) {
            for (auto it = slabs_.begin(); it != slabs_.end() && barBytes > dynamicMaxBarBudgetBytes;) {
                const auto& s = *it;
                if (s && s.get() != chosen && s->deviceKey == device && s->isGpuUploadHeap && s->buffer &&
                    s->cursor == 0ull && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get())) {
                    const UINT64 cap = s->capacity;
                    it = slabs_.erase(it);
                    barBytes = (barBytes >= cap) ? (barBytes - cap) : 0ull;
                    if (idleCount > 0u) {
                        --idleCount;
                    }
                } else {
                    ++it;
                }
            }
        }

        if (idleCount > kMaxIdleSlabsToKeep) {
            size_t dropped = 0u;
            const size_t toDrop = idleCount - kMaxIdleSlabsToKeep;
            for (auto it = slabs_.begin(); it != slabs_.end() && dropped < toDrop;) {
                const auto& s = *it;
                if (s && s.get() != chosen && s->buffer &&
                    s->cursor == 0ull && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get())) {
                    it = slabs_.erase(it);
                    ++dropped;
                } else {
                    ++it;
                }
            }
        }
        return true;
    }

    UINT64 TrimIdle(UINT64 targetIdleBytes) noexcept
    {
        std::vector<std::unique_ptr<UmaCopyStagingSlab>> dropped;
        UINT64 freedBytes = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            UINT64 idleBytes = 0ull;
            for (const auto& s : slabs_) {
                if (s && s->buffer && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get())) {
                    idleBytes += s->capacity;
                }
            }
            while (idleBytes > targetIdleBytes) {
                auto victimIt = slabs_.end();
                UINT64 oldestSeq = UINT64_MAX;
                for (auto it = slabs_.begin(); it != slabs_.end(); ++it) {
                    const auto& s = *it;
                    if (s && s->buffer && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get()) &&
                        s->lastUsedSeq < oldestSeq) {
                        oldestSeq = s->lastUsedSeq;
                        victimIt = it;
                    }
                }
                if (victimIt == slabs_.end()) {
                    break;
                }
                const UINT64 bytes = (*victimIt)->capacity;
                idleBytes = (idleBytes >= bytes) ? (idleBytes - bytes) : 0ull;
                freedBytes += bytes;
                try {
                    dropped.push_back(std::move(*victimIt));
                } catch (...) {
                    freedBytes -= bytes;
                    break;
                }
                slabs_.erase(victimIt);
            }
            if (slabs_.empty()) {
                nextSlabBytes_ = kInitialSlabBytes;
            }
        }
        dropped.clear();
        return freedBytes;
    }

    void ReleaseForDevice(ID3D12Device* device) noexcept
    {
        if (!device) {
            return;
        }
        std::vector<std::unique_ptr<UmaCopyStagingSlab>> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = slabs_.begin(); it != slabs_.end();) {
                if (*it && (*it)->deviceKey == device) {
                    try {
                        dropped.push_back(std::move(*it));
                    } catch (...) {
                    }
                    it = slabs_.erase(it);
                } else {
                    ++it;
                }
            }
            if (slabs_.empty()) {
                nextSlabBytes_ = kInitialSlabBytes;
            }
        }
        dropped.clear();
    }

private:
    static HRESULT CreateUploadBuffer(
        ID3D12Device* device,
        UINT64 widthBytes,
        bool tryGpuUpload,
        ComPtr<ID3D12Resource>& outBuf,
        bool& outUsedGpuUpload) noexcept
    {
        outBuf.Reset();
        outUsedGpuUpload = false;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = widthBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;

        if (tryGpuUpload) {
            D3D12_HEAP_PROPERTIES gpuHeap{};
            gpuHeap.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
            gpuHeap.CreationNodeMask = 1u;
            gpuHeap.VisibleNodeMask = 1u;
            if (SUCCEEDED(device->CreateCommittedResource(
                    &gpuHeap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr,
                    IID_PPV_ARGS(outBuf.GetAddressOf()))) && outBuf) {
                outUsedGpuUpload = true;
                return S_OK;
            }
            outBuf.Reset();
        }

        D3D12_HEAP_PROPERTIES uploadHeap{};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        uploadHeap.CreationNodeMask = 1u;
        uploadHeap.VisibleNodeMask = 1u;
        return device->CreateCommittedResource(
            &uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(outBuf.GetAddressOf()));
    }

    static std::unique_ptr<UmaCopyStagingSlab> CreateSlab(
        ID3D12Device* device, UINT64 slabBytes, bool tryGpuUpload) noexcept
    {
        ComPtr<ID3D12Resource> buffer;
        bool usedGpuUpload = false;
        if (FAILED(CreateUploadBuffer(device, slabBytes, tryGpuUpload,
                                      buffer, usedGpuUpload)) || !buffer) {
            return nullptr;
        }
        void* mappedPtr = nullptr;
        const D3D12_RANGE emptyRange{0, 0};
        if (FAILED(buffer->Map(0u, &emptyRange, &mappedPtr)) || !mappedPtr) {
            return nullptr;
        }
        auto slab = std::unique_ptr<UmaCopyStagingSlab>(new (std::nothrow) UmaCopyStagingSlab());
        if (!slab) {
            buffer->Unmap(0u, &emptyRange);
            return nullptr;
        }
        slab->deviceKey = device;
        slab->buffer = std::move(buffer);
        slab->mapped = static_cast<std::byte*>(mappedPtr);
        slab->capacity = slabBytes;
        slab->cursor = 0ull;
        slab->isGpuUploadHeap = usedGpuUpload;
        if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            if (usedGpuUpload) {
                budget->RecordPooledGpuUploadAlloc(slabBytes);
            } else {
                budget->RecordStagingAlloc(slabBytes);
            }
            slab->budgetWeak = budget;
            slab->accountedInBudget = true;
        }
        if (usedGpuUpload) {
            g_umaCopySyncTelemetry.gpuUploadSlabs.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            g_umaCopySyncTelemetry.stdUploadSlabs.fetch_add(1ull, std::memory_order_relaxed);
        }
        return slab;
    }

    static bool CreateOneShotStaging(
        ID3D12Device* device,
        UINT64 sizeBytes,
        bool tryGpuUpload,
        ComPtr<ID3D12Resource>& outResource,
        std::byte*& outMapped,
        bool& outNeedsUnmap,
        bool& outUsedGpuUpload) noexcept
    {
        outUsedGpuUpload = false;
        if (sizeBytes > UINT64_MAX - 4095ull) {
            return false;
        }
        const UINT64 allocWidth = (sizeBytes + 4095ull) & ~4095ull;
        ComPtr<ID3D12Resource> buffer;
        bool usedGpuUpload = false;
        if (FAILED(CreateUploadBuffer(device, allocWidth, tryGpuUpload,
                                      buffer, usedGpuUpload)) || !buffer) {
            return false;
        }
        void* mappedPtr = nullptr;
        const D3D12_RANGE emptyRange{0, 0};
        if (FAILED(buffer->Map(0u, &emptyRange, &mappedPtr)) || !mappedPtr) {
            return false;
        }
        if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            // A dedicated buffer bypasses the slab owner. Track its committed
            // footprint until recordings and any other native references are released.
            const auto pool = usedGpuUpload ? pc_compat::PhysicalMemoryPool::Bind
                                            : pc_compat::PhysicalMemoryPool::Upload;
            (void)pc_compat::PhysicalAllocationLeaseTag::TagCommittedResource(
                budget->Account(), device, buffer.Get(), pool, 0ull,
                pc_compat::PhysicalBackingConsumer::Staging);
        }
        outResource = std::move(buffer);
        outMapped = static_cast<std::byte*>(mappedPtr);
        outNeedsUnmap = true;
        outUsedGpuUpload = usedGpuUpload;
        return true;
    }

    std::mutex mutex_;
    std::vector<std::unique_ptr<UmaCopyStagingSlab>> slabs_;
    UINT64 useSeq_ = 0ull;
    UINT64 nextSlabBytes_ = kInitialSlabBytes;
};

bool ComputePlacedFootprintCopySpan(
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& placed,
    UINT64 srcBufferWidth,
    UINT64& outCopyBytes,
    UINT64& outAllocBytes) noexcept
{
    outCopyBytes = 0ull;
    outAllocBytes = 0ull;
    const auto& fp = placed.Footprint;
    if (placed.Offset >= srcBufferWidth || fp.Width == 0u || fp.Height == 0u || fp.RowPitch == 0u) {
        return false;
    }
    const UINT64 depth = fp.Depth > 0u ? static_cast<UINT64>(fp.Depth) : 1ull;
    UINT64 blockDim = 1ull;
    UINT64 elemOrBlockBytes = 0ull;
    switch (fp.Format) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        blockDim = 4ull;
        elemOrBlockBytes = 8ull;
        break;
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        blockDim = 4ull;
        elemOrBlockBytes = 16ull;
        break;
    default:
        blockDim = 1ull;
        elemOrBlockBytes = pc_compat::GpuWrittenResourceTracker::EstimateFormatElementBytes(fp.Format);
        break;
    }
    const UINT64 numRows = (static_cast<UINT64>(fp.Height) + (blockDim - 1ull)) / blockDim;
    if (numRows == 0ull || depth > UINT64_MAX / numRows) {
        return false;
    }
    const UINT64 totalRows = numRows * depth;
    const UINT64 rowPitch = static_cast<UINT64>(fp.RowPitch);
    if (totalRows > UINT64_MAX / rowPitch) {
        return false;
    }
    const UINT64 fullPitchedBytes = totalRows * rowPitch;
    UINT64 lastRowBytes = rowPitch;
    if (elemOrBlockBytes > 0ull) {
        const UINT64 blocksX = (static_cast<UINT64>(fp.Width) + (blockDim - 1ull)) / blockDim;
        if (blocksX <= UINT64_MAX / elemOrBlockBytes) {
            const UINT64 tightLastRow = blocksX * elemOrBlockBytes;
            if (tightLastRow > 0ull && tightLastRow < lastRowBytes) {
                lastRowBytes = tightLastRow;
            }
        }
    }
    const UINT64 minRequiredBytes = (totalRows - 1ull) * rowPitch + lastRowBytes;
    const UINT64 srcAvail = srcBufferWidth - placed.Offset;
    if (srcAvail < minRequiredBytes) {
        return false;
    }
    outCopyBytes = (srcAvail < fullPitchedBytes) ? srcAvail : fullPitchedBytes;
    outAllocBytes = fullPitchedBytes;
    return true;
}

bool IsEligibleUmaCpuCopySourceHeap(pc_compat::ScarlettResource* srcProxy) noexcept
{
    if (!srcProxy) {
        return false;
    }
    if (srcProxy->IsDefaultHeap()) {
        return true;
    }
    if (!srcProxy->ActiveCpuAddress()) {
        return false;
    }
    D3D12_HEAP_PROPERTIES srcHeap{};
    if (FAILED(srcProxy->GetHeapProperties(&srcHeap, nullptr))) {
        return false;
    }
    if (IsUploadHeapType(srcHeap.Type)) {
        return true;
    }
    if (srcHeap.Type == D3D12_HEAP_TYPE_CUSTOM &&
        (srcHeap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
         srcHeap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)) {
        return true;
    }
    return false;
}

bool TryCopyUmaBufferFromCpuSource(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ScarlettResource* dstProxy,
    const ScarlettResource::NativeBufferBinding& dstBinding,
    UINT64 destOffset,
    ScarlettResource* srcProxy,
    const ScarlettResource::NativeBufferBinding& srcBinding,
    UINT64 sourceOffset,
    UINT64 bytes,
    HRESULT& outHr) noexcept
{
    outHr = S_OK;
    if (!self || self->closed || !self->desktop || bytes == 0ull || (srcProxy && srcProxy == dstProxy)) {
        return false;
    }
    if (!IsEligibleUmaCpuCopySourceHeap(srcProxy)) {
        g_umaCopySyncTelemetry.bufRejProxy.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    ID3D12Resource* const dstNative = dstBinding.native.Get();
    ID3D12Resource* const srcNativeMat = srcBinding.native.Get();
    if (dstNative == srcNativeMat) {
        g_umaCopySyncTelemetry.bufRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    UINT64 sourceGpuOffset = sourceOffset;
    UINT64 destGpuOffset = destOffset;
    // An ordinary CPU upload source can stay lazy. A potential projection
    // must reveal its backing first because another title view can own GPU bytes.
    if (!srcBinding.TranslateRange(sourceGpuOffset, bytes) || !dstBinding.TranslateRange(destGpuOffset, bytes)) {
        outHr = E_INVALIDARG;
        return true;
    }
    // The CPU fills staging; the destination is still written by a GPU copy.
    const auto dstHeapClass = QueryHeapTransitionClassCached(dstNative, side);
    if (dstHeapClass == HeapTransitionClass::Upload) {
        g_umaCopySyncTelemetry.bufRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    if (srcNativeMat &&
        (pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(srcNativeMat, sourceGpuOffset, bytes) ||
         HasListDeferredGpuWriteOverlap(
             self, self->bindingIdentity, self->recordingGeneration, srcNativeMat, sourceGpuOffset, bytes))) {
        g_umaCopySyncTelemetry.bufRejGpuWr.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    // A copy from a DEFAULT heap buffer into a READBACK heap buffer is a GPU->CPU readback
    // (e.g., auto-exposure luminance/histogram or GPU counters); never hijack it with stale CPU bytes.
    if (srcProxy->IsDefaultHeap() && dstHeapClass == HeapTransitionClass::Readback) {
        g_umaCopySyncTelemetry.bufRejGpuWr.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
    const D3D12_RESOURCE_DESC srcDesc = srcNativeMat ? srcNativeMat->GetDesc() : srcProxy->ScarlettDesc();
    if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        destGpuOffset > dstDesc.Width || sourceGpuOffset > srcDesc.Width ||
        bytes > dstDesc.Width - destGpuOffset || bytes > srcDesc.Width - sourceGpuOffset) {
        g_umaCopySyncTelemetry.bufRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    void* const rawSrcCpu = srcProxy->ActiveCpuAddress();
    const UINT64 srcCpuBytes = srcProxy->ActiveCpuBytes();
    if (!rawSrcCpu || sourceOffset > srcCpuBytes || bytes > srcCpuBytes - sourceOffset) {
        g_umaCopySyncTelemetry.bufRejCpuBnd.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const UINT64 rawSrcAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawSrcCpu));
    if (!IsScarlettUmaRangeAccessible(rawSrcAddr, sourceOffset, bytes, /*needWrite=*/false)) {
        g_umaCopySyncTelemetry.bufRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    ID3D12Device* device = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fallbackDev;
    if (!device && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
        device = fallbackDev.Get();
    }
    if (!device) {
        g_umaCopySyncTelemetry.bufRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    ComPtr<ID3D12Resource> stagingRes;
    std::byte* stagingPtr = nullptr;
    UINT64 stagingOffset = 0ull;
    bool needsUnmap = false;
    if (!UmaCopyStagingPool::Instance().AcquireSlice(
            device, bytes, 16ull, true, stagingRes, stagingPtr, stagingOffset, needsUnmap) ||
        !stagingRes || !stagingPtr) {
        g_umaCopySyncTelemetry.bufRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const bool copiedToStaging = CopyFromScarlettUmaCpu(stagingPtr, rawSrcAddr, sourceOffset, bytes);
    if (needsUnmap) {
        const D3D12_RANGE writtenRange{0, copiedToStaging ? static_cast<SIZE_T>(bytes) : 0u};
        stagingRes->Unmap(0u, &writtenRange);
    }
    if (!copiedToStaging) {
        g_umaCopySyncTelemetry.bufRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    CommonCopyBarrierContext barrierCtx{};
    if (dstHeapClass == HeapTransitionClass::Transitionable) {
        barrierCtx.AddKnownTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
    }
    outHr = native_transfer::Recorder(*self->desktop.Get(), self->transferResources,
        barrierCtx.count ? &CommonCopyBarrierContext::PreSync : nullptr, &barrierCtx, device)
        .CopyNativeBufferRegion(dstNative, destGpuOffset, stagingRes.Get(), stagingOffset, bytes);
    barrierCtx.Restore(self->desktop.Get());
    if (FAILED(outHr)) return true;

    g_umaCopySyncTelemetry.bufCpuSrc.fetch_add(1ull, std::memory_order_relaxed);
    g_umaCopySyncTelemetry.cpuBytes.fetch_add(bytes, std::memory_order_relaxed);

    const bool dstAllowCpuMirror = dstProxy &&
        (dstProxy->IsDefaultHeap() || dstHeapClass == HeapTransitionClass::Readback);
    const bool predicated = side && side->predicationBuffer;
    bool mirrored = false;
    if (dstAllowCpuMirror && !predicated) {
        void* const rawDstCpu = dstProxy->ActiveCpuAddress();
        const UINT64 dstCpuBytes = dstProxy->ActiveCpuBytes();
        if (rawDstCpu && destOffset <= dstCpuBytes && bytes <= dstCpuBytes - destOffset) {
            const UINT64 rawDstAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawDstCpu));
            mirrored = SUCCEEDED(MirrorScarlettUmaCpuToCpu(rawDstAddr, destOffset, rawSrcAddr, sourceOffset, bytes));
            if (mirrored) {
                ++self->cpuCopyMutationEpoch;
                g_umaCopySyncTelemetry.bufDstMirror.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }
    if (mirrored) {
        auto& tracker = GpuWrittenResourceTracker::Instance();
        tracker.AdvanceWriteEpoch(dstNative);
        if (IsWritableBufferUseTracked(dstNative)) {
            try {
                self->writableBufferOwnership.push_back({dstNative, {destGpuOffset, destGpuOffset + bytes},
                    WritableBufferOwner::CpuUpload});
            } catch (...) {
                tracker.MarkUnprovenMigrationOwnership(dstNative);
            }
        }
    } else {
        // The CPU view stayed unchanged. Retain the native interval for
        // migration and for later GPU consumers of the destination.
        const auto predicateResult = self->MarkBufferCopyWrite(dstNative, destGpuOffset, destGpuOffset + bytes, predicated);
        if (predicated && dstAllowCpuMirror) {
            // Publish from the retained upload snapshot after GPU execution.
            // The readback format stores row lengths as UINT.
            for (UINT64 done = 0ull; done < bytes && SUCCEEDED(self->recordingStatus);) {
                const UINT64 chunk = (std::min)(bytes - done, static_cast<UINT64>(UINT_MAX));
                TryQueueBufferCpuReadback(self, side, dstProxy, dstNative, destOffset + done,
                    destGpuOffset + done, chunk, {.predicatedCopy = true, .stagedUpload = stagingRes.Get(),
                    .stagedUploadOffset = stagingOffset + done, .predicateResult = predicateResult});
                done += chunk;
            }
        }
    }
    return true;
}

bool TryStageUmaPlacedTextureSource(
    ScarlettCommandList* self,
    const D3D12_TEXTURE_COPY_LOCATION& rawSrcLoc,
    D3D12_TEXTURE_COPY_LOCATION& outStagedLoc,
    ComPtr<ID3D12Resource>& outStagingKeepAlive,
    UINT64 checkedProjectedSpan) noexcept
{
    outStagedLoc = rawSrcLoc;
    outStagingKeepAlive.Reset();
    if (!self || self->closed || !self->desktop ||
        rawSrcLoc.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT || !rawSrcLoc.pResource) {
        return false;
    }
    pc_compat::ScarlettResource* const srcProxy = pc_compat::ScarlettResource::TryFromResource(rawSrcLoc.pResource);
    if (!IsEligibleUmaCpuCopySourceHeap(srcProxy)) {
        g_umaCopySyncTelemetry.texPlacedRejProxy.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    ID3D12Resource* const srcNativeMat = srcProxy->NativeResourceIfMaterialized();
    if (!checkedProjectedSpan && srcNativeMat && srcProxy->HasBufferProjection()) {
        // The caller must evaluate the placed rows using the newly published
        // native origin before choosing between CPU staging and a native copy.
        return false;
    }
    const D3D12_RESOURCE_DESC srcDesc = srcNativeMat && !checkedProjectedSpan
        ? srcNativeMat->GetDesc() : srcProxy->ScarlettDesc();
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        g_umaCopySyncTelemetry.texPlacedRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    UINT64 copyBytes = checkedProjectedSpan;
    UINT64 allocBytes = checkedProjectedSpan;
    if (!checkedProjectedSpan &&
        (!ComputePlacedFootprintCopySpan(rawSrcLoc.PlacedFootprint, srcDesc.Width, copyBytes, allocBytes) ||
         copyBytes == 0ull || allocBytes == 0ull)) {
        g_umaCopySyncTelemetry.texPlacedRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const UINT64 srcOffset = rawSrcLoc.PlacedFootprint.Offset;
    // The projected caller already checked GPU ownership at each native row
    // involved in this copy. Read the CPU mirror at the original title offset.
    if (!checkedProjectedSpan && srcNativeMat &&
        (pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(srcNativeMat, srcOffset, copyBytes) ||
         HasListDeferredGpuWriteOverlap(
             self, self->bindingIdentity, self->recordingGeneration, srcNativeMat, srcOffset, copyBytes))) {
        g_umaCopySyncTelemetry.texPlacedRejGpuWr.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    void* const rawSrcCpu = srcProxy->ActiveCpuAddress();
    const UINT64 srcCpuBytes = srcProxy->ActiveCpuBytes();
    if (!rawSrcCpu || srcOffset > srcCpuBytes || copyBytes > srcCpuBytes - srcOffset) {
        g_umaCopySyncTelemetry.texPlacedRejCpuBnd.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const UINT64 rawSrcAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawSrcCpu));
    if (!IsScarlettUmaRangeAccessible(rawSrcAddr, srcOffset, copyBytes, /*needWrite=*/false)) {
        g_umaCopySyncTelemetry.texPlacedRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    ID3D12Device* device = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fallbackDev;
    if (!device && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
        device = fallbackDev.Get();
    }
    if (!device) {
        g_umaCopySyncTelemetry.texPlacedRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    std::byte* stagingPtr = nullptr;
    UINT64 stagingOffset = 0ull;
    bool needsUnmap = false;
    if (!UmaCopyStagingPool::Instance().AcquireSlice(
            device, allocBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, false,
            outStagingKeepAlive, stagingPtr, stagingOffset, needsUnmap) ||
        !outStagingKeepAlive || !stagingPtr) {
        g_umaCopySyncTelemetry.texPlacedRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const bool copied = CopyFromScarlettUmaCpu(stagingPtr, rawSrcAddr, srcOffset, copyBytes);
    if (copied && allocBytes > copyBytes) {
        std::memset(stagingPtr + copyBytes, 0, static_cast<size_t>(allocBytes - copyBytes));
    }
    if (needsUnmap) {
        const D3D12_RANGE writtenRange{0, copied ? static_cast<SIZE_T>(allocBytes) : 0u};
        outStagingKeepAlive->Unmap(0u, &writtenRange);
    }
    if (!copied) {
        outStagingKeepAlive.Reset();
        g_umaCopySyncTelemetry.texPlacedRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    outStagedLoc = rawSrcLoc;
    outStagedLoc.pResource = outStagingKeepAlive.Get();
    outStagedLoc.PlacedFootprint.Offset = stagingOffset;
    g_umaCopySyncTelemetry.texCpuSrc.fetch_add(1ull, std::memory_order_relaxed);
    g_umaCopySyncTelemetry.cpuBytes.fetch_add(copyBytes, std::memory_order_relaxed);
    return true;
}

} // namespace

namespace cmdlist_core_detail {

bool AcquireSmallBufferReadback(ID3D12Device* device, UINT64 bytes,
    ComPtr<ID3D12Resource>& buffer, UINT64& offset) noexcept
{
    return SmallReadbackStagingPool::Instance().AcquireSlice(device, bytes, buffer, offset);
}

std::atomic<bool> g_cmdListGpuActiveShuttingDown{false};
std::atomic<uint32_t> g_listsWithPendingBarriers{0u};

CmdListGpuActivePool::~CmdListGpuActivePool()
{
    if (mappedReadback && readback) {
        const D3D12_RANGE noWrite{0u, 0u};
        readback->Unmap(0u, &noWrite);
    }
}

uint32_t CmdListGpuActivePool::AllocateSlot() noexcept
{
    const uint32_t start = nextWord.fetch_add(1u, std::memory_order_relaxed);
    for (uint32_t i = 0; i < kSlotWords; ++i) {
        const uint32_t word = (start + i) % kSlotWords;
        UINT64 bits = occupied[word].load(std::memory_order_relaxed);
        while (bits != UINT64_MAX) {
            const uint32_t bit = static_cast<uint32_t>(std::countr_zero(~bits));
            if (occupied[word].compare_exchange_weak(bits, bits | (UINT64{1} << bit),
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return word * 64u + bit;
            }
        }
    }
    return UINT32_MAX;
}

void CmdListGpuActivePool::FreeSlot(uint32_t slot) noexcept
{
    occupied[slot / 64u].fetch_and(~(UINT64{1} << (slot % 64u)), std::memory_order_release);
}

CmdListGpuActiveLease::CmdListGpuActiveLease(
    const std::shared_ptr<CmdListGpuActivePool>& p, uint32_t s) noexcept
    : pool(p), slot(s)
{
}

HRESULT STDMETHODCALLTYPE CmdListGpuActiveLease::QueryInterface(REFIID iid, void** out) noexcept
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
    *out = static_cast<IUnknown*>(this);
    AddRef();
    return S_OK;
}

ULONG STDMETHODCALLTYPE CmdListGpuActiveLease::AddRef() noexcept
{
    return refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG STDMETHODCALLTYPE CmdListGpuActiveLease::Release() noexcept
{
    const ULONG remaining = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (!remaining) {
        // The last reference is released only after the recording and every
        // in-flight replay are gone. Verify the marker before sampling.
        if (resolved && retirementFence && retirementValue && !pool->failed &&
            pool->mappedReadback && pool->frequencyHz) {
            const UINT64 completed = retirementFence->GetCompletedValue();
            if (completed != UINT64_MAX && completed >= retirementValue) {
                UINT64 ticks[2]{};
                std::memcpy(ticks, pool->mappedReadback + SIZE_T{slot} * sizeof(ticks), sizeof(ticks));
                if (ticks[0] && ticks[1] >= ticks[0]) {
                    const UINT64 delta = ticks[1] - ticks[0];
                    if (delta < pool->frequencyHz * 10ull) {
                        pc_compat::GetScarlettGpuTimestampProfile().RecordSubmitActiveGpuTicks(
                            pool->frequencyHz, delta, true);
                    }
                }
            }
        }
        pool->FreeSlot(slot);
        delete this;
    }
    return remaining;
}

std::shared_ptr<CmdListGpuActivePool> GetOrCreateCmdListGpuActivePool(ScarlettCommandList* self) noexcept
{
    if (!self || !self->desktop || g_cmdListGpuActiveShuttingDown.load(std::memory_order_acquire)) {
        return nullptr;
    }
    ID3D12Device* dev = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> devHolder;
    if (!dev) {
        if (FAILED(self->desktop->GetDevice(IID_PPV_ARGS(devHolder.GetAddressOf())))) {
            return nullptr;
        }
        dev = devHolder.Get();
    }
    if (!dev) {
        return nullptr;
    }
    {
        SrwSharedGuard lock(g_cmdListGpuActivePoolLock);
        for (const auto& weak : g_cmdListGpuActivePools) {
            if (auto p = weak.lock(); p && p->deviceKey == dev) {
                return p;
            }
        }
    }
    SrwExclusiveGuard lock(g_cmdListGpuActivePoolLock);
    for (auto it = g_cmdListGpuActivePools.begin(); it != g_cmdListGpuActivePools.end();) {
        if (auto p = it->lock()) {
            if (p->deviceKey == dev) return p;
            ++it;
        } else {
            it = g_cmdListGpuActivePools.erase(it);
        }
    }
    std::shared_ptr<CmdListGpuActivePool> pool;
    try {
        pool = std::make_shared<CmdListGpuActivePool>();
    } catch (...) {
        return {};
    }
    pool->deviceKey = dev;
    // Always query this device's own queue frequency; a process-wide latest
    // frequency from another device/queue would mis-scale this pool's ticks.
    UINT64 freqHz = 0ull;
    {
        const D3D12_COMMAND_QUEUE_DESC qDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        ComPtr<ID3D12CommandQueue> tempQueue;
        if (SUCCEEDED(dev->CreateCommandQueue(&qDesc, IID_PPV_ARGS(tempQueue.GetAddressOf()))) && tempQueue) {
            static_cast<void>(tempQueue->GetTimestampFrequency(&freqHz));
        }
    }
    if (freqHz == 0ull) {
        pool->failed = true;
    } else {
        const UINT queryCount = CmdListGpuActivePool::kMaxSlots * 2u;
        const D3D12_QUERY_HEAP_DESC qhDesc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, queryCount, 0u};
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = static_cast<UINT64>(queryCount) * sizeof(UINT64);
        rbDesc.Height = 1u;
        rbDesc.DepthOrArraySize = 1u;
        rbDesc.MipLevels = 1u;
        rbDesc.Format = DXGI_FORMAT_UNKNOWN;
        rbDesc.SampleDesc = {1u, 0u};
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const D3D12_HEAP_PROPERTIES rbHeap{
            D3D12_HEAP_TYPE_READBACK,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN,
            1u,
            1u,
        };
        if (FAILED(dev->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(pool->queryHeap.GetAddressOf()))) ||
            FAILED(dev->CreateCommittedResource(
                &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(pool->readback.GetAddressOf())))) {
            pool->queryHeap.Reset();
            pool->readback.Reset();
            pool->failed = true;
        } else {
            const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(rbDesc.Width)};
            void* mapped = nullptr;
            if (FAILED(pool->readback->Map(0u, &readRange, &mapped)) || !mapped) {
                pool->queryHeap.Reset();
                pool->readback.Reset();
                pool->failed = true;
            } else {
                pool->mappedReadback = static_cast<const unsigned char*>(mapped);
                pool->frequencyHz = freqHz;
            }
        }
    }
    try {
        g_cmdListGpuActivePools.emplace_back(pool);
    } catch (...) {
        return {};
    }
    return pool;
}

void DetachCmdListGpuActivePoolsOnExit() noexcept
{
    g_cmdListGpuActiveShuttingDown.store(true, std::memory_order_release);
    SrwExclusiveGuard lock(g_cmdListGpuActivePoolLock);
    for (const auto& weak : g_cmdListGpuActivePools) {
        const auto p = weak.lock();
        if (!p) continue;
        p->failed = true;
        p->mappedReadback = nullptr;
        static_cast<void>(p->readback.Detach());
        static_cast<void>(p->queryHeap.Detach());
    }
}

CommandListCoreSideState* FindSideState(const ScarlettCommandList* list) noexcept
{
    if (!list) {
        return nullptr;
    }
    const uint64_t epoch = g_sideStateDestroyEpoch.load(std::memory_order_acquire);
    auto& tls = GetSideStateTls();
    if (auto* cached = tls.Lookup(list, epoch)) {
        return cached;
    }
    auto& shard = GetSideStateShard(list);
    CommandListCoreSideState* found = nullptr;
    {
        SrwSharedGuard lock(shard.lock);
        const auto it = shard.map.find(list);
        if (it != shard.map.end()) {
            found = it->second.get();
        }
    }
    if (found) {
        tls.Insert(list, found, epoch);
    }
    return found;
}

CommandListCoreSideState* GetOrCreateSideState(const ScarlettCommandList* list) noexcept
{
    if (!list) {
        return nullptr;
    }
    const uint64_t epoch = g_sideStateDestroyEpoch.load(std::memory_order_acquire);
    auto& tls = GetSideStateTls();
    if (auto* cached = tls.Lookup(list, epoch)) {
        return cached;
    }
    auto& shard = GetSideStateShard(list);
    CommandListCoreSideState* result = nullptr;
    {
        SrwSharedGuard lock(shard.lock);
        const auto it = shard.map.find(list);
        if (it != shard.map.end()) {
            result = it->second.get();
        }
    }
    if (!result) {
        try {
            auto created = std::make_unique<CommandListCoreSideState>();
            SrwExclusiveGuard lock(shard.lock);
            auto& slot = shard.map[list];
            if (!slot) {
                slot = std::move(created);
            }
            result = slot.get();
        } catch (...) {
            return nullptr;
        }
    }
    if (result) {
        tls.Insert(list, result, epoch);
    }
    return result;
}

void DestroySideState(const ScarlettCommandList* list) noexcept
{
    if (!list) {
        return;
    }
    auto& shard = GetSideStateShard(list);
    std::unique_ptr<CommandListCoreSideState> removed;
    {
        SrwExclusiveGuard lock(shard.lock);
        const auto it = shard.map.find(list);
        if (it != shard.map.end()) {
            removed = std::move(it->second);
            shard.map.erase(it);
        }
    }
    if (removed) {
        for (const auto& batch : removed->hwrtCompactionReadbacks) hwrt::RetireCompactionReadback(batch);
        if (auto token = removed->TakeDeferredOpenToken()) {
            if (token->CloseIfStillOpen()) {
                g_openListOptTelemetry.closedByDestroy.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (removed->pendingRegistered) {
            g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
            removed->pendingRegistered = false;
            removed->pendingBarrierCount = 0u;
        }
        g_sideStateDestroyEpoch.fetch_add(1ull, std::memory_order_acq_rel);
    }
}

void FlushPendingBarriersLocked(ScarlettCommandList* self, CommandListCoreSideState& side) noexcept
{
    const uint32_t count = side.pendingBarrierCount;
    if (count == 0u) {
        if (side.pendingRegistered) {
            side.pendingRegistered = false;
            g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
        }
        return;
    }
    side.pendingBarrierCount = 0u;
    if (side.pendingRegistered) {
        side.pendingRegistered = false;
        g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
    }
    if (self && self->desktop && !self->closed && SUCCEEDED(self->recordingStatus)) {
        self->desktop->ResourceBarrier(count, side.pendingBarriers.data());
        side.dirtyFlags |= kDirtyNativeSegmentWork;
        if (auto* const scratch = self->indirectClampScratch.get()) {
            const bool sameGen = (scratch->RecordingGeneration() == self->recordingGeneration);
            for (uint32_t i = 0u; i < count; ++i) {
                const auto& b = side.pendingBarriers[i];
                if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                    if (b.UAV.pResource == nullptr) {
                        scratch->NoteGlobalUavBarrierEmittedForGeneration(
                            self->recordingGeneration, self->indirectClampBarrierEpoch);
                    } else if (sameGen) {
                        scratch->NoteResourceUavBarrierEmittedForEpoch(
                            b.UAV.pResource, self->indirectClampBarrierEpoch);
                    }
                }
            }
        }
    }
}

void ClearPendingBarriersDiscard(CommandListCoreSideState* side) noexcept
{
    if (side) {
        side->pendingBarrierCount = 0u;
        if (side->pendingRegistered) {
            side->pendingRegistered = false;
            g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
        }
    }
}

D3D12_RESOURCE_STATES SanitizeDesktopResourceStates(
    D3D12_RESOURCE_STATES raw, D3D12_COMMAND_LIST_TYPE listType) noexcept
{
    uint32_t mask = kValidDesktopDirectResourceStateMask;
    if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
        mask = kValidDesktopCopyResourceStateMask;
    } else if (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        mask = kValidDesktopComputeResourceStateMask;
    } else if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
               listType != D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        mask = kValidDesktopVideoResourceStateMask;
    }
    return static_cast<D3D12_RESOURCE_STATES>(static_cast<uint32_t>(raw) & mask);
}

D3D12_RESOURCE_BARRIER_FLAGS SanitizeDesktopBarrierFlags(
    D3D12_RESOURCE_BARRIER_TYPE type, D3D12_RESOURCE_BARRIER_FLAGS rawFlags) noexcept
{
    if (type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
        return D3D12_RESOURCE_BARRIER_FLAG_NONE;
    }
    constexpr uint32_t kValidSplitMask =
        static_cast<uint32_t>(D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) |
        static_cast<uint32_t>(D3D12_RESOURCE_BARRIER_FLAG_END_ONLY);
    const uint32_t masked = static_cast<uint32_t>(rawFlags) & kValidSplitMask;
    if (masked == kValidSplitMask) {
        return D3D12_RESOURCE_BARRIER_FLAG_NONE;
    }
    return static_cast<D3D12_RESOURCE_BARRIER_FLAGS>(masked);
}

HeapTransitionClass QueryHeapTransitionClassCached(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    if (!resource) {
        return HeapTransitionClass::Unknown;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta && meta->heapTransitionClass != HeapTransitionClass::Uncached) {
        return meta->heapTransitionClass;
    }
    D3D12_HEAP_PROPERTIES heapProps{};
    auto cls = HeapTransitionClass::Unknown;
    if (SUCCEEDED(GetBufferBackingHeapProperties(*resource, &heapProps, nullptr))) {
        if (IsUploadHeapType(heapProps.Type)) {
            cls = HeapTransitionClass::Upload;
        } else if (heapProps.Type == D3D12_HEAP_TYPE_READBACK) {
            cls = HeapTransitionClass::Readback;
        } else {
            cls = HeapTransitionClass::Transitionable;
        }
    }
    if (meta) {
        meta->heapTransitionClass = cls;
    }
    return cls;
}

bool IsUploadOrReadbackHeapResource(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    const auto cls = QueryHeapTransitionClassCached(resource, side);
    return cls == HeapTransitionClass::Upload || cls == HeapTransitionClass::Readback;
}

void EnqueueNativeBarrier(
    ScarlettCommandList* self,
    CommandListCoreSideState& side,
    const D3D12_RESOURCE_BARRIER& barrier,
    bool notifyIndirectClamp) noexcept
{
    if (self && notifyIndirectClamp) {
        if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            self->NotifyIndirectClampBarrierOrWrite(barrier.Transition.pResource);
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            self->NotifyIndirectClampBarrierOrWrite(barrier.UAV.pResource);
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            self->NotifyIndirectClampBarrierOrWrite(nullptr);
        }
    }
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListTypeFromSide(self, side);
    D3D12_RESOURCE_BARRIER sanitized = barrier;
    sanitized.Flags = SanitizeDesktopBarrierFlags(sanitized.Type, sanitized.Flags);
    if (sanitized.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
        ID3D12Resource* const res = sanitized.Transition.pResource;
        if (!res || IsUploadOrReadbackHeapResource(res, &side)) {
            return;
        }
        sanitized.Transition.StateBefore = SanitizeDesktopResourceStates(sanitized.Transition.StateBefore, listType);
        sanitized.Transition.StateAfter = SanitizeDesktopResourceStates(sanitized.Transition.StateAfter, listType);
        if (sanitized.Transition.StateBefore == sanitized.Transition.StateAfter) {
            return;
        }
        for (uint32_t i = side.pendingBarrierCount; i > 0u; --i) {
            auto& existing = side.pendingBarriers[i - 1u];
            if (!BarrierTouchesResource(existing, res)) {
                continue;
            }
            if (existing.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                existing.Transition.Subresource != sanitized.Transition.Subresource &&
                existing.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES &&
                sanitized.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
                // A texture range can enqueue several independent mip, slice or plane transitions.
                // Keep them in the same batch while looking for an earlier transition of this subresource.
                continue;
            }
            if (existing.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                existing.Transition.pResource == res &&
                existing.Transition.Subresource == sanitized.Transition.Subresource) {
                if (existing.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE &&
                    sanitized.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE) {
                    if (existing.Transition.StateAfter == sanitized.Transition.StateBefore) {
                        if (existing.Transition.StateBefore == sanitized.Transition.StateAfter) {
                            // Exact inverse transitions (A -> B then B -> A) with no intervening work cancel out.
                            for (uint32_t j = i - 1u; j + 1u < side.pendingBarrierCount; ++j) {
                                side.pendingBarriers[j] = side.pendingBarriers[j + 1u];
                            }
                            --side.pendingBarrierCount;
                            if (side.pendingBarrierCount == 0u && side.pendingRegistered) {
                                side.pendingRegistered = false;
                                g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
                            }
                        } else {
                            // Chain transitions (A -> B then B -> C) into a single A -> C transition.
                            existing.Transition.StateAfter = sanitized.Transition.StateAfter;
                        }
                        return;
                    }
                    if (existing.Transition.StateBefore == sanitized.Transition.StateBefore &&
                        existing.Transition.StateAfter == sanitized.Transition.StateAfter) {
                        // Exact duplicate transition on the same subresource before flush.
                        return;
                    }
                } else if (existing.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY &&
                           sanitized.Flags == D3D12_RESOURCE_BARRIER_FLAG_END_ONLY &&
                           existing.Transition.StateBefore == sanitized.Transition.StateBefore &&
                           existing.Transition.StateAfter == sanitized.Transition.StateAfter) {
                    // Split begin+end on the same command list with no intervening work collapses to NONE.
                    existing.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                    return;
                }
            }
            // Flush overlapping transitions that cannot merge, and preserve UAV/aliasing ordering.
            FlushPendingBarriersLocked(self, side);
            break;
        }
        if (side.pendingBarrierCount >= CommandListCoreSideState::kMaxPendingBarriers) {
            FlushPendingBarriersLocked(self, side);
        }
        AppendPendingBarrierUnchecked(side, sanitized);
        return;
    }

    if (sanitized.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
        if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
            return;
        }
        ID3D12Resource* const res = sanitized.UAV.pResource;
        if (res != nullptr && IsUploadOrReadbackHeapResource(res, &side)) {
            return;
        }
        if (res == nullptr) {
            if (side.pendingBarrierCount > 0u) {
                const auto& last = side.pendingBarriers[side.pendingBarrierCount - 1u];
                if (last.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && last.UAV.pResource == nullptr) {
                    return;
                }
                // Flush prior non-UAV barriers so transitions take effect before a global UAV barrier.
                bool anyNonUav = false;
                for (uint32_t i = 0u; i < side.pendingBarrierCount; ++i) {
                    if (side.pendingBarriers[i].Type != D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                        anyNonUav = true;
                        break;
                    }
                }
                if (anyNonUav) {
                    FlushPendingBarriersLocked(self, side);
                } else {
                    // All pending barriers are per-resource UAVs; a single global UAV barrier subsumes them.
                    side.pendingBarrierCount = 0u;
                }
            }
        } else {
            for (uint32_t i = side.pendingBarrierCount; i > 0u; --i) {
                const auto& existing = side.pendingBarriers[i - 1u];
                if (existing.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV &&
                    (existing.UAV.pResource == res || existing.UAV.pResource == nullptr)) {
                    return; // Duplicate consecutive UAV barrier with no intervening work.
                }
                if (BarrierTouchesResource(existing, res)) {
                    FlushPendingBarriersLocked(self, side);
                    break;
                }
            }
        }
        if (side.pendingBarrierCount >= CommandListCoreSideState::kMaxPendingBarriers) {
            FlushPendingBarriersLocked(self, side);
        }
        AppendPendingBarrierUnchecked(side, sanitized);
        return;
    }

    // Aliasing barrier: flush on any overlap or global aliasing to guarantee exact ordering.
    if (sanitized.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
        ID3D12Resource* const beforeRes = sanitized.Aliasing.pResourceBefore;
        ID3D12Resource* const afterRes = sanitized.Aliasing.pResourceAfter;
        if (side.pendingBarrierCount > 0u) {
            bool conflict = (beforeRes == nullptr || afterRes == nullptr);
            if (!conflict) {
                for (uint32_t i = 0u; i < side.pendingBarrierCount; ++i) {
                    const auto& existing = side.pendingBarriers[i];
                    if (BarrierTouchesResource(existing, beforeRes) ||
                        BarrierTouchesResource(existing, afterRes)) {
                        conflict = true;
                        break;
                    }
                }
            }
            if (conflict) {
                FlushPendingBarriersLocked(self, side);
            }
        }
        if (side.pendingBarrierCount >= CommandListCoreSideState::kMaxPendingBarriers) {
            FlushPendingBarriersLocked(self, side);
        }
        AppendPendingBarrierUnchecked(side, sanitized);
        return;
    }

    FlushPendingBarriersLocked(self, side);
    if (self && self->desktop) {
        self->desktop->ResourceBarrier(1u, &sanitized);
    }
}

bool HasClearRestoreCommonTag(ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    if (!resource) {
        return false;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta && meta->clearRestoreCommon != 0u) {
        return meta->clearRestoreCommon == 2u;
    }
    UINT tag = 0u;
    UINT size = sizeof(tag);
    const bool marked =
        SUCCEEDED(resource->GetPrivateData(kScarlettClearRestoreCommon, &size, &tag)) &&
        size == sizeof(tag) && tag == 1u;
    if (meta) {
        meta->clearRestoreCommon = marked ? 2u : 1u;
    }
    return marked;
}

bool IsBufferResourceCached(ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    if (!resource) {
        return false;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta) {
        if (meta->isBuffer != 0u) {
            return meta->isBuffer == 2u;
        }
        if (meta->hasDesc) {
            const bool isBuf = (meta->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
            meta->isBuffer = isBuf ? 2u : 1u;
            return isBuf;
        }
    }
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    const bool isBuf = (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (meta) {
        meta->desc = desc;
        meta->hasDesc = true;
        meta->isBuffer = isBuf ? 2u : 1u;
    }
    return isBuf;
}

bool CanTransitionCommonCopyResource(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    return QueryHeapTransitionClassCached(resource, side) == HeapTransitionClass::Transitionable;
}

UINT ComputeMaxTextureSubresources(const D3D12_RESOURCE_DESC& desc) noexcept
{
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return 1u;
    }
    const UINT mips = desc.MipLevels > 0u ? static_cast<UINT>(desc.MipLevels) : 1u;
    const UINT slices = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u
        : (desc.DepthOrArraySize > 0u ? static_cast<UINT>(desc.DepthOrArraySize) : 1u);
    return mips * slices * 2u;
}

void RetainTransferResourceDedup(
    std::vector<ComPtr<ID3D12Resource>>& retained,
    ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return;
    }
    const size_t n = retained.size();
    const size_t scanStart = (n > 16u) ? (n - 16u) : 0u;
    for (size_t i = n; i > scanStart; --i) {
        if (retained[i - 1u].Get() == resource) {
            return;
        }
    }
    try {
        retained.emplace_back(resource);
    } catch (...) {
    }
}

std::shared_ptr<const PredicatedBufferCopyResult> PreparePredicatedBufferCopyResult(ScarlettCommandList& self) noexcept
try
{
    ID3D12Device* device = self.cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fetchedDev;
    if (!device) {
        if (!self.desktop || FAILED(self.desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) return {};
        device = fetchedDev.Get();
        if (!device) return {};
    }
    auto result = std::make_shared<PredicatedBufferCopyResult>();
    constexpr std::array<UINT64, 2u> values{0ull, 1ull};
    std::byte* mapped = nullptr;
    bool needsUnmap = false;
    if (!SmallReadbackStagingPool::Instance().AcquireSlice(
            device, sizeof(UINT64), result->readback, result->readbackOffset) ||
        !UmaCopyStagingPool::Instance().AcquireSlice(device, sizeof(values), alignof(UINT64),
            /*allowBar=*/false, result->constants, mapped, result->constantsOffset, needsUnmap) ||
        !result->readback || !result->constants || !mapped) {
        return {};
    }
    std::memcpy(mapped, values.data(), sizeof(values));
    if (needsUnmap) {
        constexpr D3D12_RANGE written{0u, sizeof(values)};
        result->constants->Unmap(0u, &written);
    }
    return result;
} catch (const std::bad_alloc&) {
    return {};
}

constexpr UINT64 kMaxForcedDefaultReadbackBytes = 512ull * 1024ull;

bool TryQueueBufferCpuReadback(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 dstGpuOffset,
    UINT64 copyBytes,
    BufferReadbackOptions options) noexcept
{
    if (!self || self->closed || !self->desktop || !rawDest || !dstNative || copyBytes == 0ull) {
        return false;
    }
    constexpr UINT64 kMaxSmallDefaultReadbackBytes = 256ull * 1024ull;
    constexpr UINT64 kMaxReadbackHeapPublishBytes = 64ull * 1024ull * 1024ull;
    const auto fail = [&](HRESULT hr) noexcept {
        if (options.predicatedCopy) {
            self->RecordFailure("PredicatedBufferCopyReadback", 0u, nullptr, hr, dstOffset, dstGpuOffset, copyBytes);
        }
        return false;
    };
    auto* const dstProxy = pc_compat::ScarlettResource::TryFromResource(rawDest);
    if (!dstProxy || !dstProxy->ActiveCpuAddress()) {
        return false;
    }
    D3D12_HEAP_PROPERTIES dstHeap{};
    if (FAILED(GetBufferBackingHeapProperties(*dstNative, &dstHeap, nullptr))) {
        return false;
    }
    const bool isReadbackHeap = (dstHeap.Type == D3D12_HEAP_TYPE_READBACK);
    const bool isSmallDefault =
        (dstHeap.Type == D3D12_HEAP_TYPE_DEFAULT || dstHeap.Type == D3D12_HEAP_TYPE_CUSTOM) &&
        (copyBytes <= kMaxSmallDefaultReadbackBytes ||
         (options.forceSmallDefault && copyBytes <= kMaxForcedDefaultReadbackBytes));
    if (!options.stagedUpload && !isReadbackHeap && !isSmallDefault) {
        if (copyBytes >= (1024ull * 1024ull)) {
            pc_compat::NotePlacedBufferReadbackRejectedTooLarge();
        }
        return false;
    }
    if ((!options.stagedUpload && copyBytes > kMaxReadbackHeapPublishBytes) ||
        copyBytes > static_cast<UINT64>((std::numeric_limits<UINT>::max)())) {
        return false;
    }
    const UINT64 cpuBytes = dstProxy->ActiveCpuBytes();
    if (dstOffset > cpuBytes || copyBytes > cpuBytes - dstOffset) {
        return false;
    }
    const UINT64 rawDstAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(dstProxy->ActiveCpuAddress()));
    if (!IsScarlettUmaRangeAccessible(rawDstAddr, dstOffset, copyBytes, /*needWrite=*/true)) {
        return false;
    }
    CommandListCoreSideState* const activeSide = side ? side : GetOrCreateSideState(self);
    if (!activeSide) {
        return fail(E_OUTOFMEMORY);
    }

    pc_compat::PlacedBufferReadback rb{};
    rb.source = dstNative;
    rb.destination = dstNative;
    rb.titleBuffer = dstProxy;
    rb.titleBacking = dstProxy->ActiveCpuAddress();
    rb.destinationOffset = dstOffset;
    rb.titlePitch = static_cast<UINT>(copyBytes);
    rb.rowBytes = static_cast<UINT>(copyBytes);
    rb.hostFootprint.Footprint.Format = DXGI_FORMAT_UNKNOWN;
    rb.hostFootprint.Footprint.Width = static_cast<UINT>(copyBytes);
    rb.hostFootprint.Footprint.Height = 1u;
    rb.hostFootprint.Footprint.Depth = 1u;
    rb.hostFootprint.Footprint.RowPitch = static_cast<UINT>(copyBytes);

    const bool needsPayloadCopy = !options.stagedUpload && !isReadbackHeap;
    ID3D12Device* device = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fetchedDev;
    if (needsPayloadCopy && !device) {
        const HRESULT hr = self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf()));
        if (FAILED(hr)) return fail(hr);
        device = fetchedDev.Get();
        if (!device) return fail(E_POINTER);
    }
    if (options.stagedUpload) {
        rb.readback = options.stagedUpload;
        rb.hostFootprint.Offset = options.stagedUploadOffset;
    } else if (isReadbackHeap) {
        rb.readback = dstNative;
        rb.hostFootprint.Offset = dstGpuOffset;
    } else {
        ComPtr<ID3D12Resource> stagingRb;
        UINT64 stagingOffset = 0ull;
        if (!SmallReadbackStagingPool::Instance().AcquireSlice(device, copyBytes, stagingRb, stagingOffset) || !stagingRb) {
            return fail(E_OUTOFMEMORY);
        }
        rb.readback = std::move(stagingRb);
        rb.hostFootprint.Offset = stagingOffset;
    }

    if (!rb.CaptureMappingGeneration()) return fail(HRESULT_FROM_WIN32(ERROR_RETRY));
    if (rb.destination) {
        rb.destinationWriteEpoch =
            pc_compat::GpuWrittenResourceTracker::Instance().QueryWriteEpoch(rb.destination.Get());
    }
    try {
        if (options.predicatedCopy) {
            rb.predicatedCopy = options.predicateResult ? options.predicateResult : PreparePredicatedBufferCopyResult(*self);
            if (!rb.predicatedCopy) return fail(E_OUTOFMEMORY);
        }
        activeSide->placedBufferReadbacks.push_back(std::move(rb));
    } catch (const std::bad_alloc&) {
        return fail(E_OUTOFMEMORY);
    }
    // Retain staging before recording a command that references it.
    // A failed allocation/capture must not leave a dangling GPU copy.
    const auto& recorded = activeSide->placedBufferReadbacks.back();
    if (needsPayloadCopy) {
        CommonCopyBarrierContext barrierCtx{};
        barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COPY_SOURCE, activeSide,
                                 self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
        CommonCopyBarrierContext::PreSync(self->desktop.Get(), dstNative, true, &barrierCtx);
        self->desktop->CopyBufferRegion(
            recorded.readback.Get(), recorded.hostFootprint.Offset, dstNative, dstGpuOffset, copyBytes);
        barrierCtx.Restore(self->desktop.Get());
    }
    if (recorded.predicatedCopy && !options.predicateResult) recorded.predicatedCopy->RecordExecuted(*self->desktop.Get());
    pc_compat::NotePlacedBufferReadbackQueued();
    return true;
}

bool TryStageQueryResolveReadback(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 copyBytes,
    QueryResolveReadbackKind kind,
    ComPtr<ID3D12Resource>& outStagingRb,
    UINT64& outStagingOffset) noexcept
{
    outStagingRb.Reset();
    outStagingOffset = 0ull;
    if (!self || self->closed || !self->desktop || !rawDest || !dstNative || copyBytes == 0ull) {
        return false;
    }
    constexpr UINT64 kMaxUploadQueryReadbackBytes = 64ull * 1024ull * 1024ull;
    const bool nativeMirror = kind == QueryResolveReadbackKind::NativeMirror;
    const UINT64 maxBytes = nativeMirror ? kMaxForcedDefaultReadbackBytes : kMaxUploadQueryReadbackBytes;
    if (copyBytes > maxBytes) {
        if (nativeMirror && copyBytes >= 1024ull * 1024ull) {
            pc_compat::NotePlacedBufferReadbackRejectedTooLarge();
        }
        return false;
    }
    auto* const dstProxy = pc_compat::ScarlettResource::TryFromResource(rawDest);
    if (!dstProxy || !dstProxy->ActiveCpuAddress()) {
        return false;
    }
    const UINT64 cpuBytes = dstProxy->ActiveCpuBytes();
    if (dstOffset > cpuBytes || copyBytes > cpuBytes - dstOffset) {
        return false;
    }
    const UINT64 rawDstAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(dstProxy->ActiveCpuAddress()));
    if (!IsScarlettUmaRangeAccessible(rawDstAddr, dstOffset, copyBytes, /*needWrite=*/true)) {
        return false;
    }
    CommandListCoreSideState* const activeSide = side ? side : GetOrCreateSideState(self);
    if (!activeSide) {
        return false;
    }

    ID3D12Device* device = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fetchedDev;
    if (!device && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) {
        device = fetchedDev.Get();
    }
    if (!device) {
        return false;
    }

    ComPtr<ID3D12Resource> stagingRb;
    UINT64 stagingOffset = 0ull;
    if (!SmallReadbackStagingPool::Instance().AcquireSlice(device, copyBytes, stagingRb, stagingOffset) ||
        !stagingRb || (stagingOffset % 8ull) != 0ull) {
        return false;
    }

    pc_compat::PlacedBufferReadback rb{};
    rb.source = nativeMirror ? dstNative : stagingRb.Get();
    rb.destination = dstNative;
    rb.readback = stagingRb;
    rb.titleBuffer = dstProxy;
    rb.titleBacking = dstProxy->ActiveCpuAddress();
    rb.destinationOffset = dstOffset;
    rb.titlePitch = static_cast<UINT>(copyBytes);
    rb.rowBytes = static_cast<UINT>(copyBytes);
    rb.hostFootprint.Offset = stagingOffset;
    rb.hostFootprint.Footprint.Format = DXGI_FORMAT_UNKNOWN;
    rb.hostFootprint.Footprint.Width = static_cast<UINT>(copyBytes);
    rb.hostFootprint.Footprint.Height = 1u;
    rb.hostFootprint.Footprint.Depth = 1u;
    rb.hostFootprint.Footprint.RowPitch = static_cast<UINT>(copyBytes);
    // Only the UPLOAD path updates title RAM without writing the native destination.
    rb.notifyUmaDirtyOnPublish = !nativeMirror;

    if (!rb.CaptureMappingGeneration()) {
        return false;
    }
    if (nativeMirror) {
        rb.destinationWriteEpoch =
            pc_compat::GpuWrittenResourceTracker::Instance().QueryWriteEpoch(dstNative);
    }
    try {
        activeSide->placedBufferReadbacks.push_back(std::move(rb));
    } catch (const std::bad_alloc&) {
        return false;
    }
    outStagingRb = std::move(stagingRb);
    outStagingOffset = stagingOffset;
    pc_compat::NotePlacedBufferReadbackQueued();
    return true;
}

} // namespace cmdlist_core_detail

namespace {

constexpr UINT kMaxPostDispatchTargetedUavBarriers = 32u;

__declspec(noinline) void RecordPostDispatchUavBarriers(
    ID3D12GraphicsCommandList& desktop, std::span<ID3D12Resource* const> resources) noexcept
{
    D3D12_RESOURCE_BARRIER barriers[kMaxPostDispatchTargetedUavBarriers];
    for (size_t i = 0u; i < resources.size(); ++i) {
        barriers[i] = {};
        barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barriers[i].UAV.pResource = resources[i];
    }
    desktop.ResourceBarrier(static_cast<UINT>(resources.size()), barriers);
}

struct PostDispatchUavBarrierProf {
    std::atomic<UINT64> globalCalls{0ull};
    std::atomic<UINT64> overflowGlobalCalls{0ull};
    std::atomic<UINT64> targetedCalls{0ull};
    std::atomic<UINT64> targetedBarriers{0ull};
    std::atomic<UINT64> deferredCalls{0ull};
    std::atomic<UINT64> immediateCalls{0ull};
};
PostDispatchUavBarrierProf g_postDispatchUavProf{};

} // namespace

void ScarlettCommandList::EnqueuePostDispatchUavBarriers(
    std::span<ID3D12Resource* const> resources, bool needsGlobal, bool defer) noexcept
{
    ID3D12Resource* const global = nullptr;
    const bool overflowGlobal = !needsGlobal && (resources.size() > kMaxPostDispatchTargetedUavBarriers);
    if (needsGlobal || overflowGlobal) {
        // The existing global fallback covers the entire dispatch, including unknown UAVs.
        resources = std::span(&global, 1u);
    }
    if (resources.empty()) {
        return;
    }
    const bool profEnabled = IsPhaseProfileEnabledFast();
    if (profEnabled) {
        if (needsGlobal) {
            g_postDispatchUavProf.globalCalls.fetch_add(1ull, std::memory_order_relaxed);
        } else if (overflowGlobal) {
            g_postDispatchUavProf.overflowGlobalCalls.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            g_postDispatchUavProf.targetedCalls.fetch_add(1ull, std::memory_order_relaxed);
            g_postDispatchUavProf.targetedBarriers.fetch_add(
                static_cast<UINT64>(resources.size()), std::memory_order_relaxed);
        }
    }
    // An exposed native list can be used without passing through the wrapper.
    if (auto* side = (defer && !externalNativeUnwrapActive) ? GetOrCreateSideState(this) : nullptr) {
        if (profEnabled) {
            g_postDispatchUavProf.deferredCalls.fetch_add(1ull, std::memory_order_relaxed);
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        for (auto* resource : resources) {
            barrier.UAV.pResource = resource;
            // The dispatch already reports which live clamp inputs it may write.
            EnqueueNativeBarrier(this, *side, barrier, /*notifyIndirectClamp=*/false);
        }
        return;
    }
    if (profEnabled) {
        g_postDispatchUavProf.immediateCalls.fetch_add(1ull, std::memory_order_relaxed);
    }
    FlushPendingBarriersIfAny(this);
    RecordPostDispatchUavBarriers(*desktop.Get(), resources);
    if (auto* const scratch = indirectClampScratch.get()) {
        const bool sameGen = (scratch->RecordingGeneration() == recordingGeneration);
        for (auto* resource : resources) {
            if (resource == nullptr) {
                scratch->NoteGlobalUavBarrierEmittedForGeneration(
                    recordingGeneration, indirectClampBarrierEpoch);
            } else if (sameGen) {
                scratch->NoteResourceUavBarrierEmittedForEpoch(
                    resource, indirectClampBarrierEpoch);
            }
        }
    }
}

void ScarlettCommandList::RestoreTextureStates() noexcept
{
    if (desktop && textureStates.HasTrackedResources()) {
        FlushPendingBarriersIfAny(this);
        textureStates.Restore(*desktop.Get());
    }
}

size_t BeginSmallSlotMemoryReadback(ScarlettCommandList* list, UINT64 titleAddress) noexcept
try
{
    constexpr UINT64 kMaxSmallWriteback = 256ull * 1024ull;
    constexpr UINT64 kLargeBufferSliceBytes = 4096ull;
    if (!list || !list->desktop || !list->resourceRegistry || !list->translatedPageDirectory) return SIZE_MAX;
    pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    pc_compat::ScarlettResourceAddressRegistry::ResolveOptions options{};
    options.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    if (!list->resourceRegistry->ResolveAny(titleAddress, resolved, options) || !resolved.native || !resolved.proxy) return SIZE_MAX;
    auto* proxy = pc_compat::ScarlettResource::TryFromResource(resolved.proxy.Get());
    if (!proxy || !proxy->ActiveCpuAddress() || proxy->ScarlettDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        proxy->TitleAddress() != resolved.baseAddress) return SIZE_MAX;
    const UINT64 width = proxy->ScarlettDesc().Width;
    if (!width || (width & 3ull) || titleAddress < resolved.baseAddress ||
        titleAddress - resolved.baseAddress >= width || width > proxy->ActiveCpuBytes() ||
        width > resolved.backingBytes || width > resolved.desc.Width) return SIZE_MAX;
    const UINT64 relOffset = titleAddress - resolved.baseAddress;
    UINT64 sliceOffset = 0ull;
    UINT64 sliceBytes = width;
    if (width > kMaxSmallWriteback) {
        sliceOffset = relOffset & ~(kLargeBufferSliceBytes - 1ull);
        const UINT64 sliceEnd = (std::min)(width, sliceOffset + kLargeBufferSliceBytes);
        sliceBytes = (sliceEnd - sliceOffset) & ~3ull;
        if (sliceBytes == 0ull) return SIZE_MAX;
    }
    if (!list->translatedPageDirectory->IsWritableTitleBufferRange(
            resolved.baseAddress + sliceOffset, sliceBytes, resolved.native.Get(), sliceOffset)) return SIZE_MAX;
    D3D12_HEAP_PROPERTIES heap{};
    if (FAILED(GetBufferBackingHeapProperties(*resolved.native.Get(), &heap, nullptr)) ||
        (heap.Type != D3D12_HEAP_TYPE_DEFAULT && heap.Type != D3D12_HEAP_TYPE_CUSTOM)) return SIZE_MAX;
    const auto fastProbe = ProbeFastXMemRegionForReadback(resolved.baseAddress + sliceOffset, sliceBytes);
    if (!fastProbe.confirmedCommittedWritable) {
        const auto backing = reinterpret_cast<UINT_PTR>(proxy->ActiveCpuAddress());
        if (!IsScarlettUmaRangeAccessible(backing, sliceOffset, sliceBytes, true)) return SIZE_MAX;
    }
    auto* side = GetOrCreateSideState(list);
    if (!side) return SIZE_MAX;
    ID3D12Device* device = list->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> holdDevice;
    if (!device && SUCCEEDED(list->desktop->GetDevice(IID_PPV_ARGS(holdDevice.GetAddressOf())))) device = holdDevice.Get();
    ComPtr<ID3D12Resource> staging;
    UINT64 slabOffset = 0ull;
    if (!SmallReadbackStagingPool::Instance().AcquireSlice(device, 2ull * sliceBytes, staging, slabOffset)) return SIZE_MAX;
    pc_compat::PlacedBufferReadback rb{};
    rb.source = resolved.native;
    rb.destination = resolved.native;
    rb.titleBuffer = resolved.proxy;
    rb.titleBacking = proxy->ActiveCpuAddress();
    rb.destinationOffset = sliceOffset;
    rb.readback = std::move(staging);
    rb.rowBytes = rb.titlePitch = static_cast<UINT>(sliceBytes);
    rb.hostFootprint = {slabOffset + sliceBytes, {DXGI_FORMAT_UNKNOWN, static_cast<UINT>(sliceBytes), 1u, 1u, static_cast<UINT>(sliceBytes)}};
    rb.compareBeforeOffset = slabOffset;
    rb.urgentSyncPublish = true;
    rb.notifyUmaDirtyOnPublish = true;
    if (!rb.CaptureMappingGeneration()) return SIZE_MAX;
    const size_t index = side->placedBufferReadbacks.size();
    side->placedBufferReadbacks.push_back(std::move(rb));
    const auto& record = side->placedBufferReadbacks.back();
    CommonCopyBarrierContext barriers{};
    barriers.AddTransition(record.source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_SOURCE, side, list->computeRecording.UmaPoolStateBeforeCopy(record.source.Get()));
    CommonCopyBarrierContext::PreSync(list->desktop.Get(), record.source.Get(), true, &barriers);
    list->desktop->CopyBufferRegion(
        record.readback.Get(), record.compareBeforeOffset, record.source.Get(), record.destinationOffset, sliceBytes);
    barriers.Restore(list->desktop.Get());
    return index;
}
catch (...) { return SIZE_MAX; }

void FinishSmallSlotMemoryReadback(ScarlettCommandList* list, size_t index) noexcept
{
    if (!list || index == SIZE_MAX) return;
    auto* side = FindSideState(list);
    if (!side || index >= side->placedBufferReadbacks.size()) return;
    const auto& record = side->placedBufferReadbacks[index];
    CommonCopyBarrierContext barriers{};
    barriers.AddTransition(record.source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_SOURCE, side, list->computeRecording.UmaPoolStateBeforeCopy(record.source.Get()));
    CommonCopyBarrierContext::PreSync(list->desktop.Get(), record.source.Get(), true, &barriers);
    list->desktop->CopyBufferRegion(record.readback.Get(), record.hostFootprint.Offset,
        record.source.Get(), record.destinationOffset, record.rowBytes);
    barriers.Restore(list->desktop.Get());
    pc_compat::NotePlacedBufferReadbackQueued();
}

namespace {

bool IsNativeResourceInPlaceTagged(ID3D12Resource* native) noexcept
{
    if (!native) {
        return false;
    }
    UINT32 tag = 0u;
    UINT bytes = sizeof(tag);
    return SUCCEEDED(native->GetPrivateData(kScarlettInPlaceBufferGuid, &bytes, &tag)) &&
           bytes == sizeof(tag) &&
           tag == kScarlettInPlaceBufferTag;
}

struct SelectiveUavProfCounters {
    std::atomic<UINT64> prepTicks{0ull};
    StripedAtomicU64<16u> boundedTicks{}, boundedCalls{};
    StripedAtomicU64<16u> boundedMetadataTicks{}, boundedMetadataCalls{};
    StripedAtomicU64<16u> boundedCoverageTicks{}, boundedCoverageCalls{};
    StripedAtomicU64<16u> boundedProbeTicks{}, boundedProbeCalls{};
    StripedAtomicU64<16u> boundedAliasTicks{}, boundedAliasCalls{};
    StripedAtomicU64<16u> boundedValidateTicks{}, boundedValidateCalls{};
    StripedAtomicU64<16u> boundedValResolveTicks{}, boundedValAccTicks{}, boundedValCapTplTicks{}, boundedValCapMissTicks{};
    StripedAtomicU64<16u> boundedStageRecordTicks{}, boundedStageRecordCalls{};
    std::atomic<UINT64> aliasPlanTicks{0ull};
    std::atomic<UINT64> aliasPlanQueryTicks{0ull};
    std::atomic<UINT64> aliasPlanResolveTicks{0ull};
    std::atomic<UINT64> aliasPlanSnapshotTicks{0ull};
    std::atomic<UINT64> aliasPlanEarlySkipTicks{0ull};
    std::atomic<UINT64> aliasPlanRealCopyTicks{0ull};
    std::atomic<UINT64> aliasPlanShadowOverlapTicks{0ull};
    std::atomic<UINT64> aliasPlanMapGenChangeTicks{0ull};
    std::atomic<UINT64> aliasCopyTicks{0ull};
    std::atomic<UINT64> metaTicks{0ull};
    std::atomic<UINT64> accessTicks{0ull};
    std::atomic<UINT64> captureTicks{0ull};
    std::atomic<UINT64> stageTicks{0ull};
    std::atomic<UINT64> recordTicks{0ull};
    std::atomic<UINT64> queued{0ull};
    std::atomic<UINT64> tplHit{0ull};
    std::atomic<UINT64> fastConfirm{0ull};
    std::atomic<UINT64> gpuOptSkip{0ull};
    std::atomic<UINT64> accFail{0ull};
    std::atomic<UINT64> capFail{0ull};
    std::atomic<UINT64> capFailUnbStable{0ull};
    std::atomic<UINT64> capFailUnbRace{0ull};
    std::atomic<UINT64> capFailBndEntryWait{0ull};
    std::atomic<UINT64> capFailBndEntryDrop{0ull};
    std::atomic<UINT64> capFailBndStable{0ull};
    std::atomic<UINT64> capFailBndRace{0ull};
    std::atomic<UINT64> capFailBndMatch{0ull};
    std::atomic<UINT64> capFailBndLayTpl{0ull};
    std::atomic<UINT64> capFailBndLayNew{0ull};
    std::atomic<UINT64> budgetSkip{0ull};
    std::atomic<UINT64> aliasCopies{0ull};
    std::atomic<UINT64> aliasCopyBytes{0ull};
    std::atomic<UINT64> aliasCopyGroups{0ull};
    std::atomic<UINT64> aliasPlanRetries{0ull};
    std::atomic<UINT64> aliasPlanSnapshots{0ull};
    std::atomic<UINT64> aliasFastSkip{0ull};
    std::atomic<UINT64> aliasQueryMcTicks{0ull};
    std::atomic<UINT64> aliasQueryMcCalls{0ull};
    std::atomic<UINT64> aliasQueryScTicks{0ull};
    std::atomic<UINT64> aliasQueryScCalls{0ull};
    std::atomic<UINT64> aliasQueryPrTicks{0ull};
    std::atomic<UINT64> aliasQueryPrCalls{0ull};
    std::atomic<UINT64> aliasQuerySnTicks{0ull};
    std::atomic<UINT64> aliasQuerySnCalls{0ull};
    std::atomic<UINT64> aliasNoChunkRange{0ull};
    std::atomic<UINT64> aliasNoSecEpoch{0ull};
    std::atomic<UINT64> aliasNsUnsafe{0ull};
    std::atomic<UINT64> aliasNsPeerGen{0ull};
    std::atomic<UINT64> aliasNsNoPeer{0ull};
    std::atomic<UINT64> aliasNsSpanFail{0ull};
    std::atomic<UINT64> aliasOverflowSpans{0ull};
    std::atomic<UINT64> aliasMaxQueryBytes{0ull};
    std::atomic<UINT64> aliasTargetsFound{0ull};
    std::atomic<UINT64> aliasRawTargets{0ull};
    std::atomic<UINT64> aliasSelfErased{0ull};
    std::atomic<UINT64> aliasWritersSeen{0ull};
    std::atomic<UINT64> aliasRejSrcHeap{0ull};
    std::atomic<UINT64> aliasRejNonBuf{0ull};
    std::atomic<UINT64> aliasRejSameStor{0ull};
    std::atomic<UINT64> aliasRejNonTrans{0ull};
};

SelectiveUavProfCounters g_selectiveUavProf{};

inline void RecordAliasMaxQueryBytes(UINT64 queryBytes) noexcept
{
    if (!IsPhaseProfileEnabledFast()) return;
    UINT64 prev = g_selectiveUavProf.aliasMaxQueryBytes.load(std::memory_order_relaxed);
    while (queryBytes > prev &&
           !g_selectiveUavProf.aliasMaxQueryBytes.compare_exchange_weak(
               prev, queryBytes, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

inline UINT64 QueryUavProfQpc() noexcept
{
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<UINT64>(li.QuadPart);
}

struct AliasPropagationTimer {
    std::atomic<UINT64>& ticks;
    const UINT64 start = IsPhaseProfileEnabledFast() ? QueryUavProfQpc() : 0ull;

    ~AliasPropagationTimer() noexcept {
        if (start == 0ull) return;
        const UINT64 end = QueryUavProfQpc();
        if (end > start) ticks.fetch_add(end - start, std::memory_order_relaxed);
    }
};

bool IsXMemRangeUnmappedPlaceholder(UINT64 titleVa, UINT64 bytes) noexcept
{
    if (titleVa < 0x10000ull || bytes == 0ull || bytes > UINTPTR_MAX - titleVa) {
        return false;
    }
    const auto api = pc_compat::mapped_identity::Resolve();
    if (!api.queryUmaRange) {
        return false;
    }
    UINT64 cpuVa = 0ull;
    return api.queryUmaRange(titleVa, static_cast<SIZE_T>(bytes), &cpuVa) == MEM_RESERVE;
}

// A published generation can remain unchanged while a batch replaces its
// mappings. Treat it as a cache key only when XMem also certifies stability.
std::optional<UINT64> TryGetStableAliasMappingGeneration() noexcept
{
    UINT64 generation = 0ull;
    if (pc_compat::mapped_identity::TryGetStableMappingGeneration(generation)) return generation;
    if (!GetModuleHandleW(L"xmem.dll")) return 0ull;
    return std::nullopt;
}

// Fast-path lock-free stable generation read; when a background streaming thread
// is inside an XMemCompatUpdateGpuPageMappings batch (g_compatBatchSeq odd), wait
// briefly (bounded <= maxWaitMs) so readback captures do not drop mid-batch.
std::optional<UINT64> TryWaitStableAliasMappingGeneration(
    UINT64 maxWaitMs = 8ull, bool* outWaited = nullptr) noexcept
{
    if (outWaited) *outWaited = false;
    if (const auto immediate = TryGetStableAliasMappingGeneration()) {
        return immediate;
    }
    if (outWaited) *outWaited = true;
    for (uint32_t spin = 0u; spin < 16u; ++spin) {
        _mm_pause();
        if (const auto gen = TryGetStableAliasMappingGeneration()) {
            return gen;
        }
    }
    for (uint32_t y = 0u; y < 16u; ++y) {
        ::SwitchToThread();
        if (const auto gen = TryGetStableAliasMappingGeneration()) {
            return gen;
        }
    }
    const ULONGLONG deadline = ::GetTickCount64() + maxWaitMs;
    for (;;) {
        if (const auto gen = TryGetStableAliasMappingGeneration()) {
            return gen;
        }
        if (::GetTickCount64() >= deadline) {
            return TryGetStableAliasMappingGeneration();
        }
        ::Sleep(1u);
    }
}

// CaptureSelectivePhysicalLayout calls XMemCompatWithPhysicalLayoutLeases which uses
// try_to_lock on XMem's mappingLock and physicalLock. During command-list recording
// (no queue submit lock held), brief ERROR_BUSY contention from background physical
// allocations does not advance mappingGen; retry briefly before failing.
bool TryCaptureSelectivePhysicalLayoutWithRetry(
    pc_compat::PlacedBufferReadback& rb,
    const pc_compat::mapped_identity::PhysicalLayoutLease& physicalLayout,
    UINT64 expectedMappingGen,
    bool* outMappingGenAdvanced = nullptr,
    HRESULT* outLastProbeHr = nullptr) noexcept
{
    if (outMappingGenAdvanced) *outMappingGenAdvanced = false;
    if (outLastProbeHr) *outLastProbeHr = S_OK;
    if (!physicalLayout) return true;
    const ULONGLONG deadline = ::GetTickCount64() + 12ull;
    uint32_t sOkRetries = 0u;
    for (uint32_t attempt = 0u; ; ++attempt) {
        auto layoutCopy = physicalLayout;
        if (rb.CaptureSelectivePhysicalLayout(std::move(layoutCopy))) {
            return true;
        }
        const auto curGen = TryWaitStableAliasMappingGeneration(12ull);
        if (!curGen || *curGen != expectedMappingGen) {
            if (outMappingGenAdvanced) *outMappingGenAdvanced = true;
            return false;
        }
        const XMemCompatPhysicalLayoutLease* const leases[]{physicalLayout.get()};
        const HRESULT probeHr = pc_compat::mapped_identity::WithPhysicalLayoutLeases(
            leases, [](void*) noexcept -> HRESULT { return S_OK; }, nullptr);
        if (outLastProbeHr) *outLastProbeHr = probeHr;
        if (probeHr == S_OK) {
            if (sOkRetries++ >= 2u) {
                return false;
            }
        } else if (probeHr != HRESULT_FROM_WIN32(ERROR_BUSY)) {
            // Permanent stale lease (e.g. ERROR_RETRY): do not spin.
            return false;
        }
        if (attempt >= 32u || ::GetTickCount64() >= deadline) {
            return false;
        }
        if (attempt < 8u) {
            _mm_pause();
        } else if (attempt < 16u) {
            ::SwitchToThread();
        } else {
            ::Sleep(1u);
        }
    }
}

void RecordUavCapFailSample(
    const char* subCause,
    UINT64 titleVa,
    UINT64 bytes,
    UINT64 shaderHashPrefix,
    UINT64 preGen,
    UINT64 postGen) noexcept
{
    struct SampleKey {
        UINT64 page64k = 0ull;
        UINT64 bytes = 0ull;
        const char* subCause = nullptr;
    };
    static SRWLOCK s_lock = SRWLOCK_INIT;
    static std::array<SampleKey, 8u> s_seen{};
    static size_t s_seenCount = 0u;
    if (s_seenCount >= s_seen.size()) {
        return;
    }
    const UINT64 page64k = titleVa & ~0xFFFFull;
    bool isNew = false;
    {
        SrwExclusiveGuard guard(s_lock);
        if (s_seenCount < s_seen.size()) {
            bool dup = false;
            for (size_t i = 0u; i < s_seenCount; ++i) {
                if (s_seen[i].page64k == page64k && s_seen[i].bytes == bytes &&
                    s_seen[i].subCause == subCause) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                s_seen[s_seenCount++] = SampleKey{page64k, bytes, subCause};
                isNew = true;
            }
        }
    }
    if (!isNew) {
        return;
    }
    UINT32 xmemCat = 0u;
    UINT32 xmemFlags = 0u;
    UINT64 xmemRegSize = 0ull;
    if (const HMODULE mod = ::GetModuleHandleW(L"xmem.dll")) {
        if (const auto fn = reinterpret_cast<PfnXMemCompatQueryRegionMetadata>(
                ::GetProcAddress(mod, "XMemCompatQueryRegionMetadata"))) {
            XMEM_COMPAT_REGION_METADATA meta{};
            if (fn(titleVa, &meta)) {
                xmemCat = meta.mappingCategory;
                xmemFlags = meta.flags;
                xmemRegSize = meta.regionSize;
            }
        }
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (titleVa >= 0x10000ull) {
        static_cast<void>(::VirtualQuery(
            reinterpret_cast<LPCVOID>(static_cast<UINT_PTR>(titleVa)), &mbi, sizeof(mbi)));
    }
    if (pc_compat::TraceEnabled()) {
        pc_compat::Trace(
            "[pc_compat][uav_cap_fail] sub=%s va=0x%llX bytes=%llu cs=0x%016llX "
            "gen=%llu->%llu xmem(cat=%u fl=0x%X regSz=0x%llX) mbi(st=0x%lX prot=0x%lX type=0x%lX)",
            subCause ? subCause : "?",
            static_cast<unsigned long long>(titleVa),
            static_cast<unsigned long long>(bytes),
            static_cast<unsigned long long>(shaderHashPrefix),
            static_cast<unsigned long long>(preGen),
            static_cast<unsigned long long>(postGen),
            xmemCat, xmemFlags, static_cast<unsigned long long>(xmemRegSize),
            static_cast<unsigned long>(mbi.State),
            static_cast<unsigned long>(mbi.Protect),
            static_cast<unsigned long>(mbi.Type));
    }
}

// Physical intersections depend on the exact title interval and stable XMem
// generation. Registry changes still require resolving those spans again.
struct BufferAliasScratch {
    struct Observation {
        UINT64 titleBase = 0ull;
        UINT64 bytes = 0ull;
        UINT64 generation = 0ull;
        std::vector<XMemCompatPhysicalAliasSpan> spans;
    };
    static constexpr size_t kObservationSlots = 32u;
    static constexpr size_t kMaxCachedSpans = 256u;

    std::array<Observation, kObservationSlots> observations{};
    std::vector<XMemCompatPhysicalAliasSpan> spans;
    UINT32 count = 0u;
    std::span<const XMemCompatPhysicalAliasSpan> observed{};

    HRESULT Capture(UINT64 titleBase, UINT64 bytes, UINT64 expectedMappingGeneration) noexcept
    {
        observed = {};
        // The caller brackets observation use with stability checks. A locked
        // snapshot during an active mapping batch uses its own batch query.
        const size_t key = static_cast<size_t>((titleBase >> 12u) ^ (titleBase >> 19u) ^ bytes ^ (bytes >> 12u));
        auto& entry = observations[key % kObservationSlots];
        if (expectedMappingGeneration != 0ull && entry.generation == expectedMappingGeneration &&
            entry.titleBase == titleBase && entry.bytes == bytes) {
            observed = entry.spans;
            return S_OK;
        }

        const HRESULT hr = CaptureUncached(titleBase, bytes, expectedMappingGeneration);
        if (FAILED(hr)) return hr;
        observed = {spans.data(), count};
        if (expectedMappingGeneration != 0ull && count <= kMaxCachedSpans) {
            // Skip caching if storage cannot be allocated. The observation is
            // already available in the query scratch buffer.
            entry.generation = 0ull;
            try {
                entry.spans.assign(observed.begin(), observed.end());
                entry.titleBase = titleBase;
                entry.bytes = bytes;
                entry.generation = expectedMappingGeneration;
            } catch (...) {}
        }
        return S_OK;
    }

    HRESULT CaptureUncached(UINT64 titleBase, UINT64 bytes, UINT64 expectedMappingGeneration) noexcept
    try
    {
        count = 0u;
        if (expectedMappingGeneration == 0ull) {
            if (!GetModuleHandleW(L"xmem.dll")) {
                return S_OK;
            }
            return pc_compat::mapped_identity::MappingGeneration() != 0ull
                ? HRESULT_FROM_WIN32(ERROR_RETRY) : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        }
        using QueryFn = decltype(&XMemCompatQueryPhysicalAliases);
        static std::atomic<QueryFn> cachedQuery{nullptr};
        auto query = cachedQuery.load(std::memory_order_acquire);
        if (!query) {
            const auto module = GetModuleHandleW(L"xmem.dll");
            if (!module) {
                return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
            }
            query = reinterpret_cast<QueryFn>(
                GetProcAddress(module, "XMemCompatQueryPhysicalAliases"));
            if (!query) {
                return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
            }
            cachedQuery.store(query, std::memory_order_release);
        }

        UINT64 observedGeneration = 0ull;
        UINT32 observedCount = 0u;
        const auto capture = [&]() {
            return query(titleBase, static_cast<SIZE_T>(bytes), spans.data(),
                         static_cast<UINT32>(spans.size()), &observedCount, &observedGeneration) != FALSE;
        };
        bool captured = capture();
        if (!captured && observedGeneration == expectedMappingGeneration && observedCount > spans.size()) {
            spans.resize(observedCount);
            captured = capture();
        }
        if (observedGeneration != 0ull && observedGeneration != expectedMappingGeneration) {
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        }
        if (!captured || observedGeneration == 0ull || observedCount > spans.size()) {
            return E_FAIL;
        }

        const auto end = spans.begin() + observedCount;
        for (auto span = spans.begin(); span != end; ++span) {
            if (span->sourceOffset >= bytes || span->bytes == 0ull ||
                span->bytes > bytes - span->sourceOffset || span->aliasVa < 0x10000ull ||
                span->bytes > UINT64_MAX - span->aliasVa) {
                return E_UNEXPECTED;
            }
        }

        count = observedCount;
        return S_OK;
    }
    catch (...) {
        return E_OUTOFMEMORY;
    }

    std::span<const XMemCompatPhysicalAliasSpan> ObservedSpans() const noexcept
    {
        return observed;
    }
};

// Unified 64-shard cross-thread eligibility + readback capture-template cache (zero COM refs).
// Replaces separate per-thread metadata and template caches so parallel recording threads share
// a single XMem probe and CaptureMappingGeneration per buffer per mapping generation, eliminating
// redundant xmem mappingLock / VirtualQuery stalls across worker threads.
class SharedSelectiveUavReadbackCache final {
public:
    static constexpr size_t kShards = 64u;
    static constexpr size_t kSetsPerShard = 32u;
    static constexpr size_t kWays = 4u;

    static constexpr uint8_t kStatusNone = 0u;
    static constexpr uint8_t kRejectPermanent = 1u;
    static constexpr uint8_t kRejectNeedsAlias = 2u;
    static constexpr uint8_t kRejectUnmappedForMapGen = 3u;
    static constexpr uint8_t kRejectCaptureFailForMapGen = 4u;
    static constexpr uint8_t kEligibleGeneral = 5u;
    static constexpr uint8_t kEligibleXmemFullWritable = 6u;
    static constexpr uint8_t kEligibleXmemConfirmed = 7u;

    // Immutable per-(native, token) XMem region properties preserved across unrelated
    // Pool B streaming xmemMapGen bumps so recording threads avoid re-acquiring
    // xmem state.mappingLock inside XMemCompatQueryRegionMetadata.
    struct StaticMeta {
        bool valid = false;
        bool isPrivateCommitted = false;
        bool isNonStreaming = false;
        bool isSmallWcOrCoherent = false;
        bool isGpuOptimalNonCoherent = false;
        bool gpuOptimalFromReservation = false;
        bool fullRangeGpuWritable = false;
        bool confirmedWithoutRemapCheck = false;
    };

    struct LookupResult {
        uint8_t status = kStatusNone;
        StaticMeta staticMeta{};
        bool hasTemplate = false;
        const void* templateBacking = nullptr;
        UINT64 templateWidth = 0ull;
        UINT64 sliceBegin = 0ull;
        UINT64 sliceEnd = 0ull;
        pc_compat::PlacedBufferReadback templateRb{};
    };

    static SharedSelectiveUavReadbackCache& Instance() noexcept
    {
        static auto* s_instance = new SharedSelectiveUavReadbackCache();
        return *s_instance;
    }

    LookupResult Lookup(
        const ID3D12Resource* native,
        UINT64 token,
        UINT64 baseAddress,
        UINT64 backingBytes,
        UINT64 expectedWidth,
        UINT64 bufMutEpoch,
        UINT64 curXmemMapGen) noexcept
    {
        LookupResult out{};
        if (!native || token == 0ull) {
            return out;
        }
        const uint64_t h = HashKey(native, token);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 53u) & (kSetsPerShard - 1u);

        SrwSharedGuard lock(shard.lock);
        const auto& ways = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            const Entry& e = ways[w];
            if (e.native != native || e.token != token ||
                e.baseAddress != baseAddress || e.backingBytes != backingBytes ||
                (e.status == kStatusNone && !e.staticMeta.valid)) {
                continue;
            }
            out.staticMeta = e.staticMeta;
            bool statusValid = false;
            switch (e.status) {
            case kRejectPermanent:
                statusValid = true;
                break;
            case kRejectNeedsAlias:
                statusValid = (e.bufMutEpoch == bufMutEpoch) &&
                    e.metaXmemMapGen == curXmemMapGen;
                break;
            case kRejectUnmappedForMapGen:
            case kRejectCaptureFailForMapGen:
                statusValid = (curXmemMapGen != 0ull && e.metaXmemMapGen == curXmemMapGen);
                break;
            case kEligibleXmemFullWritable:
            case kEligibleXmemConfirmed:
                statusValid = e.staticMeta.isPrivateCommitted ||
                    (curXmemMapGen != 0ull && e.metaXmemMapGen == curXmemMapGen);
                break;
            case kEligibleGeneral:
                statusValid = e.staticMeta.isPrivateCommitted ||
                    curXmemMapGen == 0ull || e.metaXmemMapGen == curXmemMapGen;
                break;
            default:
                statusValid = false;
                break;
            }
            if (!statusValid) {
                return out;
            }
            out.status = e.status;
            const bool templateGenOk =
                e.staticMeta.isPrivateCommitted ||
                (curXmemMapGen != 0ull && e.templateXmemMapGen == curXmemMapGen);
            if (e.hasTemplate &&
                templateGenOk &&
                e.templateWidth == expectedWidth &&
                e.sliceEnd > e.sliceBegin) {
                out.hasTemplate = true;
                out.templateBacking = e.templateBacking;
                out.templateWidth = e.templateWidth;
                out.sliceBegin = e.sliceBegin;
                out.sliceEnd = e.sliceEnd;
                out.templateRb = e.templateRb;
            }
            return out;
        }
        return out;
    }

    void StoreStatus(
        const ID3D12Resource* native,
        UINT64 token,
        UINT64 baseAddress,
        UINT64 backingBytes,
        UINT64 bufMutEpoch,
        UINT64 metaXmemMapGen,
        uint8_t status,
        const StaticMeta* staticMeta = nullptr) noexcept
    {
        if (!native || token == 0ull || (status == kStatusNone && (!staticMeta || !staticMeta->valid))) {
            return;
        }
        const uint64_t h = HashKey(native, token);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 53u) & (kSetsPerShard - 1u);

        SrwExclusiveGuard lock(shard.lock);
        auto& ways = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].native == native && ways[w].token == token) {
                auto& dst = ways[w];
                const bool isPrivate = (staticMeta && staticMeta->valid)
                    ? staticMeta->isPrivateCommitted
                    : dst.staticMeta.isPrivateCommitted;
                const bool keepTemplate =
                    dst.hasTemplate &&
                    dst.baseAddress == baseAddress &&
                    dst.backingBytes == backingBytes &&
                    (isPrivate || (dst.templateXmemMapGen == metaXmemMapGen && metaXmemMapGen != 0ull)) &&
                    (status == kEligibleGeneral ||
                     status == kEligibleXmemFullWritable ||
                     status == kEligibleXmemConfirmed);
                dst.baseAddress = baseAddress;
                dst.backingBytes = backingBytes;
                dst.bufMutEpoch = bufMutEpoch;
                dst.metaXmemMapGen = metaXmemMapGen;
                if (status != kStatusNone) {
                    dst.status = status;
                }
                if (staticMeta && staticMeta->valid) {
                    dst.staticMeta = *staticMeta;
                }
                if (!keepTemplate) {
                    dst.hasTemplate = false;
                    dst.templateBacking = nullptr;
                    dst.templateWidth = 0ull;
                    dst.sliceBegin = 0ull;
                    dst.sliceEnd = 0ull;
                    dst.templateXmemMapGen = 0ull;
                    dst.templateRb = {};
                }
                return;
            }
        }
        const size_t victim = static_cast<size_t>(shard.nextWay[setIdx]++ & (kWays - 1u));
        Entry entry{};
        entry.native = native;
        entry.token = token;
        entry.baseAddress = baseAddress;
        entry.backingBytes = backingBytes;
        entry.bufMutEpoch = bufMutEpoch;
        entry.metaXmemMapGen = metaXmemMapGen;
        entry.status = status;
        if (staticMeta && staticMeta->valid) {
            entry.staticMeta = *staticMeta;
        }
        ways[victim] = std::move(entry);
    }

    void StoreTemplate(
        const ID3D12Resource* native,
        UINT64 token,
        UINT64 baseAddress,
        UINT64 backingBytes,
        UINT64 bufMutEpoch,
        uint8_t status,
        const StaticMeta& staticMeta,
        const void* titleBacking,
        UINT64 width,
        UINT64 sliceBegin,
        UINT64 sliceEnd,
        UINT64 xmemMapGen,
        const pc_compat::PlacedBufferReadback& capturedRb) noexcept
    {
        if (!native || token == 0ull || !titleBacking || width == 0ull ||
            sliceEnd <= sliceBegin || (xmemMapGen == 0ull && !staticMeta.isPrivateCommitted)) {
            return;
        }
        // Strip every COM ref and external lease before storing in the shared cache.
        pc_compat::PlacedBufferReadback cleanCopy = capturedRb;
        cleanCopy.source.Reset();
        cleanCopy.destination.Reset();
        cleanCopy.readback.Reset();
        cleanCopy.scratch.Reset();
        cleanCopy.titleBuffer.Reset();
        cleanCopy.rawArenaLease.reset();

        const uint64_t h = HashKey(native, token);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 53u) & (kSetsPerShard - 1u);

        SrwExclusiveGuard lock(shard.lock);
        auto& ways = shard.sets[setIdx];
        size_t targetWay = SIZE_MAX;
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].native == native && ways[w].token == token) {
                targetWay = w;
                break;
            }
        }
        if (targetWay == SIZE_MAX) {
            targetWay = static_cast<size_t>(shard.nextWay[setIdx]++ & (kWays - 1u));
        }
        auto& dst = ways[targetWay];
        dst.native = native;
        dst.token = token;
        dst.baseAddress = baseAddress;
        dst.backingBytes = backingBytes;
        dst.bufMutEpoch = bufMutEpoch;
        dst.metaXmemMapGen = xmemMapGen;
        dst.status = status;
        if (staticMeta.valid) {
            dst.staticMeta = staticMeta;
        }
        dst.hasTemplate = true;
        dst.templateBacking = titleBacking;
        dst.templateWidth = width;
        dst.sliceBegin = sliceBegin;
        dst.sliceEnd = sliceEnd;
        dst.templateXmemMapGen = xmemMapGen;
        dst.templateRb = std::move(cleanCopy);
    }

private:
    struct Entry {
        const ID3D12Resource* native = nullptr;
        UINT64 token = 0ull;
        UINT64 baseAddress = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 bufMutEpoch = 0ull;
        UINT64 metaXmemMapGen = 0ull;
        uint8_t status = kStatusNone;
        StaticMeta staticMeta{};
        bool hasTemplate = false;
        const void* templateBacking = nullptr;
        UINT64 templateWidth = 0ull;
        UINT64 sliceBegin = 0ull;
        UINT64 sliceEnd = 0ull;
        UINT64 templateXmemMapGen = 0ull;
        pc_compat::PlacedBufferReadback templateRb{};
    };

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional cache-line padding per shard
#endif
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::array<std::array<Entry, kWays>, kSetsPerShard> sets{};
        std::array<uint8_t, kSetsPerShard> nextWay{};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    static uint64_t HashKey(const ID3D12Resource* native, UINT64 token) noexcept
    {
        return (reinterpret_cast<uintptr_t>(native) * 11400714819323198485ull) ^
               (token * 14029467366897019727ull);
    }

    std::array<Shard, kShards> shards_{};
};

struct BufferAliasTarget {
    pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    UINT64 srcOff = 0ull;
    UINT64 dstOff = 0ull;
    UINT64 ovBytes = 0ull;
};

struct AliasWriteWindow {
    UINT64 begin = UINT64_MAX;
    UINT64 end = 0ull;

    bool Empty() const noexcept { return begin >= end; }
    bool Covers(UINT64 base, UINT64 width) const noexcept { return begin <= base && end >= base + width; }
    AliasWriteWindow ClipTo(UINT64 base, UINT64 width) const noexcept {
        return {(std::max)(begin, base), (std::min)(end, base + width)};
    }
};

UINT64 BufferAliasBackingWidth(UINT64 backingBytes, UINT64 nativeBaseOffset, UINT64 nativeWidth) noexcept
{
    return nativeBaseOffset < nativeWidth ? (std::min)(backingBytes, nativeWidth - nativeBaseOffset) : 0ull;
}

AliasWriteWindow GetAliasWriteWindow(
    std::span<const ComputeBufferAliasWriter> writers, const ID3D12Resource* source) noexcept
{
    // The enclosing range limits lookups. Each writer's original bounds
    // still control the copies and conflict checks after lookup.
    AliasWriteWindow window{};
    for (const auto& writer : writers) {
        if (writer.resource != source || writer.begin >= writer.end) continue;
        if (writer.end == UINT64_MAX) return {0ull, UINT64_MAX};
        window.begin = (std::min)(window.begin, writer.begin);
        window.end = (std::max)(window.end, writer.end);
    }
    return window;
}

using BufferAliasReadView = pc_compat::ScarlettResourceAddressRegistry::BufferAliasReadView;

// Combine only proven physical intersections with the registrations that cover
// each VA. A scoped registry reader supplies the same operation on the slow path.
HRESULT ResolveBufferAliasTargets(
    const pc_compat::ScarlettResourceAddressRegistry& registry, const BufferAliasReadView* view,
    UINT64 titleStart, AliasWriteWindow window,
    const ID3D12Resource* excludeNative,
    std::span<const XMemCompatPhysicalAliasSpan> spans,
    std::vector<BufferAliasTarget>& targets,
    const ID3D12Resource* selfResource = nullptr,
    const pc_compat::WritableBufferTileLayout* selfTiles = nullptr,
    size_t* outSelfSkipped = nullptr) noexcept
try
{
    const AliasPropagationTimer timer(g_selectiveUavProf.aliasPlanResolveTicks);
    std::vector<pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry> aliases;
    const auto collect = [&](UINT64 srcOff, UINT64 aliasVa, UINT64 bytes, const ID3D12Resource* excluded) -> HRESULT {
        aliases.clear();
        const HRESULT hr = view ? view->CollectOverlappingBufferAliases(aliasVa, bytes, excluded, aliases)
            : registry.CollectOverlappingBufferAliases(aliasVa, bytes, excluded, aliases);
        if (FAILED(hr)) return hr;
        for (auto& entry : aliases) {
            if (!entry.native) {
                continue;
            }
            if (entry.desc.Width == 0ull) {
                entry.desc = entry.native->GetDesc();
            }
            if (entry.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                (entry.desc.Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) != 0u) {
                continue;
            }
            const UINT64 dstBytes = BufferAliasBackingWidth(entry.backingBytes, entry.nativeBaseOffset, entry.desc.Width);
            if (dstBytes == 0ull || dstBytes > UINT64_MAX - entry.baseAddress) {
                continue;
            }
            const UINT64 begin = (std::max)(aliasVa, entry.baseAddress);
            const UINT64 end = (std::min)(aliasVa + bytes, entry.baseAddress + dstBytes);
            if (begin < end) {
                const UINT64 ovSrcOff = srcOff + (begin - aliasVa);
                const UINT64 dstOff = entry.nativeBaseOffset + (begin - entry.baseAddress);
                const UINT64 ovBytes = end - begin;
                if (selfResource && entry.native.Get() == selfResource &&
                    (ovSrcOff == dstOff ||
                     (selfTiles && selfTiles->MapsSameStorage(ovSrcOff, dstOff, ovBytes)))) {
                    if (outSelfSkipped) {
                        ++(*outSelfSkipped);
                    }
                    continue;
                }
                targets.push_back(BufferAliasTarget{
                    std::move(entry), ovSrcOff, dstOff, ovBytes});
            }
        }
        return S_OK;
    };
    HRESULT hr = collect(window.begin, titleStart, window.end - window.begin, excludeNative);
    if (FAILED(hr)) return hr;
    for (const auto& span : spans) {
        // A single title interval may contain the same PFN at a second offset.
        // Include that binding and let the native offset check resolve it.
        hr = collect(window.begin + span.sourceOffset, span.aliasVa, span.bytes, nullptr);
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}
catch (...) {
    return E_OUTOFMEMORY;
}

void MergeEquivalentBufferAliasTargets(std::vector<BufferAliasTarget>& targets) noexcept
{
    const auto relation = [](const BufferAliasTarget& t) {
        return std::pair{reinterpret_cast<uintptr_t>(t.resolved.native.Get()), t.dstOff - t.srcOff};
    };
    std::sort(targets.begin(), targets.end(), [&](const auto& a, const auto& b) {
        return std::pair{relation(a), a.srcOff} < std::pair{relation(b), b.srcOff};
    });
    // Different title aliases can name the same destination bytes. Combine
    // overlapping or adjacent copies only for a common source/destination offset.
    size_t mergedCount = 0u;
    for (auto& target : targets) {
        if (mergedCount > 0u) {
            auto& back = targets[mergedCount - 1u];
            if (relation(back) == relation(target) && target.srcOff <= back.srcOff + back.ovBytes) {
                back.ovBytes = (std::max)(back.ovBytes, target.srcOff - back.srcOff + target.ovBytes);
                continue;
            }
        }
        if (&targets[mergedCount] != &target) {
            targets[mergedCount] = std::move(target);
        }
        ++mergedCount;
    }
    targets.resize(mergedCount);
}

// ERROR_RETRY discards an observation made across registry or XMem changes.
HRESULT CollectBufferAliasTargets(
    const pc_compat::ScarlettResourceAddressRegistry& registry,
    UINT64 titleStart, AliasWriteWindow window, const ID3D12Resource* excludeNative,
    UINT64 bindingBase, UINT64 bindingWidth,
    UINT64 expectedRegistryEpoch, UINT64 expectedXmemMapGen, BufferAliasScratch& aliasScratch,
    std::vector<BufferAliasTarget>& targets,
    bool* outUsedGlobalXmemMapGen = nullptr,
    CmdXMemSectionEpochSet* outSectionEpochs = nullptr,
    const ID3D12Resource* selfResource = nullptr,
    const pc_compat::WritableBufferTileLayout* selfTiles = nullptr,
    size_t* outSelfSkipped = nullptr,
    bool* outRanXmemQuery = nullptr) noexcept
{
    if (outUsedGlobalXmemMapGen) *outUsedGlobalXmemMapGen = false;
    if (outSectionEpochs) *outSectionEpochs = {};
    if (outRanXmemQuery) *outRanXmemQuery = false;
    const bool profEnabled = IsPhaseProfileEnabledFast();
    const UINT64 queryBytes = window.end - window.begin;
    UINT64 firstAligned = 0ull;
    UINT64 lastAligned = 0ull;
    UINT64 bindEnd = 0ull;
    size_t chunkCount = 0u;
    const bool hasChunkRange = XMemNoPhysicalAliasChunkCache::ComputeChunkBounds(
        titleStart, queryBytes, bindingBase, bindingWidth,
        firstAligned, lastAligned, bindEnd, chunkCount);
    if (!hasChunkRange && profEnabled) {
        g_selectiveUavProf.aliasNoChunkRange.fetch_add(1ull, std::memory_order_relaxed);
    }
    auto& chunkCache = XMemNoPhysicalAliasChunkCache::Instance();

    const UINT64 titleEnd = titleStart + queryBytes;
    const auto computeNoRegOverlap = [&](
        UINT64 cBegin, UINT64 cEnd,
        const XMemNoPhysicalAliasChunkCache::SpanList& chunkSpans) noexcept -> bool {
        if (excludeNative == nullptr ||
            registry.HasOverlappingBufferAlias(cBegin, cEnd - cBegin, excludeNative)) {
            return false;
        }
        for (const auto& s : chunkSpans) {
            const UINT64 aliasEnd = (s.bytes <= UINT64_MAX - s.aliasVa) ? (s.aliasVa + s.bytes) : UINT64_MAX;
            if ((s.aliasVa < bindEnd && aliasEnd > bindingBase) ||
                registry.HasOverlappingBufferAlias(s.aliasVa, s.bytes, nullptr)) {
                return false;
            }
        }
        return true;
    };

    const auto recordCertFail = [&](uint8_t reason) noexcept {
        if (!profEnabled) return;
        g_selectiveUavProf.aliasNoSecEpoch.fetch_add(1ull, std::memory_order_relaxed);
        switch (reason) {
        case XMemNoPhysicalAliasChunkCache::kCertFailUnsafe:
            g_selectiveUavProf.aliasNsUnsafe.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case XMemNoPhysicalAliasChunkCache::kCertFailPeerGen:
            g_selectiveUavProf.aliasNsPeerGen.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case XMemNoPhysicalAliasChunkCache::kCertFailNoPeer:
            g_selectiveUavProf.aliasNsNoPeer.fetch_add(1ull, std::memory_order_relaxed);
            break;
        default:
            g_selectiveUavProf.aliasNsSpanFail.fetch_add(1ull, std::memory_order_relaxed);
            break;
        }
    };

    XMemNoPhysicalAliasChunkCache::CheckResult rangeHit{};
    XMemNoPhysicalAliasChunkCache::SpanList cachedRangeSpans;
    if (hasChunkRange && (expectedRegistryEpoch & 1ull) == 0ull &&
        registry.BufferMutationEpoch() == expectedRegistryEpoch) {
        rangeHit = chunkCache.LookupRange(
            firstAligned, lastAligned, bindingBase, bindEnd,
            expectedRegistryEpoch, expectedXmemMapGen, excludeNative,
            titleStart, titleEnd, &cachedRangeSpans);
        if (rangeHit.allXmemCached) {
            if (!rangeHit.usedSectionEpoch && outUsedGlobalXmemMapGen) {
                *outUsedGlobalXmemMapGen = true;
            }
            if (outSectionEpochs && rangeHit.usedSectionEpoch && rangeHit.sectionEpochsComplete) {
                *outSectionEpochs = rangeHit.sectionEpochs;
            }
            if (rangeHit.registryUnaliased) {
                if (registry.BufferMutationEpoch() != expectedRegistryEpoch ||
                    (!rangeHit.usedSectionEpoch && TryGetStableAliasMappingGeneration() != expectedXmemMapGen)) {
                    return HRESULT_FROM_WIN32(ERROR_RETRY);
                }
                return S_OK;
            }
            const HRESULT resolveHr = ResolveBufferAliasTargets(
                registry, nullptr, titleStart, window, excludeNative, cachedRangeSpans, targets,
                selfResource, selfTiles, outSelfSkipped);
            if (SUCCEEDED(resolveHr) &&
                (registry.BufferMutationEpoch() != expectedRegistryEpoch ||
                 (!rangeHit.usedSectionEpoch && TryGetStableAliasMappingGeneration() != expectedXmemMapGen))) {
                targets.clear();
                return HRESULT_FROM_WIN32(ERROR_RETRY);
            }
            if (SUCCEEDED(resolveHr) && excludeNative != nullptr && targets.empty() &&
                chunkCount == 1u && rangeHit.xmemUnaliased &&
                registry.BufferMutationEpoch() == expectedRegistryEpoch) {
                const UINT64 cBegin = (std::max)(firstAligned, bindingBase);
                const UINT64 cEnd = (std::min)(firstAligned + XMemNoPhysicalAliasChunkCache::kChunkBytes, bindEnd);
                if (!registry.HasOverlappingBufferAlias(cBegin, cEnd - cBegin, excludeNative) &&
                    registry.BufferMutationEpoch() == expectedRegistryEpoch) {
                    CmdXMemSectionEpochSet secSet = rangeHit.usedSectionEpoch ? rangeHit.sectionEpochs : CmdXMemSectionEpochSet{};
                    const bool hasSec = !secSet.Empty() ||
                        QueryCmdXMemSectionEpochSet(cBegin, cEnd - cBegin, secSet) ||
                        XMemNoPhysicalAliasChunkCache::TryCertifyAliasRange(
                            cBegin, cEnd, {}, nullptr, true, secSet);
                    if (hasSec || expectedXmemMapGen != 0ull) {
                        chunkCache.StoreChunk(
                            cBegin, cEnd, expectedXmemMapGen,
                            hasSec ? &secSet : nullptr, expectedRegistryEpoch, excludeNative, true);
                    }
                    if (outSectionEpochs && hasSec) {
                        *outSectionEpochs = secSet;
                    }
                }
            }
            return resolveHr;
        }
    }

    if (expectedXmemMapGen == 0ull) {
        const auto stableGen = TryGetStableAliasMappingGeneration();
        if (!stableGen) return HRESULT_FROM_WIN32(ERROR_RETRY);
        expectedXmemMapGen = *stableGen;
    }

    const auto snapshotMatches = [&]() noexcept {
        return (expectedRegistryEpoch & 1ull) == 0ull &&
               registry.BufferMutationEpoch() == expectedRegistryEpoch &&
               TryGetStableAliasMappingGeneration() == expectedXmemMapGen;
    };
    if (!snapshotMatches()) return HRESULT_FROM_WIN32(ERROR_RETRY);

    const auto storeChunkSpans = [&](
        UINT64 cBegin, UINT64 cEnd, UINT64 qStart,
        std::span<const XMemCompatPhysicalAliasSpan> qSpans,
        const CmdXMemSectionEpochSet* preQueriedSecSet = nullptr,
        CmdXMemSectionEpochSet* outStoredSecSet = nullptr,
        bool preQueriedAttempted = false,
        bool allowRegOverlapCache = true) noexcept {
        if (outStoredSecSet) *outStoredSecSet = {};
        XMemNoPhysicalAliasChunkCache::SpanList localSpans;
        const bool extracted = XMemNoPhysicalAliasChunkCache::ExtractChunkLocalSpans(
            cBegin, cEnd, qStart, qSpans, localSpans);
        CmdXMemSectionEpochSet secSet{};
        bool hasSec = false;
        if (preQueriedSecSet && !preQueriedSecSet->Empty()) {
            secSet = *preQueriedSecSet;
            hasSec = true;
        } else if (!preQueriedAttempted) {
            hasSec = QueryCmdXMemSectionEpochSet(cBegin, cEnd - cBegin, secSet);
        }
        if (!extracted) {
            if (profEnabled) {
                g_selectiveUavProf.aliasOverflowSpans.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (snapshotMatches()) {
                chunkCache.StoreChunkHasAlias(
                    cBegin, cEnd, expectedXmemMapGen, hasSec ? &secSet : nullptr);
            }
            return;
        }
        if (localSpans.empty()) {
            bool secValid = hasSec;
            uint8_t failReason = XMemNoPhysicalAliasChunkCache::kCertFailNone;
            if (!secValid) {
                CmdXMemSectionEpochSet peerSet{};
                if (XMemNoPhysicalAliasChunkCache::TryCertifyAliasRange(
                        cBegin, cEnd, {}, nullptr, true, peerSet, &failReason)) {
                    secSet = peerSet;
                    secValid = true;
                }
            }
            if (!secValid) {
                recordCertFail(failReason);
            }
            const bool noRegOv = allowRegOverlapCache && (excludeNative != nullptr) &&
                !registry.HasOverlappingBufferAlias(cBegin, cEnd - cBegin, excludeNative);
            if (snapshotMatches()) {
                chunkCache.StoreChunk(
                    cBegin, cEnd, expectedXmemMapGen,
                    secValid ? &secSet : nullptr,
                    allowRegOverlapCache ? expectedRegistryEpoch : 0ull,
                    allowRegOverlapCache ? excludeNative : nullptr,
                    noRegOv);
                if (outStoredSecSet && secValid) {
                    *outStoredSecSet = secSet;
                }
            }
            return;
        }
        CmdXMemSectionEpochSet combinedSecSet{};
        uint8_t failReason = XMemNoPhysicalAliasChunkCache::kCertFailNone;
        const bool secValidForAllAliases = XMemNoPhysicalAliasChunkCache::TryCertifyAliasRange(
            cBegin, cEnd, localSpans, hasSec ? &secSet : nullptr, true, combinedSecSet, &failReason);
        if (!secValidForAllAliases) {
            recordCertFail(failReason);
        }
        const bool noRegOv = allowRegOverlapCache && computeNoRegOverlap(cBegin, cEnd, localSpans);
        if (snapshotMatches()) {
            chunkCache.StoreChunkWithAliases(
                cBegin, cEnd, expectedXmemMapGen,
                secValidForAllAliases ? &combinedSecSet : nullptr,
                allowRegOverlapCache ? expectedRegistryEpoch : 0ull,
                allowRegOverlapCache ? excludeNative : nullptr,
                noRegOv, std::move(localSpans));
            if (outStoredSecSet && secValidForAllAliases) {
                *outStoredSecSet = combinedSecSet;
            }
        }
    };

    // Multi-chunk fast path: skip every 4 MiB chunk already cached (unaliased OR positive
    // alias spans) in XMemNoPhysicalAliasChunkCache and capture ONLY uncached chunk runs.
    if (hasChunkRange && chunkCount > 1u) {
        std::vector<XMemCompatPhysicalAliasSpan> combinedSpans;
        bool anyCaptureRan = false;
        CmdXMemSectionEpochSet multiChunkEpochs{};
        bool allMultiChunksSecEpoch = true;
        UINT64 runBegin = 0ull;
        UINT64 runEnd = 0ull;
        const auto flushRun = [&]() noexcept -> HRESULT {
            if (runEnd <= runBegin) return S_OK;
            const UINT64 savedRunBegin = runBegin;
            const UINT64 savedRunEnd = runEnd;
            runBegin = runEnd = 0ull;
            if (savedRunEnd <= savedRunBegin) return S_OK;
            anyCaptureRan = true;
            if (outRanXmemQuery) *outRanXmemQuery = true;
            // Capture the full aligned chunk run [savedRunBegin, savedRunEnd) (already
            // clamped strictly to [bindingBase, bindEnd)) so first/last edge chunks are
            // stored into XMemNoPhysicalAliasChunkCache on the very first miss instead
            // of re-querying XMem on every subsequent bufMutEpoch bump (aq.mc).
            RecordAliasMaxQueryBytes(savedRunEnd - savedRunBegin);
            {
                const AliasPropagationTimer timer(g_selectiveUavProf.aliasPlanQueryTicks);
                const AliasPropagationTimer subTimer(g_selectiveUavProf.aliasQueryMcTicks);
                if (profEnabled) {
                    g_selectiveUavProf.aliasQueryMcCalls.fetch_add(1ull, std::memory_order_relaxed);
                }
                const HRESULT captureHr = aliasScratch.Capture(
                    savedRunBegin, savedRunEnd - savedRunBegin, expectedXmemMapGen);
                if (FAILED(captureHr)) return captureHr;
            }
            if (!snapshotMatches()) return HRESULT_FROM_WIN32(ERROR_RETRY);
            const auto subSpans = aliasScratch.ObservedSpans();
            try {
                for (const auto& s : subSpans) {
                    const UINT64 sVaBegin = savedRunBegin + s.sourceOffset;
                    const UINT64 sVaEnd = sVaBegin + s.bytes;
                    const UINT64 clipBegin = (std::max)(sVaBegin, titleStart);
                    const UINT64 clipEnd = (std::min)(sVaEnd, titleEnd);
                    if (clipEnd <= clipBegin) continue;
                    XMemCompatPhysicalAliasSpan adj{};
                    adj.sourceOffset = clipBegin - titleStart;
                    adj.aliasVa = s.aliasVa + (clipBegin - sVaBegin);
                    adj.bytes = clipEnd - clipBegin;
                    combinedSpans.push_back(adj);
                }
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            }
            for (UINT64 a = savedRunBegin & ~(XMemNoPhysicalAliasChunkCache::kChunkBytes - 1ull);
                 a < savedRunEnd; a += XMemNoPhysicalAliasChunkCache::kChunkBytes) {
                const UINT64 cBegin = (std::max)(a, bindingBase);
                const UINT64 cEnd = (std::min)(a + XMemNoPhysicalAliasChunkCache::kChunkBytes, bindEnd);
                if (cBegin < savedRunBegin || cEnd > savedRunEnd) {
                    allMultiChunksSecEpoch = false;
                    continue;
                }
                CmdXMemSectionEpochSet chunkSecSet{};
                storeChunkSpans(
                    cBegin, cEnd, savedRunBegin, subSpans, nullptr,
                    allMultiChunksSecEpoch ? &chunkSecSet : nullptr);
                if (allMultiChunksSecEpoch &&
                    (chunkSecSet.Empty() || !multiChunkEpochs.TryMergeFrom(chunkSecSet))) {
                    allMultiChunksSecEpoch = false;
                }
            }
            return S_OK;
        };
        for (UINT64 a = firstAligned; ; a += XMemNoPhysicalAliasChunkCache::kChunkBytes) {
            const UINT64 cBegin = (std::max)(a, bindingBase);
            const UINT64 cEnd = (std::min)(a + XMemNoPhysicalAliasChunkCache::kChunkBytes, bindEnd);
            UINT64 spanOrigin = cBegin;
            auto cHit = chunkCache.LookupChunk(
                cBegin, cEnd, expectedRegistryEpoch, expectedXmemMapGen, excludeNative);
            if (!cHit.allXmemCached && (cBegin != a || cEnd != a + XMemNoPhysicalAliasChunkCache::kChunkBytes) &&
                a >= 0x10000ull && a <= UINT64_MAX - XMemNoPhysicalAliasChunkCache::kChunkBytes) {
                auto alignedHit = chunkCache.LookupChunk(
                    a, a + XMemNoPhysicalAliasChunkCache::kChunkBytes, 0ull, expectedXmemMapGen, nullptr);
                if (alignedHit.allXmemCached) {
                    cHit = std::move(alignedHit);
                    spanOrigin = a;
                }
            }
            if (cHit.allXmemCached) {
                const HRESULT hr = flushRun();
                if (FAILED(hr)) return hr;
                if (allMultiChunksSecEpoch) {
                    if (!cHit.usedSectionEpoch || !cHit.sectionEpochsComplete ||
                        !multiChunkEpochs.TryMergeFrom(cHit.sectionEpochs)) {
                        allMultiChunksSecEpoch = false;
                    }
                }
                if (cHit.hasCachedAliases && cHit.aliasSpans &&
                    !XMemNoPhysicalAliasChunkCache::AppendClippedChunkSpans(
                        spanOrigin, *cHit.aliasSpans, titleStart, titleEnd, combinedSpans)) {
                    return E_OUTOFMEMORY;
                }
            } else {
                if (runEnd == 0ull) runBegin = cBegin;
                runEnd = cEnd;
            }
            if (a == lastAligned) break;
        }
        const HRESULT flushHr = flushRun();
        if (FAILED(flushHr)) return flushHr;
        (void)anyCaptureRan;
        const HRESULT resolveHr = ResolveBufferAliasTargets(
            registry, nullptr, titleStart, window, excludeNative, combinedSpans, targets,
            selfResource, selfTiles, outSelfSkipped);
        if (SUCCEEDED(resolveHr) && !snapshotMatches()) {
            targets.clear();
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        }
        if (SUCCEEDED(resolveHr)) {
            if (!allMultiChunksSecEpoch && combinedSpans.empty() &&
                queryBytes <= (256ull * 1024ull * 1024ull) * CmdXMemSectionEpochSet::kMaxTokens) {
                // Contiguous >32 MiB buffers (e.g. 174 MiB) can overflow kMaxTokens=8 when
                // merging 4 MiB chunk tokens individually; certify the whole span in 1-8 tokens.
                CmdXMemSectionEpochSet wholeSet{};
                if (XMemNoPhysicalAliasChunkCache::TryCertifyAliasRange(
                        titleStart, titleEnd, {}, nullptr, false, wholeSet) &&
                    !wholeSet.Empty()) {
                    multiChunkEpochs = wholeSet;
                    allMultiChunksSecEpoch = true;
                }
            }
            if (allMultiChunksSecEpoch && !multiChunkEpochs.Empty()) {
                if (outSectionEpochs) {
                    *outSectionEpochs = multiChunkEpochs;
                }
            } else if (outUsedGlobalXmemMapGen) {
                *outUsedGlobalXmemMapGen = true;
            }
        }
        return resolveHr;
    }

    if (hasChunkRange && chunkCount == 1u && !rangeHit.hasKnownAlias) {
        const UINT64 cBegin = (std::max)(firstAligned, bindingBase);
        const UINT64 cEnd = (std::min)(firstAligned + XMemNoPhysicalAliasChunkCache::kChunkBytes, bindEnd);
        const UINT64 alignedEnd = (firstAligned >= 0x10000ull &&
            firstAligned <= UINT64_MAX - XMemNoPhysicalAliasChunkCache::kChunkBytes)
            ? (firstAligned + XMemNoPhysicalAliasChunkCache::kChunkBytes) : 0ull;
        // Prefer capturing the full aligned 4 MiB chunk when a smaller transient/ring binding
        // sits wholly inside a certifiable managed pool or region so sibling buffers inside the
        // same 4 MiB slice immediately hit XMemNoPhysicalAliasChunkCache in O(1).
        UINT64 captureBegin = cBegin;
        UINT64 captureEnd = cEnd;
        bool captureFullAligned = false;
        CmdXMemSectionEpochSet probeSecSet{};
        bool probeAttempted = false;
        bool secCert = false;
        bool canChunkCapture = false;

        const bool peerGenAlive = [&]() noexcept {
            const UINT64 g = pc_compat::mapped_identity::LogicalPoolPeerGeneration(0ull);
            return g != 0ull && (g & 0x8000000000000000ull) == 0ull;
        }();
        auto& poolReg = ObservedManagedPoolRegistry::Instance();

        if ((cBegin != firstAligned || cEnd != alignedEnd) && alignedEnd > firstAligned && peerGenAlive) {
            UINT64 pB = 0ull, pS = 0ull, pG = 0ull;
            bool pHasPeer = false;
            if (poolReg.TryFindContainingPool(
                    firstAligned, XMemNoPhysicalAliasChunkCache::kChunkBytes, expectedXmemMapGen,
                    pB, pS, pHasPeer, pG)) {
                captureBegin = firstAligned;
                captureEnd = alignedEnd;
                captureFullAligned = true;
                canChunkCapture = true;
                // ManagedPool chunks certify via solitary/peer guard (or QueryCmdXMemSectionEpochSet
                // inside storeChunkSpans only when needed); skip redundant pre-query when !pHasPeer.
                probeAttempted = !pHasPeer;
            }
        }
        if (!canChunkCapture && (cBegin < titleStart || cEnd > titleEnd) && cEnd > cBegin) {
            const UINT64 chunkBytes = cEnd - cBegin;
            UINT64 pB = 0ull, pS = 0ull, pG = 0ull;
            bool pHasPeer = false;
            if (peerGenAlive &&
                poolReg.TryFindContainingPool(cBegin, chunkBytes, expectedXmemMapGen, pB, pS, pHasPeer, pG)) {
                canChunkCapture = true;
                probeAttempted = !pHasPeer;
            } else {
                probeAttempted = true;
                secCert = QueryCmdXMemSectionEpochSet(cBegin, chunkBytes, probeSecSet);
                if (secCert) {
                    canChunkCapture = true;
                } else if (peerGenAlive) {
                    UINT64 pBase = 0ull;
                    UINT64 pSize = 0ull;
                    canChunkCapture = (ClassifyAliasRange(cBegin, chunkBytes, pBase, pSize) !=
                        AliasRangeSafety::Unsafe);
                } else if (chunkBytes <= (std::max)(queryBytes * 4ull, 256ull * 1024ull)) {
                    canChunkCapture = true;
                }
            }
        }
        if (canChunkCapture && captureEnd > captureBegin) {
            if (outRanXmemQuery) *outRanXmemQuery = true;
            RecordAliasMaxQueryBytes(captureEnd - captureBegin);
            {
                const AliasPropagationTimer timer(g_selectiveUavProf.aliasPlanQueryTicks);
                const AliasPropagationTimer subTimer(g_selectiveUavProf.aliasQueryScTicks);
                if (profEnabled) {
                    g_selectiveUavProf.aliasQueryScCalls.fetch_add(1ull, std::memory_order_relaxed);
                }
                const HRESULT captureHr = aliasScratch.Capture(
                    captureBegin, captureEnd - captureBegin, expectedXmemMapGen);
                if (FAILED(captureHr)) return captureHr;
            }
            if (!snapshotMatches()) return HRESULT_FROM_WIN32(ERROR_RETRY);
            const auto chunkSpans = aliasScratch.ObservedSpans();
            std::vector<XMemCompatPhysicalAliasSpan> clippedSpans;
            try {
                for (const auto& s : chunkSpans) {
                    const UINT64 sVaBegin = captureBegin + s.sourceOffset;
                    const UINT64 sVaEnd = sVaBegin + s.bytes;
                    const UINT64 clipBegin = (std::max)(sVaBegin, titleStart);
                    const UINT64 clipEnd = (std::min)(sVaEnd, titleEnd);
                    if (clipEnd <= clipBegin) continue;
                    XMemCompatPhysicalAliasSpan adj{};
                    adj.sourceOffset = clipBegin - titleStart;
                    adj.aliasVa = s.aliasVa + (clipBegin - sVaBegin);
                    adj.bytes = clipEnd - clipBegin;
                    clippedSpans.push_back(adj);
                }
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            }
            const HRESULT resolveHr = ResolveBufferAliasTargets(
                registry, nullptr, titleStart, window, excludeNative, clippedSpans, targets,
                selfResource, selfTiles, outSelfSkipped);
            if (SUCCEEDED(resolveHr) && !snapshotMatches()) {
                targets.clear();
                return HRESULT_FROM_WIN32(ERROR_RETRY);
            }
            if (SUCCEEDED(resolveHr)) {
                CmdXMemSectionEpochSet chunkSecSet{};
                storeChunkSpans(
                    captureBegin, captureEnd, captureBegin, chunkSpans,
                    secCert ? &probeSecSet : nullptr,
                    &chunkSecSet,
                    probeAttempted,
                    !captureFullAligned);
                if (captureFullAligned && excludeNative != nullptr && targets.empty() &&
                    cBegin >= captureBegin && cEnd <= captureEnd && snapshotMatches()) {
                    // Also populate the clamped binding entry for fast registryUnaliased hits
                    // on repeated writes to the same buffer (reusing chunkSecSet with zero extra XMem locks).
                    XMemNoPhysicalAliasChunkCache::SpanList clampedSpans;
                    if (XMemNoPhysicalAliasChunkCache::ExtractChunkLocalSpans(
                            cBegin, cEnd, captureBegin, chunkSpans, clampedSpans)) {
                        const bool noRegOv = computeNoRegOverlap(cBegin, cEnd, clampedSpans);
                        if (noRegOv && snapshotMatches()) {
                            if (clampedSpans.empty()) {
                                chunkCache.StoreChunk(
                                    cBegin, cEnd, expectedXmemMapGen,
                                    !chunkSecSet.Empty() ? &chunkSecSet : nullptr,
                                    expectedRegistryEpoch, excludeNative, true);
                            } else {
                                chunkCache.StoreChunkWithAliases(
                                    cBegin, cEnd, expectedXmemMapGen,
                                    !chunkSecSet.Empty() ? &chunkSecSet : nullptr,
                                    expectedRegistryEpoch, excludeNative, true, std::move(clampedSpans));
                            }
                        }
                    }
                }
                CmdXMemSectionEpochSet effectiveSecSet = chunkSecSet;
                if (effectiveSecSet.Empty()) {
                    CmdXMemSectionEpochSet subSecSet{};
                    if (XMemNoPhysicalAliasChunkCache::TryCertifyAliasRange(
                            titleStart, titleEnd, clippedSpans, nullptr, false, subSecSet)) {
                        effectiveSecSet = subSecSet;
                    }
                }
                if (!effectiveSecSet.Empty()) {
                    if (outSectionEpochs) {
                        *outSectionEpochs = effectiveSecSet;
                    }
                } else if (outUsedGlobalXmemMapGen) {
                    *outUsedGlobalXmemMapGen = true;
                }
            }
            return resolveHr;
        }
    }

    if (outRanXmemQuery) *outRanXmemQuery = true;
    RecordAliasMaxQueryBytes(queryBytes);
    {
        const AliasPropagationTimer timer(g_selectiveUavProf.aliasPlanQueryTicks);
        const AliasPropagationTimer subTimer(g_selectiveUavProf.aliasQueryScTicks);
        if (profEnabled) {
            g_selectiveUavProf.aliasQueryScCalls.fetch_add(1ull, std::memory_order_relaxed);
        }
        const HRESULT captureHr = aliasScratch.Capture(
            titleStart, queryBytes, expectedXmemMapGen);
        if (FAILED(captureHr)) return captureHr;
    }

    const auto observedSpans = aliasScratch.ObservedSpans();
    const HRESULT resolveHr = ResolveBufferAliasTargets(registry, nullptr, titleStart, window,
        excludeNative, observedSpans, targets, selfResource, selfTiles, outSelfSkipped);
    if (SUCCEEDED(resolveHr) && !snapshotMatches()) {
        targets.clear();
        return HRESULT_FROM_WIN32(ERROR_RETRY);
    }
    if (SUCCEEDED(resolveHr)) {
        CmdXMemSectionEpochSet certifiedSecSet{};
        if (hasChunkRange && chunkCount == 1u) {
            const UINT64 cBegin = (std::max)(firstAligned, bindingBase);
            const UINT64 cEnd = (std::min)(firstAligned + XMemNoPhysicalAliasChunkCache::kChunkBytes, bindEnd);
            if (cBegin >= titleStart && cEnd <= titleEnd) {
                storeChunkSpans(cBegin, cEnd, titleStart, observedSpans, nullptr, &certifiedSecSet);
            } else {
                // Certify the exact observed sub-range [titleStart, titleEnd) at zero extra capture
                // cost so BufferAliasMetaCache and crossAliasSkipCache survive unrelated xmemMapGen
                // bumps (including bounded writes inside ManagedPoolAlias / MEM_PRIVATE buffers).
                XMemNoPhysicalAliasChunkCache::TryCertifyAliasRange(
                    titleStart, titleEnd, observedSpans, nullptr, false, certifiedSecSet);
            }
        } else {
            XMemNoPhysicalAliasChunkCache::TryCertifyAliasRange(
                titleStart, titleEnd, observedSpans, nullptr, false, certifiedSecSet);
        }
        if (!certifiedSecSet.Empty()) {
            if (outSectionEpochs) {
                *outSectionEpochs = certifiedSecSet;
            }
        } else if (outUsedGlobalXmemMapGen) {
            *outUsedGlobalXmemMapGen = true;
        }
    }
    return resolveHr;
}

std::optional<bool> HasOverlappingBufferAliasPeek(
    const pc_compat::ScarlettResourceAddressRegistry& registry,
    UINT64 titleBase,
    UINT64 width,
    const ID3D12Resource* selfNative,
    UINT64 curXmemMapGen,
    BufferAliasScratch& aliasScratch) noexcept
{
    if (titleBase < 0x10000ull || width == 0ull || width > UINT64_MAX - titleBase || !selfNative) {
        return false;
    }
    const UINT64 registryEpoch = registry.BufferMutationEpoch();
    if (registry.HasOverlappingBufferAlias(titleBase, width, selfNative)) {
        return true;
    }
    UINT64 chunkBegin = 0ull;
    UINT64 chunkEnd = 0ull;
    if (XMemNoPhysicalAliasChunkCache::ComputeSingleClampedChunk(
            titleBase, width, titleBase, width, chunkBegin, chunkEnd)) {
        const auto hit = XMemNoPhysicalAliasChunkCache::Instance().LookupChunk(
            chunkBegin, chunkEnd, registryEpoch, curXmemMapGen, selfNative);
        if (hit.allXmemCached) {
            if (hit.xmemUnaliased || hit.registryUnaliased) {
                if (registry.BufferMutationEpoch() != registryEpoch ||
                    (!hit.usedSectionEpoch && TryGetStableAliasMappingGeneration() != curXmemMapGen)) {
                    return std::nullopt;
                }
                return false;
            }
            if (hit.hasCachedAliases && hit.aliasSpans) {
                const UINT64 qEnd = titleBase + width;
                bool found = false;
                for (const auto& s : *hit.aliasSpans) {
                    const UINT64 sLo = chunkBegin + s.sourceOffset;
                    const UINT64 sHi = sLo + s.bytes;
                    const UINT64 ovLo = (std::max)(sLo, titleBase);
                    const UINT64 ovHi = (std::min)(sHi, qEnd);
                    if (ovLo < ovHi &&
                        registry.HasOverlappingBufferAlias(
                            s.aliasVa + (ovLo - sLo), ovHi - ovLo, selfNative)) {
                        found = true;
                        break;
                    }
                }
                if (registry.BufferMutationEpoch() != registryEpoch ||
                    (!hit.usedSectionEpoch && TryGetStableAliasMappingGeneration() != curXmemMapGen)) {
                    return std::nullopt;
                }
                return found;
            }
        }
    }
    if (TryGetStableAliasMappingGeneration() != curXmemMapGen ||
        FAILED(aliasScratch.Capture(titleBase, width, curXmemMapGen))) {
        return std::nullopt;
    }
    const auto spans = aliasScratch.ObservedSpans();
    const bool found = std::any_of(spans.begin(), spans.end(), [&](const auto& span) {
        return registry.HasOverlappingBufferAlias(span.aliasVa, span.bytes, selfNative);
    });
    if (registry.BufferMutationEpoch() != registryEpoch ||
        TryGetStableAliasMappingGeneration() != curXmemMapGen) {
        return std::nullopt;
    }
    if (spans.empty() && chunkEnd > chunkBegin) {
        CmdXMemSectionEpochSet secSet{};
        const bool hasSec = QueryCmdXMemSectionEpochSet(chunkBegin, chunkEnd - chunkBegin, secSet);
        XMemNoPhysicalAliasChunkCache::Instance().StoreChunk(
            chunkBegin, chunkEnd, curXmemMapGen,
            hasSec ? &secSet : nullptr, registryEpoch, selfNative, !found);
    }
    return found;
}

// Per-list POD seen filter (zero COM refs, 512x2 = 1024 entries) for PrepareSelectiveComputeUavReadbacks.
// Already-queued and permanently-rejected entries ignore bufMutEpoch/xmemMapGen; alias-dependent
// and accessibility/capture failures re-check their respective epochs while preventing per-dispatch
// retry loops on the same command list.
struct SelectiveUavListSeenCache {
    static constexpr size_t kSets = 512u;
    static constexpr size_t kWays = 2u;
    struct Entry {
        const ScarlettCommandList* list = nullptr;
        const ID3D12Resource* native = nullptr;
        UINT64 listIdentity = 0ull;
        UINT64 recordingGen = 0ull;
        UINT64 prefixCount = 0ull;
        UINT64 bufMutEpoch = 0ull;
        UINT64 sideDestroyEpoch = 0ull;
        UINT64 xmemMapGen = 0ull;
        bool checkBufMutEpoch = false;
        bool checkXmemMapGen = false;
    };
    std::array<std::array<Entry, kWays>, kSets> sets{};
    std::array<uint8_t, kSets> nextWay{};

    static size_t SetIndex(const ScarlettCommandList* list, const ID3D12Resource* native) noexcept
    {
        const uint64_t h =
            (reinterpret_cast<uintptr_t>(list) * 11400714819323198485ull) ^
            (reinterpret_cast<uintptr_t>(native) * 14029467366897019727ull);
        return static_cast<size_t>(h >> 55u) & (kSets - 1u);
    }

    bool Contains(
        const ScarlettCommandList* list, const ID3D12Resource* native,
        UINT64 recordingGen, UINT64 prefixCount,
        UINT64 bufMutEpoch, UINT64 sideDestroyEpoch, UINT64 curXmemMapGen) const noexcept
    {
        const UINT64 listId = list ? list->bindingIdentity : 0ull;
        const auto& ways = sets[SetIndex(list, native)];
        for (size_t w = 0u; w < kWays; ++w) {
            const Entry& e = ways[w];
            if (e.list == list && e.native == native && e.listIdentity == listId &&
                e.recordingGen == recordingGen && e.prefixCount == prefixCount &&
                e.sideDestroyEpoch == sideDestroyEpoch &&
                (!e.checkBufMutEpoch || e.bufMutEpoch == bufMutEpoch) &&
                (!e.checkXmemMapGen || e.xmemMapGen == curXmemMapGen)) {
                return true;
            }
        }
        return false;
    }

    void Insert(
        const ScarlettCommandList* list, const ID3D12Resource* native,
        UINT64 recordingGen, UINT64 prefixCount,
        UINT64 bufMutEpoch, UINT64 sideDestroyEpoch, UINT64 curXmemMapGen,
        bool checkBufMutEpoch = false, bool checkXmemMapGen = false) noexcept
    {
        const UINT64 listId = list ? list->bindingIdentity : 0ull;
        const size_t setIdx = SetIndex(list, native);
        auto& ways = sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].list == list && ways[w].native == native &&
                ways[w].listIdentity == listId &&
                ways[w].recordingGen == recordingGen && ways[w].prefixCount == prefixCount &&
                ways[w].sideDestroyEpoch == sideDestroyEpoch) {
                ways[w].bufMutEpoch = bufMutEpoch;
                ways[w].xmemMapGen = curXmemMapGen;
                ways[w].checkBufMutEpoch = checkBufMutEpoch;
                ways[w].checkXmemMapGen = checkXmemMapGen;
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & 1u);
        ways[victim] = Entry{
            list, native, listId, recordingGen, prefixCount, bufMutEpoch, sideDestroyEpoch,
            curXmemMapGen, checkBufMutEpoch, checkXmemMapGen};
    }
};

// Per-list POD seen filter (zero COM refs, 512x2 = 1024 entries) for PrepareBoundedComputeUavReadbacks.
// Eliminates repeated TryPeekByNativeMetadata, XMem probes, and validation on repeated bounded dispatches.
struct BoundedReadbackListSeenCache {
    static constexpr size_t kSets = 512u;
    static constexpr size_t kWays = 2u;
    struct Entry {
        const ScarlettCommandList* list = nullptr;
        const ID3D12Resource* native = nullptr;
        UINT64 begin = 0ull;
        UINT64 end = 0ull;
        UINT64 recordingGen = 0ull;
        UINT64 prefixCount = 0ull;
        UINT64 bufMutEpoch = 0ull;
        UINT64 sideDestroyEpoch = 0ull;
        UINT64 xmemMapGen = 0ull;
        size_t minRbCount = 0u;
        CmdXMemSectionEpochToken sectionEpoch{};
        bool hasSectionEpoch = false;
        bool checkBufMutEpoch = false;
        bool checkXmemMapGen = false;
        bool checkRbCount = false;
        bool exactRbCount = false;
        UINT64 listIdentity = 0ull;
    };
    std::array<std::array<Entry, kWays>, kSets> sets{};
    std::array<uint8_t, kSets> nextWay{};

    static size_t SetIndex(
        const ScarlettCommandList* list, const ID3D12Resource* native, UINT64 begin, UINT64 end) noexcept
    {
        const uint64_t h =
            (reinterpret_cast<uintptr_t>(list) * 11400714819323198485ull) ^
            (reinterpret_cast<uintptr_t>(native) * 14029467366897019727ull) ^
            (begin * 0x9E3779B97F4A7C15ull) ^
            (end * 0xBF58476D1CE4E5B9ull);
        return static_cast<size_t>(h >> 55u) & (kSets - 1u);
    }

    bool Contains(
        const ScarlettCommandList* list, const ID3D12Resource* native,
        UINT64 begin, UINT64 end,
        UINT64 recordingGen, UINT64 prefixCount,
        UINT64 bufMutEpoch, UINT64 sideDestroyEpoch, UINT64 curXmemMapGen,
        size_t curRbCount) const noexcept
    {
        const UINT64 listId = list ? list->bindingIdentity : 0ull;
        const auto& ways = sets[SetIndex(list, native, begin, end)];
        for (size_t w = 0u; w < kWays; ++w) {
            const Entry& e = ways[w];
            if (e.list == list && e.native == native && e.listIdentity == listId &&
                e.begin == begin && e.end == end &&
                e.recordingGen == recordingGen && e.prefixCount == prefixCount &&
                e.sideDestroyEpoch == sideDestroyEpoch &&
                (!e.checkRbCount || (e.exactRbCount ? curRbCount == e.minRbCount : curRbCount >= e.minRbCount)) &&
                (!e.checkBufMutEpoch || e.bufMutEpoch == bufMutEpoch) &&
                (!e.checkXmemMapGen ||
                 (e.hasSectionEpoch ? IsCmdXMemSectionUnchanged(e.sectionEpoch) : e.xmemMapGen == curXmemMapGen))) {
                return true;
            }
        }
        return false;
    }

    void Insert(const Entry& entry) noexcept
    {
        Entry stored = entry;
        stored.listIdentity = stored.list ? stored.list->bindingIdentity : 0ull;
        const size_t setIdx = SetIndex(stored.list, stored.native, stored.begin, stored.end);
        auto& ways = sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            auto& cur = ways[w];
            if (cur.list == stored.list && cur.native == stored.native &&
                cur.listIdentity == stored.listIdentity &&
                cur.begin == stored.begin && cur.end == stored.end &&
                cur.recordingGen == stored.recordingGen && cur.prefixCount == stored.prefixCount &&
                cur.sideDestroyEpoch == stored.sideDestroyEpoch) {
                cur = stored;
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & 1u);
        ways[victim] = stored;
    }
};

// Cross-thread 64-shard metadata & eligibility cache for PrepareBoundedComputeUavReadbacks (zero COM refs).
// Avoids repeated ProbeFastXMemRegionForReadback, HasOverlappingBufferAliasPeek, and GetHeapProperties calls
// across worker threads and command lists.
class SharedBoundedReadbackMetaCache final {
public:
    static constexpr size_t kShards = 64u;
    static constexpr size_t kSetsPerShard = 128u;
    static constexpr size_t kWays = 4u;

    static constexpr uint8_t kStatusNone = 0u;
    static constexpr uint8_t kSkipNotGpuWritable = 1u;
    static constexpr uint8_t kSkipUnaliasedGpuOpt = 2u;
    static constexpr uint8_t kSkipInvalidHeap = 3u;
    static constexpr uint8_t kNeedsReadback = 4u;

    struct LookupResult {
        uint8_t status = kStatusNone;
        bool confirmedCommittedWritable = false;
        bool gpuOptSkip = false;
        bool hasSectionEpoch = false;
        CmdXMemSectionEpochToken sectionEpoch{};
        bool hasTemplate = false;
        bool isAllPrivateMem = false;
        const void* templateBacking = nullptr;
        UINT64 templateOffset = 0ull;
        UINT64 templateBytes = 0ull;
        UINT64 templateMappingGen = 0ull;
        pc_compat::PlacedBufferReadback templateRb{};
    };

    static SharedBoundedReadbackMetaCache& Instance() noexcept
    {
        static auto* s_instance = new SharedBoundedReadbackMetaCache();
        return *s_instance;
    }

    LookupResult Lookup(
        const ID3D12Resource* native,
        UINT64 token,
        UINT64 titleStart,
        UINT64 bytes,
        UINT64 bufMutEpoch,
        UINT64 curXmemMapGen) const noexcept
    {
        LookupResult out{};
        if (!native || token == 0ull || bytes == 0ull) {
            return out;
        }
        const uint64_t h = HashKey(native, token, titleStart, bytes);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 53u) & (kSetsPerShard - 1u);

        SrwSharedGuard lock(shard.lock);
        const auto& ways = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            const Entry& e = ways[w];
            if (e.status == kStatusNone ||
                e.native != native || e.token != token ||
                e.titleStart != titleStart || e.bytes != bytes) {
                continue;
            }
            if (e.status == kSkipInvalidHeap) {
                if (e.bufMutEpoch == bufMutEpoch) {
                    out.status = e.status;
                    return out;
                }
                continue;
            }
            if (e.status != kSkipNotGpuWritable && e.status != kNeedsReadback &&
                e.bufMutEpoch != bufMutEpoch) {
                continue;
            }
            const bool sectionOrMapValid = e.hasSectionEpoch
                ? IsCmdXMemSectionUnchanged(e.sectionEpoch)
                : (e.xmemMapGen == curXmemMapGen ||
                   (e.status == kNeedsReadback && e.hasTemplate && e.isAllPrivateMem));
            if (!sectionOrMapValid) {
                continue;
            }
            out.status = e.status;
            out.confirmedCommittedWritable = e.confirmedCommittedWritable;
            out.gpuOptSkip = e.gpuOptSkip;
            out.hasSectionEpoch = e.hasSectionEpoch;
            out.sectionEpoch = e.sectionEpoch;
            if (e.status == kNeedsReadback && e.hasTemplate &&
                (e.templateMappingGen == curXmemMapGen || e.hasSectionEpoch || e.isAllPrivateMem)) {
                out.hasTemplate = true;
                out.isAllPrivateMem = e.isAllPrivateMem;
                out.templateBacking = e.templateBacking;
                out.templateOffset = e.templateOffset;
                out.templateBytes = e.templateBytes;
                out.templateMappingGen = e.templateMappingGen;
                out.templateRb = e.templateRb;
            }
            return out;
        }
        return out;
    }

    void Store(
        const ID3D12Resource* native,
        UINT64 token,
        UINT64 titleStart,
        UINT64 bytes,
        UINT64 bufMutEpoch,
        UINT64 curXmemMapGen,
        const CmdXMemSectionEpochToken* sectionEpoch,
        uint8_t status,
        bool confirmedCommittedWritable,
        bool gpuOptSkip) noexcept
    {
        if (!native || token == 0ull || bytes == 0ull || status == kStatusNone) {
            return;
        }
        const uint64_t h = HashKey(native, token, titleStart, bytes);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 53u) & (kSetsPerShard - 1u);

        Entry entry{};
        entry.native = native;
        entry.token = token;
        entry.titleStart = titleStart;
        entry.bytes = bytes;
        entry.bufMutEpoch = bufMutEpoch;
        entry.xmemMapGen = curXmemMapGen;
        if (sectionEpoch && sectionEpoch->sectionSlotId != 0u && sectionEpoch->chunkCount != 0u) {
            entry.sectionEpoch = *sectionEpoch;
            entry.hasSectionEpoch = true;
        }
        entry.status = status;
        entry.confirmedCommittedWritable = confirmedCommittedWritable;
        entry.gpuOptSkip = gpuOptSkip;

        SrwExclusiveGuard lock(shard.lock);
        auto& ways = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].native == native && ways[w].token == token &&
                ways[w].titleStart == titleStart && ways[w].bytes == bytes) {
                ways[w] = std::move(entry);
                return;
            }
        }
        const size_t victim = static_cast<size_t>(shard.nextWay[setIdx]++ & (kWays - 1u));
        ways[victim] = std::move(entry);
    }

    void StoreTemplate(
        const ID3D12Resource* native,
        UINT64 token,
        UINT64 titleStart,
        UINT64 bytes,
        UINT64 bufMutEpoch,
        UINT64 curXmemMapGen,
        const CmdXMemSectionEpochToken* sectionEpoch,
        bool confirmedCommittedWritable,
        const void* templateBacking,
        UINT64 templateOffset,
        const pc_compat::PlacedBufferReadback& capturedRb) noexcept
    {
        if (!native || token == 0ull || bytes == 0ull || !templateBacking || curXmemMapGen == 0ull) {
            return;
        }
        pc_compat::PlacedBufferReadback tpl = capturedRb;
        // Zero COM refs inside the global cache so resource lifetimes remain strictly owner-managed.
        tpl.source.Reset();
        tpl.destination.Reset();
        tpl.titleBuffer.Reset();
        tpl.readback.Reset();

        const uint64_t h = HashKey(native, token, titleStart, bytes);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 53u) & (kSetsPerShard - 1u);

        Entry entry{};
        entry.native = native;
        entry.token = token;
        entry.titleStart = titleStart;
        entry.bytes = bytes;
        entry.bufMutEpoch = bufMutEpoch;
        entry.xmemMapGen = curXmemMapGen;
        if (sectionEpoch && sectionEpoch->sectionSlotId != 0u && sectionEpoch->chunkCount != 0u) {
            entry.sectionEpoch = *sectionEpoch;
            entry.hasSectionEpoch = true;
        }
        entry.status = kNeedsReadback;
        entry.confirmedCommittedWritable = confirmedCommittedWritable;
        entry.hasTemplate = true;
        entry.isAllPrivateMem = capturedRb.IsAllPrivateMem();
        entry.templateBacking = templateBacking;
        entry.templateOffset = templateOffset;
        entry.templateBytes = bytes;
        entry.templateMappingGen = curXmemMapGen;
        entry.templateRb = std::move(tpl);

        SrwExclusiveGuard lock(shard.lock);
        auto& ways = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].native == native && ways[w].token == token &&
                ways[w].titleStart == titleStart && ways[w].bytes == bytes) {
                ways[w] = std::move(entry);
                return;
            }
        }
        const size_t victim = static_cast<size_t>(shard.nextWay[setIdx]++ & (kWays - 1u));
        ways[victim] = std::move(entry);
    }

private:
    struct Entry {
        const ID3D12Resource* native = nullptr;
        UINT64 token = 0ull;
        UINT64 titleStart = 0ull;
        UINT64 bytes = 0ull;
        UINT64 bufMutEpoch = 0ull;
        UINT64 xmemMapGen = 0ull;
        CmdXMemSectionEpochToken sectionEpoch{};
        bool hasSectionEpoch = false;
        uint8_t status = kStatusNone;
        bool confirmedCommittedWritable = false;
        bool gpuOptSkip = false;
        bool hasTemplate = false;
        bool isAllPrivateMem = false;
        const void* templateBacking = nullptr;
        UINT64 templateOffset = 0ull;
        UINT64 templateBytes = 0ull;
        UINT64 templateMappingGen = 0ull;
        pc_compat::PlacedBufferReadback templateRb{};
    };

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) Shard {
        mutable SRWLOCK lock = SRWLOCK_INIT;
        std::array<std::array<Entry, kWays>, kSetsPerShard> sets{};
        std::array<uint8_t, kSetsPerShard> nextWay{};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    static uint64_t HashKey(
        const ID3D12Resource* native, UINT64 token, UINT64 titleStart, UINT64 bytes) noexcept
    {
        return (reinterpret_cast<uintptr_t>(native) * 11400714819323198485ull) ^
               (token * 14029467366897019727ull) ^
               (titleStart * 0x9E3779B97F4A7C15ull) ^
               (bytes * 0xBF58476D1CE4E5B9ull);
    }

    mutable std::array<Shard, kShards> shards_{};
};

// Per-list pre-registry skip filter (zero COM refs) for PropagateSelectiveComputeUavCrossAliases.
// Eliminates TryPeekByNativeMetadata shared locks for textures and non-aliased buffers.
struct CrossAliasListSkipCache {
    static constexpr size_t kSets = 512u;
    static constexpr size_t kWays = 2u;
    struct Entry {
        const ScarlettCommandList* list = nullptr;
        const ID3D12Resource* native = nullptr;
        UINT64 listIdentity = 0ull;
        UINT64 windowBegin = 0ull;
        UINT64 windowEnd = UINT64_MAX;
        UINT64 recordingGen = 0ull;
        UINT64 prefixCount = 0ull;
        UINT64 bufMutEpoch = 0ull;
        UINT64 sideDestroyEpoch = 0ull;
        UINT64 xmemMapGen = 0ull;
        CmdXMemSectionEpochSet sectionEpochs{};
        bool hasSectionEpoch = false;
        bool checkEpochs = false;
    };
    std::array<std::array<Entry, kWays>, kSets> sets{};
    std::array<uint8_t, kSets> nextWay{};

    static size_t SetIndex(const ScarlettCommandList* list, const ID3D12Resource* native) noexcept
    {
        const uint64_t h =
            (reinterpret_cast<uintptr_t>(list) * 11400714819323198485ull) ^
            (reinterpret_cast<uintptr_t>(native) * 14029467366897019727ull);
        return static_cast<size_t>(h >> 55u) & (kSets - 1u);
    }

    bool Contains(
        const ScarlettCommandList* list, const ID3D12Resource* native,
        UINT64 winBegin, UINT64 winEnd,
        UINT64 recordingGen, UINT64 prefixCount,
        UINT64 bufMutEpoch, UINT64 sideDestroyEpoch, UINT64 xmemMapGen,
        bool* outUsedSectionEpoch = nullptr,
        CmdXMemSectionEpochSet* outSectionEpochs = nullptr) const noexcept
    {
        if (outSectionEpochs) *outSectionEpochs = {};
        const UINT64 listId = list ? list->bindingIdentity : 0ull;
        const auto& ways = sets[SetIndex(list, native)];
        for (size_t w = 0u; w < kWays; ++w) {
            const Entry& e = ways[w];
            if (e.list == list && e.native == native && e.listIdentity == listId &&
                e.windowBegin <= winBegin && e.windowEnd >= winEnd &&
                e.recordingGen == recordingGen && e.prefixCount == prefixCount &&
                e.sideDestroyEpoch == sideDestroyEpoch) {
                if (!e.checkEpochs) {
                    if (outUsedSectionEpoch) *outUsedSectionEpoch = true;
                    return true;
                }
                if (e.bufMutEpoch == bufMutEpoch) {
                    if (e.hasSectionEpoch) {
                        if (e.sectionEpochs.AllUnchanged()) {
                            if (outUsedSectionEpoch) *outUsedSectionEpoch = true;
                            if (outSectionEpochs) *outSectionEpochs = e.sectionEpochs;
                            return true;
                        }
                    } else if (xmemMapGen != 0ull && e.xmemMapGen == xmemMapGen) {
                        if (outUsedSectionEpoch) *outUsedSectionEpoch = false;
                        return true;
                    }
                }
            }
        }
        return false;
    }

    void Insert(
        const ScarlettCommandList* list, const ID3D12Resource* native,
        UINT64 winBegin, UINT64 winEnd,
        UINT64 recordingGen, UINT64 prefixCount,
        UINT64 bufMutEpoch, UINT64 sideDestroyEpoch, UINT64 xmemMapGen,
        bool checkEpochs, const CmdXMemSectionEpochSet* sectionEpochs = nullptr) noexcept
    {
        const bool hasSec = sectionEpochs && !sectionEpochs->Empty();
        if (checkEpochs && !hasSec && xmemMapGen == 0ull) {
            return;
        }
        const UINT64 listId = list ? list->bindingIdentity : 0ull;
        const size_t setIdx = SetIndex(list, native);
        auto& ways = sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].list == list && ways[w].native == native &&
                ways[w].listIdentity == listId &&
                ways[w].recordingGen == recordingGen && ways[w].prefixCount == prefixCount &&
                ways[w].sideDestroyEpoch == sideDestroyEpoch &&
                ((ways[w].windowBegin == winBegin && ways[w].windowEnd == winEnd) ||
                 (winBegin <= ways[w].windowBegin && winEnd >= ways[w].windowEnd))) {
                ways[w].windowBegin = winBegin;
                ways[w].windowEnd = winEnd;
                ways[w].bufMutEpoch = bufMutEpoch;
                ways[w].xmemMapGen = xmemMapGen;
                ways[w].checkEpochs = checkEpochs;
                ways[w].hasSectionEpoch = hasSec;
                ways[w].sectionEpochs = hasSec ? *sectionEpochs : CmdXMemSectionEpochSet{};
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & 1u);
        ways[victim] = Entry{
            list, native, listId, winBegin, winEnd, recordingGen, prefixCount, bufMutEpoch, sideDestroyEpoch,
            xmemMapGen, hasSec ? *sectionEpochs : CmdXMemSectionEpochSet{}, hasSec, checkEpochs};
    }
};

// Cross-thread 64-shard positive + negative alias cache (zero COM refs) for BuildComputeUavAliasPlan.
// Supports both full-buffer and bounded-window observations with multi-section-range epoch validation
// so hits survive unrelated texture streaming xmemMapGen bumps without taking xmem locks.
class BufferAliasMetaCache final {
public:
    static constexpr size_t kShards = 64u;
    static constexpr size_t kSetsPerShard = 32u;
    static constexpr size_t kWays = 4u;
    static constexpr uint8_t kNoAlias = 1u;
    static constexpr uint8_t kHasAlias = 2u;

    struct Entry {
        const ID3D12Resource* srcNative = nullptr;
        UINT64 srcToken = 0ull;
        UINT64 windowBegin = 0ull;
        UINT64 windowEnd = UINT64_MAX;
        UINT64 bufMutEpoch = 0ull;
        UINT64 xmemMapGen = 0ull;
        CmdXMemSectionEpochSet srcSectionEpochs{};
        CmdXMemSectionEpochSet dstSectionEpochs{};
        bool hasSrcSectionEpoch = false;
        bool hasDstSectionEpoch = false;
        ID3D12Resource* dstNativeRaw = nullptr;
        UINT64 dstToken = 0ull;
        UINT64 dstBaseAddr = 0ull;
        UINT64 dstBackingBytes = 0ull;
        UINT64 srcOff = 0ull;
        UINT64 dstOff = 0ull;
        UINT64 ovBytes = 0ull;
        uint8_t status = 0u;
    };

    static BufferAliasMetaCache& Instance() noexcept
    {
        static auto* s_instance = new BufferAliasMetaCache();
        return *s_instance;
    }

    bool Lookup(
        const ID3D12Resource* srcNative, UINT64 srcToken,
        UINT64 winBegin, UINT64 winEnd,
        UINT64 bufMutEpoch, UINT64 xmemMapGen, Entry& outEntry,
        bool* outUsedSectionEpoch = nullptr) const noexcept
    {
        if (!srcNative || srcToken == 0ull) {
            return false;
        }
        const auto probeSet = [&](uint64_t h) noexcept -> bool {
            auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
            const size_t setIdx = static_cast<size_t>(h >> 53u) & (kSetsPerShard - 1u);
            SrwSharedGuard lock(shard.lock);
            const auto& ways = shard.sets[setIdx];
            for (size_t w = 0u; w < kWays; ++w) {
                const Entry& e = ways[w];
                if (e.status == 0u ||
                    e.srcNative != srcNative ||
                    e.srcToken != srcToken ||
                    e.bufMutEpoch != bufMutEpoch) {
                    continue;
                }
                const bool windowMatches = (e.status == kNoAlias)
                    ? (e.windowBegin <= winBegin && e.windowEnd >= winEnd)
                    : (e.windowBegin == winBegin && e.windowEnd == winEnd);
                if (!windowMatches) {
                    continue;
                }
                const bool srcValid = e.hasSrcSectionEpoch
                    ? e.srcSectionEpochs.AllUnchanged()
                    : (xmemMapGen != 0ull && e.xmemMapGen == xmemMapGen);
                if (!srcValid) {
                    continue;
                }
                if (e.status == kHasAlias) {
                    const bool dstValid = e.hasDstSectionEpoch
                        ? e.dstSectionEpochs.AllUnchanged()
                        : (xmemMapGen != 0ull && e.xmemMapGen == xmemMapGen);
                    if (!dstValid) {
                        continue;
                    }
                }
                if (outUsedSectionEpoch) {
                    *outUsedSectionEpoch = e.hasSrcSectionEpoch &&
                        (e.status != kHasAlias || e.hasDstSectionEpoch);
                }
                outEntry = e;
                return true;
            }
            return false;
        };
        if (probeSet(HashKey(srcNative, srcToken))) {
            return true;
        }
        if (winBegin != 0ull || winEnd != UINT64_MAX) {
            return probeSet(HashKeyBounded(srcNative, srcToken, winBegin, winEnd));
        }
        return false;
    }

    void Insert(const Entry& entry) noexcept
    {
        if (!entry.srcNative || entry.srcToken == 0ull || entry.status == 0u) {
            return;
        }
        if ((!entry.hasSrcSectionEpoch || (entry.status == kHasAlias && !entry.hasDstSectionEpoch)) &&
            entry.xmemMapGen == 0ull) {
            return;
        }
        const bool isFullBuffer = (entry.windowBegin == 0ull && entry.windowEnd == UINT64_MAX);
        const uint64_t h = isFullBuffer
            ? HashKey(entry.srcNative, entry.srcToken)
            : HashKeyBounded(entry.srcNative, entry.srcToken, entry.windowBegin, entry.windowEnd);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 53u) & (kSetsPerShard - 1u);

        SrwExclusiveGuard lock(shard.lock);
        auto& ways = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].srcNative == entry.srcNative && ways[w].srcToken == entry.srcToken &&
                ((ways[w].windowBegin == entry.windowBegin && ways[w].windowEnd == entry.windowEnd) ||
                 (entry.status == kNoAlias && entry.windowBegin <= ways[w].windowBegin &&
                  entry.windowEnd >= ways[w].windowEnd))) {
                ways[w] = entry;
                return;
            }
        }
        const size_t victim = static_cast<size_t>(shard.nextWay[setIdx]++ & (kWays - 1u));
        ways[victim] = entry;
    }

private:
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) Shard {
        mutable SRWLOCK lock = SRWLOCK_INIT;
        std::array<std::array<Entry, kWays>, kSetsPerShard> sets{};
        std::array<uint8_t, kSetsPerShard> nextWay{};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    static uint64_t HashKey(const ID3D12Resource* native, UINT64 token) noexcept
    {
        return (reinterpret_cast<uintptr_t>(native) * 11400714819323198485ull) ^
               (token * 14029467366897019727ull);
    }

    static uint64_t HashKeyBounded(
        const ID3D12Resource* native, UINT64 token, UINT64 winBegin, UINT64 winEnd) noexcept
    {
        return HashKey(native, token) ^
               ((winBegin >> 4u) * 0x9E3779B185EBCA87ull) ^
               ((winEnd >> 4u) * 0xC2B2AE3D27D4EB4Full);
    }

    mutable std::array<Shard, kShards> shards_{};
};

struct SelectiveUavTlsCaches {
    BufferAliasScratch aliasScratch{};
    SelectiveUavListSeenCache listSeenCache{};
    BoundedReadbackListSeenCache boundedListSeenCache{};
    CrossAliasListSkipCache crossAliasSkipCache{};
    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> writableRanges;
    std::vector<ScarlettResourceAddressRegistry::SpanMetadata> readbackBindings;
    std::vector<CmdXMemSectionEpochSet> usedAliasSectionEpochs;
};

SelectiveUavTlsCaches* GetSelectiveUavTlsCaches() noexcept
{
    thread_local std::unique_ptr<SelectiveUavTlsCaches> s_tls;
    if (!s_tls) {
        s_tls.reset(new (std::nothrow) SelectiveUavTlsCaches());
    }
    return s_tls.get();
}

constexpr UINT64 kMaxCoherentReadbackBytes = 1024ull * 1024ull;
// Keep large WC and GPU-only cull/indirect scratch off PCIe readback copies.
constexpr UINT64 kMaxSmallWcReadbackBytes = 64ull * 1024ull;
constexpr UINT64 kMaxAliasedReadbackBytes = 1024ull * 1024ull;
constexpr size_t kMaxSelectiveEntriesPerList = 32u;
constexpr UINT64 kMaxSelectiveBytesPerList = 4ull * 1024ull * 1024ull;
// Dedicated reserve so tiny <= 4 KiB WC buffers (e.g. 64-256 B exposure/counter
// readbacks) recorded late in a list are never starved by 32 earlier larger buffers.
constexpr size_t kMaxTinySelectiveEntriesPerList = 64u;
constexpr UINT64 kMaxTinySelectiveBytes = 4096ull;

struct SelectiveReadbackBudget {
    size_t count = 0u;
    size_t tinyCount = 0u;
    UINT64 bytes = 0ull;

    explicit SelectiveReadbackBudget(const CommandListCoreSideState* side) noexcept
    {
        if (!side) return;
        for (const auto& rb : side->placedBufferReadbacks) {
            if (rb.deferAfterCopyToSubmit) {
                Record(rb.rowBytes);
            }
        }
    }

    bool Fits(UINT64 additionalBytes) const noexcept
    {
        if (additionalBytes == 0ull) {
            return count < kMaxSelectiveEntriesPerList || tinyCount < kMaxTinySelectiveEntriesPerList;
        }
        if (count < kMaxSelectiveEntriesPerList && bytes < kMaxSelectiveBytesPerList &&
            additionalBytes <= kMaxSelectiveBytesPerList - bytes) {
            return true;
        }
        return additionalBytes <= kMaxTinySelectiveBytes && tinyCount < kMaxTinySelectiveEntriesPerList;
    }

    void Record(UINT64 addedBytes) noexcept
    {
        if (count < kMaxSelectiveEntriesPerList && bytes < kMaxSelectiveBytesPerList &&
            addedBytes <= kMaxSelectiveBytesPerList - bytes) {
            ++count;
            bytes += addedBytes;
        } else if (addedBytes <= kMaxTinySelectiveBytes) {
            ++tinyCount;
        } else {
            ++count;
            bytes += addedBytes;
        }
    }
};

bool NeedsUnboundedUavReadback(
    std::span<const ComputeBufferAliasWriter> writers, ID3D12Resource* resource) noexcept
{
    bool hasBoundedWriter = false;
    for (const auto& writer : writers) {
        if (writer.resource != resource) continue;
        if (writer.end == UINT64_MAX) return true;
        hasBoundedWriter = true;
    }
    return !hasBoundedWriter;
}

void RecordSelectiveUavReadback(
    ScarlettCommandList& list, CommandListCoreSideState& side,
    pc_compat::PlacedBufferReadback&& rb)
{
    side.placedBufferReadbacks.push_back(std::move(rb));
    const auto& record = side.placedBufferReadbacks.back();
    // The epilogue snapshot is unconditional. A suppressed dispatch must
    // still have a valid pre-dispatch baseline to compare against.
    if (side.predicationBuffer) {
        list.desktop->SetPredication(nullptr, 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
    }
    CommonCopyBarrierContext barriers{};
    barriers.AddTransition(
        record.source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_SOURCE, &side,
        list.computeRecording.UmaPoolStateBeforeCopy(record.source.Get()));
    CommonCopyBarrierContext::PreSync(list.desktop.Get(), record.source.Get(), true, &barriers);
    list.desktop->CopyBufferRegion(
        record.readback.Get(), record.compareBeforeOffset, record.source.Get(),
        record.SelectiveNativeOffset(), record.rowBytes);
    barriers.Restore(list.desktop.Get());
    if (side.predicationBuffer) {
        list.desktop->SetPredication(side.predicationBuffer, side.predicationOffset, side.predicationOp);
    }
    pc_compat::NotePlacedBufferReadbackQueued();
    g_selectiveUavProf.queued.fetch_add(1ull, std::memory_order_relaxed);
}

} // namespace

static void PrepareUnboundedComputeUavReadbacks(
    ScarlettCommandList* list,
    std::span<const ComputeBufferAliasWriter> writers,
    std::span<ID3D12Resource* const> uavResources,
    UINT64 shaderHashPrefix) noexcept
try
{
    if (!list || list->closed || !list->desktop || !list->resourceRegistry ||
        uavResources.empty()) {
        return;
    }

    const bool profEnabled = IsPhaseProfileEnabledFast();
    CommandListCoreSideState* side = FindSideState(list);
    SelectiveReadbackBudget budget(side);
    if (!budget.Fits(0ull)) return;

    SelectiveUavTlsCaches* const tls = GetSelectiveUavTlsCaches();
    if (!tls) {
        return;
    }

    const UINT64 recGen = list->recordingGeneration;
    const UINT64 prefixCount = static_cast<UINT64>(list->recordingPrefixes.size());
    const UINT64 bufMutEpoch = list->resourceRegistry->BufferMutationEpoch();
    const UINT64 sideDestroyEpoch = g_sideStateDestroyEpoch.load(std::memory_order_acquire);
    UINT64 curXmemMapGen = pc_compat::mapped_identity::MappingGeneration();

    auto& tlSeenCache = tls->listSeenCache;
    auto& tlWritableRanges = tls->writableRanges;
    auto& sharedCache = SharedSelectiveUavReadbackCache::Instance();
    using SharedCache = SharedSelectiveUavReadbackCache;

    ID3D12Device* device = list->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> holdDevice;

    for (ID3D12Resource* rawNative : uavResources) {
        if (!rawNative || !NeedsUnboundedUavReadback(writers, rawNative)) {
            continue;
        }
        if (!budget.Fits(0ull)) {
            break;
        }
        if (tlSeenCache.Contains(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen)) {
            continue;
        }
        if (pc_compat::ScarlettResource::IsResourceOrProxyAliasPoolGpuOwned(rawNative)) {
            g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
            continue;
        }
        if (side) {
            bool alreadyTracked = false;
            for (const auto& existing : side->placedBufferReadbacks) {
                if (existing.source.Get() == rawNative && !existing.selectiveRegistrationToken &&
                    (existing.deferAfterCopyToSubmit || existing.compareBeforeOffset != UINT64_MAX)) {
                    alreadyTracked = true;
                    break;
                }
            }
            if (alreadyTracked) {
                tlSeenCache.Insert(
                    list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                    /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
                continue;
            }
        }

        const UINT64 metaStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
        auto finishMetaTimer = [&]() noexcept {
            if (profEnabled) {
                const UINT64 now = QueryUavProfQpc();
                if (now > metaStartQpc) {
                    g_selectiveUavProf.metaTicks.fetch_add(now - metaStartQpc, std::memory_order_relaxed);
                }
            }
        };

        // The native-only readback uses one title range starting at native byte
        // zero. Projected writes require the actual binding that produced them.
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
        if (!list->resourceRegistry->TryPeekByNativeMetadata(rawNative, spanMeta) ||
            !spanMeta.hasProxy || spanMeta.isProjectedBuffer || spanMeta.hasOtherNativeBindings ||
            spanMeta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            spanMeta.scarlettDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            spanMeta.baseAddress < 0x10000ull ||
            spanMeta.backingBytes == 0ull ||
            spanMeta.backingBytes > kMaxCoherentReadbackBytes ||
            (spanMeta.backingBytes & 3ull) != 0ull) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/true, /*checkXmemMapGen=*/false);
            continue;
        }
        const UINT64 peekWidth = spanMeta.scarlettDesc.Width;
        if (peekWidth == 0ull || peekWidth > kMaxCoherentReadbackBytes || (peekWidth & 3ull) != 0ull ||
            peekWidth > spanMeta.backingBytes || peekWidth > spanMeta.desc.Width) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }

        SharedCache::LookupResult cached = sharedCache.Lookup(
            rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
            peekWidth, bufMutEpoch, curXmemMapGen);
        if (cached.status == SharedCache::kRejectPermanent) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }
        if (cached.status == SharedCache::kRejectNeedsAlias) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/true, /*checkXmemMapGen=*/true);
            continue;
        }
        if (cached.status == SharedCache::kRejectUnmappedForMapGen ||
            cached.status == SharedCache::kRejectCaptureFailForMapGen) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/true);
            continue;
        }

        uint8_t metaStatus = cached.status;
        SharedCache::StaticMeta staticMeta = cached.staticMeta;
        bool eligibleOnlyViaAlias = false;
        if (metaStatus == SharedCache::kStatusNone) {
            // Fast lock-free revalidation when immutable per-(native, token) XMem region
            // semantics were already classified on an earlier xmemMapGen: skip GetPrivateData,
            // GetHeapProperties, and XMemCompatQueryRegionMetadata (state.mappingLock!).
            bool classifiedFast = false;
            if (staticMeta.valid &&
                (staticMeta.isSmallWcOrCoherent ||
                 staticMeta.gpuOptimalFromReservation ||
                 staticMeta.isNonStreaming)) {
                if (!staticMeta.isSmallWcOrCoherent) {
                    const std::optional<bool> isAliased = peekWidth < kMaxAliasedReadbackBytes
                        ? HasOverlappingBufferAliasPeek(
                            *list->resourceRegistry, spanMeta.baseAddress, peekWidth, rawNative,
                            curXmemMapGen, tls->aliasScratch)
                        : std::optional<bool>{false};
                    if (!isAliased.has_value()) {
                        finishMetaTimer();
                        continue;
                    }
                    if (!*isAliased) {
                        if (staticMeta.isGpuOptimalNonCoherent) {
                            g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        sharedCache.StoreStatus(
                            rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                            bufMutEpoch, curXmemMapGen, SharedCache::kRejectNeedsAlias, &staticMeta);
                        finishMetaTimer();
                        tlSeenCache.Insert(
                            list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                            /*checkBufMutEpoch=*/true, /*checkXmemMapGen=*/true);
                        continue;
                    }
                    eligibleOnlyViaAlias = true;
                }
                UINT64 probeCpuVa = 0ull;
                const DWORD umaState = pc_compat::mapped_identity::QueryUmaRange(
                    spanMeta.baseAddress, static_cast<SIZE_T>(peekWidth), &probeCpuVa);
                if (umaState == MEM_RESERVE) {
                    metaStatus = staticMeta.fullRangeGpuWritable
                        ? SharedCache::kEligibleXmemFullWritable
                        : SharedCache::kEligibleGeneral;
                    classifiedFast = true;
                } else if (staticMeta.isPrivateCommitted ||
                           (umaState == MEM_COMMIT && staticMeta.confirmedWithoutRemapCheck)) {
                    metaStatus = staticMeta.confirmedWithoutRemapCheck
                        ? SharedCache::kEligibleXmemConfirmed
                        : (staticMeta.fullRangeGpuWritable
                               ? SharedCache::kEligibleXmemFullWritable
                               : SharedCache::kEligibleGeneral);
                    classifiedFast = true;
                    if (!eligibleOnlyViaAlias) {
                        const UINT64 postFastGen = pc_compat::mapped_identity::MappingGeneration();
                        const UINT64 storeGen = (postFastGen == curXmemMapGen) ? postFastGen : 0ull;
                        curXmemMapGen = postFastGen;
                        if (storeGen != 0ull || staticMeta.isPrivateCommitted) {
                            sharedCache.StoreStatus(
                                rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                                bufMutEpoch, storeGen, metaStatus, &staticMeta);
                        }
                    }
                }
            }

            if (!classifiedFast) {
                if (IsNativeResourceInPlaceTagged(rawNative) ||
                    (HasWritableBufferBackingLayouts() && GetWritableBufferBackingLayout(*rawNative))) {
                    sharedCache.StoreStatus(
                        rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                        bufMutEpoch, curXmemMapGen, SharedCache::kRejectPermanent);
                    finishMetaTimer();
                    tlSeenCache.Insert(
                        list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                        /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
                    continue;
                }
                D3D12_HEAP_PROPERTIES heap{};
                if (FAILED(rawNative->GetHeapProperties(&heap, nullptr)) ||
                    (heap.Type != D3D12_HEAP_TYPE_DEFAULT && heap.Type != D3D12_HEAP_TYPE_CUSTOM)) {
                    sharedCache.StoreStatus(
                        rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                        bufMutEpoch, curXmemMapGen, SharedCache::kRejectPermanent);
                    finishMetaTimer();
                    tlSeenCache.Insert(
                        list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                        /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
                    continue;
                }

                const UINT64 preProbeMapGen = pc_compat::mapped_identity::MappingGeneration();
                const auto xmemProbe = ProbeFastXMemRegionForReadback(spanMeta.baseAddress, peekWidth);
                const UINT64 postProbeMapGen = pc_compat::mapped_identity::MappingGeneration();
                curXmemMapGen = postProbeMapGen;
                if (xmemProbe.coversFullRange && xmemProbe.sem.isGpuOwnedAliasPool) {
                    g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
                    sharedCache.StoreStatus(
                        rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                        bufMutEpoch, postProbeMapGen, SharedCache::kRejectPermanent);
                    finishMetaTimer();
                    tlSeenCache.Insert(
                        list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                        /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
                    continue;
                }
                if (xmemProbe.coversFullRange && !xmemProbe.fullRangeGpuWritable) {
                    sharedCache.StoreStatus(
                        rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                        bufMutEpoch, postProbeMapGen, SharedCache::kRejectPermanent);
                    finishMetaTimer();
                    tlSeenCache.Insert(
                        list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                        /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
                    continue;
                }
                const bool isSmallWc = peekWidth <= kMaxSmallWcReadbackBytes;
                // GPU-optimal physical pools (XMEM_GRAPHICS) are mapped PAGE_READWRITE on host
                // without PAGE_WRITECOMBINE; unless explicitly marked GPU-coherent/uncached or
                // aliased with another buffer, cap >64 KiB GPU-optimal compute scratch off readback.
                const bool isGpuOptimalNonCoherent =
                    xmemProbe.hasMetadata &&
                    xmemProbe.sem.isGpuOptimalBandwidth &&
                    !xmemProbe.sem.gpuCoherentOrUncached;
                const bool isCoherent =
                    !xmemProbe.sem.cpuWriteCombine &&
                    !isGpuOptimalNonCoherent &&
                    (peekWidth <= kMaxCoherentReadbackBytes);
                if (xmemProbe.hasMetadata) {
                    const bool validCategory =
                        xmemProbe.mappingCategory == pc_compat::ScarlettPhysicalMappingCategory::PrivateCommitted ||
                        xmemProbe.mappingCategory == pc_compat::ScarlettPhysicalMappingCategory::StaticGraphicsSection ||
                        xmemProbe.mappingCategory == pc_compat::ScarlettPhysicalMappingCategory::DynamicPhysicalPool ||
                        xmemProbe.mappingCategory == pc_compat::ScarlettPhysicalMappingCategory::AliasedPhysicalSection;
                    staticMeta.valid = true;
                    staticMeta.isPrivateCommitted = xmemProbe.isPrivateCommitted;
                    staticMeta.isNonStreaming = xmemProbe.isNonStreamingCategory;
                    staticMeta.isSmallWcOrCoherent = isSmallWc || isCoherent;
                    staticMeta.isGpuOptimalNonCoherent = isGpuOptimalNonCoherent;
                    staticMeta.gpuOptimalFromReservation = xmemProbe.gpuOptimalFromReservation;
                    staticMeta.fullRangeGpuWritable = xmemProbe.fullRangeGpuWritable;
                    staticMeta.confirmedWithoutRemapCheck =
                        xmemProbe.coversFullRange &&
                        validCategory &&
                        xmemProbe.fullRangeGpuWritable &&
                        xmemProbe.protAllowsWrite &&
                        (!xmemProbe.isDemandCommit || xmemProbe.singlePage4k);
                }
                if (isSmallWc || isCoherent) {
                    const UINT64 storeMapGen =
                        (postProbeMapGen == preProbeMapGen) ? postProbeMapGen : 0ull;
                    metaStatus = xmemProbe.confirmedCommittedWritable
                        ? SharedCache::kEligibleXmemConfirmed
                        : (xmemProbe.hasMetadata && xmemProbe.fullRangeGpuWritable
                               ? SharedCache::kEligibleXmemFullWritable
                               : SharedCache::kEligibleGeneral);
                    if (storeMapGen != 0ull || staticMeta.valid || metaStatus == SharedCache::kEligibleGeneral) {
                        sharedCache.StoreStatus(
                            rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                            bufMutEpoch, storeMapGen,
                            (storeMapGen != 0ull || staticMeta.isPrivateCommitted ||
                             metaStatus == SharedCache::kEligibleGeneral)
                                ? metaStatus
                                : SharedCache::kStatusNone,
                            staticMeta.valid ? &staticMeta : nullptr);
                    }
                } else {
                    const std::optional<bool> isAliased = peekWidth < kMaxAliasedReadbackBytes
                        ? HasOverlappingBufferAliasPeek(
                            *list->resourceRegistry, spanMeta.baseAddress, peekWidth, rawNative,
                            curXmemMapGen, tls->aliasScratch)
                        : std::optional<bool>{false};
                    if (!isAliased.has_value()) {
                        finishMetaTimer();
                        continue;
                    }
                    if (!*isAliased) {
                        if (isGpuOptimalNonCoherent) {
                            g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        sharedCache.StoreStatus(
                            rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                            bufMutEpoch, curXmemMapGen, SharedCache::kRejectNeedsAlias,
                            staticMeta.valid ? &staticMeta : nullptr);
                        finishMetaTimer();
                        tlSeenCache.Insert(
                            list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                            /*checkBufMutEpoch=*/true, /*checkXmemMapGen=*/true);
                        continue;
                    }
                    eligibleOnlyViaAlias = true;
                    metaStatus = xmemProbe.confirmedCommittedWritable
                        ? SharedCache::kEligibleXmemConfirmed
                        : (xmemProbe.hasMetadata && xmemProbe.fullRangeGpuWritable
                               ? SharedCache::kEligibleXmemFullWritable
                               : SharedCache::kEligibleGeneral);
                }
            }
        }

        // Only acquire COM refs from ScarlettResourceAddressRegistry after passing all
        // metadata/heap/GPU-optimal/alias eligibility filters.
        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
        if (!list->resourceRegistry->ResolveByNative(rawNative, resolved) ||
            !resolved.native || !resolved.proxy || resolved.isProjectedBuffer || resolved.token != spanMeta.token ||
            resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }
        auto* const proxy = pc_compat::ScarlettResource::TryFromResource(resolved.proxy.Get());
        if (!proxy || !proxy->ActiveCpuAddress() ||
            proxy->ScarlettDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            proxy->TitleAddress() != resolved.baseAddress) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }
        const UINT64 width = proxy->ScarlettDesc().Width;
        if (width == 0ull || width > kMaxCoherentReadbackBytes || (width & 3ull) != 0ull ||
            width > proxy->ActiveCpuBytes() || width > resolved.backingBytes ||
            width > resolved.desc.Width) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }
        finishMetaTimer();

        const bool xmemConfirmedWritable = (metaStatus == SharedCache::kEligibleXmemConfirmed);
        const bool xmemFullRangeWritable =
            xmemConfirmedWritable || (metaStatus == SharedCache::kEligibleXmemFullWritable);
        const bool allowTemplateCache =
            (curXmemMapGen != 0ull || staticMeta.isPrivateCommitted) &&
            xmemFullRangeWritable && !eligibleOnlyViaAlias;

        void* const cpuBacking = proxy->ActiveCpuAddress();
        UINT64 sliceBegin = 0ull;
        UINT64 sliceEnd = width & ~3ull;
        pc_compat::PlacedBufferReadback rb{};
        const bool reusedCapture = allowTemplateCache &&
            cached.hasTemplate &&
            cached.templateBacking == cpuBacking &&
            cached.templateWidth == width &&
            cached.sliceEnd > cached.sliceBegin;
        if (reusedCapture) {
            sliceBegin = cached.sliceBegin;
            sliceEnd = cached.sliceEnd;
            rb = std::move(cached.templateRb);
            g_selectiveUavProf.tplHit.fetch_add(1ull, std::memory_order_relaxed);
        } else if (xmemConfirmedWritable) {
            g_selectiveUavProf.fastConfirm.fetch_add(1ull, std::memory_order_relaxed);
        } else if (!xmemFullRangeWritable) {
            const UINT64 accStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
            pc_compat::GpuWrittenResourceTracker::Instance().RegisterNativeTitleSpan(
                resolved.native.Get(), resolved.baseAddress, width);
            const bool hasWritable =
                pc_compat::GpuWrittenResourceTracker::Instance().QueryClippedGpuWritableSubranges(
                    resolved.native.Get(), 0ull, width, tlWritableRanges) &&
                !tlWritableRanges.empty();
            if (profEnabled) {
                const UINT64 now = QueryUavProfQpc();
                if (now > accStartQpc) {
                    g_selectiveUavProf.accessTicks.fetch_add(now - accStartQpc, std::memory_order_relaxed);
                }
            }
            if (!hasWritable) {
                tlSeenCache.Insert(
                    list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                    /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/true);
                continue;
            }
            sliceBegin = tlWritableRanges.front().begin & ~3ull;
            sliceEnd = (std::min)(width, tlWritableRanges.back().end) & ~3ull;
        }
        if (sliceEnd <= sliceBegin) {
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }
        const UINT64 sliceBytes = sliceEnd - sliceBegin;
        if (sliceBytes > kMaxCoherentReadbackBytes || !budget.Fits(sliceBytes)) {
            g_selectiveUavProf.budgetSkip.fetch_add(1ull, std::memory_order_relaxed);
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }

        if (!reusedCapture && !xmemConfirmedWritable) {
            const UINT64 accStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
            const auto backing = reinterpret_cast<UINT_PTR>(cpuBacking);
            const bool accessible =
                IsScarlettUmaRangeAccessible(backing, sliceBegin, sliceBytes, /*needWrite=*/true);
            if (profEnabled) {
                const UINT64 now = QueryUavProfQpc();
                if (now > accStartQpc) {
                    g_selectiveUavProf.accessTicks.fetch_add(now - accStartQpc, std::memory_order_relaxed);
                }
            }
            if (!accessible) {
                g_selectiveUavProf.accFail.fetch_add(1ull, std::memory_order_relaxed);
                const UINT64 postAccGen = pc_compat::mapped_identity::MappingGeneration();
                curXmemMapGen = postAccGen;
                if (postAccGen != 0ull &&
                    IsXMemRangeUnmappedPlaceholder(resolved.baseAddress + sliceBegin, sliceBytes) &&
                    pc_compat::mapped_identity::MappingGeneration() == postAccGen) {
                    sharedCache.StoreStatus(
                        rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                        bufMutEpoch, postAccGen, SharedCache::kRejectUnmappedForMapGen,
                        staticMeta.valid ? &staticMeta : nullptr);
                }
                tlSeenCache.Insert(
                    list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                    /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/true);
                continue;
            }
        }

        // Capture mapping generation BEFORE acquiring a readback staging slice so failed
        // captures never waste staging slab cursor space or acquire SmallReadbackStagingPool::mutex_.
        rb.titleBacking = cpuBacking;
        rb.destinationOffset = sliceBegin;
        rb.rowBytes = rb.titlePitch = static_cast<UINT>(sliceBytes);
        rb.hostFootprint = {
            0ull,
            {DXGI_FORMAT_UNKNOWN, static_cast<UINT>(sliceBytes), 1u, 1u, static_cast<UINT>(sliceBytes)}
        };
        if (!reusedCapture) {
            const UINT64 capStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
            bool preCapStable = false;
            UINT64 preCapGen = 0ull;
            bool captured = false;
            bool postCapStable = false;
            UINT64 postCapGen = 0ull;
            constexpr uint32_t kMaxTransientCapRetries = 8u;
            for (uint32_t attempt = 0u; attempt < kMaxTransientCapRetries; ++attempt) {
                const auto preOpt = TryWaitStableAliasMappingGeneration();
                preCapStable = preOpt.has_value();
                preCapGen = preOpt.value_or(0ull);
                captured = preCapStable && rb.CaptureMappingGeneration();
                const auto postOpt = TryWaitStableAliasMappingGeneration();
                postCapStable = postOpt.has_value();
                postCapGen = postOpt.value_or(0ull);
                if (captured && postCapStable && postCapGen == preCapGen) {
                    break;
                }
                // Unchanged stable generation means permanent failure: never spin.
                if (preCapStable && postCapStable && postCapGen == preCapGen) {
                    break;
                }
                if (attempt + 1u < kMaxTransientCapRetries) {
                    if (attempt < 2u) {
                        _mm_pause();
                    } else {
                        ::SwitchToThread();
                    }
                }
            }
            if (profEnabled) {
                const UINT64 now = QueryUavProfQpc();
                if (now > capStartQpc) {
                    g_selectiveUavProf.captureTicks.fetch_add(now - capStartQpc, std::memory_order_relaxed);
                }
            }
            curXmemMapGen = postCapStable
                ? postCapGen
                : pc_compat::mapped_identity::MappingGeneration();
            if (!captured) {
                g_selectiveUavProf.capFail.fetch_add(1ull, std::memory_order_relaxed);
                const bool stableFail = preCapStable && postCapStable && postCapGen == preCapGen;
                if (stableFail) {
                    g_selectiveUavProf.capFailUnbStable.fetch_add(1ull, std::memory_order_relaxed);
                    VerifiedWritablePageCache::Instance().InvalidateRange(
                        resolved.baseAddress + sliceBegin, sliceBytes);
                    if (postCapGen != 0ull) {
                        sharedCache.StoreStatus(
                            rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                            bufMutEpoch, postCapGen, SharedCache::kRejectCaptureFailForMapGen,
                            staticMeta.valid ? &staticMeta : nullptr);
                    }
                } else {
                    g_selectiveUavProf.capFailUnbRace.fetch_add(1ull, std::memory_order_relaxed);
                }
                RecordUavCapFailSample(
                    stableFail ? "unb_stable" : "unb_race",
                    resolved.baseAddress + sliceBegin, sliceBytes, shaderHashPrefix, preCapGen, postCapGen);
                tlSeenCache.Insert(
                    list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                    /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/true);
                continue;
            }
            if (allowTemplateCache &&
                (staticMeta.isPrivateCommitted ||
                 (preCapStable && postCapStable && postCapGen != 0ull && postCapGen == preCapGen))) {
                sharedCache.StoreTemplate(
                    rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                    bufMutEpoch, metaStatus, staticMeta, cpuBacking, width, sliceBegin, sliceEnd,
                    curXmemMapGen, rb);
            }
        }

        if (!side) {
            side = GetOrCreateSideState(list);
            if (!side) {
                return;
            }
        }
        if (!device && SUCCEEDED(list->desktop->GetDevice(IID_PPV_ARGS(holdDevice.GetAddressOf())))) {
            device = holdDevice.Get();
        }
        if (!device) {
            return;
        }
        ComPtr<ID3D12Resource> staging;
        UINT64 slabOffset = 0ull;
        const UINT64 stgStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
        const bool acquiredStaging =
            SmallReadbackStagingPool::Instance().AcquireSlice(
                device, 2ull * sliceBytes, staging, slabOffset) &&
            staging != nullptr;
        if (profEnabled) {
            const UINT64 now = QueryUavProfQpc();
            if (now > stgStartQpc) {
                g_selectiveUavProf.stageTicks.fetch_add(now - stgStartQpc, std::memory_order_relaxed);
            }
        }
        if (!acquiredStaging) {
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }

        const UINT64 recStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
        rb.source = resolved.native;
        rb.destination = resolved.native;
        rb.titleBuffer = resolved.proxy;
        rb.readback = std::move(staging);
        rb.hostFootprint.Offset = slabOffset + sliceBytes;
        rb.compareBeforeOffset = slabOffset;
        rb.destinationWriteEpoch =
            pc_compat::GpuWrittenResourceTracker::Instance().QueryWriteEpoch(resolved.native.Get());
        rb.deferAfterCopyToSubmit = true;
        rb.notifyUmaDirtyOnPublish = true;

        RecordSelectiveUavReadback(*list, *side, std::move(rb));
        if (profEnabled) {
            const UINT64 now = QueryUavProfQpc();
            if (now > recStartQpc) {
                g_selectiveUavProf.recordTicks.fetch_add(now - recStartQpc, std::memory_order_relaxed);
            }
        }
        tlSeenCache.Insert(
            list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
            /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
        budget.Record(sliceBytes);
    }
}
catch (...) {}

namespace {

void PrepareBoundedComputeUavReadbacks(
    ScarlettCommandList& list, std::span<const ComputeBufferAliasWriter> writers,
    UINT64 shaderHashPrefix)
{
    if (writers.empty()) return;
    auto& profile = g_selectiveUavProf;
    ScopedPhaseTimer boundedTimer(profile.boundedTicks, &profile.boundedCalls);
    auto* tls = GetSelectiveUavTlsCaches();
    if (!tls) return;
    auto* side = FindSideState(&list);
    SelectiveReadbackBudget budget(side);
    if (!budget.Fits(0ull)) return;
    const UINT64 recGen = list.recordingGeneration;
    const UINT64 prefixCount = static_cast<UINT64>(list.recordingPrefixes.size());
    const UINT64 sideDestroyEpoch = g_sideStateDestroyEpoch.load(std::memory_order_acquire);
    // P0-R5 O(1) fast-skip: GPU-owned alias-pool writers never require CPU readback;
    // avoid waiting on XMem mapping generation when every bounded writer skips cleanly.
    {
        bool anyCandidate = false;
        for (const auto& writer : writers) {
            if (!writer.resource || writer.end == UINT64_MAX || writer.begin >= writer.end) {
                continue;
            }
            if (pc_compat::ScarlettResource::IsResourceOrProxyAliasPoolGpuOwned(writer.resource)) {
                g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
                continue;
            }
            anyCandidate = true;
            break;
        }
        if (!anyCandidate) {
            return;
        }
    }
    bool waitedEntry = false;
    const auto mappingGen = TryWaitStableAliasMappingGeneration(16ull, &waitedEntry);
    if (!mappingGen) {
        g_selectiveUavProf.capFailBndEntryDrop.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }
    if (waitedEntry) {
        g_selectiveUavProf.capFailBndEntryWait.fetch_add(1ull, std::memory_order_relaxed);
    }

    auto& registry = *list.resourceRegistry;
    auto& bindings = tls->readbackBindings;
    auto& sharedMetaCache = SharedBoundedReadbackMetaCache::Instance();
    const UINT64 bufMutEpoch = registry.BufferMutationEpoch();
    ID3D12Device* device = list.cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> holdDevice;

    struct BindingOutcome {
        bool allHandledCleanly = true;
        bool checkBufMutEpoch = false;
        bool checkXmemMapGen = false;
        bool checkRbCount = false;
        bool exactRbCount = false;
        bool hasSectionEpoch = false;
        bool multiSectionConflict = false;
        CmdXMemSectionEpochToken sectionEpoch{};

        void TrackSectionEpochToken(const CmdXMemSectionEpochToken* tok, bool hasTok) noexcept
        {
            checkXmemMapGen = true;
            if (multiSectionConflict) {
                return;
            }
            if (!hasTok || !tok || tok->sectionSlotId == 0u || tok->chunkCount == 0u) {
                multiSectionConflict = true;
                hasSectionEpoch = false;
                sectionEpoch = {};
                return;
            }
            if (!hasSectionEpoch) {
                hasSectionEpoch = true;
                sectionEpoch = *tok;
            } else if (sectionEpoch.sectionSlotId != tok->sectionSlotId ||
                       sectionEpoch.firstChunk != tok->firstChunk ||
                       sectionEpoch.chunkCount != tok->chunkCount) {
                multiSectionConflict = true;
                hasSectionEpoch = false;
                sectionEpoch = {};
            }
        }
    };

    const auto recordBinding = [&](const ComputeBufferAliasWriter& writer,
                                   const ScarlettResourceAddressRegistry::SpanMetadata& meta,
                                   BindingOutcome& outcome) {
        if (!meta.hasProxy || !meta.token || meta.baseAddress < 0x10000ull ||
            meta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            meta.scarlettDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            meta.nativeBaseOffset >= meta.desc.Width) {
            outcome.checkBufMutEpoch = true;
            return;
        }
        const UINT64 logicalBytes = (std::min)({meta.scarlettDesc.Width, meta.backingBytes,
                                              meta.desc.Width - meta.nativeBaseOffset});
        const UINT64 windowBegin = (std::max)(writer.begin, meta.nativeBaseOffset);
        const UINT64 windowEnd = (std::min)(writer.end, meta.nativeBaseOffset + logicalBytes);
        if (windowBegin >= windowEnd ||
            windowEnd - meta.nativeBaseOffset > UINTPTR_MAX - meta.baseAddress) {
            return;
        }

        for (UINT64 begin = windowBegin; begin < windowEnd && budget.Fits(0ull);) {
            ScopedPhaseTimer coverageTimer(profile.boundedCoverageTicks, &profile.boundedCoverageCalls);
            UINT64 next = windowEnd;
            UINT64 alreadyCoveredEnd = begin;
            if (side) {
                // Preserve the earliest GPU baseline for each byte. A subsequent
                // partially overlapping UAV must capture only its uncovered tail.
                for (const auto& rb : side->placedBufferReadbacks) {
                    if (!rb.MatchesSelectiveRecording(writer.resource, meta.token, *mappingGen)) continue;
                    const UINT64 recordedBegin = rb.SelectiveNativeOffset();
                    const UINT64 recordedEnd = recordedBegin + rb.rowBytes;
                    if (recordedBegin <= begin) {
                        alreadyCoveredEnd = (std::max)(alreadyCoveredEnd, recordedEnd);
                    } else {
                        next = (std::min)(next, recordedBegin);
                    }
                }
            }
            coverageTimer.Stop();
            if (alreadyCoveredEnd > begin) {
                outcome.checkRbCount = true;
                begin = alreadyCoveredEnd;
                continue;
            }
            const UINT64 sourceOffset = begin;
            const UINT64 titleOffset = begin - meta.nativeBaseOffset;
            const UINT64 bytes = next - begin;
            begin = next;

            // Check GPU-owned 0x2040_2000 alias-pool and non-GPU-writable skips BEFORE
            // budget/cap checks so >1 MiB writes into WritableBufferFamily alias-pool buffers
            // skip cleanly as gpuOptSkip without hitting budgetSkip or poisoning seen-caches.
            const UINT64 titleStart = meta.baseAddress + titleOffset;
            auto cachedMeta = sharedMetaCache.Lookup(
                writer.resource, meta.token, titleStart, bytes, bufMutEpoch, *mappingGen);
            bool confirmedCommittedWritable = cachedMeta.confirmedCommittedWritable;
            if (cachedMeta.status == SharedBoundedReadbackMetaCache::kSkipNotGpuWritable) {
                outcome.TrackSectionEpochToken(&cachedMeta.sectionEpoch, cachedMeta.hasSectionEpoch);
                continue;
            }
            if (cachedMeta.status == SharedBoundedReadbackMetaCache::kSkipUnaliasedGpuOpt) {
                if (cachedMeta.gpuOptSkip) {
                    g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
                }
                outcome.checkBufMutEpoch = true;
                outcome.TrackSectionEpochToken(&cachedMeta.sectionEpoch, cachedMeta.hasSectionEpoch);
                continue;
            }
            if (cachedMeta.status == SharedBoundedReadbackMetaCache::kSkipInvalidHeap) {
                outcome.checkBufMutEpoch = true;
                continue;
            }

            CmdXMemSectionEpochToken activeSecTok = cachedMeta.sectionEpoch;
            bool hasActiveSecTok = cachedMeta.hasSectionEpoch;
            if (cachedMeta.status == SharedBoundedReadbackMetaCache::kStatusNone) {
                ScopedPhaseTimer probeTimer(profile.boundedProbeTicks, &profile.boundedProbeCalls);
                const auto probe = ProbeFastXMemRegionForReadback(
                    titleStart, bytes, &activeSecTok, &hasActiveSecTok);
                probeTimer.Stop();
                if (!hasActiveSecTok) {
                    hasActiveSecTok = QueryCmdXMemSectionEpoch(titleStart, bytes, activeSecTok);
                }
                if (probe.coversFullRange && probe.sem.isGpuOwnedAliasPool) {
                    sharedMetaCache.Store(
                        writer.resource, meta.token, titleStart, bytes, bufMutEpoch, *mappingGen,
                        hasActiveSecTok ? &activeSecTok : nullptr,
                        SharedBoundedReadbackMetaCache::kSkipUnaliasedGpuOpt, false, true);
                    outcome.checkBufMutEpoch = true;
                    outcome.TrackSectionEpochToken(&activeSecTok, hasActiveSecTok);
                    g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
                    continue;
                }
                if (probe.coversFullRange && !probe.fullRangeGpuWritable) {
                    sharedMetaCache.Store(
                        writer.resource, meta.token, titleStart, bytes, bufMutEpoch, *mappingGen,
                        hasActiveSecTok ? &activeSecTok : nullptr,
                        SharedBoundedReadbackMetaCache::kSkipNotGpuWritable, false, false);
                    outcome.TrackSectionEpochToken(&activeSecTok, hasActiveSecTok);
                    continue;
                }
                if (bytes > kMaxCoherentReadbackBytes) {
                    g_selectiveUavProf.budgetSkip.fetch_add(1ull, std::memory_order_relaxed);
                    // Size cap is invariant for exact (resource, begin, end) while
                    // buffer registrations and list readback coverage remain unchanged.
                    outcome.checkBufMutEpoch = true;
                    outcome.checkRbCount = true;
                    outcome.exactRbCount = true;
                    continue;
                }
                if (!budget.Fits(bytes)) {
                    g_selectiveUavProf.budgetSkip.fetch_add(1ull, std::memory_order_relaxed);
                    outcome.allHandledCleanly = false;
                    continue;
                }
                const bool gpuOptimal = probe.hasMetadata && probe.sem.isGpuOptimalBandwidth &&
                    !probe.sem.gpuCoherentOrUncached;
                if (bytes > kMaxSmallWcReadbackBytes && (gpuOptimal || probe.sem.cpuWriteCombine)) {
                    ScopedPhaseTimer aliasTimer(profile.boundedAliasTicks, &profile.boundedAliasCalls);
                    const auto aliased = HasOverlappingBufferAliasPeek(
                        registry, titleStart, bytes, writer.resource, *mappingGen, tls->aliasScratch);
                    if (!aliased.value_or(false)) {
                        if (aliased.has_value()) {
                            sharedMetaCache.Store(
                                writer.resource, meta.token, titleStart, bytes, bufMutEpoch, *mappingGen,
                                hasActiveSecTok ? &activeSecTok : nullptr,
                                SharedBoundedReadbackMetaCache::kSkipUnaliasedGpuOpt, false, gpuOptimal);
                            outcome.checkBufMutEpoch = true;
                            outcome.TrackSectionEpochToken(&activeSecTok, hasActiveSecTok);
                        } else {
                            outcome.allHandledCleanly = false;
                        }
                        if (gpuOptimal) g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
                        continue;
                    }
                }
                D3D12_HEAP_PROPERTIES heap{};
                if (IsNativeResourceInPlaceTagged(writer.resource) ||
                    FAILED(GetBufferBackingHeapProperties(*writer.resource, &heap, nullptr)) ||
                    (heap.Type != D3D12_HEAP_TYPE_DEFAULT && heap.Type != D3D12_HEAP_TYPE_CUSTOM)) {
                    sharedMetaCache.Store(
                        writer.resource, meta.token, titleStart, bytes, bufMutEpoch, *mappingGen,
                        hasActiveSecTok ? &activeSecTok : nullptr,
                        SharedBoundedReadbackMetaCache::kSkipInvalidHeap, false, false);
                    outcome.checkBufMutEpoch = true;
                    continue;
                }
                confirmedCommittedWritable = probe.confirmedCommittedWritable;
                sharedMetaCache.Store(
                    writer.resource, meta.token, titleStart, bytes, bufMutEpoch, *mappingGen,
                    hasActiveSecTok ? &activeSecTok : nullptr,
                    SharedBoundedReadbackMetaCache::kNeedsReadback, confirmedCommittedWritable, false);
            } else if (bytes > kMaxCoherentReadbackBytes) {
                g_selectiveUavProf.budgetSkip.fetch_add(1ull, std::memory_order_relaxed);
                outcome.checkBufMutEpoch = true;
                outcome.checkRbCount = true;
                outcome.exactRbCount = true;
                continue;
            } else if (!budget.Fits(bytes)) {
                g_selectiveUavProf.budgetSkip.fetch_add(1ull, std::memory_order_relaxed);
                outcome.allHandledCleanly = false;
                continue;
            }

            ScopedPhaseTimer validateTimer(profile.boundedValidateTicks, &profile.boundedValidateCalls);
            ScopedPhaseTimer valResolveTimer(profile.boundedValResolveTicks);
            ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
            if (!registry.ResolveBufferRegistration(meta.token, resolved) ||
                resolved.native.Get() != writer.resource || resolved.baseAddress != meta.baseAddress ||
                resolved.nativeBaseOffset != meta.nativeBaseOffset ||
                resolved.scarlettDesc.Width < titleOffset + bytes ||
                resolved.backingBytes < titleOffset + bytes) {
                outcome.allHandledCleanly = false;
                continue;
            }
            auto* proxy = pc_compat::ScarlettResource::TryFromResource(resolved.proxy.Get());
            if (!proxy || proxy->TitleAddress() != resolved.baseAddress ||
                !proxy->ActiveCpuAddress() || proxy->ActiveCpuBytes() < titleOffset + bytes) {
                outcome.allHandledCleanly = false;
                continue;
            }

            mapped_identity::PhysicalLayoutLease physicalLayout;
            if (HasWritableBufferBackingLayouts()) {
                bool hasBackingLayout = false;
                physicalLayout = GetWritableBufferRegistrationLayout(resolved, &hasBackingLayout);
                // A late join carries its own window lease on the same backing.
                if (hasBackingLayout && (!physicalLayout ||
                    reinterpret_cast<UINT64>(proxy->ActiveCpuAddress()) != resolved.baseAddress)) {
                    outcome.allHandledCleanly = false;
                    continue;
                }
            }
            valResolveTimer.Stop();

            void* const cpuBacking = proxy->ActiveCpuAddress();
            pc_compat::PlacedBufferReadback rb{};
            const bool templateKeyMatches =
                cachedMeta.hasTemplate &&
                cachedMeta.templateBacking == cpuBacking &&
                cachedMeta.templateOffset == titleOffset &&
                cachedMeta.templateBytes == bytes;
            // Non-XMem MEM_PRIVATE pages can be decommitted via VirtualFree(MEM_DECOMMIT)
            // without advancing XMem mappingGen, so always revalidate isAllPrivateMem
            // templates instead of blindly trusting a matching templateMappingGen.
            bool reusedTemplate =
                templateKeyMatches &&
                !cachedMeta.isAllPrivateMem &&
                cachedMeta.templateMappingGen == *mappingGen;
            if (reusedTemplate) {
                rb = std::move(cachedMeta.templateRb);
            } else if (templateKeyMatches && (cachedMeta.hasSectionEpoch || cachedMeta.isAllPrivateMem)) {
                ScopedPhaseTimer valCapTimer(profile.boundedValCapTplTicks);
                pc_compat::PlacedBufferReadback candidate = std::move(cachedMeta.templateRb);
                if (candidate.RevalidateTemplateForCurrentGeneration(*mappingGen)) {
                    rb = std::move(candidate);
                    sharedMetaCache.StoreTemplate(
                        writer.resource, meta.token, titleStart, bytes, bufMutEpoch, *mappingGen,
                        hasActiveSecTok ? &activeSecTok : nullptr, confirmedCommittedWritable,
                        cpuBacking, titleOffset, rb);
                    reusedTemplate = true;
                } else if (cachedMeta.isAllPrivateMem) {
                    confirmedCommittedWritable = false;
                }
            }
            if (reusedTemplate) {
                rb.source = resolved.native;
                rb.destination = resolved.native;
                rb.titleBuffer = resolved.proxy;
                rb.deferAfterCopyToSubmit = true;
                rb.notifyUmaDirtyOnPublish = true;
                rb.selectiveRegistrationToken = meta.token;
                rb.selectiveNativeOffset = sourceOffset;
                if (physicalLayout) {
                    ScopedPhaseTimer valCapTimer(profile.boundedValCapTplTicks);
                    bool mappingGenAdvanced = false;
                    HRESULT probeHr = S_OK;
                    if (!TryCaptureSelectivePhysicalLayoutWithRetry(
                            rb, physicalLayout, *mappingGen, &mappingGenAdvanced, &probeHr)) {
                        if (mappingGenAdvanced) {
                            // Mapping generation advanced mid-batch: recapture fresh instead of dropping.
                            reusedTemplate = false;
                            confirmedCommittedWritable = false;
                            rb = {};
                        } else {
                            g_selectiveUavProf.capFail.fetch_add(1ull, std::memory_order_relaxed);
                            g_selectiveUavProf.capFailBndLayTpl.fetch_add(1ull, std::memory_order_relaxed);
                            const char* subName =
                                (probeHr == HRESULT_FROM_WIN32(ERROR_BUSY)) ? "bnd_lay_tpl_busy" :
                                (probeHr == HRESULT_FROM_WIN32(ERROR_RETRY)) ? "bnd_lay_tpl_retry" :
                                "bnd_lay_tpl";
                            RecordUavCapFailSample(
                                subName, titleStart, bytes, shaderHashPrefix,
                                *mappingGen, static_cast<UINT64>(static_cast<UINT32>(probeHr)));
                            outcome.allHandledCleanly = false;
                            continue;
                        }
                    }
                }
                if (reusedTemplate) {
                    resolved.native.Reset();
                    resolved.proxy.Reset();
                    g_selectiveUavProf.tplHit.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
            if (!reusedTemplate) {
                rb.source = resolved.native;
                rb.destination = std::move(resolved.native);
                rb.titleBuffer = std::move(resolved.proxy);
                rb.titleBacking = cpuBacking;
                rb.destinationOffset = titleOffset;
                rb.rowBytes = rb.titlePitch = static_cast<UINT>(bytes);
                rb.hostFootprint = {0ull, {DXGI_FORMAT_UNKNOWN, rb.rowBytes, 1u, 1u, rb.rowBytes}};
                rb.deferAfterCopyToSubmit = true;
                rb.notifyUmaDirtyOnPublish = true;
                rb.selectiveRegistrationToken = meta.token;
                rb.selectiveNativeOffset = sourceOffset;
                if (!confirmedCommittedWritable) {
                    ScopedPhaseTimer valAccTimer(profile.boundedValAccTicks);
                    if (!IsScarlettUmaRangeAccessibleCached(
                            reinterpret_cast<UINT_PTR>(rb.titleBacking), titleOffset, bytes,
                            *mappingGen, hasActiveSecTok ? &activeSecTok : nullptr)) {
                        g_selectiveUavProf.accFail.fetch_add(1ull, std::memory_order_relaxed);
                        outcome.allHandledCleanly = false;
                        continue;
                    }
                }
                ScopedPhaseTimer valCapTimer(profile.boundedValCapMissTicks);
                UINT64 capturedGen = *mappingGen;
                bool capturedOk = false;
                bool lastCapOk = false;
                bool lastStableUnchanged = false;
                UINT64 lastPreGen = 0ull;
                UINT64 lastPostGen = 0ull;
                constexpr uint32_t kMaxTransientCapRetries = 8u;
                for (uint32_t attempt = 0u; attempt < kMaxTransientCapRetries; ++attempt) {
                    const auto preOpt = TryWaitStableAliasMappingGeneration();
                    const bool capOk = preOpt.has_value() && rb.CaptureMappingGeneration();
                    const auto postGen = TryWaitStableAliasMappingGeneration();
                    lastCapOk = capOk;
                    lastPreGen = preOpt.value_or(0ull);
                    lastPostGen = postGen.value_or(0ull);
                    lastStableUnchanged = preOpt.has_value() && postGen.has_value() && postGen == preOpt;
                    if (capOk && lastStableUnchanged &&
                        rb.MatchesSelectiveRecording(writer.resource, meta.token, *preOpt)) {
                        capturedGen = *preOpt;
                        capturedOk = true;
                        break;
                    }
                    // Unchanged stable generation means permanent failure: never spin.
                    if (lastStableUnchanged) {
                        break;
                    }
                    if (attempt + 1u < kMaxTransientCapRetries) {
                        if (attempt < 2u) {
                            _mm_pause();
                        } else {
                            ::SwitchToThread();
                        }
                    }
                }
                if (!capturedOk) {
                    g_selectiveUavProf.capFail.fetch_add(1ull, std::memory_order_relaxed);
                    const char* subName = "bnd_race";
                    if (lastStableUnchanged) {
                        if (lastCapOk) {
                            g_selectiveUavProf.capFailBndMatch.fetch_add(1ull, std::memory_order_relaxed);
                            subName = "bnd_match";
                        } else {
                            g_selectiveUavProf.capFailBndStable.fetch_add(1ull, std::memory_order_relaxed);
                            VerifiedWritablePageCache::Instance().InvalidateRange(titleStart, bytes);
                            subName = "bnd_stable";
                        }
                    } else {
                        g_selectiveUavProf.capFailBndRace.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    RecordUavCapFailSample(
                        subName, titleStart, bytes, shaderHashPrefix, lastPreGen, lastPostGen);
                    outcome.allHandledCleanly = false;
                    continue;
                }
                // Cache template BEFORE attaching physicalLayout so the global cache holds
                // zero layout leases while still serving projected buffers on hit.
                sharedMetaCache.StoreTemplate(
                    writer.resource, meta.token, titleStart, bytes, bufMutEpoch, capturedGen,
                    (hasActiveSecTok && capturedGen == *mappingGen) ? &activeSecTok : nullptr,
                    confirmedCommittedWritable,
                    cpuBacking, titleOffset, rb);
                if (physicalLayout) {
                    bool layoutOk = false;
                    HRESULT lastProbeHr = S_OK;
                    for (uint32_t layTry = 0u; layTry < 4u; ++layTry) {
                        bool mappingGenAdvanced = false;
                        if (TryCaptureSelectivePhysicalLayoutWithRetry(
                                rb, physicalLayout, capturedGen, &mappingGenAdvanced, &lastProbeHr)) {
                            layoutOk = true;
                            break;
                        }
                        if (!mappingGenAdvanced || layTry + 1u >= 4u) {
                            break;
                        }
                        const auto retryGen = TryWaitStableAliasMappingGeneration(12ull);
                        if (retryGen && *retryGen != capturedGen &&
                            rb.CaptureMappingGeneration() &&
                            TryWaitStableAliasMappingGeneration(12ull) == retryGen &&
                            rb.MatchesSelectiveRecording(writer.resource, meta.token, *retryGen)) {
                            capturedGen = *retryGen;
                            continue;
                        }
                        break;
                    }
                    if (!layoutOk) {
                        g_selectiveUavProf.capFail.fetch_add(1ull, std::memory_order_relaxed);
                        g_selectiveUavProf.capFailBndLayNew.fetch_add(1ull, std::memory_order_relaxed);
                        const char* subName =
                            (lastProbeHr == HRESULT_FROM_WIN32(ERROR_BUSY)) ? "bnd_lay_new_busy" :
                            (lastProbeHr == HRESULT_FROM_WIN32(ERROR_RETRY)) ? "bnd_lay_new_retry" :
                            "bnd_lay_new";
                        RecordUavCapFailSample(
                            subName, titleStart, bytes, shaderHashPrefix,
                            capturedGen, static_cast<UINT64>(static_cast<UINT32>(lastProbeHr)));
                        outcome.allHandledCleanly = false;
                        continue;
                    }
                }
            }
            validateTimer.Stop();
            ScopedPhaseTimer stageRecordTimer(profile.boundedStageRecordTicks, &profile.boundedStageRecordCalls);
            if (!side) {
                side = GetOrCreateSideState(&list);
                if (!side) return;
            }
            if (!device && SUCCEEDED(list.desktop->GetDevice(IID_PPV_ARGS(holdDevice.GetAddressOf())))) {
                device = holdDevice.Get();
            }
            UINT64 stagingOffset = 0ull;
            if (!device || !SmallReadbackStagingPool::Instance().AcquireSlice(
                    device, 2ull * bytes, rb.readback, stagingOffset) || !rb.readback) {
                outcome.allHandledCleanly = false;
                continue;
            }
            rb.hostFootprint.Offset = stagingOffset + bytes;
            rb.compareBeforeOffset = stagingOffset;
            RecordSelectiveUavReadback(list, *side, std::move(rb));
            budget.Record(bytes);
            outcome.checkRbCount = true;
            outcome.checkBufMutEpoch = true;
            outcome.TrackSectionEpochToken(&activeSecTok, hasActiveSecTok);
        }
    };

    for (const auto& writer : writers) {
        if (!budget.Fits(0ull)) break;
        if (!writer.resource || writer.end == UINT64_MAX || writer.begin >= writer.end) continue;
        const size_t curRbCount = side ? side->placedBufferReadbacks.size() : 0u;
        if (tls->boundedListSeenCache.Contains(
                &list, writer.resource, writer.begin, writer.end,
                recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, *mappingGen, curRbCount)) {
            continue;
        }
        if (pc_compat::ScarlettResource::IsResourceOrProxyAliasPoolGpuOwned(writer.resource)) {
            g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
            continue;
        }
        ScopedPhaseTimer metadataTimer(profile.boundedMetadataTicks, &profile.boundedMetadataCalls);
        ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (!registry.TryPeekByNativeMetadata(writer.resource, meta)) {
            tls->boundedListSeenCache.Insert(BoundedReadbackListSeenCache::Entry{
                &list, writer.resource, writer.begin, writer.end, recGen, prefixCount,
                bufMutEpoch, sideDestroyEpoch, *mappingGen, 0u, {}, false, true, false, false});
            continue;
        }
        BindingOutcome outcome{};
        if (!meta.hasOtherNativeBindings) {
            metadataTimer.Stop();
            recordBinding(writer, meta, outcome);
        } else if (SUCCEEDED(registry.CollectBufferMetadataByNative(writer.resource, bindings))) {
            metadataTimer.Stop();
            for (const auto& binding : bindings) recordBinding(writer, binding, outcome);
        } else {
            outcome.allHandledCleanly = false;
        }
        if (outcome.allHandledCleanly && budget.Fits(0ull)) {
            const size_t finalRbCount = side ? side->placedBufferReadbacks.size() : 0u;
            tls->boundedListSeenCache.Insert(BoundedReadbackListSeenCache::Entry{
                &list, writer.resource, writer.begin, writer.end, recGen, prefixCount,
                bufMutEpoch, sideDestroyEpoch, *mappingGen, finalRbCount,
                outcome.sectionEpoch, outcome.hasSectionEpoch,
                outcome.checkBufMutEpoch, outcome.checkXmemMapGen, outcome.checkRbCount,
                outcome.exactRbCount});
        }
    }
}

} // namespace

void PrepareSelectiveComputeUavReadbacks(
    ScarlettCommandList* list, std::span<const ComputeBufferAliasWriter> writers,
    std::span<ID3D12Resource* const> uavResources,
    UINT64 shaderHashPrefix) noexcept
try
{
    if (!list || list->closed || !list->desktop || !list->resourceRegistry ||
        GetCachedListType(list) == D3D12_COMMAND_LIST_TYPE_BUNDLE) return;
    ScopedPhaseTimer prepTimer(g_selectiveUavProf.prepTicks);
    PrepareBoundedComputeUavReadbacks(*list, writers, shaderHashPrefix);
    PrepareUnboundedComputeUavReadbacks(list, writers, uavResources, shaderHashPrefix);
}
catch (...) {}

namespace {

UINT64 BufferAliasSourceWidth(const pc_compat::ScarlettResourceAddressRegistry::SpanMetadata& meta) noexcept
{
    if (meta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || meta.baseAddress < 0x10000ull ||
        (meta.desc.Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) != 0u) {
        return 0ull;
    }
    return BufferAliasBackingWidth(meta.backingBytes, meta.nativeBaseOffset, meta.desc.Width);
}

HRESULT GetBufferAliasTitleStart(const ScarlettResourceAddressRegistry::SpanMetadata& binding,
                                 AliasWriteWindow nativeWindow, UINT64& titleStart) noexcept
{
    // Writer bounds refer to the native resource, while XMem is queried in guest VA space.
    if (nativeWindow.end - binding.nativeBaseOffset > UINT64_MAX - binding.baseAddress) return E_INVALIDARG;
    titleStart = binding.baseAddress + (nativeWindow.begin - binding.nativeBaseOffset);
    return S_OK;
}

bool OverlapsComputeAliasWriter(const ComputeBufferAliasWriter& writer, UINT64 begin, UINT64 end) noexcept
{
    if (writer.begin >= writer.end) return false;
    if (writer.begin < end && begin < writer.end) return true;
    const auto tiles = GetWritableBufferTileLayout(*writer.resource);
    return tiles && tiles->OverlapsStorage(begin, end, writer.begin, writer.end);
}

struct ComputeAliasSnapshot {
    struct WriterBindings {
        size_t begin = 0u;
        size_t size = 0u;
        AliasWriteWindow window{};
        bool hasOtherBindings = false;
    };
    const BufferAliasReadView& registry;
    std::vector<WriterBindings> writerBindings;
    std::vector<ScarlettResourceAddressRegistry::SpanMetadata> bindings;
    std::vector<XMemCompatPhysicalAliasSlice> slices;
    std::vector<XMemCompatPhysicalAliasSpan> spans;

    HRESULT Capture(std::span<const ComputeBufferAliasWriter> writers)
    {
        if (writers.size() > UINT32_MAX) return E_OUTOFMEMORY;
        writerBindings.resize(writers.size());
        std::vector<XMemCompatPhysicalAliasQuery> queries;
        std::vector<ScarlettResourceAddressRegistry::SpanMetadata> sourceBindings;
        for (size_t i = 0u; i < writers.size(); ++i) {
            const auto* source = writers[i].resource;
            const auto previous = writers.first(i);
            if (!source || std::any_of(previous.begin(), previous.end(),
                    [source](const auto& prior) { return prior.resource == source; })) continue;
            const HRESULT hr = registry.CollectBufferMetadataByNative(source, sourceBindings);
            if (FAILED(hr)) return hr;
            auto& range = writerBindings[i];
            range.begin = bindings.size();
            range.window = GetAliasWriteWindow(writers.subspan(i), source);
            // A binding clipped out of the source window can still be a peer.
            range.hasOtherBindings = sourceBindings.size() > 1u;
            for (const auto& meta : sourceBindings) {
                const UINT64 bytes = BufferAliasSourceWidth(meta);
                const auto queryWindow = range.window.ClipTo(meta.nativeBaseOffset, bytes);
                if (queryWindow.Empty()) continue;
                UINT64 titleStart = 0ull;
                const HRESULT rangeHr = GetBufferAliasTitleStart(meta, queryWindow, titleStart);
                if (FAILED(rangeHr)) return rangeHr;
                if (queries.size() == UINT32_MAX) return E_OUTOFMEMORY;
                bindings.push_back(meta);
                queries.push_back({titleStart,
                    static_cast<SIZE_T>(queryWindow.end - queryWindow.begin)});
                ++range.size;
            }
        }
        slices.resize(queries.size());
        if (queries.empty()) return S_OK;

        // Fast path: reuse strictly section/peer-epoch-validated 4 MiB chunks from
        // XMemNoPhysicalAliasChunkCache and batch-query ONLY uncached chunks, with a
        // strict post-batch linearization check across all cached epochs. Never mix in
        // global-xmemMapGen chunks here (we enter ComputeAliasSnapshot specifically when
        // xmemMapGen is actively churning, so mixing non-section chunks causes a wasted
        // second full batch query).
        auto& chunkCache = XMemNoPhysicalAliasChunkCache::Instance();
        struct UncachedSubQuery {
            size_t parentQueryIdx = 0u;
            UINT64 parentRelOffset = 0ull;
            UINT64 runBegin = 0ull;
            UINT64 runEnd = 0ull;
            UINT64 bindingBase = 0ull;
            UINT64 bindEnd = 0ull;
        };
        std::vector<XMemCompatPhysicalAliasQuery> uncachedQueries;
        std::vector<UncachedSubQuery> uncachedMeta;
        std::vector<std::vector<XMemCompatPhysicalAliasSpan>> cachedSpansPerQuery(queries.size());
        std::vector<CmdXMemSectionEpochToken> usedEpochs;
        std::vector<CmdXMemPeerPoolGuard> usedPeerGuards;
        bool peerGuardConflict = false;
        auto trackUsedEpoch = [&](const CmdXMemSectionEpochToken& tok) {
            for (const auto& existing : usedEpochs) {
                if (existing.sectionSlotId == tok.sectionSlotId &&
                    existing.firstChunk == tok.firstChunk &&
                    existing.chunkCount == tok.chunkCount &&
                    existing.expectedEpochSum == tok.expectedEpochSum) {
                    return;
                }
            }
            usedEpochs.push_back(tok);
        };
        auto trackUsedPeerGuard = [&](const CmdXMemPeerPoolGuard& guard) {
            for (const auto& existing : usedPeerGuards) {
                if (existing.address == guard.address) {
                    if (existing.peerGen != guard.peerGen) {
                        peerGuardConflict = true;
                    }
                    return;
                }
            }
            usedPeerGuards.push_back(guard);
        };

        bool anyChunkCached = false;
        for (size_t qIdx = 0u; qIdx < queries.size(); ++qIdx) {
            const UINT64 qStart = queries[qIdx].startTitleVa;
            const UINT64 qBytes = static_cast<UINT64>(queries[qIdx].totalBytes);
            const UINT64 qEnd = qStart + qBytes;
            const auto& meta = bindings[qIdx];
            const UINT64 bindingWidth = BufferAliasSourceWidth(meta);
            UINT64 firstAligned = 0ull, lastAligned = 0ull, bindEnd = 0ull;
            size_t chunkCount = 0u;
            if (!XMemNoPhysicalAliasChunkCache::ComputeChunkBounds(
                    qStart, qBytes, meta.baseAddress, bindingWidth,
                    firstAligned, lastAligned, bindEnd, chunkCount)) {
                uncachedQueries.push_back(queries[qIdx]);
                uncachedMeta.push_back({qIdx, 0ull, qStart, qEnd, meta.baseAddress, meta.baseAddress + bindingWidth});
                continue;
            }
            UINT64 runBegin = 0ull;
            UINT64 runEnd = 0ull;
            const auto flushUncached = [&]() {
                if (runEnd <= runBegin) return;
                const UINT64 subBegin = (std::max)(runBegin, qStart);
                const UINT64 subEnd = (std::min)(runEnd, qEnd);
                const UINT64 savedRunBegin = runBegin;
                const UINT64 savedRunEnd = runEnd;
                runBegin = runEnd = 0ull;
                if (subEnd <= subBegin) return;
                uncachedQueries.push_back({subBegin, static_cast<SIZE_T>(subEnd - subBegin)});
                uncachedMeta.push_back({qIdx, subBegin - qStart, savedRunBegin, savedRunEnd, meta.baseAddress, bindEnd});
            };
            for (UINT64 a = firstAligned; ; a += XMemNoPhysicalAliasChunkCache::kChunkBytes) {
                const UINT64 cBegin = (std::max)(a, meta.baseAddress);
                const UINT64 cEnd = (std::min)(a + XMemNoPhysicalAliasChunkCache::kChunkBytes, bindEnd);
                UINT64 spanOrigin = cBegin;
                auto cHit = chunkCache.LookupChunk(cBegin, cEnd, 0ull, 0ull, nullptr);
                if (!cHit.allXmemCached && (cBegin != a || cEnd != a + XMemNoPhysicalAliasChunkCache::kChunkBytes) &&
                    a >= 0x10000ull && a <= UINT64_MAX - XMemNoPhysicalAliasChunkCache::kChunkBytes) {
                    auto alignedHit = chunkCache.LookupChunk(
                        a, a + XMemNoPhysicalAliasChunkCache::kChunkBytes, 0ull, 0ull, nullptr);
                    if (alignedHit.allXmemCached && alignedHit.usedSectionEpoch) {
                        cHit = std::move(alignedHit);
                        spanOrigin = a;
                    }
                }
                if (cHit.allXmemCached && cHit.usedSectionEpoch) {
                    flushUncached();
                    anyChunkCached = true;
                    for (uint8_t ti = 0u; ti < cHit.sectionEpochs.count; ++ti) {
                        trackUsedEpoch(cHit.sectionEpochs.tokens[ti]);
                    }
                    for (uint8_t pi = 0u; pi < cHit.sectionEpochs.peerGuardCount; ++pi) {
                        trackUsedPeerGuard(cHit.sectionEpochs.peerGuards[pi]);
                    }
                    if (cHit.hasCachedAliases && cHit.aliasSpans) {
                        if (!XMemNoPhysicalAliasChunkCache::AppendClippedChunkSpans(
                                spanOrigin, *cHit.aliasSpans, qStart, qEnd, cachedSpansPerQuery[qIdx])) {
                            return E_OUTOFMEMORY;
                        }
                    }
                } else {
                    if (runEnd == 0ull) runBegin = cBegin;
                    runEnd = cEnd;
                }
                if (a == lastAligned) break;
            }
            flushUncached();
        }

        const bool profEnabled = IsPhaseProfileEnabledFast();
        const auto runBatchQuery = [&](
            const std::vector<XMemCompatPhysicalAliasQuery>& batchQueries,
            std::vector<XMemCompatPhysicalAliasSpan>& outSpans,
            std::vector<XMemCompatPhysicalAliasSlice>& outSlices,
            UINT64& outGeneration) -> HRESULT {
            outGeneration = 0ull;
            outSlices.resize(batchQueries.size());
            if (batchQueries.empty()) {
                outSpans.clear();
                return S_OK;
            }
            const AliasPropagationTimer timer(g_selectiveUavProf.aliasPlanQueryTicks);
            const AliasPropagationTimer snTimer(g_selectiveUavProf.aliasQuerySnTicks);
            if (profEnabled) {
                g_selectiveUavProf.aliasQuerySnCalls.fetch_add(1ull, std::memory_order_relaxed);
                for (const auto& bq : batchQueries) {
                    RecordAliasMaxQueryBytes(static_cast<UINT64>(bq.totalBytes));
                }
            }
            using BatchQueryFn = decltype(&XMemCompatQueryPhysicalAliasesBatch);
            static std::atomic<BatchQueryFn> s_cachedBatchQuery{nullptr};
            static std::atomic<HMODULE> s_checkedMod{nullptr};
            auto query = s_cachedBatchQuery.load(std::memory_order_acquire);
            if (!query) {
                const HMODULE module = GetModuleHandleW(L"xmem.dll");
                if (!module) {
                    outSpans.clear();
                    std::fill(outSlices.begin(), outSlices.end(), XMemCompatPhysicalAliasSlice{});
                    return S_OK;
                }
                if (module != s_checkedMod.load(std::memory_order_acquire)) {
                    query = reinterpret_cast<BatchQueryFn>(
                        GetProcAddress(module, "XMemCompatQueryPhysicalAliasesBatch"));
                    if (query) {
                        s_cachedBatchQuery.store(query, std::memory_order_release);
                    }
                    s_checkedMod.store(module, std::memory_order_release);
                } else {
                    query = s_cachedBatchQuery.load(std::memory_order_acquire);
                }
                if (!query) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
            }
            UINT32 required = 0u;
            UINT64 generation = 0ull;
            for (unsigned attempt = 0u; attempt < 3u; ++attempt) {
                if (query(batchQueries.data(), static_cast<UINT32>(batchQueries.size()), outSpans.data(),
                        static_cast<UINT32>(outSpans.size()), outSlices.data(), &required, &generation)) {
                    if (generation == 0ull || required > outSpans.size()) return E_UNEXPECTED;
                    outSpans.resize(required);
                    for (size_t i = 0u; i < outSlices.size(); ++i) {
                        const auto slice = outSlices[i];
                        if (slice.firstSpan > required || slice.spanCount > required - slice.firstSpan) {
                            return E_UNEXPECTED;
                        }
                        const UINT64 bytes = batchQueries[i].totalBytes;
                        for (const auto& span : std::span{outSpans}.subspan(slice.firstSpan, slice.spanCount)) {
                            if (span.sourceOffset >= bytes || span.bytes == 0ull ||
                                span.bytes > bytes - span.sourceOffset || span.aliasVa < 0x10000ull ||
                                span.bytes > UINT64_MAX - span.aliasVa) return E_UNEXPECTED;
                        }
                    }
                    outGeneration = generation;
                    return S_OK;
                }
                if (generation == 0ull || required <= outSpans.size()) return E_FAIL;
                outSpans.resize(required);
            }
            return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        };

        if (anyChunkCached) {
            std::vector<XMemCompatPhysicalAliasSpan> subSpans;
            std::vector<XMemCompatPhysicalAliasSlice> subSlices;
            UINT64 subGen = 0ull;
            const HRESULT subHr = runBatchQuery(uncachedQueries, subSpans, subSlices, subGen);
            if (FAILED(subHr)) return subHr;
            // Strict linearization check: every cached section epoch and peer-pool guard must
            // still be unchanged at the end of the uncached batch capture.
            bool allCachedStillValid = !peerGuardConflict;
            for (const auto& tok : usedEpochs) {
                if (!allCachedStillValid) break;
                if (!IsCmdXMemSectionUnchanged(tok)) {
                    allCachedStillValid = false;
                    break;
                }
            }
            for (const auto& pg : usedPeerGuards) {
                if (!allCachedStillValid) break;
                const UINT64 curPeerGen =
                    pc_compat::mapped_identity::LogicalPoolPeerGeneration(pg.address);
                if (curPeerGen == 0ull || curPeerGen != pg.peerGen) {
                    allCachedStillValid = false;
                    break;
                }
            }
            if (allCachedStillValid) {
                for (size_t u = 0u; u < uncachedQueries.size(); ++u) {
                    const auto& um = uncachedMeta[u];
                    const auto sl = subSlices[u];
                    const auto uSpans = std::span{subSpans}.subspan(sl.firstSpan, sl.spanCount);
                    auto& dstVec = cachedSpansPerQuery[um.parentQueryIdx];
                    for (const auto& s : uSpans) {
                        XMemCompatPhysicalAliasSpan adj = s;
                        adj.sourceOffset += um.parentRelOffset;
                        dstVec.push_back(adj);
                    }
                    if (subGen != 0ull && TryGetStableAliasMappingGeneration() == subGen) {
                        const UINT64 subBegin = uncachedQueries[u].startTitleVa;
                        const UINT64 subEnd = subBegin + static_cast<UINT64>(uncachedQueries[u].totalBytes);
                        for (UINT64 a = um.runBegin & ~(XMemNoPhysicalAliasChunkCache::kChunkBytes - 1ull);
                             a < um.runEnd; a += XMemNoPhysicalAliasChunkCache::kChunkBytes) {
                            const UINT64 cBegin = (std::max)(a, um.bindingBase);
                            const UINT64 cEnd = (std::min)(a + XMemNoPhysicalAliasChunkCache::kChunkBytes, um.bindEnd);
                            if (cBegin < subBegin || cEnd > subEnd) continue;
                            XMemNoPhysicalAliasChunkCache::SpanList localSpans;
                            const bool extracted = XMemNoPhysicalAliasChunkCache::ExtractChunkLocalSpans(
                                cBegin, cEnd, subBegin, uSpans, localSpans);
                            CmdXMemSectionEpochSet secSet{};
                            const bool hasSec = QueryCmdXMemSectionEpochSet(cBegin, cEnd - cBegin, secSet);
                            if (TryGetStableAliasMappingGeneration() != subGen) break;
                            if (!extracted) {
                                chunkCache.StoreChunkHasAlias(cBegin, cEnd, subGen, hasSec ? &secSet : nullptr);
                            } else if (localSpans.empty()) {
                                bool secValid = hasSec;
                                if (!secValid) {
                                    CmdXMemSectionEpochSet peerSet{};
                                    if (XMemNoPhysicalAliasChunkCache::TryCertifyAliasRange(
                                            cBegin, cEnd, {}, nullptr, true, peerSet)) {
                                        secSet = peerSet;
                                        secValid = true;
                                    }
                                }
                                if (TryGetStableAliasMappingGeneration() == subGen) {
                                    chunkCache.StoreChunk(cBegin, cEnd, subGen, secValid ? &secSet : nullptr, 0ull, nullptr, false);
                                }
                            } else {
                                CmdXMemSectionEpochSet combinedSet{};
                                const bool secAll = XMemNoPhysicalAliasChunkCache::TryCertifyAliasRange(
                                    cBegin, cEnd, localSpans, hasSec ? &secSet : nullptr, true, combinedSet);
                                if (TryGetStableAliasMappingGeneration() == subGen) {
                                    chunkCache.StoreChunkWithAliases(
                                        cBegin, cEnd, subGen, secAll ? &combinedSet : nullptr,
                                        0ull, nullptr, false, std::move(localSpans));
                                }
                            }
                        }
                    }
                }
                spans.clear();
                for (size_t qIdx = 0u; qIdx < queries.size(); ++qIdx) {
                    const size_t first = spans.size();
                    const auto& qSpans = cachedSpansPerQuery[qIdx];
                    if (qSpans.size() > UINT32_MAX - first) return E_OUTOFMEMORY;
                    spans.insert(spans.end(), qSpans.begin(), qSpans.end());
                    slices[qIdx] = {static_cast<UINT32>(first), static_cast<UINT32>(qSpans.size())};
                }
                return S_OK;
            }
        }

        // Full atomic fallback when no chunk was cached or a cached epoch changed mid-capture.
        UINT64 fullGen = 0ull;
        const HRESULT fullHr = runBatchQuery(queries, spans, slices, fullGen);
        if (SUCCEEDED(fullHr) && fullGen != 0ull && TryGetStableAliasMappingGeneration() == fullGen) {
            for (size_t qIdx = 0u; qIdx < queries.size(); ++qIdx) {
                const UINT64 qStart = queries[qIdx].startTitleVa;
                const UINT64 qBytes = static_cast<UINT64>(queries[qIdx].totalBytes);
                const UINT64 qEnd = qStart + qBytes;
                const auto& meta = bindings[qIdx];
                const UINT64 bindingWidth = BufferAliasSourceWidth(meta);
                UINT64 firstAligned = 0ull, lastAligned = 0ull, bindEnd = 0ull;
                size_t chunkCount = 0u;
                if (!XMemNoPhysicalAliasChunkCache::ComputeChunkBounds(
                        qStart, qBytes, meta.baseAddress, bindingWidth,
                        firstAligned, lastAligned, bindEnd, chunkCount)) {
                    continue;
                }
                const auto sl = slices[qIdx];
                const auto qSpans = std::span{spans}.subspan(sl.firstSpan, sl.spanCount);
                for (UINT64 a = firstAligned; ; a += XMemNoPhysicalAliasChunkCache::kChunkBytes) {
                    const UINT64 cBegin = (std::max)(a, meta.baseAddress);
                    const UINT64 cEnd = (std::min)(a + XMemNoPhysicalAliasChunkCache::kChunkBytes, bindEnd);
                    if (cBegin >= qStart && cEnd <= qEnd) {
                        XMemNoPhysicalAliasChunkCache::SpanList localSpans;
                        const bool extracted = XMemNoPhysicalAliasChunkCache::ExtractChunkLocalSpans(
                            cBegin, cEnd, qStart, qSpans, localSpans);
                        CmdXMemSectionEpochSet secSet{};
                        const bool hasSec = QueryCmdXMemSectionEpochSet(cBegin, cEnd - cBegin, secSet);
                        if (TryGetStableAliasMappingGeneration() != fullGen) break;
                        if (!extracted) {
                            chunkCache.StoreChunkHasAlias(cBegin, cEnd, fullGen, hasSec ? &secSet : nullptr);
                        } else if (localSpans.empty()) {
                            bool secValid = hasSec;
                            if (!secValid) {
                                CmdXMemSectionEpochSet peerSet{};
                                if (XMemNoPhysicalAliasChunkCache::TryCertifyAliasRange(
                                        cBegin, cEnd, {}, nullptr, true, peerSet)) {
                                    secSet = peerSet;
                                    secValid = true;
                                }
                            }
                            if (TryGetStableAliasMappingGeneration() == fullGen) {
                                chunkCache.StoreChunk(cBegin, cEnd, fullGen, secValid ? &secSet : nullptr, 0ull, nullptr, false);
                            }
                        } else {
                            CmdXMemSectionEpochSet combinedSet{};
                            const bool secAll = XMemNoPhysicalAliasChunkCache::TryCertifyAliasRange(
                                cBegin, cEnd, localSpans, hasSec ? &secSet : nullptr, true, combinedSet);
                            if (TryGetStableAliasMappingGeneration() == fullGen) {
                                chunkCache.StoreChunkWithAliases(
                                    cBegin, cEnd, fullGen, secAll ? &combinedSet : nullptr,
                                    0ull, nullptr, false, std::move(localSpans));
                            }
                        }
                    }
                    if (a == lastAligned) break;
                }
                if (TryGetStableAliasMappingGeneration() != fullGen) break;
            }
        }
        return fullHr;
    }

    std::span<const ScarlettResourceAddressRegistry::SpanMetadata> BindingsForWriter(size_t index) const noexcept
    {
        const auto range = writerBindings[index];
        return std::span{bindings}.subspan(range.begin, range.size);
    }

    std::span<const XMemCompatPhysicalAliasSpan> SpansForBinding(
        size_t writerIndex, size_t bindingIndex) const noexcept
    {
        const size_t query = writerBindings[writerIndex].begin + bindingIndex;
        const auto slice = slices[query];
        return std::span{spans}.subspan(slice.firstSpan, slice.spanCount);
    }
};

HRESULT BuildComputeUavAliasPlan(
    ScarlettCommandList* list, CommandListCoreSideState* side, SelectiveUavTlsCaches& tls,
    UINT64 bufMutEpoch, UINT64 curXmemMapGen, std::span<const ComputeBufferAliasWriter> writers,
    std::vector<ComputeBufferAliasCopy>& copies, ComputeBufferAliasFailure& failure,
    const ComputeAliasSnapshot* snapshot = nullptr,
    bool* outUsedGlobalXmemMapGen = nullptr,
    bool* outRanXmemQuery = nullptr)
{
    if (outUsedGlobalXmemMapGen) *outUsedGlobalXmemMapGen = false;
    if (outRanXmemQuery) *outRanXmemQuery = false;
    auto& registry = *list->resourceRegistry;
    auto& sharedAliasCache = BufferAliasMetaCache::Instance();
    const UINT64 recGen = list->recordingGeneration;
    const UINT64 prefixCount = static_cast<UINT64>(list->recordingPrefixes.size());
    const UINT64 sideDestroyEpoch = g_sideStateDestroyEpoch.load(std::memory_order_acquire);
    const auto trackPlanSectionEpochs = [&](const CmdXMemSectionEpochSet& secSet) noexcept {
        if (snapshot || secSet.Empty()) return;
        try {
            tls.usedAliasSectionEpochs.push_back(secSet);
        } catch (...) {
            if (outUsedGlobalXmemMapGen) *outUsedGlobalXmemMapGen = true;
        }
    };

    for (size_t i = 0; i < writers.size(); ++i) {
        const auto& current = writers[i];
        auto* const source = current.resource;
        if (!source) continue;
        // Detect a repeated source and the first conflicting shadow in one pass.
        // A repeated source must still check every earlier writer for conflict.
        bool sourceSeen = false;
        const bool hasRange = current.begin < current.end;
        for (const auto& other : writers.first(i)) {
            if (other.resource != source) continue;
            sourceSeen = true;
            if (hasRange && other.shadow != current.shadow &&
                OverlapsComputeAliasWriter(other, current.begin, current.end)) {
                // Shadow copy-backs can conflict on the same native resource
                // even when the registry reports no alias peers.
                failure = {"shadow-overlap", current, other};
                return DXGI_ERROR_UNSUPPORTED;
            }
        }
        if (sourceSeen) continue;
        const auto window = snapshot ? snapshot->writerBindings[i].window
                                     : GetAliasWriteWindow(writers.subspan(i), source);
        if (window.Empty()) continue;
        g_selectiveUavProf.aliasWritersSeen.fetch_add(1ull, std::memory_order_relaxed);
        bool skipUsedSecEpoch = false;
        CmdXMemSectionEpochSet skipSecEpochs{};
        if (!snapshot && tls.crossAliasSkipCache.Contains(
                list, source, window.begin, window.end, recGen, prefixCount, bufMutEpoch,
                sideDestroyEpoch, curXmemMapGen, &skipUsedSecEpoch, &skipSecEpochs)) {
            if (!skipUsedSecEpoch && outUsedGlobalXmemMapGen) {
                *outUsedGlobalXmemMapGen = true;
            } else if (!skipSecEpochs.Empty()) {
                trackPlanSectionEpochs(skipSecEpochs);
            }
            continue;
        }
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
        const auto noAliasForList = [&](bool checkEpochs, UINT64 winBegin = 0ull, UINT64 winEnd = UINT64_MAX,
                                        const CmdXMemSectionEpochSet* secEpochs = nullptr) noexcept {
            if (!snapshot) {
                tls.crossAliasSkipCache.Insert(
                    list, source, winBegin, winEnd, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch,
                    curXmemMapGen, checkEpochs, secEpochs);
            }
        };
        std::vector<ScarlettResourceAddressRegistry::SpanMetadata> multipleBindings;
        std::span<const ScarlettResourceAddressRegistry::SpanMetadata> sourceBindings;
        if (snapshot) {
            sourceBindings = snapshot->BindingsForWriter(i);
        } else if (registry.TryPeekByNativeMetadata(source, meta)) {
            if (meta.hasOtherNativeBindings) {
                const HRESULT hr = registry.CollectBufferMetadataByNative(source, multipleBindings);
                if (FAILED(hr)) {
                    failure = {"collect-source-bindings", current};
                    return hr;
                }
                std::erase_if(multipleBindings, [](const auto& binding) {
                    return BufferAliasSourceWidth(binding) == 0ull;
                });
                sourceBindings = std::span{multipleBindings};
            } else if (BufferAliasSourceWidth(meta)) {
                sourceBindings = std::span{&meta, 1u};
            }
        }
        if (sourceBindings.empty()) {
            noAliasForList(true);
            continue;
        }

        std::vector<BufferAliasTarget> targets;
        // BufferAliasMetaCache validates bufMutEpoch, so any registration added/removed on
        // multi-binding resources invalidates cached entries cleanly.
        const bool cacheable = !snapshot && meta.token != 0ull;
        const bool coversAllBindings = std::all_of(sourceBindings.begin(), sourceBindings.end(),
            [&](const auto& binding) {
                return window.Covers(binding.nativeBaseOffset, BufferAliasSourceWidth(binding));
            });
        const UINT64 cacheWinBegin = coversAllBindings ? 0ull : window.begin;
        const UINT64 cacheWinEnd = coversAllBindings ? UINT64_MAX : window.end;
        BufferAliasMetaCache::Entry cacheHit{};
        bool cacheUsedSectionEpoch = false;
        const bool hasCacheHit = cacheable && sharedAliasCache.Lookup(
            source, meta.token, cacheWinBegin, cacheWinEnd, bufMutEpoch, curXmemMapGen,
            cacheHit, &cacheUsedSectionEpoch);
        if (hasCacheHit) {
            if (!cacheUsedSectionEpoch && outUsedGlobalXmemMapGen) {
                *outUsedGlobalXmemMapGen = true;
            } else if (cacheUsedSectionEpoch) {
                if (cacheHit.hasSrcSectionEpoch) {
                    trackPlanSectionEpochs(cacheHit.srcSectionEpochs);
                }
                if (cacheHit.status == BufferAliasMetaCache::kHasAlias && cacheHit.hasDstSectionEpoch) {
                    trackPlanSectionEpochs(cacheHit.dstSectionEpochs);
                }
            }
            if (cacheHit.status == BufferAliasMetaCache::kNoAlias) {
                noAliasForList(true, cacheHit.windowBegin, cacheHit.windowEnd,
                    cacheHit.hasSrcSectionEpoch ? &cacheHit.srcSectionEpochs : nullptr);
                continue;
            }
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry dst{};
            if (cacheHit.status == BufferAliasMetaCache::kHasAlias && cacheHit.dstNativeRaw &&
                registry.ResolveByNative(cacheHit.dstNativeRaw, dst) && dst.native.Get() == cacheHit.dstNativeRaw &&
                dst.token == cacheHit.dstToken && dst.baseAddress == cacheHit.dstBaseAddr &&
                dst.backingBytes == cacheHit.dstBackingBytes) {
                targets.push_back({std::move(dst), cacheHit.srcOff, cacheHit.dstOff, cacheHit.ovBytes});
            }
        }
        const auto srcTopo = pc_compat::ScarlettResource::QueryResourceOrProxyAliasBackingTopology(source);
        const bool srcIsAliasPool =
            srcTopo.topology == pc_compat::AliasBackingTopology::AliasPoolGpuOwned &&
            srcTopo.physicalStorageId != 0ull;
        CmdXMemSectionEpochSet srcSectionEpochs{};
        bool hasSrcSectionEpochs = false;
        const bool resolvedFromCache = !targets.empty();
        if (!resolvedFromCache) {
            // Intersections on the same native resource may refer to the
            // same byte through one or more virtual mappings.
            const bool hasOtherBindings = snapshot ? snapshot->writerBindings[i].hasOtherBindings
                                                   : meta.hasOtherNativeBindings;
            const auto* const excluded = hasOtherBindings ? nullptr : source;
            const auto selfTiles = hasOtherBindings ? GetWritableBufferTileLayout(*source) : nullptr;
            size_t selfPreSkipped = 0u;
            bool anyBindingUsedGlobalMapGen = false;
            bool allBindingsHadSectionEpochs = true;
            CmdXMemSectionEpochSet collectedBindingEpochs{};
            for (size_t j = 0u; j < sourceBindings.size(); ++j) {
                const auto& binding = sourceBindings[j];
                const UINT64 bindingWidth = BufferAliasSourceWidth(binding);
                const auto queryWindow = window.ClipTo(binding.nativeBaseOffset, bindingWidth);
                if (queryWindow.Empty()) continue;
                UINT64 titleStart = 0ull;
                const HRESULT rangeHr = GetBufferAliasTitleStart(binding, queryWindow, titleStart);
                if (FAILED(rangeHr)) {
                    failure = {"collect-targets", current};
                    return rangeHr;
                }
                bool bindingUsedGlobalMapGen = false;
                bool bindingRanXmemQuery = false;
                CmdXMemSectionEpochSet bindingEpochs{};
                const HRESULT collectHr = snapshot
                    ? ResolveBufferAliasTargets(registry, &snapshot->registry, titleStart, queryWindow,
                        excluded, snapshot->SpansForBinding(i, j), targets,
                        source, selfTiles.get(), &selfPreSkipped)
                    : CollectBufferAliasTargets(registry, titleStart, queryWindow,
                        excluded, binding.baseAddress, bindingWidth,
                        bufMutEpoch, curXmemMapGen, tls.aliasScratch, targets, &bindingUsedGlobalMapGen,
                        &bindingEpochs, source, selfTiles.get(), &selfPreSkipped, &bindingRanXmemQuery);
                if (bindingRanXmemQuery && outRanXmemQuery) {
                    *outRanXmemQuery = true;
                }
                if (FAILED(collectHr)) {
                    failure = {"collect-targets", current};
                    return collectHr;
                }
                if (bindingUsedGlobalMapGen) {
                    anyBindingUsedGlobalMapGen = true;
                } else if (!bindingEpochs.Empty()) {
                    trackPlanSectionEpochs(bindingEpochs);
                }
                if (bindingEpochs.Empty() || !collectedBindingEpochs.TryMergeFrom(bindingEpochs)) {
                    allBindingsHadSectionEpochs = false;
                }
            }
            if (selfPreSkipped != 0u) {
                g_selectiveUavProf.aliasSelfErased.fetch_add(selfPreSkipped, std::memory_order_relaxed);
            }
            if (anyBindingUsedGlobalMapGen && outUsedGlobalXmemMapGen) {
                *outUsedGlobalXmemMapGen = true;
            }
            if (cacheable && allBindingsHadSectionEpochs && !collectedBindingEpochs.Empty()) {
                srcSectionEpochs = collectedBindingEpochs;
                hasSrcSectionEpochs = true;
            }
            MergeEquivalentBufferAliasTargets(targets);
            if (!targets.empty()) {
                g_selectiveUavProf.aliasRawTargets.fetch_add(targets.size(), std::memory_order_relaxed);
            }
            // Strip no-op self-identity and same-pool AliasPoolGpuOwned peers (same non-zero
            // physicalStorageId, managed by D3D12_RESOURCE_BARRIER_TYPE_ALIASING as
            // temporally-disjoint render-graph transient resources even at distinct heap
            // offsets). Peers with distinct physicalStorageId or SinglePhysicalBacking
            // (projected/standalone/non-pool) are kept so two-way cross-alias copies remain
            // exact while zero-distinct-peer pools still populate BufferAliasMetaCache::kNoAlias
            // and crossAliasSkipCache (bufMutEpoch-validated) for O(1) subsequent skips.
            if (!targets.empty() && (hasOtherBindings || srcIsAliasPool)) {
                const size_t beforeErase = targets.size();
                size_t samePoolBackingErased = 0u;
                std::erase_if(targets, [&](const BufferAliasTarget& t) noexcept {
                    auto* const dst = t.resolved.native.Get();
                    if (!dst || t.ovBytes == 0ull) return true;
                    if (dst == source) {
                        if (t.srcOff == t.dstOff) return true;
                        if (selfTiles && selfTiles->MapsSameStorage(t.srcOff, t.dstOff, t.ovBytes)) return true;
                        return false;
                    }
                    if (srcIsAliasPool) {
                        const auto dstTopo = pc_compat::ScarlettResource::QueryResourceOrProxyAliasBackingTopology(dst);
                        if (dstTopo.topology == pc_compat::AliasBackingTopology::AliasPoolGpuOwned &&
                            srcTopo.physicalStorageId == dstTopo.physicalStorageId) {
                            ++samePoolBackingErased;
                            return true;
                        }
                    }
                    return false;
                });
                if (samePoolBackingErased != 0u) {
                    g_selectiveUavProf.aliasFastSkip.fetch_add(samePoolBackingErased, std::memory_order_relaxed);
                }
                if (targets.size() < beforeErase) {
                    g_selectiveUavProf.aliasSelfErased.fetch_add(
                        beforeErase - targets.size(), std::memory_order_relaxed);
                }
            }
        }
        // Cache both full-buffer and bounded-window observations (bounded entries carry exact
        // [windowBegin, windowEnd) so a narrow observation never suppresses writes outside it).
        if (cacheable && !resolvedFromCache) {
            BufferAliasMetaCache::Entry cached{};
            cached.srcNative = source;
            cached.srcToken = meta.token;
            cached.windowBegin = cacheWinBegin;
            cached.windowEnd = cacheWinEnd;
            cached.bufMutEpoch = bufMutEpoch;
            cached.xmemMapGen = curXmemMapGen;
            if (hasSrcSectionEpochs) {
                cached.srcSectionEpochs = srcSectionEpochs;
                cached.hasSrcSectionEpoch = true;
            }
            if (targets.empty()) {
                cached.status = BufferAliasMetaCache::kNoAlias;
                sharedAliasCache.Insert(cached);
                noAliasForList(true, cacheWinBegin, cacheWinEnd,
                    hasSrcSectionEpochs ? &srcSectionEpochs : nullptr);
                continue;
            }
            if (targets.size() == 1u) {
                const auto& target = targets.front();
                cached.status = BufferAliasMetaCache::kHasAlias;
                cached.dstNativeRaw = target.resolved.native.Get();
                cached.dstBaseAddr = target.resolved.baseAddress;
                cached.dstBackingBytes = target.resolved.backingBytes;
                cached.dstToken = target.resolved.token;
                cached.srcOff = target.srcOff;
                cached.dstOff = target.dstOff;
                cached.ovBytes = target.ovBytes;
                if (target.resolved.baseAddress >= 0x10000ull && target.resolved.backingBytes > 0ull) {
                    cached.hasDstSectionEpoch = QueryCmdXMemSectionEpochSet(
                        target.resolved.baseAddress, target.resolved.backingBytes, cached.dstSectionEpochs);
                }
                sharedAliasCache.Insert(cached);
            }
        }

        if (targets.empty()) {
            noAliasForList(true, cacheWinBegin, cacheWinEnd,
                hasSrcSectionEpochs ? &srcSectionEpochs : nullptr);
            continue;
        }
        g_selectiveUavProf.aliasTargetsFound.fetch_add(targets.size(), std::memory_order_relaxed);
        const auto sourceHeapClass = QueryHeapTransitionClassCached(source, side);
        if (sourceHeapClass == HeapTransitionClass::Readback || sourceHeapClass == HeapTransitionClass::Unknown) {
            g_selectiveUavProf.aliasRejSrcHeap.fetch_add(targets.size(), std::memory_order_relaxed);
            noAliasForList(false);
            continue;
        }
        for (const auto& target : targets) {
            auto* const destination = target.resolved.native.Get();
            if (!destination || !target.ovBytes ||
                (source == destination && target.srcOff == target.dstOff)) {
                g_selectiveUavProf.aliasRejSameStor.fetch_add(1ull, std::memory_order_relaxed);
                continue;
            }
            if (srcIsAliasPool && destination != source) {
                const auto dstTopo =
                    pc_compat::ScarlettResource::QueryResourceOrProxyAliasBackingTopology(destination);
                if (dstTopo.topology == pc_compat::AliasBackingTopology::AliasPoolGpuOwned &&
                    srcTopo.physicalStorageId == dstTopo.physicalStorageId) {
                    g_selectiveUavProf.aliasFastSkip.fetch_add(1ull, std::memory_order_relaxed);
                    g_selectiveUavProf.aliasRejSameStor.fetch_add(1ull, std::memory_order_relaxed);
                    continue;
                }
            }
            const auto& dstDesc = target.resolved.desc;
            const UINT64 sourceWidth = sourceBindings.front().desc.Width;
            if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                (dstDesc.Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) != 0u ||
                target.srcOff >= sourceWidth || target.dstOff >= dstDesc.Width) {
                g_selectiveUavProf.aliasRejNonBuf.fetch_add(1ull, std::memory_order_relaxed);
                continue;
            }
            const UINT64 overlapBytes = (std::min)({target.ovBytes, sourceWidth - target.srcOff,
                                                   dstDesc.Width - target.dstOff});
            const auto tiles = source == destination ? GetWritableBufferTileLayout(*source) : nullptr;
            // Once the complete target is proven to alias the same storage,
            // every writer's intersection with that target does as well.
            if (tiles && tiles->MapsSameStorage(target.srcOff, target.dstOff, overlapBytes)) {
                g_selectiveUavProf.aliasRejSameStor.fetch_add(1ull, std::memory_order_relaxed);
                continue;
            }
            for (const auto& writer : writers.subspan(i)) {
                if (writer.resource != source) continue;
                const UINT64 begin = (std::max)(writer.begin, target.srcOff);
                const UINT64 end = (std::min)(writer.end, target.srcOff + overlapBytes);
                if (begin >= end) continue;
                const UINT64 dstBegin = target.dstOff + (begin - target.srcOff);
                const UINT64 dstEnd = dstBegin + (end - begin);
                if (source == destination) {
                    // The enclosing range can span an unwritten hole with a
                    // different mapping. Check the actual writer in that case.
                    if (tiles && tiles->MapsSameStorage(begin, dstBegin, end - begin)) {
                        g_selectiveUavProf.aliasRejSameStor.fetch_add(1ull, std::memory_order_relaxed);
                        continue;
                    }
                    // Different storage for the same guest bytes cannot be
                    // made coherent inside this dispatch by a later copy.
                    failure = {"same-native-offset-conflict", {source, begin, end, writer.shadow},
                               {destination, dstBegin, dstEnd}};
                    return DXGI_ERROR_UNSUPPORTED;
                }

                // Distinct writable GPU images have no shared memory ordering.
                // A view is only a bound on possible writes, so any intersection
                // makes last-writer selection after the dispatch unknowable.
                const auto competingWriter = std::find_if(writers.begin(), writers.end(),
                    [&](const ComputeBufferAliasWriter& other) {
                        return other.resource == destination && OverlapsComputeAliasWriter(other, dstBegin, dstEnd);
                    });
                if (competingWriter != writers.end()) {
                    failure = {"destination-writer", {source, begin, end, writer.shadow}, *competingWriter};
                    return DXGI_ERROR_UNSUPPORTED;
                }
                if (!CanTransitionCommonCopyResource(destination, side)) {
                    g_selectiveUavProf.aliasRejNonTrans.fetch_add(1ull, std::memory_order_relaxed);
                    continue;
                }

                bool duplicate = false;
                for (const auto& copy : copies) {
                    if (copy.destination.Get() != destination) continue;
                    const UINT64 copyEnd = copy.dstOffset + copy.bytes;
                    if (copy.dstOffset >= dstEnd || dstBegin >= copyEnd) continue;
                    const UINT64 shared = (std::max)(copy.dstOffset, dstBegin);
                    if (copy.source != source ||
                        copy.srcOffset + (shared - copy.dstOffset) != begin + (shared - dstBegin)) {
                        failure = {"copy-overlap", {source, begin, end, writer.shadow},
                                   {copy.source, copy.srcOffset, copy.srcOffset + copy.bytes}};
                        return DXGI_ERROR_UNSUPPORTED;
                    }
                    duplicate |= copy.dstOffset <= dstBegin && dstEnd <= copyEnd;
                }
                if (!duplicate) {
                    if (!copies.empty()) {
                        auto& previous = copies.back();
                        const UINT64 previousEnd = previous.dstOffset + previous.bytes;
                        // Adjacent copies from the same source preserve their
                        // meaning when their source-to-destination offsets agree.
                        if (previous.source == source && previous.destination.Get() == destination &&
                            previous.dstOffset - previous.srcOffset == dstBegin - begin &&
                            dstBegin <= previousEnd && previous.dstOffset <= dstEnd) {
                            previous.srcOffset = (std::min)(previous.srcOffset, begin);
                            previous.dstOffset = (std::min)(previous.dstOffset, dstBegin);
                            previous.bytes = (std::max)(previousEnd, dstEnd) - previous.dstOffset;
                            continue;
                        }
                    }
                    copies.push_back({source, target.resolved.native, begin, dstBegin, end - begin});
                }
            }
        }
    }
    return S_OK;
}

struct ComputeAliasSnapshotPlan {
    ScarlettCommandList* list;
    CommandListCoreSideState* side;
    SelectiveUavTlsCaches& tls;
    std::span<const ComputeBufferAliasWriter> writers;
    std::vector<ComputeBufferAliasCopy>& copies;
    ComputeBufferAliasFailure& failure;

    static HRESULT Build(const BufferAliasReadView& registry, void* context) noexcept
    try
    {
        auto& plan = *static_cast<ComputeAliasSnapshotPlan*>(context);
        ComputeAliasSnapshot snapshot{registry};
        const HRESULT hr = snapshot.Capture(plan.writers);
        if (FAILED(hr)) {
            plan.failure = {"capture-snapshot"};
            return hr;
        }
        return BuildComputeUavAliasPlan(plan.list, plan.side, plan.tls, 0ull, 0ull,
            plan.writers, plan.copies, plan.failure, &snapshot);
    }
    catch (...) {
        static_cast<ComputeAliasSnapshotPlan*>(context)->failure = {"allocate-snapshot"};
        return E_OUTOFMEMORY;
    }
};

} // namespace

HRESULT PrepareComputeUavCrossAliasCopies(
    ScarlettCommandList* list, std::span<const ComputeBufferAliasWriter> writers,
    std::vector<ComputeBufferAliasCopy>& copies, ComputeBufferAliasFailure* failure) noexcept
try
{
    copies.clear();
    if (failure) *failure = {};
    if (!list || list->closed || !list->desktop || !list->resourceRegistry || writers.empty()) {
        return S_OK;
    }
    const AliasPropagationTimer timer(g_selectiveUavProf.aliasPlanTicks);
    const bool profBuckets = IsPhaseProfileEnabledFast();
    LARGE_INTEGER bucketStart{};
    if (profBuckets) {
        QueryPerformanceCounter(&bucketStart);
    }
    HRESULT hr = S_OK;
    bool hadMapGenChange = false;
    struct AliasPlanBucketGuard {
        bool enabled = false;
        LARGE_INTEGER start{};
        const HRESULT& hrRef;
        const bool& mapGenRef;
        const std::vector<ComputeBufferAliasCopy>& copiesRef;

        ~AliasPlanBucketGuard() noexcept
        {
            if (!enabled) return;
            LARGE_INTEGER end{};
            QueryPerformanceCounter(&end);
            if (end.QuadPart <= start.QuadPart) return;
            const UINT64 dt = static_cast<UINT64>(end.QuadPart - start.QuadPart);
            if (hrRef == DXGI_ERROR_UNSUPPORTED) {
                g_selectiveUavProf.aliasPlanShadowOverlapTicks.fetch_add(dt, std::memory_order_relaxed);
            } else if (mapGenRef) {
                g_selectiveUavProf.aliasPlanMapGenChangeTicks.fetch_add(dt, std::memory_order_relaxed);
            } else if (SUCCEEDED(hrRef) && !copiesRef.empty()) {
                g_selectiveUavProf.aliasPlanRealCopyTicks.fetch_add(dt, std::memory_order_relaxed);
            } else if (SUCCEEDED(hrRef)) {
                g_selectiveUavProf.aliasPlanEarlySkipTicks.fetch_add(dt, std::memory_order_relaxed);
            }
        }
    } bucketGuard{profBuckets, bucketStart, hr, hadMapGenChange, copies};
    CommandListCoreSideState* const side = FindSideState(list);
    if ((side && side->hasListType ? side->listType : list->desktop->GetType()) ==
            D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        return S_OK;
    }

    auto* const tls = GetSelectiveUavTlsCaches();
    if (!tls) {
        if (failure) *failure = {"allocate-scratch"};
        hr = E_OUTOFMEMORY;
        return hr;
    }
    auto& registry = *list->resourceRegistry;
    constexpr HRESULT kSnapshotChanged = HRESULT_FROM_WIN32(ERROR_RETRY);
    constexpr unsigned kOptimisticAttempts = 2u;
    ComputeBufferAliasFailure detail{};
    // The common path uses generation-keyed caches. Discard the whole plan,
    // including conflicts, if either generation changes during its construction.
    for (unsigned attempt = 0u; attempt < kOptimisticAttempts; ++attempt) {
        tls->usedAliasSectionEpochs.clear();
        UINT64 bufferEpoch = registry.BufferMutationEpoch();
        if ((bufferEpoch & 1ull) != 0ull) {
            for (unsigned spin = 0u; spin < 32u && (bufferEpoch & 1ull) != 0ull; ++spin) {
                YieldProcessor();
                bufferEpoch = registry.BufferMutationEpoch();
            }
        }
        const auto mappingGeneration = TryGetStableAliasMappingGeneration();
        bool usedGlobalMapGen = false;
        bool ranXmemQuery = false;
        if ((bufferEpoch & 1ull) != 0ull) {
            detail = {"registry-writing"};
            hr = kSnapshotChanged;
        } else {
            hr = BuildComputeUavAliasPlan(
                list, side, *tls, bufferEpoch, mappingGeneration.value_or(0ull),
                writers, copies, detail, nullptr, &usedGlobalMapGen, &ranXmemQuery);
        }
        if (SUCCEEDED(hr) || hr == DXGI_ERROR_UNSUPPORTED) {
            const bool registryChanged = registry.BufferMutationEpoch() != bufferEpoch;
            bool mappingChanged = false;
            const bool globalMapGenMoved =
                (!mappingGeneration || TryGetStableAliasMappingGeneration() != mappingGeneration);
            if (globalMapGenMoved) {
                if (usedGlobalMapGen) {
                    mappingChanged = true;
                } else {
                    for (const auto& secSet : tls->usedAliasSectionEpochs) {
                        if (!secSet.AllUnchanged()) {
                            mappingChanged = true;
                            break;
                        }
                    }
                }
            }
            if (registryChanged || mappingChanged) {
                detail = {registryChanged ? "registry-changed" : "mapping-changed"};
                hr = kSnapshotChanged;
            }
        }
        if (hr != kSnapshotChanged) break;
        hadMapGenChange = true;
        copies.clear();
        // If an optimistic attempt already hit an XMem mapping-generation race during
        // an actual XMemCompatQueryPhysicalAliases call, streaming is actively mutating
        // mappings right now; jump directly to the single atomic batch ComputeAliasSnapshot
        // instead of burning a second unbatched optimistic pass under mappingLock contention.
        if (ranXmemQuery) {
            break;
        }
        if (attempt + 1u < kOptimisticAttempts) {
            g_selectiveUavProf.aliasPlanRetries.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    if (hr == kSnapshotChanged) {
        // Streaming unrelated textures or buffers can advance the global epochs
        // continuously. Capture under a scoped registry read view instead of
        // waiting for both epochs to become idle.
        hadMapGenChange = true;
        const AliasPropagationTimer snapshotTimer(g_selectiveUavProf.aliasPlanSnapshotTicks);
        ComputeAliasSnapshotPlan plan{list, side, *tls, writers, copies, detail};
        g_selectiveUavProf.aliasPlanSnapshots.fetch_add(1ull, std::memory_order_relaxed);
        hr = registry.WithBufferAliasReadView(&ComputeAliasSnapshotPlan::Build, &plan);
    }
    if (FAILED(hr)) {
        copies.clear();
        if (failure) *failure = detail;
        return hr;
    }

    for (const auto& copy : copies) {
        if (!list->computeRecording.RetainExternalObject(copy.source) ||
            !list->computeRecording.RetainExternalObject(copy.destination.Get())) {
            if (failure) *failure = {"retain-backing"};
            copies.clear();
            hr = E_OUTOFMEMORY;
            return hr;
        }
    }
    return S_OK;
}
catch (...) {
    copies.clear();
    if (failure) *failure = {"allocate-plan"};
    return E_OUTOFMEMORY;
}

void PropagateSelectiveComputeUavCrossAliases(
    ScarlettCommandList* list, std::span<const ComputeBufferAliasCopy> copies) noexcept
{
    if (copies.empty()) return;
    const AliasPropagationTimer timer(g_selectiveUavProf.aliasCopyTicks);
    CommandListCoreSideState* const side = FindSideState(list);
    if (side) FlushPendingBarriersLocked(list, *side);

    ID3D12Resource* previousSource = nullptr;
    UINT64 copiedBytes = 0ull;
    UINT64 copyGroups = 0ull;
    for (size_t first = 0u; first < copies.size();) {
        auto* const source = copies[first].source;
        auto* const destination = copies[first].destination.Get();
        if (source != previousSource &&
            (source->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u) {
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = source;
            list->desktop->ResourceBarrier(1u, &uav);
        }
        previousSource = source;
        CommonCopyBarrierContext barriers{};
        barriers.AddTransition(
            source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, side,
            list->computeRecording.UmaPoolStateBeforeCopy(source));
        barriers.AddTransition(
            destination, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, side,
            list->computeRecording.UmaPoolStateBeforeCopy(destination));
        CommonCopyBarrierContext::PreSync(list->desktop.Get(), source, true, &barriers);
        // Keep both states across consecutive ranges of the same ordered pair.
        // No copy is moved across a read or write to another backing.
        size_t next = first;
        do {
            const auto& copy = copies[next++];
            list->desktop->CopyBufferRegion(destination, copy.dstOffset, source, copy.srcOffset, copy.bytes);
            copiedBytes += copy.bytes;
        } while (next < copies.size() && copies[next].source == source && copies[next].destination.Get() == destination);
        barriers.Restore(list->desktop.Get());
        // Publish exactly the bytes covered by the recorded copies.
        for (const auto& copy : copies.subspan(first, next - first)) {
            RecordDeferredOrImmediateBufferGpuWrite(
                destination, copy.dstOffset, copy.dstOffset + copy.bytes);
        }
        // The command list invalidates the affected resource's live indirect
        // inputs once, after recording every copy in this transition group.
        list->NotifyIndirectClampBarrierOrWrite(destination);
        ++copyGroups;
        first = next;
    }
    g_selectiveUavProf.aliasCopies.fetch_add(copies.size(), std::memory_order_relaxed);
    g_selectiveUavProf.aliasCopyBytes.fetch_add(copiedBytes, std::memory_order_relaxed);
    g_selectiveUavProf.aliasCopyGroups.fetch_add(copyGroups, std::memory_order_relaxed);
}

int FormatSelectiveUavReadbackProfile(char* outBuf, size_t outBufBytes, double msPerTick) noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return -1;
    }
    const auto loadMs = [&](const auto& ticks) noexcept -> double {
        return static_cast<double>(ticks.load(std::memory_order_relaxed)) * msPerTick;
    };
    const auto loadCount = [](const auto& counter) noexcept -> unsigned long long {
        return static_cast<unsigned long long>(counter.load(std::memory_order_relaxed));
    };
    const double aliasPlanMs = loadMs(g_selectiveUavProf.aliasPlanTicks);
    const double aliasCopyMs = loadMs(g_selectiveUavProf.aliasCopyTicks);
    const auto rbProf = pc_compat::SnapshotPlacedBufferReadbackProfTicks();
    UINT64 urEnt = 0ull, urBytes = 0ull, urRetEnt = 0ull, urRetBytes = 0ull;
    UINT64 urMiss = 0ull, urEv = 0ull, urIfEv = 0ull;
    pc_compat::scarlett_compute::SnapshotUmaRootPoolGlobalDiag(
        urEnt, urBytes, urRetEnt, urRetBytes, urMiss, urEv, urIfEv);
    const int n = std::snprintf(
        outBuf, outBufBytes,
        "[pc_compat][uav_rb_prof] prep=%.2fms(meta=%.2f acc=%.2f cap=%.2f stg=%.2f rec=%.2f) "
        "alias=%.2fms queued=%llu tplHit=%llu fastConfirm=%llu gpuOptSkip=%llu "
        "accFail=%llu capFail=%llu capSub=%llu/%llu/%llu/%llu/%llu/%llu/%llu bdgSkip=%llu slabNew=%llu aliasCopies=%llu "
        "aliasPlanRetries=%llu aliasPlanSnapshots=%llu aliasFastSkip=%llu aliasPlanMs=%.2f aliasRecordMs=%.2f "
        "aliasCopyBytes=%llu aliasCopyGroups=%llu oneShot=%llu "
        "aliasPlanQueryMs=%.2f aliasPlanResolveMs=%.2f aliasPlanSnapshotMs=%.2f "
        "aliasBkt(es=%.2f rc=%.2f sh=%.2f mg=%.2f) nsD=%llu/%llu/%llu/%llu "
        // Bounded times are nested under prep. Each subphase counts its own attempts.
        "bounded=%llu(%.2fms) boundedMeta=%llu(%.2fms) boundedCoverage=%llu(%.2fms) "
        "boundedProbe=%llu(%.2fms) boundedAlias=%llu(%.2fms) boundedValidate=%llu(%.2fms[res=%.2f acc=%.2f capTpl=%.2f capMiss=%.2f]) "
        "boundedStageRecord=%llu(%.2fms) "
        "capDet(reval=%llu/%llu fp0=%llu/%llu fp1=%llu[priv=%llu alias=%llu id=%.2f vq=%.2f sec=%.2f] slow=%llu[%.2f]) "
        "postUav(g=%llu ov=%llu t=%llu/%llu def=%llu imm=%llu) "
        "aq(mc=%llu/%.1f sc=%llu/%.1f pr=%llu/%.1f sn=%llu/%.1f nc=%llu ns=%llu ov=%llu mk=%llu) "
        "aliasRej(t=%llu raw=%llu se=%llu w=%llu src=%llu nb=%llu sm=%llu nt=%llu) "
        "uR(e=%llu m=%.1f r=%llu/%.1f mi=%llu ev=%llu if=%llu) "
        "plRb(c=%llu ok=%llu noP=%llu h=%llu up=%llu big=%llu prep=%llu)\n",
        loadMs(g_selectiveUavProf.prepTicks),
        loadMs(g_selectiveUavProf.metaTicks),
        loadMs(g_selectiveUavProf.accessTicks),
        loadMs(g_selectiveUavProf.captureTicks),
        loadMs(g_selectiveUavProf.stageTicks),
        loadMs(g_selectiveUavProf.recordTicks),
        aliasPlanMs + aliasCopyMs,
        static_cast<unsigned long long>(g_selectiveUavProf.queued.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.tplHit.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.fastConfirm.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.gpuOptSkip.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.accFail.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.capFail.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.capFailUnbStable.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.capFailUnbRace.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.capFailBndEntryWait.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.capFailBndEntryDrop.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.capFailBndStable.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.capFailBndRace.load(std::memory_order_relaxed) +
                                        g_selectiveUavProf.capFailBndMatch.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.capFailBndLayTpl.load(std::memory_order_relaxed) +
                                        g_selectiveUavProf.capFailBndLayNew.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.budgetSkip.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(SmallReadbackStagingPool::Instance().SlabCreateCount()),
        static_cast<unsigned long long>(g_selectiveUavProf.aliasCopies.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.aliasPlanRetries.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.aliasPlanSnapshots.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.aliasFastSkip.load(std::memory_order_relaxed)),
        aliasPlanMs, aliasCopyMs,
        static_cast<unsigned long long>(g_selectiveUavProf.aliasCopyBytes.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.aliasCopyGroups.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(SmallReadbackStagingPool::Instance().OneShotFallbackCount()),
        loadMs(g_selectiveUavProf.aliasPlanQueryTicks),
        loadMs(g_selectiveUavProf.aliasPlanResolveTicks),
        loadMs(g_selectiveUavProf.aliasPlanSnapshotTicks),
        loadMs(g_selectiveUavProf.aliasPlanEarlySkipTicks),
        loadMs(g_selectiveUavProf.aliasPlanRealCopyTicks),
        loadMs(g_selectiveUavProf.aliasPlanShadowOverlapTicks),
        loadMs(g_selectiveUavProf.aliasPlanMapGenChangeTicks),
        loadCount(g_selectiveUavProf.aliasNsUnsafe),
        loadCount(g_selectiveUavProf.aliasNsPeerGen),
        loadCount(g_selectiveUavProf.aliasNsNoPeer),
        loadCount(g_selectiveUavProf.aliasNsSpanFail),
        loadCount(g_selectiveUavProf.boundedCalls), loadMs(g_selectiveUavProf.boundedTicks),
        loadCount(g_selectiveUavProf.boundedMetadataCalls), loadMs(g_selectiveUavProf.boundedMetadataTicks),
        loadCount(g_selectiveUavProf.boundedCoverageCalls), loadMs(g_selectiveUavProf.boundedCoverageTicks),
        loadCount(g_selectiveUavProf.boundedProbeCalls), loadMs(g_selectiveUavProf.boundedProbeTicks),
        loadCount(g_selectiveUavProf.boundedAliasCalls), loadMs(g_selectiveUavProf.boundedAliasTicks),
        loadCount(g_selectiveUavProf.boundedValidateCalls), loadMs(g_selectiveUavProf.boundedValidateTicks),
        loadMs(g_selectiveUavProf.boundedValResolveTicks),
        loadMs(g_selectiveUavProf.boundedValAccTicks),
        loadMs(g_selectiveUavProf.boundedValCapTplTicks),
        loadMs(g_selectiveUavProf.boundedValCapMissTicks),
        loadCount(g_selectiveUavProf.boundedStageRecordCalls), loadMs(g_selectiveUavProf.boundedStageRecordTicks),
        static_cast<unsigned long long>(rbProf.capRevalOk),
        static_cast<unsigned long long>(rbProf.capRevalFail),
        static_cast<unsigned long long>(rbProf.capFp0Hits),
        static_cast<unsigned long long>(rbProf.capFp0ProbeFails),
        static_cast<unsigned long long>(rbProf.capFp1Ok),
        static_cast<unsigned long long>(rbProf.capFp1Priv),
        static_cast<unsigned long long>(rbProf.capFp1Alias),
        static_cast<double>(rbProf.capFp1IdTicks) * msPerTick,
        static_cast<double>(rbProf.capFp1VqTicks) * msPerTick,
        static_cast<double>(rbProf.capFp1SecEpTicks) * msPerTick,
        static_cast<unsigned long long>(rbProf.capSlowOk),
        static_cast<double>(rbProf.capSlowTicks) * msPerTick,
        loadCount(g_postDispatchUavProf.globalCalls),
        loadCount(g_postDispatchUavProf.overflowGlobalCalls),
        loadCount(g_postDispatchUavProf.targetedCalls),
        loadCount(g_postDispatchUavProf.targetedBarriers),
        loadCount(g_postDispatchUavProf.deferredCalls),
        loadCount(g_postDispatchUavProf.immediateCalls),
        loadCount(g_selectiveUavProf.aliasQueryMcCalls), loadMs(g_selectiveUavProf.aliasQueryMcTicks),
        loadCount(g_selectiveUavProf.aliasQueryScCalls), loadMs(g_selectiveUavProf.aliasQueryScTicks),
        loadCount(g_selectiveUavProf.aliasQueryPrCalls), loadMs(g_selectiveUavProf.aliasQueryPrTicks),
        loadCount(g_selectiveUavProf.aliasQuerySnCalls), loadMs(g_selectiveUavProf.aliasQuerySnTicks),
        loadCount(g_selectiveUavProf.aliasNoChunkRange),
        loadCount(g_selectiveUavProf.aliasNoSecEpoch),
        loadCount(g_selectiveUavProf.aliasOverflowSpans),
        static_cast<unsigned long long>(g_selectiveUavProf.aliasMaxQueryBytes.load(std::memory_order_relaxed) >> 10u),
        loadCount(g_selectiveUavProf.aliasTargetsFound),
        loadCount(g_selectiveUavProf.aliasRawTargets),
        loadCount(g_selectiveUavProf.aliasSelfErased),
        loadCount(g_selectiveUavProf.aliasWritersSeen),
        loadCount(g_selectiveUavProf.aliasRejSrcHeap),
        loadCount(g_selectiveUavProf.aliasRejNonBuf),
        loadCount(g_selectiveUavProf.aliasRejSameStor),
        loadCount(g_selectiveUavProf.aliasRejNonTrans),
        static_cast<unsigned long long>(urEnt),
        static_cast<double>(urBytes) / (1024.0 * 1024.0),
        static_cast<unsigned long long>(urRetEnt),
        static_cast<double>(urRetBytes) / (1024.0 * 1024.0),
        static_cast<unsigned long long>(urMiss),
        static_cast<unsigned long long>(urEv),
        static_cast<unsigned long long>(urIfEv),
        loadCount(g_placedTexRbDiag.calls),
        loadCount(g_placedTexRbDiag.ok),
        loadCount(g_placedTexRbDiag.rejNoProxy),
        loadCount(g_placedTexRbDiag.rejPrelimHeap),
        loadCount(g_placedTexRbDiag.rejUploadOrHeap),
        loadCount(g_placedTexRbDiag.rejTooLarge),
        loadCount(g_placedTexRbDiag.rejPrepare));
    if (n <= 0 || static_cast<size_t>(n) >= outBufBytes) {
        outBuf[0] = '\0';
    }
    return n;
}

namespace copy_detail {

void PrepareTransfers(ScarlettCommandList* self) noexcept
{
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
}

void* SideStateFor(const ScarlettCommandList* list) noexcept
{
    return FindSideState(list);
}

void FlushPendingBarriers(ScarlettCommandList* self, void* side) noexcept
{
    if (side) {
        FlushPendingBarriersLocked(self, *static_cast<CommandListCoreSideState*>(side));
    }
}

D3D12_COMMAND_LIST_TYPE CachedListType(ScarlettCommandList* self) noexcept
{
    return GetCachedListType(self);
}

bool IsUploadOrReadbackHeap(ID3D12Resource* resource, void* side) noexcept
{
    return IsUploadOrReadbackHeapResource(resource, static_cast<CommandListCoreSideState*>(side));
}

bool IsBufferCached(ID3D12Resource* resource, void* side) noexcept
{
    return IsBufferResourceCached(resource, static_cast<CommandListCoreSideState*>(side));
}

bool HasClearRestoreTag(ID3D12Resource* resource, void* side) noexcept
{
    return HasClearRestoreCommonTag(resource, static_cast<CommandListCoreSideState*>(side));
}

bool CanTransitionCopyResource(ID3D12Resource* resource, void* side) noexcept
{
    return CanTransitionCommonCopyResource(resource, static_cast<CommandListCoreSideState*>(side));
}

UINT MaxTextureSubresources(const D3D12_RESOURCE_DESC& desc) noexcept
{
    return ComputeMaxTextureSubresources(desc);
}

bool TryCopyUmaBufferFromCpu(
    ScarlettCommandList* self,
    void* side,
    ScarlettResource* dstProxy,
    const ScarlettResource::NativeBufferBinding& dstBinding,
    UINT64 destOffset,
    ScarlettResource* srcProxy,
    const ScarlettResource::NativeBufferBinding& srcBinding,
    UINT64 sourceOffset,
    UINT64 bytes,
    HRESULT& outHr) noexcept
{
    return TryCopyUmaBufferFromCpuSource(
        self, static_cast<CommandListCoreSideState*>(side),
        dstProxy, dstBinding, destOffset, srcProxy, srcBinding, sourceOffset, bytes, outHr);
}

bool TryRecordPlacedReadback(
    ScarlettCommandList* list,
    void* side,
    const D3D12_TEXTURE_COPY_LOCATION& destination,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION& source,
    const D3D12_BOX* sourceBox,
    HRESULT& hr) noexcept
{
    return TryRecordPlacedBufferReadback(
        list, static_cast<CommandListCoreSideState*>(side),
        destination, dstX, dstY, dstZ, source, sourceBox, hr);
}

bool TryStageUmaPlacedTexture(
    ScarlettCommandList* self,
    const D3D12_TEXTURE_COPY_LOCATION& rawSrcLoc,
    D3D12_TEXTURE_COPY_LOCATION& outStagedLoc,
    ComPtr<ID3D12Resource>& outStagingKeepAlive,
    UINT64 checkedProjectedSpan) noexcept
{
    return TryStageUmaPlacedTextureSource(self, rawSrcLoc, outStagedLoc, outStagingKeepAlive, checkedProjectedSpan);
}

void TryQueueBufferReadback(
    ScarlettCommandList* self,
    void* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 dstGpuOffset,
    UINT64 copyBytes,
    const std::shared_ptr<const PredicatedBufferCopyResult>& predicateResult) noexcept
{
    auto* const state = static_cast<CommandListCoreSideState*>(side);
    TryQueueBufferCpuReadback(self, state, rawDest, dstNative, dstOffset, dstGpuOffset, copyBytes,
        {.predicatedCopy = state && state->predicationBuffer, .predicateResult = predicateResult});
}

HRESULT MirrorUmaCpuToCpu(
    UINT64 rawDstBase, UINT64 dstOffset, UINT64 rawSrcBase, UINT64 srcOffset, UINT64 bytes) noexcept
{
    return MirrorScarlettUmaCpuToCpu(rawDstBase, dstOffset, rawSrcBase, srcOffset, bytes);
}

void NoteBufGpuSrc() noexcept
{
    g_umaCopySyncTelemetry.bufGpuSrc.fetch_add(1ull, std::memory_order_relaxed);
}

void NoteTexSubSrc() noexcept
{
    g_umaCopySyncTelemetry.texSubSrc.fetch_add(1ull, std::memory_order_relaxed);
}

void NoteTexGpuSrc() noexcept
{
    g_umaCopySyncTelemetry.texGpuSrc.fetch_add(1ull, std::memory_order_relaxed);
}

void NoteCopyMem() noexcept
{
    cmdlist_telemetry::IncCopyMem();
}

bool HotDebugTraceEnabled() noexcept
{
    return ShouldEmitHotDebugTrace();
}

} // namespace copy_detail

namespace cmdlist3d::uma_internal {

UINT64 TrimIdleCmdListStagingPools(UINT64 targetUploadBytes, UINT64 targetReadbackBytes) noexcept
{
    const UINT64 freedUpload = UmaCopyStagingPool::Instance().TrimIdle(targetUploadBytes);
    const UINT64 freedReadback = SmallReadbackStagingPool::Instance().TrimToBytes(targetReadbackBytes);
    return freedUpload + freedReadback;
}

void ReleaseCmdListStagingPoolsForDevice(ID3D12Device* device) noexcept
{
    if (!device) {
        return;
    }
    UmaCopyStagingPool::Instance().ReleaseForDevice(device);
    SmallReadbackStagingPool::Instance().ReleaseForDevice(device);
}

} // namespace cmdlist3d::uma_internal

} // namespace pc_compat::d3d12_internal
