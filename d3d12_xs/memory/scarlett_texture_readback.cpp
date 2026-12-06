#include "scarlett_texture_readback.h"
#include "scarlett_mapped_identity.h"

#include "scarlett_write_watch_journal.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../scarlett_resource_proxy.h"
#include "../uma_upload/uma_upload_memory.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <limits>
#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#include <intrin.h>
#include <smmintrin.h>
#endif

namespace pc_compat {
namespace {

struct PlacedReadbackFormatInfo {
    UINT pixelBytes = 0u;
    DXGI_FORMAT family = DXGI_FORMAT_UNKNOWN;
    UINT planeCount = 1u;
    UINT requiredPlane = 0u;
    bool isTypeless = false;
    bool isPlaneView = false;
};

bool ClassifyPlacedReadbackFormat(DXGI_FORMAT fmt, PlacedReadbackFormatInfo& out) noexcept
{
    out = {};
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        out = {16u, DXGI_FORMAT_R32G32B32A32_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        out = {16u, DXGI_FORMAT_R32G32B32A32_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
        out = {12u, DXGI_FORMAT_R32G32B32_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        out = {12u, DXGI_FORMAT_R32G32B32_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        out = {8u, DXGI_FORMAT_R16G16B16A16_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        out = {8u, DXGI_FORMAT_R16G16B16A16_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R32G32_TYPELESS:
        out = {8u, DXGI_FORMAT_R32G32_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        out = {8u, DXGI_FORMAT_R32G32_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        out = {4u, DXGI_FORMAT_R32G8X24_TYPELESS, 2u, 0u, true, false};
        return true;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        out = {4u, DXGI_FORMAT_R32G8X24_TYPELESS, 2u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        out = {4u, DXGI_FORMAT_R32G8X24_TYPELESS, 2u, 0u, false, true};
        return true;
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        out = {1u, DXGI_FORMAT_R32G8X24_TYPELESS, 2u, 1u, false, true};
        return true;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        out = {4u, DXGI_FORMAT_R10G10B10A2_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
        out = {4u, DXGI_FORMAT_R10G10B10A2_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R11G11B10_FLOAT:
        out = {4u, DXGI_FORMAT_R11G11B10_FLOAT, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        out = {4u, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        out = {4u, DXGI_FORMAT_R8G8B8A8_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
        out = {4u, DXGI_FORMAT_R8G8B8A8_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        out = {4u, DXGI_FORMAT_B8G8R8A8_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        out = {4u, DXGI_FORMAT_B8G8R8A8_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        out = {4u, DXGI_FORMAT_B8G8R8X8_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        out = {4u, DXGI_FORMAT_B8G8R8X8_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R16G16_TYPELESS:
        out = {4u, DXGI_FORMAT_R16G16_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
        out = {4u, DXGI_FORMAT_R16G16_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R32_TYPELESS:
        out = {4u, DXGI_FORMAT_R32_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
        out = {4u, DXGI_FORMAT_R32_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R24G8_TYPELESS:
        out = {4u, DXGI_FORMAT_R24G8_TYPELESS, 2u, 0u, true, false};
        return true;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        out = {4u, DXGI_FORMAT_R24G8_TYPELESS, 2u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        out = {4u, DXGI_FORMAT_R24G8_TYPELESS, 2u, 0u, false, true};
        return true;
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        out = {1u, DXGI_FORMAT_R24G8_TYPELESS, 2u, 1u, false, true};
        return true;
    case DXGI_FORMAT_R8G8_TYPELESS:
        out = {2u, DXGI_FORMAT_R8G8_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        out = {2u, DXGI_FORMAT_R8G8_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R16_TYPELESS:
        out = {2u, DXGI_FORMAT_R16_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
        out = {2u, DXGI_FORMAT_R16_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_B5G6R5_UNORM:
        out = {2u, DXGI_FORMAT_B5G6R5_UNORM, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_B5G5R5A1_UNORM:
        out = {2u, DXGI_FORMAT_B5G5R5A1_UNORM, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        out = {2u, DXGI_FORMAT_B4G4R4A4_UNORM, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R8_TYPELESS:
        out = {1u, DXGI_FORMAT_R8_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        out = {1u, DXGI_FORMAT_R8_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_A8_UNORM:
        out = {1u, DXGI_FORMAT_A8_UNORM, 1u, 0u, false, false};
        return true;
    default:
        return false;
    }
}

struct ReadbackTelemetryAtomics {
    std::atomic<UINT64> queued{0ull};
    std::atomic<UINT64> published{0ull};
    std::atomic<UINT64> publishedBytes{0ull};
    std::atomic<UINT64> droppedRemap{0ull};
    std::atomic<UINT64> failed{0ull};
    std::atomic<UINT64> rejectedTooLarge{0ull};
    std::atomic<UINT64> profMapTicks{0ull};
    std::atomic<UINT64> profDiffTicks{0ull};
    std::atomic<UINT64> profVerifyTicks{0ull};
    std::atomic<UINT64> profVerifyDisarmTicks{0ull};
    std::atomic<UINT64> profVerifyIdentityTicks{0ull};
    std::atomic<UINT64> profVerifyVqTicks{0ull};
    std::atomic<UINT64> profWriteTicks{0ull};
};

ReadbackTelemetryAtomics& GlobalReadbackTelemetry() noexcept
{
    static ReadbackTelemetryAtomics s_stats{};
    return s_stats;
}

bool IsReadbackProfEnabled() noexcept
{
    static const bool s_enabled = []() noexcept -> bool {
        char buf[16]{};
        const DWORD len = ::GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_PHASE_PROFILE", buf, static_cast<DWORD>(sizeof(buf)));
        return (len > 0u && buf[0] != '0');
    }();
    return s_enabled;
}

UINT64 ReadbackQpcNow() noexcept
{
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return static_cast<UINT64>(li.QuadPart);
}

struct CachedCpuAccessRegion {
    UINT64 base = 0ull;
    UINT64 end = 0ull;
    bool writable = false;
    bool privateNoGuard = false;
};

bool VerifyCpuRangeAccessCached(
    UINT64 cpuStart,
    UINT64 bytes,
    bool requireWritable,
    CachedCpuAccessRegion& cache,
    bool* outAllPrivateNoGuard = nullptr) noexcept
{
    if (cpuStart < 0x10000ull || bytes == 0ull || bytes > UINTPTR_MAX - cpuStart) {
        if (outAllPrivateNoGuard) {
            *outAllPrivateNoGuard = false;
        }
        return false;
    }
    const UINT64 end = cpuStart + bytes;
    if (cpuStart >= cache.base && end <= cache.end && (!requireWritable || cache.writable)) {
        if (outAllPrivateNoGuard && !cache.privateNoGuard) {
            *outAllPrivateNoGuard = false;
        }
        return true;
    }
    for (UINT64 cur = cpuStart; cur < end; ) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!::VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(cur)), &mbi, sizeof(mbi)) ||
            mbi.State != MEM_COMMIT) {
            if (outAllPrivateNoGuard) {
                *outAllPrivateNoGuard = false;
            }
            return false;
        }
        const bool isWritable = mapped_identity::IsProtectionWritable(mbi.Protect);
        if (requireWritable ? !isWritable : !mapped_identity::IsProtectionReadable(mbi.Protect)) {
            if (outAllPrivateNoGuard) {
                *outAllPrivateNoGuard = false;
            }
            return false;
        }
        const UINT64 base = reinterpret_cast<UINT_PTR>(mbi.BaseAddress);
        if (mbi.RegionSize > UINTPTR_MAX - base || base + mbi.RegionSize <= cur) {
            if (outAllPrivateNoGuard) {
                *outAllPrivateNoGuard = false;
            }
            return false;
        }
        const UINT64 regionEnd = base + mbi.RegionSize;
        const bool isPrivateNoGuard =
            (mbi.Type == MEM_PRIVATE) && ((mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) == 0u);
        cache.base = base;
        cache.end = regionEnd;
        cache.writable = isWritable;
        cache.privateNoGuard = isPrivateNoGuard;
        if (outAllPrivateNoGuard && !isPrivateNoGuard) {
            *outAllPrivateNoGuard = false;
        }
        cur = (std::min)(end, regionEnd);
    }
    return true;
}

// Zero-syscall hardware PTE writability probe for MEM_PRIVATE readback targets.
// Executes an atomic no-op RMW (_InterlockedOr8(..., 0)) on each distinct 4 KiB page
// inside SEH before any payload byte is written:
// - Zero bit modifications and race-free with concurrent CPU writers on x86-64.
// - Traps immediately on PAGE_READONLY, PAGE_NOACCESS, MEM_RESERVE, or MEM_FREE.
// - Eliminates kernel EPROCESS::AddressCreationLock stalls from ::VirtualQuery.
__declspec(noinline) bool ProbeWritablePages4kGuarded(UINT64 cpuStart, UINT64 bytes) noexcept
{
    if (cpuStart < 0x10000ull || bytes == 0ull || bytes > UINTPTR_MAX - cpuStart) {
        return false;
    }
    const UINT64 firstPage = cpuStart & ~0xFFFull;
    const UINT64 lastPage = (cpuStart + bytes - 1ull) & ~0xFFFull;
    __try {
        for (UINT64 page = firstPage; ; page += 0x1000ull) {
            static_cast<void>(_InterlockedOr8(
                reinterpret_cast<volatile char*>(static_cast<UINT_PTR>(page)), 0));
            if (page >= lastPage) {
                break;
            }
        }
        return true;
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

UINT64 ResolveCpuVaWithoutVirtualQuery(
    const mapped_identity::Api& api,
    UINT64 rawStart,
    UINT64 chunk) noexcept
{
    if (rawStart < 0x10000ull || chunk == 0ull) {
        return 0ull;
    }
    UINT64 target = rawStart;
    if (api.queryUmaRange) {
        const DWORD state = api.queryUmaRange(rawStart, static_cast<SIZE_T>(chunk), &target);
        if (state == MEM_RESERVE) {
            return 0ull;
        }
        if (state != MEM_COMMIT) {
            target = rawStart;
        } else if (!target) {
            return 0ull;
        }
    }
    return target;
}

struct XMemCompatWriteRunAbi {
    UINT64 offsetInPage;
    const void* src;
    SIZE_T bytes;
};

struct XMemCompatPageIdentityEntryAbi {
    UINT64 cpuVa;
    UINT64 physicalPfn;
};

using WriteMappedCheckedRunsFn = BOOL(WINAPI*)(
    UINT64 pageTitleVa, UINT64 pageCpuVa, UINT64 pageIdentity, SIZE_T pageSpanBytes,
    const XMemCompatWriteRunAbi* runs, SIZE_T runCount);
using CommitMappedRangeFn = BOOL(WINAPI*)(UINT64 cpuVa, SIZE_T bytes);
using QueryMappedIdentityRangeFn = BOOL(WINAPI*)(
    UINT64 startTitleVa, SIZE_T totalBytes,
    XMemCompatPageIdentityEntryAbi* outPages, UINT32 maxPages,
    UINT32* outPageCount, UINT64* outMappingGen);
using QuerySectionRangeEpochFn = BOOL(WINAPI*)(
    UINT64 startVa, SIZE_T totalBytes, ReadbackSectionRangeEpoch* outEpoch);
using IsSectionRangeUnchangedFn = BOOL(WINAPI*)(const ReadbackSectionRangeEpoch* token);

struct ReadbackXmemExtraApi {
    WriteMappedCheckedRunsFn writeRuns = nullptr;
    CommitMappedRangeFn commitMappedRange = nullptr;
    QueryMappedIdentityRangeFn queryIdentityRange = nullptr;
    QuerySectionRangeEpochFn querySectionEpoch = nullptr;
    IsSectionRangeUnchangedFn isSectionRangeUnchanged = nullptr;
};

using WriteLeasedPhysicalRangeRunsFn = decltype(&XMemCompatWriteLeasedPhysicalRangeRuns);

WriteLeasedPhysicalRangeRunsFn ResolveLeasedPhysicalWriter() noexcept
{
    // Each owning layout lease keeps this module loaded through completion.
    const HMODULE module = GetModuleHandleW(L"xmem.dll");
    return module ? reinterpret_cast<WriteLeasedPhysicalRangeRunsFn>(
        GetProcAddress(module, "XMemCompatWriteLeasedPhysicalRangeRuns")) : nullptr;
}

ReadbackXmemExtraApi ResolveReadbackXmemExtraApi() noexcept
{
    static std::atomic<WriteMappedCheckedRunsFn> s_writeRuns{nullptr};
    static std::atomic<CommitMappedRangeFn> s_commitMapped{nullptr};
    static std::atomic<QueryMappedIdentityRangeFn> s_queryRange{nullptr};
    static std::atomic<QuerySectionRangeEpochFn> s_querySecEpoch{nullptr};
    static std::atomic<IsSectionRangeUnchangedFn> s_isSecUnchanged{nullptr};
    static std::atomic<HMODULE> s_checkedMod{nullptr};
    auto wr = s_writeRuns.load(std::memory_order_acquire);
    auto cm = s_commitMapped.load(std::memory_order_acquire);
    auto qr = s_queryRange.load(std::memory_order_acquire);
    auto qse = s_querySecEpoch.load(std::memory_order_acquire);
    auto isu = s_isSecUnchanged.load(std::memory_order_acquire);
    if (!wr || !cm || !qr || !qse || !isu) {
        if (const HMODULE mod = ::GetModuleHandleW(L"xmem.dll")) {
            if (mod != s_checkedMod.load(std::memory_order_acquire)) {
                if (!wr) {
                    wr = reinterpret_cast<WriteMappedCheckedRunsFn>(
                        ::GetProcAddress(mod, "XMemCompatWriteMappedCheckedRuns"));
                    if (wr) {
                        s_writeRuns.store(wr, std::memory_order_release);
                    }
                }
                if (!cm) {
                    cm = reinterpret_cast<CommitMappedRangeFn>(
                        ::GetProcAddress(mod, "XMemCompatCommitMappedRange"));
                    if (cm) {
                        s_commitMapped.store(cm, std::memory_order_release);
                    }
                }
                if (!qr) {
                    qr = reinterpret_cast<QueryMappedIdentityRangeFn>(
                        ::GetProcAddress(mod, "XMemCompatQueryMappedIdentityRange"));
                    if (qr) {
                        s_queryRange.store(qr, std::memory_order_release);
                    }
                }
                if (!qse) {
                    qse = reinterpret_cast<QuerySectionRangeEpochFn>(
                        ::GetProcAddress(mod, "XMemCompatQuerySectionRangeEpoch"));
                    if (qse) {
                        s_querySecEpoch.store(qse, std::memory_order_release);
                    }
                }
                if (!isu) {
                    isu = reinterpret_cast<IsSectionRangeUnchangedFn>(
                        ::GetProcAddress(mod, "XMemCompatIsSectionRangeUnchanged"));
                    if (isu) {
                        s_isSecUnchanged.store(isu, std::memory_order_release);
                    }
                }
                s_checkedMod.store(mod, std::memory_order_release);
            }
        }
    }
    return {wr, cm, qr, qse, isu};
}

bool CapturePhysicalIdentityWithApi(
    const mapped_identity::Api& api,
    UINT64 raw,
    UINT64 cpu,
    UINT64 bytes,
    UINT64& pfn) noexcept
{
    pfn = 0;
    if (!api.query || !api.write) {
        // An older xmem cannot promise physical lifetime safety.
        return !GetModuleHandleW(L"xmem.dll");
    }
    return api.query(raw, cpu, static_cast<SIZE_T>(bytes), &pfn) >= 0;
}

bool VerifyReadbackSubSpanStillMappedWritable(
    const mapped_identity::Api& api,
    const ReadbackXmemExtraApi& extraApi,
    UINT64 fullDestRawStart,
    UINT64 subRawStart,
    UINT64 subSpanBytes,
    std::span<const ReadbackPageSnapshot> expectedCpuPages,
    UINT64 capturedMappingGen,
    bool capturedAllPrivateMem = false,
    bool requireWritable = true,
    bool profEnabled = false,
    UINT64* outIdTicks = nullptr,
    UINT64* outVqTicks = nullptr) noexcept
{
    if (fullDestRawStart < 0x10000ull || subRawStart < fullDestRawStart ||
        subSpanBytes == 0ull || subSpanBytes - 1ull > UINTPTR_MAX - subRawStart) {
        return false;
    }
    const UINT64 curMapGen = api.mappingGen ? static_cast<UINT64>(api.mappingGen()) : 0ull;
    const bool xmemGenUnchanged = (capturedMappingGen != 0ull && curMapGen == capturedMappingGen);
    CachedCpuAccessRegion accessCache{};

    const auto checkCpuWritable = [&](UINT64 expectedVa, UINT64 chunk, UINT64 physicalPfn) noexcept -> bool {
        if (!requireWritable) {
            return true;
        }
        // XMem physical pages (physicalPfn != 0) are atomically identity-verified and
        // SEH-guarded inside XMemCompatWriteMappedChecked[Runs] (and RO-guard was just
        // disarmed above). MEM_PRIVATE targets use a zero-syscall hardware PTE write probe
        // (_InterlockedOr8(..., 0) per 4 KiB page) to eliminate ::VirtualQuery stalls.
        if (physicalPfn != 0ull && api.write != nullptr) {
            return true;
        }
        const UINT64 vqStart = (profEnabled && outVqTicks) ? ReadbackQpcNow() : 0ull;
        const bool ok = (physicalPfn == 0ull && capturedAllPrivateMem)
            ? ProbeWritablePages4kGuarded(expectedVa, chunk)
            : VerifyCpuRangeAccessCached(expectedVa, chunk, /*requireWritable=*/true, accessCache);
        if (profEnabled && outVqTicks) {
            *outVqTicks += (ReadbackQpcNow() - vqStart);
        }
        return ok;
    };

    // Batched single-lock (or lock-free for non-pool MEM_PRIVATE) identity verification
    // across 64-page chunks, eliminating per-page mappingLock + physicalLock loops.
    const UINT64 subPageCount64 =
        (((subRawStart + subSpanBytes - 1ull) >> 16u) - (subRawStart >> 16u)) + 1ull;
    constexpr UINT32 kMaxBatchIdentityPages = 64u;
    if (!xmemGenUnchanged && extraApi.queryIdentityRange &&
        subPageCount64 > 0ull && subSpanBytes <= (std::numeric_limits<SIZE_T>::max)()) {
        XMemCompatPageIdentityEntryAbi batchEntries[kMaxBatchIdentityPages]{};
        UINT64 cur = subRawStart;
        UINT64 rem = subSpanBytes;
        while (rem > 0ull) {
            const UINT64 curPageIdx = cur >> 16u;
            const UINT64 maxEndForBatch = ((curPageIdx + kMaxBatchIdentityPages) << 16u);
            const UINT64 batchBytes = (maxEndForBatch > cur)
                ? (std::min)(rem, maxEndForBatch - cur)
                : rem;
            const UINT64 expectedBatchPages =
                (((cur + batchBytes - 1ull) >> 16u) - curPageIdx) + 1ull;
            UINT32 gotPages = 0u;
            UINT64 batchGen = 0ull;
            const UINT64 idStart = (profEnabled && outIdTicks) ? ReadbackQpcNow() : 0ull;
            const BOOL qOk = extraApi.queryIdentityRange(
                cur, static_cast<SIZE_T>(batchBytes),
                batchEntries, kMaxBatchIdentityPages, &gotPages, &batchGen);
            if (profEnabled && outIdTicks) {
                *outIdTicks += (ReadbackQpcNow() - idStart);
            }
            if (!qOk || gotPages != static_cast<UINT32>(expectedBatchPages)) {
                return false;
            }
            for (UINT32 i = 0u; i < gotPages; ++i) {
                const UINT64 chunk = (std::min)(rem, 0x10000ull - (cur & 0xFFFFull));
                const UINT64 pageIndex64 = (cur >> 16u) - (fullDestRawStart >> 16u);
                if (pageIndex64 >= expectedCpuPages.size()) {
                    return false;
                }
                const auto& saved = expectedCpuPages[static_cast<size_t>(pageIndex64)];
                const UINT64 pageStart = (std::max)(fullDestRawStart, cur & ~0xFFFFull);
                const UINT64 expectedVa = saved.cpuVa + (cur - pageStart);
                const UINT64 expectedPfn = saved.physicalPfn
                    ? (saved.physicalPfn + ((cur >> 12u) - (pageStart >> 12u)))
                    : 0ull;
                if (batchEntries[i].cpuVa != expectedVa || batchEntries[i].physicalPfn != expectedPfn) {
                    return false;
                }
                if (!checkCpuWritable(expectedVa, chunk, saved.physicalPfn)) {
                    return false;
                }
                cur += chunk;
                rem -= chunk;
            }
        }
        return true;
    }

    UINT64 cur = subRawStart;
    UINT64 rem = subSpanBytes;
    while (rem > 0ull) {
        const UINT64 chunk = (std::min)(rem, 0x10000ull - (cur & 0xFFFFull));
        const UINT64 pageIndex64 = (cur >> 16u) - (fullDestRawStart >> 16u);
        if (pageIndex64 >= expectedCpuPages.size()) {
            return false;
        }
        const auto& saved = expectedCpuPages[static_cast<size_t>(pageIndex64)];
        const UINT64 pageStart = (std::max)(fullDestRawStart, cur & ~0xFFFFull);
        const UINT64 expectedVa = saved.cpuVa + (cur - pageStart);
        if (!xmemGenUnchanged) {
            const UINT64 idStart = (profEnabled && outIdTicks) ? ReadbackQpcNow() : 0ull;
            const UINT64 targetVa = ResolveCpuVaWithoutVirtualQuery(api, cur, chunk);
            UINT64 pfn = 0ull;
            const bool idOk =
                (targetVa != 0ull && targetVa == expectedVa &&
                 CapturePhysicalIdentityWithApi(api, cur, targetVa, chunk, pfn));
            if (profEnabled && outIdTicks) {
                *outIdTicks += (ReadbackQpcNow() - idStart);
            }
            if (!idOk) {
                return false;
            }
            const UINT64 expectedPfn = saved.physicalPfn
                ? (saved.physicalPfn + ((cur >> 12u) - (pageStart >> 12u)))
                : 0ull;
            if (pfn != expectedPfn) {
                return false;
            }
        }
        if (!checkCpuWritable(expectedVa, chunk, saved.physicalPfn)) {
            return false;
        }
        cur += chunk;
        rem -= chunk;
    }
    return true;
}

struct DirtyReadbackRun {
    UINT startByte = 0u;
    UINT runBytes = 0u;
};

void AppendChangedBytes(
    const std::byte* before, const std::byte* after, UINT start, UINT end,
    std::vector<DirtyReadbackRun>& out)
{
    for (UINT off = start; off < end;) {
        if (before[off] == after[off]) {
            ++off;
            continue;
        }
        const UINT first = off++;
        while (off < end && before[off] != after[off]) ++off;
        if (!out.empty() && out.back().startByte + out.back().runBytes == first) {
            out.back().runBytes += off - first;
        } else {
            out.push_back({first, off - first});
        }
    }
}

// Skip equal DWORD blocks with SSE, then narrow changed blocks for selective
// writes. Legacy DWORD consumers retain their existing publication granularity.
void CollectDifferentialRuns(
    const std::byte* before,
    const std::byte* data,
    UINT rowBytes,
    bool exactBytes,
    std::vector<DirtyReadbackRun>& outRuns)
{
    outRuns.clear();
    const UINT dwordCount = rowBytes >> 2u;
    UINT wordIdx = 0u;
#if defined(_M_X64) || defined(__x86_64__)
    const bool baseAligned16 =
        uma_upload_detail::HasSse41StreamingLoad() &&
        ((reinterpret_cast<uintptr_t>(before) & 15u) == 0u) &&
        ((reinterpret_cast<uintptr_t>(data) & 15u) == 0u);
#endif
    while (wordIdx < dwordCount) {
#if defined(_M_X64) || defined(__x86_64__)
        // MOVNTDQA requires strict 16-byte alignment on every load; only use
        // streaming loads when both base pointers and wordIdx (4-DWORD stride)
        // are 16-byte aligned, otherwise fall back to unaligned _mm_loadu_si128.
        const bool useStreamHere = baseAligned16 && ((wordIdx & 3u) == 0u);
        auto loadVec = [useStreamHere](const std::byte* p) noexcept -> __m128i {
            if (useStreamHere) {
                return _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(p)));
            }
            return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        };
        // Fast-skip 64 identical bytes (16 DWORDs) per iteration.
        while (wordIdx + 16u <= dwordCount) {
            const size_t byteOff = static_cast<size_t>(wordIdx) << 2u;
            const __m128i eq0 = _mm_cmpeq_epi8(loadVec(before + byteOff), loadVec(data + byteOff));
            const __m128i eq1 = _mm_cmpeq_epi8(loadVec(before + byteOff + 16u), loadVec(data + byteOff + 16u));
            const __m128i eq2 = _mm_cmpeq_epi8(loadVec(before + byteOff + 32u), loadVec(data + byteOff + 32u));
            const __m128i eq3 = _mm_cmpeq_epi8(loadVec(before + byteOff + 48u), loadVec(data + byteOff + 48u));
            const __m128i allEq = _mm_and_si128(_mm_and_si128(eq0, eq1), _mm_and_si128(eq2, eq3));
            if (_mm_movemask_epi8(allEq) != 0xFFFF) {
                break;
            }
            wordIdx += 16u;
        }
        // Fast-skip remaining 16-byte (4 DWORD) chunks.
        while (wordIdx + 4u <= dwordCount) {
            const size_t byteOff = static_cast<size_t>(wordIdx) << 2u;
            const __m128i vb = loadVec(before + byteOff);
            const __m128i vd = loadVec(data + byteOff);
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(vb, vd)) != 0xFFFF) {
                break;
            }
            wordIdx += 4u;
        }
        if (wordIdx >= dwordCount) {
            break;
        }
#endif
        UINT32 bWord = 0u;
        UINT32 dWord = 0u;
        std::memcpy(&bWord, before + (static_cast<size_t>(wordIdx) << 2u), 4u);
        std::memcpy(&dWord, data + (static_cast<size_t>(wordIdx) << 2u), 4u);
        if (bWord == dWord) {
            ++wordIdx;
            continue;
        }
        const UINT startWord = wordIdx++;
        while (wordIdx < dwordCount) {
            std::memcpy(&bWord, before + (static_cast<size_t>(wordIdx) << 2u), 4u);
            std::memcpy(&dWord, data + (static_cast<size_t>(wordIdx) << 2u), 4u);
            if (bWord == dWord) {
                break;
            }
            ++wordIdx;
        }
        const UINT startByte = startWord << 2u;
        const UINT runBytes = (wordIdx - startWord) << 2u;
        if (exactBytes) {
            AppendChangedBytes(before, data, startByte, startByte + runBytes, outRuns);
        } else {
            outRuns.push_back({startByte, runBytes});
        }
    }
    if (exactBytes) AppendChangedBytes(before, data, dwordCount << 2u, rowBytes, outRuns);
}

} // namespace

void NotePlacedBufferReadbackQueued() noexcept
{
    GlobalReadbackTelemetry().queued.fetch_add(1ull, std::memory_order_relaxed);
}

void NotePlacedBufferReadbackRejectedTooLarge() noexcept
{
    GlobalReadbackTelemetry().rejectedTooLarge.fetch_add(1ull, std::memory_order_relaxed);
}

PlacedBufferReadbackStats SnapshotPlacedBufferReadbackStats() noexcept
{
    const auto& s = GlobalReadbackTelemetry();
    PlacedBufferReadbackStats out{};
    out.queued = s.queued.load(std::memory_order_relaxed);
    out.published = s.published.load(std::memory_order_relaxed);
    out.publishedBytes = s.publishedBytes.load(std::memory_order_relaxed);
    out.droppedRemap = s.droppedRemap.load(std::memory_order_relaxed);
    out.failed = s.failed.load(std::memory_order_relaxed);
    out.rejectedTooLarge = s.rejectedTooLarge.load(std::memory_order_relaxed);
    return out;
}

PlacedBufferReadbackProfTicks SnapshotPlacedBufferReadbackProfTicks() noexcept
{
    const auto& s = GlobalReadbackTelemetry();
    PlacedBufferReadbackProfTicks out{};
    out.mapTicks = s.profMapTicks.load(std::memory_order_relaxed);
    out.diffTicks = s.profDiffTicks.load(std::memory_order_relaxed);
    out.verifyTicks = s.profVerifyTicks.load(std::memory_order_relaxed);
    out.verifyDisarmTicks = s.profVerifyDisarmTicks.load(std::memory_order_relaxed);
    out.verifyIdentityTicks = s.profVerifyIdentityTicks.load(std::memory_order_relaxed);
    out.verifyVqTicks = s.profVerifyVqTicks.load(std::memory_order_relaxed);
    out.writeTicks = s.profWriteTicks.load(std::memory_order_relaxed);
    return out;
}

bool PlacedBufferReadback::CaptureMappingGeneration() noexcept
try
{
    resolvedCpuPages_.reset();
    selectivePhysicalLayout_.reset();
    capturedMappingGen_ = 0ull;
    capturedSectionEpoch_ = {};
    hasCapturedSectionEpoch_ = false;
    capturedAllPrivateMem_ = false;
    const auto api = mapped_identity::Resolve();
    const auto backing = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(titleBacking));
    const UINT64 span = DestinationSpan();
    if (!backing || !span || destinationOffset > UINTPTR_MAX - backing ||
        span > UINTPTR_MAX - backing - destinationOffset) {
        return false;
    }
    const UINT64 startVa = backing + destinationOffset;
    const size_t expectedPages = static_cast<size_t>(
        (((startVa + span - 1ull) >> 16u) - (startVa >> 16u)) + 1ull);
    const auto extraApi = ResolveReadbackXmemExtraApi();
    CachedCpuAccessRegion accessCache{};

    // Fast path: capture all 64 KiB page identities + atomic mappingGen in ONE
    // XMemCompatQueryMappedIdentityRange call (0 locks for non-pool MEM_PRIVATE buffers,
    // 1 mappingLock + 1 lazy physicalLock for physical pool buffers, and no post-gen loop).
    constexpr UINT32 kMaxBatchCapturePages = 64u;
    if (extraApi.queryIdentityRange && api.write &&
        expectedPages > 0u && expectedPages <= kMaxBatchCapturePages &&
        span <= (std::numeric_limits<SIZE_T>::max)()) {
        XMemCompatPageIdentityEntryAbi batchEntries[kMaxBatchCapturePages]{};
        UINT32 gotPages = 0u;
        UINT64 batchGen = 0ull;
        if (extraApi.queryIdentityRange(
                startVa, static_cast<SIZE_T>(span),
                batchEntries, kMaxBatchCapturePages, &gotPages, &batchGen) &&
            gotPages == static_cast<UINT32>(expectedPages)) {
            bool allReadable = true;
            bool allPrivateNoGuard = true;
            UINT64 cur = startVa;
            UINT64 remaining = span;
            for (UINT32 i = 0u; i < gotPages; ++i) {
                const UINT64 chunk = (std::min)(remaining, 0x10000ull - (cur & 0xffffull));
                const UINT64 resolved = batchEntries[i].cpuVa;
                if (!resolved) {
                    allReadable = false;
                    break;
                }
                bool segPrivate = true;
                bool readable = VerifyCpuRangeAccessCached(
                    resolved, chunk, /*requireWritable=*/false, accessCache, &segPrivate);
                if (!readable && extraApi.commitMappedRange &&
                    extraApi.commitMappedRange(resolved, static_cast<SIZE_T>(chunk)) != FALSE) {
                    accessCache = {};
                    segPrivate = true;
                    readable = VerifyCpuRangeAccessCached(
                        resolved, chunk, /*requireWritable=*/false, accessCache, &segPrivate);
                }
                if (!readable) {
                    allReadable = false;
                    break;
                }
                if (!segPrivate || batchEntries[i].physicalPfn != 0ull) {
                    allPrivateNoGuard = false;
                }
                cur += chunk;
                remaining -= chunk;
            }
            if (allReadable) {
                auto pages = std::make_shared<std::vector<ReadbackPageSnapshot>>();
                pages->reserve(expectedPages);
                bool allDirectPhysical = (gotPages > 1u);
                UINT64 checkRaw = startVa;
                UINT64 checkRem = span;
                for (UINT32 i = 0u; i < gotPages; ++i) {
                    const UINT64 chunk = (std::min)(checkRem, 0x10000ull - (checkRaw & 0xffffull));
                    if (batchEntries[i].physicalPfn == 0ull || batchEntries[i].cpuVa != checkRaw) {
                        allDirectPhysical = false;
                    }
                    pages->push_back({batchEntries[i].cpuVa, batchEntries[i].physicalPfn});
                    checkRaw += chunk;
                    checkRem -= chunk;
                }
                resolvedCpuPages_ = std::move(pages);
                capturedMappingGen_ = batchGen;
                capturedAllPrivateMem_ = allPrivateNoGuard;
                if (allDirectPhysical && extraApi.querySectionEpoch) {
                    ReadbackSectionRangeEpoch secEp{};
                    if (extraApi.querySectionEpoch(startVa, static_cast<SIZE_T>(span), &secEp) != FALSE &&
                        secEp.mappingGen == batchGen) {
                        capturedSectionEpoch_ = secEp;
                        hasCapturedSectionEpoch_ = true;
                    }
                }
                return true;
            }
            return false;
        }
    }

    const UINT64 mappingGeneration = api.mappingGen ? static_cast<UINT64>(api.mappingGen()) : 0ull;
    auto pages = std::make_shared<std::vector<ReadbackPageSnapshot>>();
    pages->reserve(expectedPages);
    bool allPrivateNoGuard = true;
    UINT64 cur = startVa;
    UINT64 remaining = span;
    while (remaining) {
        const UINT64 chunk = (std::min)(remaining, 0x10000ull - (cur & 0xffffull));
        const UINT64 resolved = ResolveCpuVaWithoutVirtualQuery(api, cur, chunk);
        if (!resolved) {
            return false;
        }
        bool segPrivate = true;
        bool readable = VerifyCpuRangeAccessCached(
            resolved, chunk, /*requireWritable=*/false, accessCache, &segPrivate);
        if (!readable && extraApi.commitMappedRange &&
            extraApi.commitMappedRange(resolved, static_cast<SIZE_T>(chunk)) != FALSE) {
            // A freshly bulk-mapped (>= 128 MiB) SEC_RESERVE physical pool view may
            // be uncommitted before first CPU touch; commit only this readback span.
            accessCache = {};
            segPrivate = true;
            readable = VerifyCpuRangeAccessCached(
                resolved, chunk, /*requireWritable=*/false, accessCache, &segPrivate);
        }
        UINT64 pfn = 0;
        if (!readable || !CapturePhysicalIdentityWithApi(api, cur, resolved, chunk, pfn)) {
            return false;
        }
        if (!segPrivate || pfn != 0ull) {
            allPrivateNoGuard = false;
        }
        pages->push_back({resolved, pfn});
        cur += chunk;
        remaining -= chunk;
    }
    // Streaming can advance the global generation for an unrelated VA while we
    // capture a multi-page range. Re-validate mapping/PFN identity without repeating VirtualQuery.
    const UINT64 postGen = api.mappingGen ? static_cast<UINT64>(api.mappingGen()) : 0ull;
    if (mappingGeneration != postGen) {
        cur = startVa;
        remaining = span;
        for (const auto& saved : *pages) {
            const UINT64 chunk = (std::min)(remaining, 0x10000ull - (cur & 0xffffull));
            const UINT64 resolved = ResolveCpuVaWithoutVirtualQuery(api, cur, chunk);
            UINT64 pfn = 0;
            if (!resolved || resolved != saved.cpuVa ||
                !CapturePhysicalIdentityWithApi(api, cur, resolved, chunk, pfn) || pfn != saved.physicalPfn)
                return false;
            cur += chunk;
            remaining -= chunk;
        }
    }
    resolvedCpuPages_ = std::move(pages);
    capturedMappingGen_ = postGen;
    capturedAllPrivateMem_ = allPrivateNoGuard;
    if (expectedPages > 1u && extraApi.querySectionEpoch && span <= (std::numeric_limits<SIZE_T>::max)()) {
        bool allDirectPhysical = true;
        UINT64 checkRaw = startVa;
        UINT64 checkRem = span;
        for (const auto& saved : *resolvedCpuPages_) {
            const UINT64 chunk = (std::min)(checkRem, 0x10000ull - (checkRaw & 0xffffull));
            if (saved.physicalPfn == 0ull || saved.cpuVa != checkRaw) {
                allDirectPhysical = false;
                break;
            }
            checkRaw += chunk;
            checkRem -= chunk;
        }
        if (allDirectPhysical) {
            ReadbackSectionRangeEpoch secEp{};
            if (extraApi.querySectionEpoch(startVa, static_cast<SIZE_T>(span), &secEp) != FALSE &&
                secEp.mappingGen == postGen) {
                capturedSectionEpoch_ = secEp;
                hasCapturedSectionEpoch_ = true;
            }
        }
    }
    return true;
}
catch (...) { return false; }

bool PlacedBufferReadback::CaptureSelectivePhysicalLayout(
    std::shared_ptr<XMemCompatPhysicalLayoutLease> layout) noexcept
{
    if (!layout || !selectiveRegistrationToken || !capturedMappingGen_ || !resolvedCpuPages_ ||
        !ResolveLeasedPhysicalWriter() ||
        std::any_of(resolvedCpuPages_->begin(), resolvedCpuPages_->end(),
            [](const auto& page) { return !page.physicalPfn; })) return false;
    const XMemCompatPhysicalLayoutLease* const leases[]{layout.get()};
    if (mapped_identity::WithPhysicalLayoutLeases(leases,
            [](void*) noexcept -> HRESULT { return S_OK; }, nullptr) != S_OK) return false;
    UINT64 verifiedMappingGen = 0ull;
    if (!mapped_identity::TryGetStableMappingGeneration(verifiedMappingGen) ||
        verifiedMappingGen != capturedMappingGen_) return false;
    selectivePhysicalLayout_ = std::move(layout);
    return true;
}

bool PlacedBufferReadback::CaptureRawArenaPage(
    UINT64 pageStart,
    UINT64 verifiedCpuVa,
    UINT64 verifiedPfn,
    UINT64 expectedMappingGen) noexcept
try
{
    resolvedCpuPages_.reset();
    selectivePhysicalLayout_.reset();
    capturedMappingGen_ = 0ull;
    capturedSectionEpoch_ = {};
    hasCapturedSectionEpoch_ = false;
    capturedAllPrivateMem_ = false;
    const auto backing = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(titleBacking));
    if (!rawArenaBackingBytes || rawArenaBackingBytes != 0x10000ull ||
        destinationOffset != 0ull || backing != pageStart ||
        (pageStart & 0xFFFFull) != 0ull || DestinationSpan() != 0x10000ull) {
        return false;
    }
    // Fast path: reuse the already-verified alias and PFN when xmem's mapping
    // generation stayed stable and the CPU range is still committed/readable.
    const auto api = mapped_identity::Resolve();
    const bool hasCheckedApi = (api.query != nullptr && api.write != nullptr) || !GetModuleHandleW(L"xmem.dll");
    if (!hasCheckedApi) {
        return false;
    }
    if (verifiedCpuVa >= 0x10000ull &&
        mapped_identity::VerifyCpuRangeAccess(verifiedCpuVa, 0x10000ull, /*requireWritable=*/false) &&
        (expectedMappingGen != 0ull && expectedMappingGen == mapped_identity::MappingGeneration())) {
        auto pages = std::make_shared<std::vector<ReadbackPageSnapshot>>();
        pages->push_back({verifiedCpuVa, verifiedPfn});
        resolvedCpuPages_ = std::move(pages);
        capturedMappingGen_ = expectedMappingGen;
        return true;
    }
    return CaptureMappingGeneration();
}
catch (...) { return false; }

bool PlacedBufferReadback::ValidateRawArenaPhysicalPage(UINT64 pfn, UINT64 revision) const noexcept
{
    if (rawArenaBackingBytes && rawArenaMappingRevision == revision &&
        resolvedCpuPages_ && resolvedCpuPages_->size() == 1u &&
        resolvedCpuPages_->front().physicalPfn == pfn) return true;
    GlobalReadbackTelemetry().droppedRemap.fetch_add(1ull, std::memory_order_relaxed);
    return false;
}

UINT64 PlacedBufferReadback::DestinationSpan() const noexcept
{
    if (hostFootprint.Footprint.Height == 0u) {
        return 0ull;
    }
    return static_cast<UINT64>(hostFootprint.Footprint.Height - 1u) * titlePitch + rowBytes;
}

UINT64 PlacedBufferReadback::HostSpan() const noexcept
{
    if (hostFootprint.Footprint.Height == 0u) {
        return 0ull;
    }
    return static_cast<UINT64>(hostFootprint.Footprint.Height - 1u) *
        hostFootprint.Footprint.RowPitch + rowBytes;
}

HRESULT PreparePlacedBufferReadback(
    ID3D12Device& device,
    ScarlettResource& titleBuffer,
    ID3D12Resource& nativeDestination,
    ID3D12Resource& nativeSource,
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& destination,
    UINT dstX, UINT dstY, UINT dstZ,
    UINT sourceSubresource, const D3D12_BOX* sourceBox,
    PlacedBufferReadback& out) noexcept
{
    const auto& dst = destination.Footprint;
    PlacedReadbackFormatInfo dstFmtInfo{};
    if (!ClassifyPlacedReadbackFormat(dst.Format, dstFmtInfo) || dstFmtInfo.isTypeless) {
        return S_FALSE;
    }
    const UINT pixelBytes = dstFmtInfo.pixelBytes;

    const auto src = nativeSource.GetDesc();
    const auto nativeDst = nativeDestination.GetDesc();
    PlacedReadbackFormatInfo srcFmtInfo{};
    if (!ClassifyPlacedReadbackFormat(src.Format, srcFmtInfo) ||
        srcFmtInfo.family != dstFmtInfo.family ||
        (src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
         src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)) {
        return S_FALSE;
    }
    const UINT subresourcesPerPlane = static_cast<UINT>(src.MipLevels) * src.DepthOrArraySize;
    const UINT maxSubresources = subresourcesPerPlane * srcFmtInfo.planeCount;
    if (src.SampleDesc.Count != 1u || src.MipLevels == 0u ||
        subresourcesPerPlane == 0u || sourceSubresource >= maxSubresources ||
        nativeDst.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        dstZ != 0u || dst.Depth != 1u || dstX >= dst.Width || dstY >= dst.Height ||
        static_cast<UINT64>(dst.Width) * pixelBytes > dst.RowPitch) {
        return E_INVALIDARG;
    }
    const UINT planeSlice = sourceSubresource / subresourcesPerPlane;
    if (srcFmtInfo.planeCount > 1u) {
        if (dstFmtInfo.isPlaneView) {
            if (planeSlice != dstFmtInfo.requiredPlane) {
                return S_FALSE;
            }
        } else if (planeSlice != 0u) {
            return S_FALSE;
        }
    } else if (dstFmtInfo.isPlaneView) {
        return S_FALSE;
    }

    const UINT planeLocalSub = sourceSubresource % subresourcesPerPlane;
    const UINT mip = planeLocalSub % src.MipLevels;
    const auto width = static_cast<UINT>((std::max)(1ull, src.Width >> mip));
    const UINT height = (std::max)(1u, src.Height >> mip);
    const D3D12_BOX box = sourceBox ? *sourceBox : D3D12_BOX{0, 0, 0, width, height, 1};
    if (box.left >= box.right || box.top >= box.bottom ||
        box.right > width || box.bottom > height || box.front != 0u || box.back != 1u) {
        return E_INVALIDARG;
    }
    const UINT copyWidth = box.right - box.left;
    const UINT copyHeight = box.bottom - box.top;
    if (copyWidth > dst.Width - dstX || copyHeight > dst.Height - dstY) {
        return E_INVALIDARG;
    }
    const UINT64 copyRowBytes64 = static_cast<UINT64>(copyWidth) * pixelBytes;
    if (copyRowBytes64 == 0ull ||
        copyRowBytes64 > (std::numeric_limits<UINT>::max)() - D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) {
        return E_INVALIDARG;
    }

    out.sourceBox = box;
    out.titlePitch = dst.RowPitch;
    out.rowBytes = static_cast<UINT>(copyRowBytes64);
    const UINT hostPitch = (out.rowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) &
        ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
    out.hostFootprint = {0, {dst.Format, copyWidth, copyHeight, 1, hostPitch}};

    const UINT64 dstLimit = (std::min)({titleBuffer.ActiveCpuBytes(),
                                       titleBuffer.ScarlettDesc().Width, nativeDst.Width});
    const UINT64 firstByte = static_cast<UINT64>(dstY) * dst.RowPitch +
        static_cast<UINT64>(dstX) * pixelBytes;
    if (destination.Offset > dstLimit || firstByte > dstLimit - destination.Offset ||
        out.DestinationSpan() > dstLimit - destination.Offset - firstByte) {
        return E_INVALIDARG;
    }

    out.destinationOffset = destination.Offset + firstByte;
    out.titleBacking = titleBuffer.ActiveCpuAddress();
    if (!out.titleBacking) {
        return S_FALSE;
    }

    const bool nativeFootprintFits =
        destination.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0u &&
        dst.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0u &&
        static_cast<UINT64>(dst.Height - 1u) * dst.RowPitch +
            static_cast<UINT64>(dst.Width) * pixelBytes <= nativeDst.Width - destination.Offset;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = out.HostSpan();
    buffer.Height = 1u;
    buffer.DepthOrArraySize = 1u;
    buffer.MipLevels = 1u;
    buffer.SampleDesc.Count = 1u;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = 1u;
    heap.VisibleNodeMask = 1u;
    HRESULT hr = device.CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(out.readback.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    if (!nativeFootprintFits) {
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        hr = device.CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(out.scratch.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
    }
    out.source = &nativeSource;
    out.destination = &nativeDestination;
    out.titleBuffer = &titleBuffer;
    return S_OK;
}

void RecordPlacedBufferReadback(
    ID3D12GraphicsCommandList& list,
    const PlacedBufferReadback& readback,
    const D3D12_TEXTURE_COPY_LOCATION& destination,
    UINT dstX, UINT dstY, UINT sourceSubresource) noexcept
{
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = readback.source.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = sourceSubresource;
    D3D12_TEXTURE_COPY_LOCATION staging{};
    staging.pResource = readback.readback.Get();
    staging.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    staging.PlacedFootprint = readback.hostFootprint;

    if (!readback.scratch) {
        list.CopyTextureRegion(&destination, dstX, dstY, 0, &src, &readback.sourceBox);
        list.CopyTextureRegion(&staging, 0, 0, 0, &src, &readback.sourceBox);
        return;
    }

    // Repack when the title pitch or offset cannot be expressed as a desktop
    // footprint. Keep the native destination coherent for GPU consumers.
    staging.pResource = readback.scratch.Get();
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {staging.pResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    list.ResourceBarrier(1, &barrier);
    list.CopyTextureRegion(&staging, 0, 0, 0, &src, &readback.sourceBox);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list.ResourceBarrier(1, &barrier);
    list.CopyBufferRegion(readback.readback.Get(), 0, staging.pResource, 0, readback.HostSpan());
    for (UINT row = 0; row < staging.PlacedFootprint.Footprint.Height; ++row) {
        list.CopyBufferRegion(
            readback.destination.Get(), readback.destinationOffset + static_cast<UINT64>(row) * readback.titlePitch,
            staging.pResource, static_cast<UINT64>(row) * staging.PlacedFootprint.Footprint.RowPitch,
            readback.rowBytes);
    }
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list.ResourceBarrier(1, &barrier);
}

bool PlacedBufferReadback::SameSelectiveIdentity(const PlacedBufferReadback& rhs) const noexcept
{
    if (selectiveRegistrationToken != rhs.selectiveRegistrationToken) return false;
    if (!selectiveRegistrationToken) return true;
    return selectiveNativeOffset == rhs.selectiveNativeOffset &&
        capturedMappingGen_ == rhs.capturedMappingGen_ &&
        selectivePhysicalLayout_ == rhs.selectivePhysicalLayout_;
}

void PlacedBufferReadback::AppendPublicationRanges(std::vector<ReadbackPublicationRange>& out) const
{
    const UINT64 backing = reinterpret_cast<UINT_PTR>(titleBacking);
    const UINT64 span = DestinationSpan();
    if (!backing || !span || destinationOffset > UINTPTR_MAX - backing ||
        span > UINTPTR_MAX - backing - destinationOffset) return;
    UINT64 raw = backing + destinationOffset;
    UINT64 remaining = span;
    out.push_back({raw, raw + span});
    if (!resolvedCpuPages_) return;
    for (const auto& page : *resolvedCpuPages_) {
        const UINT64 resolved = page.cpuVa;
        if (!remaining) break;
        const UINT64 chunk = (std::min)(remaining, 0x10000ull - (raw & 0xffffull));
        if (resolved != raw && resolved && chunk <= UINTPTR_MAX - resolved)
            out.push_back({resolved, resolved + chunk});
        // Distinct mapped VAs can name the same section/PFN. VA-only hazard
        // tracking lets independent retire workers overwrite one another.
        AppendReadbackPhysicalRange(out, page.physicalPfn, resolved, chunk);
        raw += chunk;
        remaining -= chunk;
    }
}

void PredicatedBufferCopyResult::RecordReset(ID3D12GraphicsCommandList& list) const noexcept
{
    list.CopyBufferRegion(readback.Get(), readbackOffset, constants.Get(), constantsOffset, sizeof(UINT64));
}

void PredicatedBufferCopyResult::RecordExecuted(ID3D12GraphicsCommandList& list) const noexcept
{
    list.CopyBufferRegion(readback.Get(), readbackOffset, constants.Get(), constantsOffset + sizeof(UINT64), sizeof(UINT64));
}

HRESULT PredicatedBufferCopyResult::PublicationStatus() const noexcept
{
    const auto offset = static_cast<SIZE_T>(readbackOffset);
    const D3D12_RANGE range{offset, offset + sizeof(UINT64)};
    void* mapped = nullptr;
    const HRESULT hr = readback->Map(0u, &range, &mapped);
    if (FAILED(hr)) return hr;
    UINT64 executed = 0ull;
    if (mapped) std::memcpy(&executed, static_cast<const std::byte*>(mapped) + offset, sizeof(executed));
    constexpr D3D12_RANGE noWrites{};
    readback->Unmap(0u, &noWrites);
    if (!mapped || executed > 1ull) return E_UNEXPECTED;
    return executed ? S_OK : S_FALSE;
}

HRESULT PlacedBufferReadback::Publish(
    WriteObserver observer,
    void* context,
    PlacedBufferPublishInfo* outInfo,
    const std::byte* preMappedReadbackBase) const noexcept
{
    if (outInfo) {
        *outInfo = {};
    }
    if (predicatedCopy) {
        const HRESULT status = predicatedCopy->PublicationStatus();
        if (status != S_OK) return status;
    }
    auto* const proxy = ScarlettResource::TryFromResource(titleBuffer.Get());
    const auto backing = reinterpret_cast<UINT_PTR>(titleBacking);
    const bool rawArena = !proxy && rawArenaLease && rawArenaBackingBytes &&
        compareBeforeOffset != UINT64_MAX;
    const UINT64 backingBytes = proxy ? proxy->ActiveCpuBytes() :
        (rawArena ? rawArenaBackingBytes : 0ull);
    const UINT64 destSpan = DestinationSpan();
    const UINT64 hostSpan = HostSpan();
    const UINT64 mapOffset = hostFootprint.Offset;
    if ((!proxy && !rawArena) || !backing || !readback ||
        (proxy && proxy->ActiveCpuAddress() != titleBacking) ||
        destSpan == 0ull || hostSpan == 0ull ||
        destinationOffset > backingBytes || destSpan > backingBytes - destinationOffset ||
        destinationOffset > UINTPTR_MAX - backing ||
        destSpan > UINTPTR_MAX - backing - destinationOffset ||
        mapOffset > (std::numeric_limits<SIZE_T>::max)() ||
        hostSpan > (std::numeric_limits<SIZE_T>::max)() - mapOffset) {
        GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
        return E_INVALIDARG;
    }
    if (!resolvedCpuPages_) {
        GlobalReadbackTelemetry().droppedRemap.fetch_add(1ull, std::memory_order_relaxed);
        return S_FALSE;
    }

    const auto stagingDesc = readback->GetDesc();
    if (stagingDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        mapOffset > stagingDesc.Width || hostSpan > stagingDesc.Width - mapOffset ||
        rowBytes > titlePitch || rowBytes > hostFootprint.Footprint.RowPitch) {
        GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
        return E_INVALIDARG;
    }
    const bool differential = compareBeforeOffset != UINT64_MAX;
    const bool exactBytes = selectiveRegistrationToken != 0ull;
    if (differential && (hostFootprint.Footprint.Height != 1u || (!exactBytes && (rowBytes & 3u) != 0u) ||
        compareBeforeOffset > mapOffset || hostSpan > mapOffset - compareBeforeOffset)) {
        GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
        return E_INVALIDARG;
    }

    const bool profEnabled = IsReadbackProfEnabled();
    const std::byte* mappedBase = preMappedReadbackBase;
    bool mappedHere = false;
    if (!mappedBase) {
        const UINT64 mapStart = profEnabled ? ReadbackQpcNow() : 0ull;
        void* mapped = nullptr;
        const D3D12_RANGE readRange{static_cast<SIZE_T>(differential ? compareBeforeOffset : mapOffset),
            static_cast<SIZE_T>(mapOffset + hostSpan)};
        const HRESULT hr = readback->Map(0, &readRange, &mapped);
        if (profEnabled) {
            GlobalReadbackTelemetry().profMapTicks.fetch_add(
                ReadbackQpcNow() - mapStart, std::memory_order_relaxed);
        }
        if (FAILED(hr)) {
            GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
            return hr;
        }
        if (!mapped) {
            const D3D12_RANGE noCpuWrites{0, 0};
            readback->Unmap(0, &noCpuWrites);
            GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
            return E_POINTER;
        }
        mappedBase = static_cast<const std::byte*>(mapped);
        mappedHere = true;
    }
    struct UnmapGuard {
        ID3D12Resource* res = nullptr;
        bool prof = false;
        ~UnmapGuard() noexcept {
            if (res) {
                const UINT64 unmapStart = prof ? ReadbackQpcNow() : 0ull;
                const D3D12_RANGE noCpuWrites{0, 0};
                res->Unmap(0, &noCpuWrites);
                if (prof) {
                    GlobalReadbackTelemetry().profMapTicks.fetch_add(
                        ReadbackQpcNow() - unmapStart, std::memory_order_relaxed);
                }
            }
        }
    } unmapGuard{mappedHere ? readback.Get() : nullptr, profEnabled};

    const UINT64 destRawStart = static_cast<UINT64>(backing) + destinationOffset;
    const auto api = mapped_identity::Resolve();
    const auto extraApi = ResolveReadbackXmemExtraApi();
    const auto* const data = mappedBase + static_cast<size_t>(mapOffset);
    const auto* const before = differential ? mappedBase + static_cast<size_t>(compareBeforeOffset) : nullptr;

    static thread_local std::vector<DirtyReadbackRun> tlDiffRuns;
    UINT64 verifyStart = destRawStart;
    UINT64 verifySpan = destSpan;
    if (differential) {
        const UINT64 diffStart = profEnabled ? ReadbackQpcNow() : 0ull;
        try {
            CollectDifferentialRuns(before, data, rowBytes, exactBytes, tlDiffRuns);
        } catch (...) {
            if (profEnabled) {
                GlobalReadbackTelemetry().profDiffTicks.fetch_add(
                    ReadbackQpcNow() - diffStart, std::memory_order_relaxed);
            }
            GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
            return E_OUTOFMEMORY;
        }
        if (profEnabled) {
            GlobalReadbackTelemetry().profDiffTicks.fetch_add(
                ReadbackQpcNow() - diffStart, std::memory_order_relaxed);
        }
        if (tlDiffRuns.empty()) {
            // Zero changed bytes: no CPU memory is written, so skip DisarmRange,
            // VirtualQuery, and xmem mappingLock identity re-validation completely.
            GlobalReadbackTelemetry().published.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        }
        const auto& first = tlDiffRuns.front();
        const auto& last = tlDiffRuns.back();
        verifyStart = destRawStart + first.startByte;
        verifySpan = static_cast<UINT64>(last.startByte) + last.runBytes - first.startByte;
    }

    if (selectivePhysicalLayout_) {
        const auto write = ResolveLeasedPhysicalWriter();
        if (!write || !differential) {
            GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
            return !write ? HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND) : E_INVALIDARG;
        }
        static thread_local std::vector<XMemCompatLeasedPhysicalWriteRun> runs;
        runs.clear();
        UINT64 copiedBytes = 0ull;
        try {
            runs.reserve(tlDiffRuns.size());
            for (const auto& run : tlDiffRuns) {
                runs.push_back({run.startByte, data + run.startByte, run.runBytes});
                copiedBytes += run.runBytes;
            }
        } catch (...) {
            GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
            return E_OUTOFMEMORY;
        }
        // A single call validates all changed intervals before writing any of
        // them. The lease addresses the old sections, even if this VA was reused.
        const UINT64 writeStart = profEnabled ? ReadbackQpcNow() : 0ull;
        const HRESULT hr = write(selectivePhysicalLayout_.get(), backing, static_cast<SIZE_T>(destinationOffset),
            static_cast<SIZE_T>(destSpan), runs.data(), runs.size());
        auto& telemetry = GlobalReadbackTelemetry();
        if (profEnabled) {
            telemetry.profWriteTicks.fetch_add(ReadbackQpcNow() - writeStart, std::memory_order_relaxed);
        }
        if (hr == HRESULT_FROM_WIN32(ERROR_RETRY)) {
            telemetry.droppedRemap.fetch_add(1ull, std::memory_order_relaxed);
            // One retired PFN rejects the whole differential, including live
            // peers. Downstream fences must see the publication failure.
            return hr;
        }
        if (hr != S_OK) {
            telemetry.failed.fetch_add(1ull, std::memory_order_relaxed);
            return FAILED(hr) ? hr : E_UNEXPECTED;
        }
        // A VA-based observer or dirty notification could target a new
        // allocation after remap. Shared native peers already see the write.
        if (outInfo) outInfo->copiedBytes = copiedBytes;
        telemetry.published.fetch_add(1ull, std::memory_order_relaxed);
        telemetry.publishedBytes.fetch_add(copiedBytes, std::memory_order_relaxed);
        return S_OK;
    }

    // Disarm RO-guard (with cooldown to stop Disarm(RW)<->Arm(RO) VirtualProtect
    // TLB-shootdown ping-pong on active GPU readback targets) ONLY on the actual
    // touched pages BEFORE verifying writability/identity and copying bytes.
    struct TouchedPageSpan {
        UINT64 pageIdx = 0ull;
        UINT64 rawStart = 0ull;
        UINT64 rawEnd = 0ull;
    };
    static thread_local std::vector<TouchedPageSpan> tlTouchedPages;
    if (differential) {
        tlTouchedPages.clear();
        try {
            for (const auto& run : tlDiffRuns) {
                UINT64 curRaw = destRawStart + static_cast<UINT64>(run.startByte);
                UINT64 rem = static_cast<UINT64>(run.runBytes);
                while (rem > 0ull) {
                    const UINT64 chunk = (std::min)(rem, 0x10000ull - (curRaw & 0xFFFFull));
                    const UINT64 pageIdx = (curRaw >> 16u) - (destRawStart >> 16u);
                    if (!tlTouchedPages.empty() && tlTouchedPages.back().pageIdx == pageIdx) {
                        if (curRaw + chunk > tlTouchedPages.back().rawEnd) {
                            tlTouchedPages.back().rawEnd = curRaw + chunk;
                        }
                    } else {
                        tlTouchedPages.push_back(TouchedPageSpan{pageIdx, curRaw, curRaw + chunk});
                    }
                    curRaw += chunk;
                    rem -= chunk;
                }
            }
        } catch (...) {
            GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
            return E_OUTOFMEMORY;
        }
    }

    const UINT64 verifyStartTicks = profEnabled ? ReadbackQpcNow() : 0ull;
    UINT64 localDisarmTicks = 0ull;
    UINT64 localIdTicks = 0ull;
    UINT64 localVqTicks = 0ull;
    if (ScarlettReadOnlyPageGuard::IsEnabled()) {
        const UINT64 daStart = profEnabled ? ReadbackQpcNow() : 0ull;
        auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
        if (differential) {
            for (const auto& tp : tlTouchedPages) {
                roGuard.DisarmRange(tp.rawStart & ~0xFFFFull, 0x10000ull, /*applyCooldown=*/true);
            }
        } else {
            roGuard.DisarmRange(verifyStart, verifySpan, /*applyCooldown=*/true);
        }
        if (profEnabled) {
            localDisarmTicks = ReadbackQpcNow() - daStart;
        }
    }
    const UINT64 verifyFirstPageIdx = (verifyStart >> 16u) - (destRawStart >> 16u);
    const UINT64 verifyLastPageIdx = ((verifyStart + verifySpan - 1ull) >> 16u) - (destRawStart >> 16u);
    const bool sectionChunkUnchanged =
        hasCapturedSectionEpoch_ &&
        extraApi.isSectionRangeUnchanged != nullptr &&
        extraApi.isSectionRangeUnchanged(&capturedSectionEpoch_) != FALSE;
    bool allTouchedPhysical = (api.write != nullptr);
    bool preVerifiedOk = false;
    bool skippedGlobalIdentityScan = false;
    if (differential) {
        if (allTouchedPhysical) {
            for (const auto& tp : tlTouchedPages) {
                if (tp.pageIdx >= resolvedCpuPages_->size() ||
                    (*resolvedCpuPages_)[static_cast<size_t>(tp.pageIdx)].physicalPfn == 0ull) {
                    allTouchedPhysical = false;
                    break;
                }
            }
        }
        if (allTouchedPhysical && (tlTouchedPages.size() == 1u || sectionChunkUnchanged)) {
            // XMem rechecks physical identity while writing. A single touched
            // page or an unchanged section can skip the global identity walk.
            // Exact-byte publication still verifies live CPU write access below.
            preVerifiedOk = true;
            skippedGlobalIdentityScan = true;
        } else {
            // Verify ONLY the distinct touched 64 KiB pages (coalescing adjacent touched pages)
            // instead of scanning untouched gap pages across the full [min, max) bounding box.
            preVerifiedOk = true;
            for (size_t ti = 0u; ti < tlTouchedPages.size(); ) {
                const UINT64 runStart = tlTouchedPages[ti].rawStart;
                UINT64 runEnd = tlTouchedPages[ti].rawEnd;
                size_t nextTi = ti + 1u;
                while (nextTi < tlTouchedPages.size() &&
                       tlTouchedPages[nextTi].pageIdx == tlTouchedPages[nextTi - 1u].pageIdx + 1ull) {
                    runEnd = tlTouchedPages[nextTi].rawEnd;
                    ++nextTi;
                }
                if (!VerifyReadbackSubSpanStillMappedWritable(
                        api, extraApi, destRawStart, runStart, runEnd - runStart,
                        *resolvedCpuPages_, capturedMappingGen_, capturedAllPrivateMem_,
                        /*requireWritable=*/true,
                        profEnabled, &localIdTicks, &localVqTicks)) {
                    preVerifiedOk = false;
                    break;
                }
                ti = nextTi;
            }
        }
    } else {
        if (allTouchedPhysical) {
            if (verifyLastPageIdx >= resolvedCpuPages_->size()) {
                allTouchedPhysical = false;
            } else {
                for (UINT64 pi = verifyFirstPageIdx; pi <= verifyLastPageIdx; ++pi) {
                    if ((*resolvedCpuPages_)[static_cast<size_t>(pi)].physicalPfn == 0ull) {
                        allTouchedPhysical = false;
                        break;
                    }
                }
            }
        }
        if (allTouchedPhysical &&
            (verifyFirstPageIdx == verifyLastPageIdx || sectionChunkUnchanged)) {
            preVerifiedOk = true;
            skippedGlobalIdentityScan = true;
        } else {
            preVerifiedOk = VerifyReadbackSubSpanStillMappedWritable(
                api, extraApi, destRawStart, verifyStart, verifySpan,
                *resolvedCpuPages_, capturedMappingGen_, capturedAllPrivateMem_,
                /*requireWritable=*/true,
                profEnabled, &localIdTicks, &localVqTicks);
        }
    }
    bool physicalDestinationWritable = true;
    if (preVerifiedOk && differential && exactBytes && api.write && !capturedAllPrivateMem_) {
        // The checked XMem writes validate identity one 64 KiB page at a time.
        // Preflight every changed run after disarming guards so a later protected
        // page cannot leave an earlier run published. Do not inspect unchanged gaps.
        const UINT64 accessStart = profEnabled ? ReadbackQpcNow() : 0ull;
        CachedCpuAccessRegion accessCache{};
        for (const auto& run : tlDiffRuns) {
            UINT64 raw = destRawStart + run.startByte;
            UINT64 remaining = run.runBytes;
            while (remaining) {
                const UINT64 chunk = (std::min)(remaining, 0x10000ull - (raw & 0xffffull));
                const UINT64 pageIdx = (raw >> 16u) - (destRawStart >> 16u);
                const UINT64 pageStart = (std::max)(destRawStart, raw & ~0xffffull);
                const auto& expected = (*resolvedCpuPages_)[static_cast<size_t>(pageIdx)];
                if (expected.physicalPfn && !VerifyCpuRangeAccessCached(expected.cpuVa + (raw - pageStart), chunk,
                        /*requireWritable=*/true, accessCache)) {
                    physicalDestinationWritable = false;
                    break;
                }
                raw += chunk;
                remaining -= chunk;
            }
            if (!physicalDestinationWritable) break;
        }
        if (profEnabled) localVqTicks += ReadbackQpcNow() - accessStart;
    }
    if (profEnabled) {
        auto& stats = GlobalReadbackTelemetry();
        stats.profVerifyTicks.fetch_add(ReadbackQpcNow() - verifyStartTicks, std::memory_order_relaxed);
        if (localDisarmTicks != 0ull) {
            stats.profVerifyDisarmTicks.fetch_add(localDisarmTicks, std::memory_order_relaxed);
        }
        if (localIdTicks != 0ull) {
            stats.profVerifyIdentityTicks.fetch_add(localIdTicks, std::memory_order_relaxed);
        }
        if (localVqTicks != 0ull) {
            stats.profVerifyVqTicks.fetch_add(localVqTicks, std::memory_order_relaxed);
        }
    }
    if (!preVerifiedOk) {
        GlobalReadbackTelemetry().droppedRemap.fetch_add(1ull, std::memory_order_relaxed);
        return S_FALSE;
    }
    if (!physicalDestinationWritable) {
        GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }
    const uint64_t verifiedMapGen = skippedGlobalIdentityScan
        ? capturedMappingGen_
        : (api.mappingGen ? static_cast<uint64_t>(api.mappingGen()) : 0ull);

    const UINT64 writeStartTicks = profEnabled ? ReadbackQpcNow() : 0ull;
    UINT64 copiedBytes = 0ull;
    // Track per-page revalidation only if global xmem mapping generation changes mid-publish
    // (avoiding per-4B-run VirtualQuery/XMem lock storms in differential readbacks).
    uint64_t lastCheckedNonPhysPage = UINT64_MAX;
    uint64_t lastCheckedNonPhysGen = verifiedMapGen;
    const auto copyRun = [&](UINT64 raw, const std::byte* src, UINT64 remaining) noexcept {
        while (remaining > 0u) {
            const UINT64 chunk = (std::min)(remaining, 0x10000ull - (raw & 0xffffull));
            const UINT64 pageIndex = ((raw >> 16u) - (destRawStart >> 16u));
            const UINT64 pageStart = (std::max)(destRawStart, raw & ~0xffffull);
            if (pageIndex >= resolvedCpuPages_->size()) return false;
            const auto& saved = (*resolvedCpuPages_)[static_cast<size_t>(pageIndex)];
            const UINT64 expected = saved.cpuVa + (raw - pageStart);
            if (saved.physicalPfn) {
                // XMemCompatWriteMappedChecked atomically validates (raw, expected) -> pfn
                // under xmem's mapping + physical locks before copying, so a prior per-run
                // ResolveDirectReadableCpuVa (VirtualQuery + XMem lock) is redundant.
                const UINT64 pfn = saved.physicalPfn + ((raw >> 12u) - (pageStart >> 12u));
                if (!api.write || !api.write(raw, expected, pfn, src, static_cast<SIZE_T>(chunk))) return false;
            } else {
                const uint64_t curMapGen = api.mappingGen ? static_cast<uint64_t>(api.mappingGen()) : 0ull;
                if (curMapGen != verifiedMapGen &&
                    (pageIndex != lastCheckedNonPhysPage || curMapGen != lastCheckedNonPhysGen)) {
                    const UINT64 resolved = ResolveCpuVaWithoutVirtualQuery(api, raw, chunk);
                    UINT64 pfn = 0;
                    if (!resolved || resolved != expected ||
                        !CapturePhysicalIdentityWithApi(api, raw, resolved, chunk, pfn) || pfn) {
                        return false;
                    }
                    lastCheckedNonPhysPage = pageIndex;
                    lastCheckedNonPhysGen = curMapGen;
                }
                if (!uma_upload_detail::CopyUmaBytesGuarded(src,
                        reinterpret_cast<void*>(static_cast<UINT_PTR>(expected)), static_cast<size_t>(chunk))) {
                    return false;
                }
            }
            if (observer) observer(context, raw, src, static_cast<size_t>(chunk));
            copiedBytes += chunk;
            raw += chunk;
            src += chunk;
            remaining -= chunk;
        }
        return true;
    };
    bool copied = true;
    if (differential) {
        if (extraApi.writeRuns && tlDiffRuns.size() >= 2u) {
            // Coalesce all differential runs targeting the same physical 64 KiB page
            // into ONE XMemCompatWriteMappedCheckedRuns call (1 mappingLock + 1 physicalLock
            // + 1 QueryMappedIdentityLocked per page instead of 1 per 4-byte run!).
            static thread_local std::vector<XMemCompatWriteRunAbi> tlPageRuns;
            tlPageRuns.clear();
            UINT64 batchPageIdx = UINT64_MAX;
            UINT64 batchFirstRaw = 0ull;
            UINT64 batchLastEnd = 0ull;
            UINT64 batchTotalBytes = 0ull;
            const auto flushPageBatch = [&]() noexcept -> bool {
                if (tlPageRuns.empty()) {
                    return true;
                }
                if (batchPageIdx >= resolvedCpuPages_->size()) {
                    tlPageRuns.clear();
                    return false;
                }
                const auto& saved = (*resolvedCpuPages_)[static_cast<size_t>(batchPageIdx)];
                const UINT64 pageStart = (std::max)(destRawStart, batchFirstRaw & ~0xffffull);
                const UINT64 spanBytes = batchLastEnd - batchFirstRaw;
                const UINT64 spanCpuVa = saved.cpuVa + (batchFirstRaw - pageStart);
                const UINT64 spanPfn = saved.physicalPfn + ((batchFirstRaw >> 12u) - (pageStart >> 12u));
                const bool ok = extraApi.writeRuns(
                    batchFirstRaw, spanCpuVa, spanPfn, static_cast<SIZE_T>(spanBytes),
                    tlPageRuns.data(), tlPageRuns.size()) != FALSE;
                if (ok) {
                    if (observer) {
                        for (const auto& r : tlPageRuns) {
                            observer(context, batchFirstRaw + r.offsetInPage,
                                     static_cast<const std::byte*>(r.src), static_cast<size_t>(r.bytes));
                        }
                    }
                    copiedBytes += batchTotalBytes;
                }
                tlPageRuns.clear();
                batchPageIdx = UINT64_MAX;
                batchFirstRaw = 0ull;
                batchLastEnd = 0ull;
                batchTotalBytes = 0ull;
                return ok;
            };

            for (const auto& run : tlDiffRuns) {
                UINT64 raw = destRawStart + static_cast<UINT64>(run.startByte);
                const std::byte* src = data + run.startByte;
                UINT64 rem = run.runBytes;
                while (rem > 0ull) {
                    const UINT64 chunk = (std::min)(rem, 0x10000ull - (raw & 0xffffull));
                    const UINT64 pageIdx = (raw >> 16u) - (destRawStart >> 16u);
                    if (pageIdx >= resolvedCpuPages_->size()) {
                        copied = false;
                        break;
                    }
                    const auto& saved = (*resolvedCpuPages_)[static_cast<size_t>(pageIdx)];
                    if (saved.physicalPfn != 0ull) {
                        if (!tlPageRuns.empty() && pageIdx != batchPageIdx) {
                            if (!flushPageBatch()) {
                                copied = false;
                                break;
                            }
                        }
                        if (tlPageRuns.empty()) {
                            batchPageIdx = pageIdx;
                            batchFirstRaw = raw;
                            batchLastEnd = raw + chunk;
                            batchTotalBytes = 0ull;
                        }
                        try {
                            tlPageRuns.push_back(XMemCompatWriteRunAbi{
                                raw - batchFirstRaw, src, static_cast<SIZE_T>(chunk)});
                        } catch (...) {
                            if (!flushPageBatch() || !copyRun(raw, src, chunk)) {
                                copied = false;
                                break;
                            }
                            raw += chunk;
                            src += chunk;
                            rem -= chunk;
                            continue;
                        }
                        if (raw + chunk > batchLastEnd) {
                            batchLastEnd = raw + chunk;
                        }
                        batchTotalBytes += chunk;
                    } else {
                        if (!tlPageRuns.empty() && !flushPageBatch()) {
                            copied = false;
                            break;
                        }
                        if (!copyRun(raw, src, chunk)) {
                            copied = false;
                            break;
                        }
                    }
                    raw += chunk;
                    src += chunk;
                    rem -= chunk;
                }
                if (!copied) {
                    break;
                }
            }
            if (copied && !tlPageRuns.empty()) {
                copied = flushPageBatch();
            } else {
                tlPageRuns.clear();
            }
        } else {
            for (const auto& run : tlDiffRuns) {
                if (!copyRun(destRawStart + run.startByte, data + run.startByte, run.runBytes)) {
                    copied = false;
                    break;
                }
            }
        }
    } else {
        for (UINT row = 0; copied && row < hostFootprint.Footprint.Height; ++row) {
            copied = copyRun(destRawStart + static_cast<UINT64>(row) * titlePitch,
                data + static_cast<size_t>(row) * hostFootprint.Footprint.RowPitch, rowBytes);
        }
    }
    if (profEnabled) {
        GlobalReadbackTelemetry().profWriteTicks.fetch_add(
            ReadbackQpcNow() - writeStartTicks, std::memory_order_relaxed);
    }
    // An exact Compute range does not certify publication of the entire native resource.
    if (copiedBytes && proxy && !selectiveRegistrationToken) {
        if (destination) {
            if (destinationWriteEpoch != 0ull) {
                GpuWrittenResourceTracker::Instance().RecordReadbackPublished(
                    destination.Get(), destinationWriteEpoch);
            } else {
                GpuWrittenResourceTracker::Instance().RecordReadbackPublished(destination.Get());
            }
        }
    }
    if (copied) {
        if (outInfo) {
            outInfo->copiedBytes = copiedBytes;
            if (copiedBytes > 0ull) {
                outInfo->minChangedRawVa = verifyStart;
                outInfo->maxChangedRawEnd = verifyStart + verifySpan;
            }
        }
        GlobalReadbackTelemetry().published.fetch_add(1ull, std::memory_order_relaxed);
        GlobalReadbackTelemetry().publishedBytes.fetch_add(copiedBytes, std::memory_order_relaxed);
        return S_OK;
    }
    const uint64_t postFailGen = api.mappingGen ? static_cast<uint64_t>(api.mappingGen()) : 0ull;
    if (postFailGen != verifiedMapGen) {
        GlobalReadbackTelemetry().droppedRemap.fetch_add(1ull, std::memory_order_relaxed);
        return S_FALSE;
    }
    GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
    return HRESULT_FROM_WIN32(ERROR_NOACCESS);
}

} // namespace pc_compat
