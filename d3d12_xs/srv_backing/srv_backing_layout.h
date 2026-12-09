#pragma once

#include "../../xmem/xmem_region_metadata.h"
#include "../../xg_xs/rdna2_tiling.h"
#include "../uma_upload/uma_upload_layout.h"
#include "../uma_upload/uma_upload_memory.h"

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <vector>

namespace pc_compat::srv_backing {

inline constexpr UINT kExplicitSwizzleFlag = 0x100u;

struct BufferProjectionWindow {
    UINT64 nativeOffset = 0ull;
    UINT64 remainingBytes = 0ull;
};

// A projection reserves a title span inside a larger native allocation. Both
// limits apply before converting the physical byte start into view elements.
[[nodiscard]] inline bool ResolveBufferProjectionWindow(
    UINT64 titleOffset, UINT64 logicalBytes, UINT64 nativeBaseOffset, UINT64 nativeWidth,
    BufferProjectionWindow& out) noexcept
{
    if (titleOffset >= logicalBytes || nativeBaseOffset >= nativeWidth ||
        titleOffset >= nativeWidth - nativeBaseOffset) {
        return false;
    }
    out.nativeOffset = nativeBaseOffset + titleOffset;
    out.remainingBytes = (std::min)(logicalBytes - titleOffset, nativeWidth - out.nativeOffset);
    return true;
}

struct BufferPrePeekHint {
    UINT64 titleAddr = 0ull;
    UINT64 aliasedAddr = 0ull;
    UINT64 lookupAddr = 0ull;
    bool active = false;
    bool peekHit = false;
    bool hasNative = false;
    bool* outDecodedFromRegistry = nullptr;
    bool* outResourceIsNativeUnwrapped = nullptr;
    bool* outSrvAlreadyReconciled = nullptr;
};

// Lock-free per-thread cache of D3D12_HEAP_TYPE for registered native buffers,
// invalidated automatically whenever BufferMutationEpoch() advances.
inline bool TryGetCachedBufferHeapType(
    ID3D12Resource* res, UINT64 bufMutationEpoch, D3D12_HEAP_TYPE& outType) noexcept
{
    if (!res) return false;
    const bool cacheable = (bufMutationEpoch != 0ull) && ((bufMutationEpoch & 1ull) == 0ull);
    struct Slot {
        UINT64 epoch = 0ull;
        const ID3D12Resource* res = nullptr;
        D3D12_HEAP_TYPE type = D3D12_HEAP_TYPE_DEFAULT;
        bool valid = false;
    };
    static thread_local std::array<Slot, 64u> s_cache{};
    const size_t idx = (static_cast<size_t>(reinterpret_cast<uintptr_t>(res)) >> 6u) & 63u;
    if (cacheable) {
        const Slot& s = s_cache[idx];
        if (s.epoch == bufMutationEpoch && s.res == res) {
            outType = s.type;
            return s.valid;
        }
    }
    D3D12_HEAP_PROPERTIES hp{};
    const bool ok = SUCCEEDED(res->GetHeapProperties(&hp, nullptr));
    if (ok) {
        outType = hp.Type;
    }
    if (cacheable) {
        s_cache[idx] = Slot{bufMutationEpoch, res, ok ? hp.Type : D3D12_HEAP_TYPE_DEFAULT, ok};
    }
    return ok;
}

// Produces the single-pixel or 4x4-block neutral mid-gray pattern (0.5, 0.5, 0.5, 1.0)
// for concrete UNORM/SRGB color formats. Returns false for depth/float/integer/typeless formats.
bool FillNeutralGrayBlockBytes(
    DXGI_FORMAT fmt, std::byte outBlock[16], UINT& outBlockBytes, UINT& outBlockDim) noexcept;

// Resolves a concrete neutral-gray copy format for a resource (including _TYPELESS
// UNORM/SRGB color families via semanticHintFmt), or DXGI_FORMAT_UNKNOWN if unsupported.
DXGI_FORMAT ResolveNeutralGrayCopyFormat(
    DXGI_FORMAT resourceFmt, DXGI_FORMAT semanticHintFmt = DXGI_FORMAT_UNKNOWN) noexcept;

// Uploads neutral mid-gray pixels into [firstMip, firstMip + mipCount) across all slices
// of a newly created COMMON-state DEFAULT/Reserved color texture (including _TYPELESS
// UNORM/SRGB color families via semanticHintFmt). No-op (returns S_FALSE) for depth,
// float, signed, or integer formats.
HRESULT UploadNeutralGrayTextureMips(
    const void* ownerResolver, ID3D12Device* device, ID3D12Resource* tex,
    const D3D12_RESOURCE_DESC& desc, UINT firstMip, UINT mipCount,
    DXGI_FORMAT semanticHintFmt = DXGI_FORMAT_UNKNOWN) noexcept;

void ReleaseNeutralGrayUploaderForOwner(const void* ownerResolver) noexcept;
void ReleaseTagBufferCacheForOwner(const void* ownerResolver) noexcept;
HRESULT QueueNeutralGrayGpuWaitLatest(ID3D12CommandQueue* consumerQueue) noexcept;
// Waits for submitted work on this device, including a tail whose first Signal failed.
HRESULT WaitForNeutralGrayIdle(ID3D12Device* device) noexcept;
void EnsureReservedTileAsyncSubmitHook() noexcept;

// Thread-local xmemMappingGen-validated page residency + alias cache for
// XMem placeholder pools (bypasses repeated cross-DLL XMemCompatQueryUmaRange /
// XMemCompatTranslateAliasAddress calls across hot descriptor decodes).
// Soundness invariant:
// - 64 KiB cache ONLY stores full-64 KiB MEM_COMMIT (uniform cpuDelta across all
//   64 KiB) or state==0 (outside all 64 KiB-aligned XMem placeholder pools).
// - When a 64 KiB page returns MEM_RESERVE (which may be either fully unmapped
//   or partially mapped at 4 KiB OS page granularity), a secondary 4 KiB cache
//   caches exact 4 KiB OS page MEM_COMMIT / MEM_RESERVE results.
// - Every write validates MappingGeneration() after the query so concurrent
//   remaps can never poison a thread-local slot.
namespace uma_page_cache_detail {

struct PageQueryResult {
    DWORD state = 0u;   // MEM_COMMIT, MEM_RESERVE, or 0 (outside XMem pools)
    INT64 cpuDelta = 0ll;
    bool coversFull64k = false;
};

struct PageCacheEntry {
    UINT64 pageAddr = 0ull;
    uint64_t mappingGen = 0ull;
    INT64 cpuDelta = 0ll;
    DWORD state = 0u;
};

inline constexpr size_t kSlots64k = 4096u;
inline constexpr size_t kSlots4k = 1024u;

inline PageCacheEntry* ThreadUmaPageCache64k() noexcept
{
    static thread_local std::array<PageCacheEntry, kSlots64k> s_cache64k{};
    return s_cache64k.data();
}

inline PageCacheEntry* ThreadUmaPageCache4k() noexcept
{
    static thread_local std::array<PageCacheEntry, kSlots4k> s_cache4k{};
    return s_cache4k.data();
}

inline size_t UmaPageSlotIndex64k(UINT64 page64k) noexcept
{
    return static_cast<size_t>((page64k >> 16u) ^ (page64k >> 25u)) & (kSlots64k - 1u);
}

inline bool LookupUmaPage64kTlsOnly(
    UINT64 page64k, uint64_t curGen, PageQueryResult& out) noexcept
{
    const PageCacheEntry& e64 = ThreadUmaPageCache64k()[UmaPageSlotIndex64k(page64k)];
    if (e64.mappingGen == curGen && e64.pageAddr == page64k) {
        out = {e64.state, e64.cpuDelta, true};
        return true;
    }
    return false;
}

inline void StoreUmaPage64kTls(
    UINT64 page64k, uint64_t curGen, INT64 cpuDelta, DWORD state) noexcept
{
    ThreadUmaPageCache64k()[UmaPageSlotIndex64k(page64k)] =
        PageCacheEntry{page64k, curGen, cpuDelta, state};
}

inline bool QueryUmaPageCached(
    UINT64 titleAddress, bool allow4kLookup, PageQueryResult& out) noexcept
{
    out = {};
    if (titleAddress < 0x10000ull) {
        return false;
    }
    const uint64_t curGen = mapped_identity::MappingGeneration();
    if (curGen == 0ull) {
        return false;
    }
    PageCacheEntry* const cache64k = ThreadUmaPageCache64k();
    PageCacheEntry* const cache4k = ThreadUmaPageCache4k();

    const UINT64 page64k = titleAddress & ~0xFFFFull;
    const size_t idx64 = UmaPageSlotIndex64k(page64k);
    PageCacheEntry& e64 = cache64k[idx64];
    if (e64.mappingGen == curGen && e64.pageAddr == page64k) {
        out = {e64.state, e64.cpuDelta, true};
        return true;
    }

    const UINT64 page4k = titleAddress & ~0xFFFull;
    const size_t idx4 = static_cast<size_t>((page4k >> 12u) ^ (page4k >> 20u)) & (kSlots4k - 1u);
    if (allow4kLookup) {
        const PageCacheEntry& e4 = cache4k[idx4];
        if (e4.mappingGen == curGen && e4.pageAddr == page4k) {
            out = {e4.state, e4.cpuDelta, false};
            return true;
        }
    }

    UINT64 pageCpuVa = page64k;
    const DWORD st64 = mapped_identity::QueryUmaRange(page64k, 0x10000u, &pageCpuVa);
    if (st64 == MEM_COMMIT) {
        const UINT64 resolved = pageCpuVa ? pageCpuVa : page64k;
        const INT64 delta = static_cast<INT64>(resolved) - static_cast<INT64>(page64k);
        if (mapped_identity::MappingGeneration() == curGen) {
            e64 = PageCacheEntry{page64k, curGen, delta, MEM_COMMIT};
        }
        out = {MEM_COMMIT, delta, true};
        return true;
    }
    if (st64 == 0u) {
        if (mapped_identity::MappingGeneration() == curGen) {
            e64 = PageCacheEntry{page64k, curGen, 0ll, 0u};
        }
        out = {0u, 0ll, true};
        return true;
    }
    if (st64 == MEM_RESERVE && allow4kLookup) {
        UINT64 cpu4k = page4k;
        const DWORD st4 = mapped_identity::QueryUmaRange(page4k, 0x1000u, &cpu4k);
        if (st4 == MEM_COMMIT) {
            const UINT64 resolved = cpu4k ? cpu4k : page4k;
            const INT64 delta = static_cast<INT64>(resolved) - static_cast<INT64>(page4k);
            if (mapped_identity::MappingGeneration() == curGen) {
                cache4k[idx4] = PageCacheEntry{page4k, curGen, delta, MEM_COMMIT};
            }
            out = {MEM_COMMIT, delta, false};
            return true;
        }
        if (st4 == MEM_RESERVE) {
            if (mapped_identity::MappingGeneration() == curGen) {
                cache4k[idx4] = PageCacheEntry{page4k, curGen, 0ll, MEM_RESERVE};
            }
            out = {MEM_RESERVE, 0ll, false};
            return true;
        }
    }
    return false;
}

// Zero-syscall hardware PTE readability verifier for cached non-XMem regions.
// Catches immediate VirtualFree / VirtualProtect(PAGE_NOACCESS) without
// 10 ms TTL VirtualQuery storms or kernel AddressCreationLock contention.
inline __declspec(noinline) bool ProbeReadablePages4kNonXmemGuarded(
    UINT64 startVa, UINT64 endExclusive) noexcept
{
    if (startVa < 0x10000ull || startVa >= endExclusive) {
        return false;
    }
    const UINT64 firstPage = startVa & ~0xFFFull;
    const UINT64 lastPage = (endExclusive - 1ull) & ~0xFFFull;
    __try {
        for (UINT64 page = firstPage; ; page += 0x1000ull) {
            const volatile unsigned char sink =
                *reinterpret_cast<const volatile unsigned char*>(static_cast<uintptr_t>(page));
            (void)sink;
            if (page >= lastPage) {
                break;
            }
        }
        return true;
    } __except (pc_compat::uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

struct NonXmemRegionEntry {
    UINT64 regionBase = 0ull;
    UINT64 regionEnd = 0ull;
    uint64_t mappingGen = 0ull;
    uint32_t hitsRemaining = 0u;
};

struct NonXmemRangeMruState {
    static constexpr size_t kMruSlots = 32u;
    std::array<NonXmemRegionEntry, kMruSlots> entries{};
    size_t count = 0u;
};

inline NonXmemRangeMruState& ThreadNonXmemRangeMru() noexcept
{
    static thread_local NonXmemRangeMruState s_mru{};
    return s_mru;
}

inline NonXmemRegionEntry* ThreadNonXmemRegionCache() noexcept
{
    static constexpr size_t kSlots = 4096u;
    static thread_local std::array<NonXmemRegionEntry, kSlots> s_cache{};
    return s_cache.data();
}

inline size_t NonXmemRegionSlotIndex(UINT64 titleVa) noexcept
{
    const UINT64 page64k = titleVa & ~0xFFFFull;
    return static_cast<size_t>((page64k >> 16u) ^ (page64k >> 25u)) & 4095u;
}

// Revalidates a cached non-XMem committed region without ::VirtualQuery syscalls:
// - If MappingGeneration() is unchanged, the region is still outside all XMem
//   placeholder pools, so only zero-syscall hardware PTE read verification is needed.
// - If MappingGeneration() advanced due to unrelated XMem map/unmap traffic, a
//   ~10 ns lock-free QueryUmaRange == 0 check proves [titleVa, endExclusive) is still
//   disjoint from all XMem placeholder pools before hardware PTE read verification.
inline bool VerifyNonXmemEntryHit(
    NonXmemRegionEntry& entry, UINT64 titleVa, UINT64 endExclusive, uint64_t curGen) noexcept
{
    bool nonXmemOk = (entry.mappingGen == curGen);
    if (!nonXmemOk && curGen != 0ull) {
        UINT64 tmpVa = titleVa;
        nonXmemOk = (mapped_identity::QueryUmaRange(
                         titleVa, static_cast<SIZE_T>(endExclusive - titleVa), &tmpVa) == 0u);
    }
    if (nonXmemOk && ProbeReadablePages4kNonXmemGuarded(titleVa, endExclusive)) {
        --entry.hitsRemaining;
        return true;
    }
    entry = {};
    return false;
}

inline bool QueryNonXmemCommittedRangeCached(
    UINT64 titleVa, UINT64 endExclusive, uint64_t curGen) noexcept
{
    if (titleVa >= endExclusive) {
        return false;
    }
    auto& mru = ThreadNonXmemRangeMru();
    for (size_t i = 0u; i < mru.count; ++i) {
        auto& e = mru.entries[i];
        if (e.hitsRemaining > 0u &&
            titleVa >= e.regionBase &&
            endExclusive <= e.regionEnd) {
            if (VerifyNonXmemEntryHit(e, titleVa, endExclusive, curGen)) {
                if (i > 0u) {
                    const NonXmemRegionEntry hit = e;
                    for (size_t j = i; j > 0u; --j) {
                        mru.entries[j] = mru.entries[j - 1u];
                    }
                    mru.entries[0] = hit;
                }
                return true;
            }
            for (size_t j = i + 1u; j < mru.count; ++j) {
                mru.entries[j - 1u] = mru.entries[j];
            }
            --mru.count;
            mru.entries[mru.count] = {};
            ThreadNonXmemRegionCache()[NonXmemRegionSlotIndex(titleVa)] = {};
            return false;
        }
    }
    NonXmemRegionEntry& slot = ThreadNonXmemRegionCache()[NonXmemRegionSlotIndex(titleVa)];
    if (slot.hitsRemaining > 0u &&
        titleVa >= slot.regionBase &&
        endExclusive <= slot.regionEnd) {
        if (VerifyNonXmemEntryHit(slot, titleVa, endExclusive, curGen)) {
            return true;
        }
        return false;
    }
    return false;
}

inline void RecordNonXmemCommittedRange(
    UINT64 titleVa, UINT64 regionBase, UINT64 regionEnd, uint64_t curGen) noexcept
{
    if (regionBase >= regionEnd) {
        return;
    }
    if (mapped_identity::MappingGeneration() != curGen) {
        return;
    }
    constexpr uint32_t kMaxHits = 65536u;
    const NonXmemRegionEntry rec{regionBase, regionEnd, curGen, kMaxHits};
    ThreadNonXmemRegionCache()[NonXmemRegionSlotIndex(titleVa)] = rec;
    auto& mru = ThreadNonXmemRangeMru();
    size_t pos = mru.count;
    for (size_t i = 0u; i < mru.count; ++i) {
        if (mru.entries[i].regionBase == regionBase && mru.entries[i].regionEnd == regionEnd) {
            pos = i;
            break;
        }
    }
    if (pos == mru.count) {
        if (mru.count < NonXmemRangeMruState::kMruSlots) {
            pos = mru.count++;
        } else {
            pos = NonXmemRangeMruState::kMruSlots - 1u;
        }
    }
    for (size_t j = pos; j > 0u; --j) {
        mru.entries[j] = mru.entries[j - 1u];
    }
    mru.entries[0] = rec;
}

} // namespace uma_page_cache_detail

inline UINT64 TranslateScarlettUmaAliasCached(UINT64 titleAddress) noexcept
{
    if (titleAddress < 0x10000ull) {
        return titleAddress;
    }
    uma_page_cache_detail::PageQueryResult res{};
    if (uma_page_cache_detail::QueryUmaPageCached(titleAddress, /*allow4kLookup=*/true, res)) {
        if (res.state == MEM_COMMIT) {
            return static_cast<UINT64>(static_cast<INT64>(titleAddress) + res.cpuDelta);
        }
        return titleAddress;
    }
    return TranslateScarlettUmaAlias(titleAddress);
}

inline pc_compat::uma_upload::UmaRangeProbeResult QueryUmaRangeStateFastCached(
    UINT64 titleVa, size_t bytes) noexcept
{
    if (titleVa >= 0x10000ull && bytes > 0u &&
        static_cast<UINT64>(bytes - 1u) <= UINT64_MAX - titleVa) {
        const UINT64 lastByte = titleVa + static_cast<UINT64>(bytes - 1u);
        const UINT64 firstPage64k = titleVa & ~0xFFFFull;
        const UINT64 lastPage64k = lastByte & ~0xFFFFull;
        const auto probeNonXmemDirect = [&](UINT64 startVa, UINT64 endByte) noexcept
            -> pc_compat::uma_upload::UmaRangeProbeResult {
            const uint64_t curGen = mapped_identity::MappingGeneration();
            if (endByte < UINT64_MAX) {
                const UINT64 endExcl = endByte + 1ull;
                if (uma_page_cache_detail::QueryNonXmemCommittedRangeCached(startVa, endExcl, curGen)) {
                    return pc_compat::uma_upload::UmaRangeProbeResult{MEM_COMMIT, true, startVa};
                }
                DWORD firstState = 0u;
                UINT64 firstBegin = 0ull;
                UINT64 lastEnd = 0ull;
                size_t regCount = 0u;
                bool allReadable = true;
                for (UINT64 cursor = startVa; cursor < endExcl;) {
                    pc_compat::uma_upload_detail::UmaVirtualRegion reg{};
                    const bool valid = pc_compat::uma_upload_detail::QueryUmaVirtualRegion(
                        static_cast<uintptr_t>(cursor), reg);
                    if (regCount == 0u) firstState = reg.state;
                    if (!valid || !reg.readable) {
                        allReadable = false;
                        break;
                    }
                    if (regCount == 0u) firstBegin = static_cast<UINT64>(reg.begin);
                    lastEnd = static_cast<UINT64>(reg.end);
                    ++regCount;
                    cursor = lastEnd;
                }
                if (allReadable && regCount >= 1u) {
                    uma_page_cache_detail::RecordNonXmemCommittedRange(startVa, firstBegin, lastEnd, curGen);
                    return pc_compat::uma_upload::UmaRangeProbeResult{MEM_COMMIT, true, startVa};
                }
                if (regCount >= 1u && firstBegin < lastEnd) {
                    // Partial commit: still cache the valid committed prefix [firstBegin, lastEnd)
                    // so follow-up head/sub-span probes skip redundant ::VirtualQuery syscalls.
                    uma_page_cache_detail::RecordNonXmemCommittedRange(startVa, firstBegin, lastEnd, curGen);
                }
                return pc_compat::uma_upload::UmaRangeProbeResult{firstState, false, startVa};
            }
            return pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(startVa, bytes);
        };
        if (firstPage64k == lastPage64k) {
            const uint64_t curGen = mapped_identity::MappingGeneration();
            if (curGen == 0ull) {
                return probeNonXmemDirect(titleVa, lastByte);
            }
            const bool same4k = ((titleVa >> 12u) == (lastByte >> 12u));
            uma_page_cache_detail::PageQueryResult res{};
            if (uma_page_cache_detail::LookupUmaPage64kTlsOnly(firstPage64k, curGen, res)) {
                if (res.state == MEM_COMMIT) {
                    return pc_compat::uma_upload::UmaRangeProbeResult{
                        MEM_COMMIT, true,
                        static_cast<UINT64>(static_cast<INT64>(titleVa) + res.cpuDelta)};
                }
                if (res.state == 0u) {
                    return probeNonXmemDirect(titleVa, lastByte);
                }
            }
            if (lastByte < UINT64_MAX &&
                uma_page_cache_detail::QueryNonXmemCommittedRangeCached(titleVa, lastByte + 1ull, curGen)) {
                return pc_compat::uma_upload::UmaRangeProbeResult{MEM_COMMIT, true, titleVa};
            }
            if (uma_page_cache_detail::QueryUmaPageCached(titleVa, same4k, res)) {
                if (res.state == MEM_COMMIT && (res.coversFull64k || same4k)) {
                    return pc_compat::uma_upload::UmaRangeProbeResult{
                        MEM_COMMIT, true,
                        static_cast<UINT64>(static_cast<INT64>(titleVa) + res.cpuDelta)};
                }
                if (res.state == MEM_RESERVE && same4k) {
                    return pc_compat::uma_upload::UmaRangeProbeResult{MEM_RESERVE, false, titleVa};
                }
                if (res.state == 0u) {
                    return probeNonXmemDirect(titleVa, lastByte);
                }
            } else if (!same4k) {
                // Partially-mapped 64 KiB XMem page spanning 2..16 x 4 KiB OS pages:
                // check the 4 KiB TLS cache before falling through to VirtualQuery.
                const UINT64 first4k = titleVa & ~0xFFFull;
                const UINT64 last4k = lastByte & ~0xFFFull;
                uma_page_cache_detail::PageQueryResult r0{};
                if (uma_page_cache_detail::QueryUmaPageCached(first4k, /*allow4kLookup=*/true, r0)) {
                    if (r0.state == MEM_RESERVE) {
                        return pc_compat::uma_upload::UmaRangeProbeResult{MEM_RESERVE, false, titleVa};
                    }
                    if (r0.state == MEM_COMMIT) {
                        bool allCommitSameDelta = true;
                        for (UINT64 p4 = first4k + 0x1000ull; p4 <= last4k; p4 += 0x1000ull) {
                            uma_page_cache_detail::PageQueryResult rn{};
                            if (!uma_page_cache_detail::QueryUmaPageCached(p4, /*allow4kLookup=*/true, rn) ||
                                rn.state != MEM_COMMIT || rn.cpuDelta != r0.cpuDelta) {
                                allCommitSameDelta = false;
                                break;
                            }
                        }
                        if (allCommitSameDelta) {
                            return pc_compat::uma_upload::UmaRangeProbeResult{
                                MEM_COMMIT, true,
                                static_cast<UINT64>(static_cast<INT64>(titleVa) + r0.cpuDelta)};
                        }
                    }
                }
            }
        } else if (bytes <= 4u * 1024u * 1024u) {
            // Multi-64 KiB span (up to 64 contiguous 64 KiB pages = 4 MiB, covering the full
            // UmaBufferSlabPool range and large multi-slice texture mip-tails).
            const uint64_t curGen = mapped_identity::MappingGeneration();
            if (curGen == 0ull) {
                return probeNonXmemDirect(titleVa, lastByte);
            }
            if (curGen != 0ull) {
                // 1) Pure TLS 64 KiB XMem hit path first (1 cache line, avoids scanning the
                //    non-XMem MRU for warm XMem placeholder buffers).
                const UINT64 pageCount = ((lastPage64k - firstPage64k) >> 16u) + 1ull;
                bool allNonXmemTls = false;
                if (pageCount <= 64ull) {
                    uma_page_cache_detail::PageQueryResult res0{};
                    if (uma_page_cache_detail::LookupUmaPage64kTlsOnly(firstPage64k, curGen, res0)) {
                        if (res0.state == MEM_COMMIT) {
                            bool allHitSameDelta = true;
                            for (UINT64 i = 1ull; i < pageCount; ++i) {
                                uma_page_cache_detail::PageQueryResult res{};
                                if (!uma_page_cache_detail::LookupUmaPage64kTlsOnly(
                                        firstPage64k + (i << 16u), curGen, res) ||
                                    res.state != MEM_COMMIT || res.cpuDelta != res0.cpuDelta) {
                                    allHitSameDelta = false;
                                    break;
                                }
                            }
                            if (allHitSameDelta) {
                                return pc_compat::uma_upload::UmaRangeProbeResult{
                                    MEM_COMMIT, true,
                                    static_cast<UINT64>(static_cast<INT64>(titleVa) + res0.cpuDelta)};
                            }
                        } else if (res0.state == 0u) {
                            allNonXmemTls = true;
                            for (UINT64 i = 1ull; i < pageCount; ++i) {
                                uma_page_cache_detail::PageQueryResult res{};
                                if (!uma_page_cache_detail::LookupUmaPage64kTlsOnly(
                                        firstPage64k + (i << 16u), curGen, res) ||
                                    res.state != 0u) {
                                    allNonXmemTls = false;
                                    break;
                                }
                            }
                        }
                    }
                }
                // 2) Check non-XMem LRU/direct cache (survives unrelated XMem MappingGeneration
                //    bumps via ~10 ns lock-free QueryUmaRange == 0 + hardware PTE read verify).
                if (lastByte < UINT64_MAX &&
                    uma_page_cache_detail::QueryNonXmemCommittedRangeCached(titleVa, lastByte + 1ull, curGen)) {
                    return pc_compat::uma_upload::UmaRangeProbeResult{MEM_COMMIT, true, titleVa};
                }
                if (allNonXmemTls) {
                    return probeNonXmemDirect(titleVa, lastByte);
                }
                // 3) On any TLS miss (e.g. after MappingGeneration bump), issue ONE bulk
                //    lock-free XMem QueryUmaRange call across the entire span instead of
                //    up to 64 per-page cross-DLL queries.
                UINT64 bulkCpuVa = titleVa;
                const DWORD bulkSt = mapped_identity::QueryUmaRange(titleVa, bytes, &bulkCpuVa);
                if (bulkSt == MEM_COMMIT) {
                    const UINT64 resolved = bulkCpuVa ? bulkCpuVa : titleVa;
                    const INT64 delta = static_cast<INT64>(resolved) - static_cast<INT64>(titleVa);
                    // Cache strictly interior full-64 KiB pages into TLS when mappingGen stayed stable.
                    const UINT64 fullStart = (titleVa + 0xFFFFull) & ~0xFFFFull;
                    const UINT64 fullEnd = (lastByte < UINT64_MAX) ? ((lastByte + 1ull) & ~0xFFFFull) : 0ull;
                    if (fullStart < fullEnd && ((fullEnd - fullStart) >> 16u) <= 16ull &&
                        mapped_identity::MappingGeneration() == curGen) {
                        for (UINT64 pg = fullStart; pg < fullEnd; pg += 0x10000ull) {
                            uma_page_cache_detail::StoreUmaPage64kTls(pg, curGen, delta, MEM_COMMIT);
                        }
                    }
                    return pc_compat::uma_upload::UmaRangeProbeResult{MEM_COMMIT, true, resolved};
                }
                if (bulkSt == MEM_RESERVE) {
                    return pc_compat::uma_upload::UmaRangeProbeResult{MEM_RESERVE, false, titleVa};
                }
                if (bulkSt == 0u) {
                    return probeNonXmemDirect(titleVa, lastByte);
                }
            }
        }
    }
    return pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(titleVa, bytes);
}

// Thread-local cache for equivalent physical spans. The public generation can
// still be frozen while a batch installs new mappings, so require a stable sample.
inline mapped_identity::DirectPhysicalSpan QueryDirectPhysicalSpanCached(
    UINT64 titleVa, SIZE_T bytes) noexcept
{
    if (!titleVa || !bytes) {
        return {};
    }
    UINT64 curGen = 0ull;
    if (!mapped_identity::TryGetStableMappingGeneration(curGen)) {
        return {};
    }
    struct Slot {
        UINT64 titleVa = 0ull;
        UINT64 bytes = 0ull;
        uint64_t mappingGen = 0ull;
        mapped_identity::DirectPhysicalSpan span{};
    };
    static constexpr size_t kSlots = 256u;
    static thread_local std::array<Slot, kSlots> s_cache{};
    const UINT64 h = (titleVa ^ (static_cast<UINT64>(bytes) * 0x9E3779B185EBCA87ull));
    Slot& s = s_cache[static_cast<size_t>((h >> 4u) ^ (h >> 16u)) & (kSlots - 1u)];
    if (s.mappingGen == curGen && s.titleVa == titleVa && s.bytes == static_cast<UINT64>(bytes)) {
        return s.span;
    }
    const auto span = mapped_identity::QueryDirectPhysicalSpan(titleVa, bytes);
    UINT64 afterGen = 0ull;
    if (!mapped_identity::TryGetStableMappingGeneration(afterGen) || afterGen != curGen ||
        (span.Valid() && span.mappingGeneration != curGen)) {
        return {};
    }
    s = Slot{titleVa, static_cast<UINT64>(bytes), curGen, span};
    return span;
}

// Zero-overhead-when-off x-ray sub-breakdown of DecodePendingRawSrvSnapshot /
// DecodePendingRawUavSnapshot (written to <PC_COMPAT_TELEMETRY_FILE>.pend_dec_xray.txt
// only when PhaseProfileEnabled() is active).
struct PendDecXrayCounters {
    std::atomic<bool> enabled{false};
    std::atomic<UINT64> lastFlushTickMs{0ull};
    std::atomic<UINT64> srvTotalCnt{0ull}, srvTotalTicks{0ull};
    std::atomic<UINT64> decodeRawSrvCnt{0ull}, decodeRawSrvTicks{0ull};
    std::atomic<UINT64> unalignCnt{0ull}, unalignTicks{0ull};
    std::atomic<UINT64> bufRegCnt{0ull}, bufRegTicks{0ull};
    std::atomic<UINT64> bufProbeCnt{0ull}, bufProbeTicks{0ull};
    std::atomic<UINT64> bufSlabCnt{0ull}, bufSlabTicks{0ull};
    std::atomic<UINT64> bufSlabExHitCnt{0ull}, bufSlabCovHitCnt{0ull}, bufSlabLargeCovHitCnt{0ull}, bufSlabMissCnt{0ull};
    std::atomic<UINT64> bufSlabMissNoEntry{0ull}, bufSlabMissDeadSlab{0ull};
    std::atomic<UINT64> bufSlabMissSampleDiff{0ull}, bufSlabMissDigestDiff{0ull};
    std::atomic<UINT64> bufSlabStaticSlabsUsed{0ull}, bufSlabDynDetached{0ull}, bufSlabCoalescePromotes{0ull};
    std::atomic<UINT64> bufSlabAllocTicks{0ull}, bufSlabCopyTicks{0ull};
    std::atomic<UINT64> bufUpCnt{0ull}, bufUpTicks{0ull}, bufUpHitCnt{0ull};
    std::atomic<UINT64> bufTagCnt{0ull}, bufTagTicks{0ull};
    std::atomic<UINT64> texRegCnt{0ull}, texRegTicks{0ull};
    std::atomic<UINT64> texDefCnt{0ull}, texDefTicks{0ull};
    std::atomic<UINT64> texImmCnt{0ull}, texImmTicks{0ull};
    std::atomic<UINT64> texPhCnt{0ull}, texPhTicks{0ull};
    std::atomic<UINT64> ensNatCnt{0ull}, ensNatTicks{0ull};
    std::atomic<UINT64> srvReconCnt{0ull}, srvReconTicks{0ull};
    std::atomic<UINT64> uavTotalCnt{0ull}, uavTotalTicks{0ull};
    std::atomic<UINT64> uavFastBufCnt{0ull};
    std::atomic<UINT64> uavMatCnt{0ull}, uavMatTicks{0ull};
    std::atomic<UINT64> uavShdCnt{0ull}, uavShdTicks{0ull};
    std::atomic<UINT64> uavReconCnt{0ull}, uavReconTicks{0ull};
};

inline PendDecXrayCounters& GetPendDecXrayCounters() noexcept
{
    static PendDecXrayCounters s_counters{};
    return s_counters;
}

inline INT64 QueryPendDecQpcNow() noexcept
{
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline void FlushPendDecXrayFileIfDue(bool force = false) noexcept
{
    auto& c = GetPendDecXrayCounters();
    if (!c.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const UINT64 nowMs = ::GetTickCount64();
    UINT64 prevMs = c.lastFlushTickMs.load(std::memory_order_relaxed);
    if (!force && prevMs != 0ull && nowMs >= prevMs && (nowMs - prevMs) < 2000ull) {
        return;
    }
    if (!force && !c.lastFlushTickMs.compare_exchange_strong(prevMs, nowMs, std::memory_order_acq_rel)) {
        return;
    }
    wchar_t path[1024]{};
    constexpr wchar_t kSuffix[] = L".pend_dec_xray.txt";
    constexpr DWORD kCap = static_cast<DWORD>(std::size(path) - std::size(kSuffix));
    const DWORD len = ::GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", path, kCap);
    if (len == 0u || len >= kCap) {
        return;
    }
    static const double kInvFreqMs = []() noexcept -> double {
        LARGE_INTEGER f{};
        ::QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0LL) ? (1000.0 / static_cast<double>(f.QuadPart)) : 0.0;
    }();
    const auto ms = [&](const std::atomic<UINT64>& a) noexcept -> double {
        return static_cast<double>(a.load(std::memory_order_relaxed)) * kInvFreqMs;
    };
    const auto cnt = [&](const std::atomic<UINT64>& a) noexcept -> unsigned long long {
        return static_cast<unsigned long long>(a.load(std::memory_order_relaxed));
    };
    char buf[1536]{};
    const int n = std::snprintf(
        buf, sizeof(buf),
        "[pc_compat][pend_dec_xray] srv(tot=%.2fms/%llu rawDec=%.2fms/%llu unal=%.2fms/%llu "
        "bufReg=%.2fms/%llu bufPrb=%.2fms/%llu bufSlab=%.2fms/%llu[ex=%llu cov=%llu lcov=%llu miss=%llu"
        "(noEnt=%llu dead=%llu samp=%llu dig=%llu) statSlabs=%llu dynDet=%llu prom=%llu alloc=%.2fms copy=%.2fms] "
        "bufUp=%.2fms/%llu[hit=%llu] bufTag=%.2fms/%llu "
        "texReg=%.2fms/%llu texDef=%.2fms/%llu texImm=%.2fms/%llu texPh=%.2fms/%llu "
        "ensNat=%.2fms/%llu recon=%.2fms/%llu) "
        "uav(tot=%.2fms/%llu fastBuf=%llu mat=%.2fms/%llu shd=%.2fms/%llu recon=%.2fms/%llu)\n",
        ms(c.srvTotalTicks), cnt(c.srvTotalCnt),
        ms(c.decodeRawSrvTicks), cnt(c.decodeRawSrvCnt),
        ms(c.unalignTicks), cnt(c.unalignCnt),
        ms(c.bufRegTicks), cnt(c.bufRegCnt),
        ms(c.bufProbeTicks), cnt(c.bufProbeCnt),
        ms(c.bufSlabTicks), cnt(c.bufSlabCnt),
        cnt(c.bufSlabExHitCnt), cnt(c.bufSlabCovHitCnt), cnt(c.bufSlabLargeCovHitCnt), cnt(c.bufSlabMissCnt),
        cnt(c.bufSlabMissNoEntry), cnt(c.bufSlabMissDeadSlab),
        cnt(c.bufSlabMissSampleDiff), cnt(c.bufSlabMissDigestDiff),
        cnt(c.bufSlabStaticSlabsUsed), cnt(c.bufSlabDynDetached), cnt(c.bufSlabCoalescePromotes),
        ms(c.bufSlabAllocTicks), ms(c.bufSlabCopyTicks),
        ms(c.bufUpTicks), cnt(c.bufUpCnt), cnt(c.bufUpHitCnt),
        ms(c.bufTagTicks), cnt(c.bufTagCnt),
        ms(c.texRegTicks), cnt(c.texRegCnt),
        ms(c.texDefTicks), cnt(c.texDefCnt),
        ms(c.texImmTicks), cnt(c.texImmCnt),
        ms(c.texPhTicks), cnt(c.texPhCnt),
        ms(c.ensNatTicks), cnt(c.ensNatCnt),
        ms(c.srvReconTicks), cnt(c.srvReconCnt),
        ms(c.uavTotalTicks), cnt(c.uavTotalCnt), cnt(c.uavFastBufCnt),
        ms(c.uavMatTicks), cnt(c.uavMatCnt),
        ms(c.uavShdTicks), cnt(c.uavShdCnt),
        ms(c.uavReconTicks), cnt(c.uavReconCnt));
    if (n <= 0) {
        return;
    }
    std::memcpy(path + len, kSuffix, sizeof(kSuffix));
    HANDLE file = ::CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        const DWORD writeLen = static_cast<DWORD>((std::min)(static_cast<size_t>(n), sizeof(buf) - 1u));
        DWORD written = 0u;
        ::WriteFile(file, buf, writeLen, &written, nullptr);
        ::CloseHandle(file);
    }
}

inline BufferPrePeekHint& ThreadLocalBufferPrePeekHint() noexcept
{
    static thread_local BufferPrePeekHint s_hint{};
    return s_hint;
}

class ScopedBufferPrePeekHint final {
public:
    explicit ScopedBufferPrePeekHint(const BufferPrePeekHint& next) noexcept
        : prev_(ThreadLocalBufferPrePeekHint())
    {
        ThreadLocalBufferPrePeekHint() = next;
    }
    ~ScopedBufferPrePeekHint() noexcept
    {
        ThreadLocalBufferPrePeekHint() = prev_;
    }
    ScopedBufferPrePeekHint(const ScopedBufferPrePeekHint&) = delete;
    ScopedBufferPrePeekHint& operator=(const ScopedBufferPrePeekHint&) = delete;
private:
    BufferPrePeekHint prev_{};
};

inline bool ReadUmaMemorySafe(UINT64 addr, size_t totalBytes, std::vector<std::byte>& outBuf) noexcept
{
    if (!addr || !totalBytes || addr > UINT64_MAX - static_cast<UINT64>(totalBytes)) {
        return false;
    }
    try {
        outBuf.assign(totalBytes, std::byte{0});
    } catch (...) {
        return false;
    }
    if (pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(addr, outBuf.data(), totalBytes)) {
        return true;
    }
    // Partial commit fallback: copy every readable MEM_COMMIT region intersecting [addr, addr + totalBytes).
    // Prefer lock-free xmem/UMA 64 KiB slice checks and fall back to VirtualQuery ONLY for non-xmem regions.
    constexpr UINT64 kXmemSliceBytes = 65536ull;
    const HANDLE proc = GetCurrentProcess();
    UINT64 cursor = addr;
    const UINT64 end = addr + static_cast<UINT64>(totalBytes);
    bool anyRead = false;
    while (cursor < end) {
        const UINT64 nextAligned = (cursor & ~(kXmemSliceBytes - 1ull)) + kXmemSliceBytes;
        const UINT64 sliceEnd = (nextAligned > cursor) ? (std::min)(end, nextAligned) : end;
        const size_t sliceLen = static_cast<size_t>(sliceEnd - cursor);
        const auto probe = QueryUmaRangeStateFastCached(cursor, sliceLen);
        if (probe.readable && probe.cpuVa != 0ull) {
            const size_t dstOff = static_cast<size_t>(cursor - addr);
            if (pc_compat::uma_upload::CopyProbedUmaBytes(
                    cursor, probe, outBuf.data() + dstOff, sliceLen)) {
                anyRead = true;
            }
            cursor = sliceEnd;
            continue;
        }
        if (probe.state == MEM_RESERVE) {
            cursor = sliceEnd;
            continue;
        }
        pc_compat::uma_upload_detail::UmaVirtualRegion region{};
        if (!pc_compat::uma_upload_detail::QueryUmaVirtualRegion(static_cast<uintptr_t>(cursor), region)) {
            break;
        }
        const UINT64 chunkEnd = (std::min)(end, static_cast<UINT64>(region.end));
        if (region.readable) {
            const size_t dstOff = static_cast<size_t>(cursor - addr);
            const size_t chunkLen = static_cast<size_t>(chunkEnd - cursor);
            SIZE_T got = 0;
            if (ReadProcessMemory(proc, reinterpret_cast<const void*>(static_cast<UINT_PTR>(cursor)),
                                  outBuf.data() + dstOff, chunkLen, &got) && got > 0u) {
                anyRead = true;
            }
        }
        cursor = chunkEnd;
    }
    return anyRead;
}

} // namespace pc_compat::srv_backing
