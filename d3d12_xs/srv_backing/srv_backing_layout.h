#pragma once

#include "../../xmem/xmem_region_metadata.h"
#include "../../common/rdna2/rdna2_tiling.h"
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

namespace uma_page_cache_detail = pc_compat::uma_upload_detail;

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
    if (!titleVa || !bytes || bytes > UINTPTR_MAX - titleVa) return {};
    const UINT64 end = titleVa + bytes;
    const UINT64 lastByte = end - 1ull;
    const UINT64 firstPage64k = titleVa & ~0xFFFFull;
    const UINT64 lastPage64k = lastByte & ~0xFFFFull;
    const auto api = mapped_identity::Resolve();
    const auto generation = uma_page_cache_detail::ObserveUmaProbeGeneration(api);

    const auto probeNative = [&]() noexcept -> pc_compat::uma_upload::UmaRangeProbeResult {
        bool readable = false;
        const DWORD state = uma_page_cache_detail::QueryNonXmemCommittedRange(titleVa, end, api, generation, readable);
        return {state, readable, titleVa};
    };
    const auto probePage = [&](const uma_page_cache_detail::PageQueryResult& page) noexcept
        -> pc_compat::uma_upload::UmaRangeProbeResult {
        if (page.state == MEM_COMMIT) {
            return {MEM_COMMIT, true, static_cast<UINT64>(static_cast<INT64>(titleVa) + page.cpuDelta)};
        }
        if (page.state == MEM_RESERVE) return {MEM_RESERVE, false, titleVa};
        return probeNative();
    };
    const bool canCachePages = api.queryUmaRange && generation.valid;
    uma_page_cache_detail::PageQueryResult firstPage{};
    const bool firstPageCached = canCachePages &&
        uma_page_cache_detail::LookupUmaPage64kTlsOnly(firstPage64k, generation.value, firstPage);
    if (firstPageCached && firstPage64k == lastPage64k && firstPage.state == MEM_COMMIT) {
        return probePage(firstPage);
    }
    if (uma_page_cache_detail::QueryNonXmemCommittedRangeCached(titleVa, end, api, generation, true)) {
        return {MEM_COMMIT, true, titleVa};
    }
    if (canCachePages && firstPage64k == lastPage64k) {
        if (firstPageCached) return probePage(firstPage);
        const bool same4k = (titleVa >> 12u) == (lastByte >> 12u);
        if (uma_page_cache_detail::QueryUmaPageCached(titleVa, same4k, firstPage, api, generation)) {
            return probePage(firstPage);
        }
    } else if (firstPageCached) {
        // Reuse a full 64 KiB alias proof across the contiguous pages that
        // are already present in this cache. A miss goes to one bulk query.
        auto nextPage = firstPage64k;
        while (nextPage != lastPage64k) {
            nextPage += 0x10000ull;
            uma_page_cache_detail::PageQueryResult page{};
            if (!uma_page_cache_detail::LookupUmaPage64kTlsOnly(nextPage, generation.value, page) ||
                page.state != firstPage.state || page.cpuDelta != firstPage.cpuDelta) break;
            if (nextPage == lastPage64k) return probePage(firstPage);
        }
    }
    if (api.queryUmaRange) {
        UINT64 cpuVa = titleVa;
        const DWORD state = api.queryUmaRange(titleVa, bytes, &cpuVa);
        if (state == MEM_RESERVE) return {state, false, titleVa};
        if (state == MEM_COMMIT) {
            const UINT64 resolved = cpuVa ? cpuVa : titleVa;
            const INT64 delta = static_cast<INT64>(resolved) - static_cast<INT64>(titleVa);
            const UINT64 fullBegin = ((titleVa - 1ull) | 0xFFFFull) + 1ull;
            const UINT64 fullEnd = end & ~0xFFFFull;
            // Seed small complete-page runs for following descriptor decodes.
            // The bound limits cache churn only; the bulk proof covers every byte.
            if (fullBegin != 0ull && fullBegin < fullEnd && ((fullEnd - fullBegin) >> 16u) <= 16ull &&
                uma_page_cache_detail::IsUmaProbeGenerationCurrent(api, generation)) {
                for (UINT64 page = fullBegin; page < fullEnd; page += 0x10000ull) {
                    uma_page_cache_detail::StoreUmaPage64kTls(page, generation.value, delta, MEM_COMMIT);
                }
            }
            return {state, true, resolved};
        }
    }
    return probeNative();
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
