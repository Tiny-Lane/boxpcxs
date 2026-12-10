#include "scarlett_texture_readback.h"
#include "scarlett_mapped_identity.h"

#include "scarlett_write_watch_journal.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../scarlett_resource_proxy.h"
#include "scarlett_physical_budget.h"
#include "../uma_upload/uma_upload_layout.h"
#include "../uma_upload/uma_upload_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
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
    std::atomic<UINT64> profCapRevalOk{0ull};
    std::atomic<UINT64> profCapRevalFail{0ull};
    std::atomic<UINT64> profCapFp0Hits{0ull};
    std::atomic<UINT64> profCapFp0ProbeFails{0ull};
    std::atomic<UINT64> profCapFp1Ok{0ull};
    std::atomic<UINT64> profCapFp1Priv{0ull};
    std::atomic<UINT64> profCapFp1Alias{0ull};
    std::atomic<UINT64> profCapSlowOk{0ull};
    std::atomic<UINT64> profCapFp1IdTicks{0ull};
    std::atomic<UINT64> profCapFp1VqTicks{0ull};
    std::atomic<UINT64> profCapFp1SecEpTicks{0ull};
    std::atomic<UINT64> profCapSlowTicks{0ull};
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
    bool privateNoGuard = false;
};

bool VerifyCpuRangeReadableCached(
    UINT64 cpuStart,
    UINT64 bytes,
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
    if (cpuStart >= cache.base && end <= cache.end) {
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
        if (!mapped_identity::IsProtectionReadable(mbi.Protect)) {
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
        cache.privateNoGuard = isPrivateNoGuard;
        if (outAllPrivateNoGuard && !isPrivateNoGuard) {
            *outAllPrivateNoGuard = false;
        }
        cur = (std::min)(end, regionEnd);
    }
    return true;
}

// Zero-syscall hardware PTE writability probe for non-differential MEM_PRIVATE targets.
// Executes an atomic no-op RMW (_InterlockedOr8(..., 0)) on each distinct 4 KiB page
// inside SEH before any payload byte is written (race-free with concurrent CPU writers,
// catches PAGE_READONLY/PAGE_NOACCESS/MEM_RESERVE/MEM_FREE without ::VirtualQuery stalls).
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

// Batched zero-syscall hardware PTE writability probe over an exact list of distinct
// 4 KiB pages touched by tlDiffRuns inside ONE SEH frame. Eliminates both kernel
// ::VirtualQuery AddressCreationLock stalls and MEM_WRITE_WATCH faults on untouched
// gap 4 KiB pages between sparse differential runs.
__declspec(noinline) bool ProbeWritablePageListGuarded(
    const UINT64* pageAddrs, size_t pageCount) noexcept
{
    if (!pageAddrs || pageCount == 0u) {
        return true;
    }
    __try {
        for (size_t i = 0u; i < pageCount; ++i) {
            const UINT64 page = pageAddrs[i];
            if (page < 0x10000ull) {
                return false;
            }
            static_cast<void>(_InterlockedOr8(
                reinterpret_cast<volatile char*>(static_cast<UINT_PTR>(page)), 0));
        }
        return true;
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

// Zero-syscall hardware PTE readability probe for already-verified direct XMem
// physical pages. Reads one volatile byte per distinct 4 KiB page inside SEH
// to catch VirtualProtect(PAGE_NOACCESS) without kernel AddressCreationLock stalls.
__declspec(noinline) bool ProbeReadablePages4kGuarded(UINT64 cpuStart, UINT64 bytes) noexcept
{
    if (cpuStart < 0x10000ull || bytes == 0ull || bytes > UINTPTR_MAX - cpuStart) {
        return false;
    }
    const UINT64 firstPage = cpuStart & ~0xFFFull;
    const UINT64 lastPage = (cpuStart + bytes - 1ull) & ~0xFFFull;
    __try {
        for (UINT64 page = firstPage; ; page += 0x1000ull) {
            const volatile unsigned char sink =
                *reinterpret_cast<const volatile unsigned char*>(static_cast<UINT_PTR>(page));
            (void)sink;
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
            } else {
                wr = s_writeRuns.load(std::memory_order_acquire);
                cm = s_commitMapped.load(std::memory_order_acquire);
                qr = s_queryRange.load(std::memory_order_acquire);
                qse = s_querySecEpoch.load(std::memory_order_acquire);
                isu = s_isSecUnchanged.load(std::memory_order_acquire);
            }
        }
    }
    return {wr, cm, qr, qse, isu};
}

// 64 KiB page-granular identity cache for direct-mapped XMem physical readback pages
// (64 shards x 64 sets x 4 ways = 16,384 pages = 1 GiB VA coverage).
// Sharding by 4 MiB chunk maps all 64 pages of a 4 MiB chunk into one shard with
// zero set conflicts, and validation uses lock-free XMemCompatIsSectionRangeUnchanged
// + zero-syscall SEH readability probes (~15 ns vs ~604 us XMem lock round-trips).
class ReadbackPageIdentityCache final {
public:
    static constexpr size_t kShardCount = 64u;
    static constexpr size_t kSetsPerShard = 64u;
    static constexpr size_t kWaysPerSet = 4u;
    static constexpr size_t kMaxRunPages = 64u;

    static ReadbackPageIdentityCache& Instance() noexcept
    {
        static ReadbackPageIdentityCache s_inst;
        return s_inst;
    }

    static bool SameSectionEpoch(
        const ReadbackSectionRangeEpoch& a,
        const ReadbackSectionRangeEpoch& b) noexcept
    {
        return a.sectionSlotId == b.sectionSlotId &&
               a.firstChunk == b.firstChunk &&
               a.chunkCount == b.chunkCount &&
               a.expectedEpochSum == b.expectedEpochSum;
    }

    bool TryLookupRun(
        UINT64 firstPage,
        size_t pageCount,
        IsSectionRangeUnchangedFn isUnchangedFn,
        UINT64* outPfns,
        ReadbackSectionRangeEpoch& outSharedSecEp,
        bool& outHasSharedSecEp) noexcept
    {
        outSharedSecEp = {};
        outHasSharedSecEp = false;
        if (!isUnchangedFn || !outPfns || pageCount == 0u || pageCount > kMaxRunPages ||
            (firstPage & 0xFFFFull) != 0ull) {
            return false;
        }
        ReadbackSectionRangeEpoch localEpochs[kMaxRunPages]{};
        for (size_t i = 0u; i < pageCount; ) {
            const UINT64 curPage = firstPage + (static_cast<UINT64>(i) << 16u);
            const size_t shardIdx = ShardIndex(curPage);
            auto& shard = shards_[shardIdx];
            ::AcquireSRWLockShared(&shard.lock);
            bool hit = true;
            while (i < pageCount) {
                const UINT64 pg = firstPage + (static_cast<UINT64>(i) << 16u);
                if (ShardIndex(pg) != shardIdx) {
                    break;
                }
                const auto& set = shard.sets[SetIndex(pg)];
                bool foundWay = false;
                for (size_t w = 0u; w < kWaysPerSet; ++w) {
                    const auto& e = set.ways[w];
                    if (e.valid && e.page64k == pg && e.physicalPfn != 0ull &&
                        e.sectionEpoch.sectionSlotId != 0u) {
                        outPfns[i] = e.physicalPfn;
                        localEpochs[i] = e.sectionEpoch;
                        foundWay = true;
                        break;
                    }
                }
                if (!foundWay) {
                    hit = false;
                    break;
                }
                ++i;
            }
            ::ReleaseSRWLockShared(&shard.lock);
            if (!hit) {
                return false;
            }
        }

        // Validate every distinct section-chunk epoch lock-free outside shard locks.
        ReadbackSectionRangeEpoch checkedEpochs[kMaxRunPages]{};
        size_t checkedCount = 0u;
        bool allSameSingleChunk = (localEpochs[0].chunkCount == 1u);
        for (size_t i = 0u; i < pageCount; ++i) {
            const auto& ep = localEpochs[i];
            if (i > 0u && !SameSectionEpoch(ep, localEpochs[0])) {
                allSameSingleChunk = false;
            }
            bool alreadyChecked = false;
            for (size_t c = 0u; c < checkedCount; ++c) {
                if (SameSectionEpoch(ep, checkedEpochs[c])) {
                    alreadyChecked = true;
                    break;
                }
            }
            if (alreadyChecked) {
                continue;
            }
            if (isUnchangedFn(&ep) == FALSE) {
                // Only evict on a genuine section-epoch change, not during a
                // transient mapping-batch freeze where stable mappingGen fails.
                UINT64 checkGen = 0ull;
                if (mapped_identity::TryGetStableMappingGeneration(checkGen) &&
                    isUnchangedFn(&ep) == FALSE) {
                    InvalidateIfMatchingEpoch(firstPage + (static_cast<UINT64>(i) << 16u), ep);
                }
                return false;
            }
            checkedEpochs[checkedCount++] = ep;
        }
        if (allSameSingleChunk) {
            outSharedSecEp = localEpochs[0];
            outHasSharedSecEp = true;
        }
        return true;
    }

    void InsertRun(
        UINT64 firstPage,
        size_t pageCount,
        const UINT64* pfns,
        const ReadbackSectionRangeEpoch* epochs) noexcept
    {
        if (!pfns || !epochs || pageCount == 0u || pageCount > kMaxRunPages ||
            (firstPage & 0xFFFFull) != 0ull) {
            return;
        }
        for (size_t i = 0u; i < pageCount; ) {
            const UINT64 curPage = firstPage + (static_cast<UINT64>(i) << 16u);
            const size_t shardIdx = ShardIndex(curPage);
            auto& shard = shards_[shardIdx];
            ::AcquireSRWLockExclusive(&shard.lock);
            while (i < pageCount) {
                const UINT64 pg = firstPage + (static_cast<UINT64>(i) << 16u);
                if (ShardIndex(pg) != shardIdx) {
                    break;
                }
                if (pfns[i] != 0ull && epochs[i].sectionSlotId != 0u && epochs[i].chunkCount == 1u) {
                    auto& set = shard.sets[SetIndex(pg)];
                    size_t targetWay = kWaysPerSet;
                    for (size_t w = 0u; w < kWaysPerSet; ++w) {
                        if (set.ways[w].valid && set.ways[w].page64k == pg) {
                            targetWay = w;
                            break;
                        }
                        if (!set.ways[w].valid && targetWay == kWaysPerSet) {
                            targetWay = w;
                        }
                    }
                    if (targetWay == kWaysPerSet) {
                        targetWay = set.nextVictim++ & (kWaysPerSet - 1u);
                    }
                    set.ways[targetWay] = Entry{pg, pfns[i], epochs[i], true};
                }
                ++i;
            }
            ::ReleaseSRWLockExclusive(&shard.lock);
        }
    }

    void InvalidateRange(UINT64 firstPage, size_t pageCount) noexcept
    {
        if (pageCount == 0u || pageCount > kMaxRunPages || (firstPage & 0xFFFFull) != 0ull) {
            return;
        }
        for (size_t i = 0u; i < pageCount; ) {
            const UINT64 curPage = firstPage + (static_cast<UINT64>(i) << 16u);
            const size_t shardIdx = ShardIndex(curPage);
            auto& shard = shards_[shardIdx];
            ::AcquireSRWLockExclusive(&shard.lock);
            while (i < pageCount) {
                const UINT64 pg = firstPage + (static_cast<UINT64>(i) << 16u);
                if (ShardIndex(pg) != shardIdx) {
                    break;
                }
                auto& set = shard.sets[SetIndex(pg)];
                for (size_t w = 0u; w < kWaysPerSet; ++w) {
                    if (set.ways[w].valid && set.ways[w].page64k == pg) {
                        set.ways[w].valid = false;
                        break;
                    }
                }
                ++i;
            }
            ::ReleaseSRWLockExclusive(&shard.lock);
        }
    }

private:
    struct Entry {
        UINT64 page64k = 0ull;
        UINT64 physicalPfn = 0ull;
        ReadbackSectionRangeEpoch sectionEpoch{};
        bool valid = false;
    };
    struct Set {
        Entry ways[kWaysPerSet]{};
        uint8_t nextVictim = 0u;
    };
    struct Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        Set sets[kSetsPerShard]{};
    };

    static size_t ShardIndex(UINT64 page64k) noexcept
    {
        return static_cast<size_t>((page64k >> 22u) & (kShardCount - 1u));
    }

    static size_t SetIndex(UINT64 page64k) noexcept
    {
        return static_cast<size_t>((page64k >> 16u) & (kSetsPerShard - 1u));
    }

    void InvalidateIfMatchingEpoch(UINT64 page64k, const ReadbackSectionRangeEpoch& staleEp) noexcept
    {
        auto& shard = shards_[ShardIndex(page64k)];
        ::AcquireSRWLockExclusive(&shard.lock);
        auto& set = shard.sets[SetIndex(page64k)];
        for (size_t w = 0u; w < kWaysPerSet; ++w) {
            if (set.ways[w].valid && set.ways[w].page64k == page64k &&
                SameSectionEpoch(set.ways[w].sectionEpoch, staleEp)) {
                set.ways[w].valid = false;
                break;
            }
        }
        ::ReleaseSRWLockExclusive(&shard.lock);
    }

    std::array<Shard, kShardCount> shards_{};
};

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

    const auto checkCpuWritable = [&](UINT64 expectedVa, UINT64 chunk, UINT64 physicalPfn) noexcept -> bool {
        if (!requireWritable) {
            return true;
        }
        // XMem physical pages (physicalPfn != 0) are atomically identity-verified and
        // SEH-guarded inside XMemCompatWriteMappedChecked[Runs] (and RO-guard was just
        // disarmed above). Non-physical non-differential targets (physicalPfn == 0)
        // use zero-syscall hardware PTE write probes to avoid ::VirtualQuery stalls.
        if (physicalPfn != 0ull && api.write != nullptr) {
            return true;
        }
        const UINT64 vqStart = (profEnabled && outVqTicks) ? ReadbackQpcNow() : 0ull;
        const bool ok = ProbeWritablePages4kGuarded(expectedVa, chunk);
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

    // Lock-free page-identity cache fast path for direct-mapped XMem physical pages:
    // validates every 64 KiB page's individual section-chunk epoch via pure atomic loads
    // even across 4 MiB chunk boundaries or unrelated streaming mappingGen bumps, avoiding
    // XMem mappingLock/physicalLock stalls on the readback publish path.
    if (!xmemGenUnchanged && extraApi.isSectionRangeUnchanged && api.write &&
        subPageCount64 > 0ull) {
        bool allDirectPhysical = true;
        {
            UINT64 checkCur = subRawStart;
            UINT64 checkRem = subSpanBytes;
            while (checkRem > 0ull) {
                const UINT64 chunk = (std::min)(checkRem, 0x10000ull - (checkCur & 0xFFFFull));
                const UINT64 pageIndex64 = (checkCur >> 16u) - (fullDestRawStart >> 16u);
                if (pageIndex64 >= expectedCpuPages.size()) {
                    allDirectPhysical = false;
                    break;
                }
                const auto& saved = expectedCpuPages[static_cast<size_t>(pageIndex64)];
                const UINT64 pageStart = (std::max)(fullDestRawStart, checkCur & ~0xFFFFull);
                const UINT64 expectedVa = saved.cpuVa + (checkCur - pageStart);
                if (saved.physicalPfn == 0ull || expectedVa != checkCur) {
                    allDirectPhysical = false;
                    break;
                }
                checkCur += chunk;
                checkRem -= chunk;
            }
        }
        if (allDirectPhysical) {
            const UINT64 idStart = (profEnabled && outIdTicks) ? ReadbackQpcNow() : 0ull;
            UINT64 preGen = 0ull;
            bool cacheVerified = mapped_identity::TryGetStableMappingGeneration(preGen) && preGen != 0ull;
            if (cacheVerified) {
                UINT64 cachedPfns[kMaxBatchIdentityPages]{};
                UINT64 cur = subRawStart;
                UINT64 rem = subSpanBytes;
                while (rem > 0ull && cacheVerified) {
                    const UINT64 curPageIdx = cur >> 16u;
                    const UINT64 maxEndForBatch = ((curPageIdx + kMaxBatchIdentityPages) << 16u);
                    const UINT64 batchBytes = (maxEndForBatch > cur)
                        ? (std::min)(rem, maxEndForBatch - cur)
                        : rem;
                    const size_t batchPages = static_cast<size_t>(
                        (((cur + batchBytes - 1ull) >> 16u) - curPageIdx) + 1ull);
                    ReadbackSectionRangeEpoch unusedSecEp{};
                    bool unusedHasSecEp = false;
                    if (!ReadbackPageIdentityCache::Instance().TryLookupRun(
                            cur & ~0xFFFFull, batchPages, extraApi.isSectionRangeUnchanged,
                            cachedPfns, unusedSecEp, unusedHasSecEp)) {
                        cacheVerified = false;
                        break;
                    }
                    for (size_t i = 0u; i < batchPages; ++i) {
                        const UINT64 chunk = (std::min)(rem, 0x10000ull - (cur & 0xFFFFull));
                        const UINT64 pageIndex64 = (cur >> 16u) - (fullDestRawStart >> 16u);
                        const auto& saved = expectedCpuPages[static_cast<size_t>(pageIndex64)];
                        const UINT64 pageStart = (std::max)(fullDestRawStart, cur & ~0xFFFFull);
                        const UINT64 expectedPfn =
                            saved.physicalPfn + ((cur >> 12u) - (pageStart >> 12u));
                        const UINT64 subDelta = (cur & 0xFFFFull) >> 12u;
                        if (cachedPfns[i] + subDelta != expectedPfn) {
                            cacheVerified = false;
                            break;
                        }
                        cur += chunk;
                        rem -= chunk;
                    }
                }
                if (cacheVerified) {
                    UINT64 postGen = 0ull;
                    cacheVerified =
                        mapped_identity::TryGetStableMappingGeneration(postGen) && postGen == preGen;
                }
            }
            if (profEnabled && outIdTicks) {
                *outIdTicks += (ReadbackQpcNow() - idStart);
            }
            if (cacheVerified) {
                return true;
            }
        }
    }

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
            const UINT64 batchStartRaw = cur;
            bool batchAllDirectPhysical = (gotPages > 0u);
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
                if (batchEntries[i].physicalPfn == 0ull || batchEntries[i].cpuVa != cur) {
                    batchAllDirectPhysical = false;
                }
                if (!checkCpuWritable(expectedVa, chunk, saved.physicalPfn)) {
                    return false;
                }
                cur += chunk;
                rem -= chunk;
            }
            // Repopulate ReadbackPageIdentityCache after a cache miss so subsequent
            // publishes validate section-chunk epochs lock-free instead of repeating
            // XMem mappingLock/physicalLock round-trips.
            if (batchAllDirectPhysical && extraApi.querySectionEpoch && extraApi.isSectionRangeUnchanged &&
                batchGen != 0ull) {
                const UINT64 alignedBatchStart = batchStartRaw & ~0xFFFFull;
                const UINT64 alignedBatchSpan = static_cast<UINT64>(gotPages) << 16u;
                if (alignedBatchSpan <= (std::numeric_limits<SIZE_T>::max)() &&
                    alignedBatchSpan <= UINTPTR_MAX - alignedBatchStart) {
                    ReadbackSectionRangeEpoch rangeSecEp{};
                    const bool useBulkEp =
                        (extraApi.querySectionEpoch(
                             batchStartRaw, static_cast<SIZE_T>(batchBytes), &rangeSecEp) != FALSE &&
                         rangeSecEp.mappingGen == batchGen &&
                         rangeSecEp.chunkCount == 1u);
                    UINT64 insertPfns[kMaxBatchIdentityPages]{};
                    ReadbackSectionRangeEpoch insertEpochs[kMaxBatchIdentityPages]{};
                    bool anyInsert = false;
                    UINT64 insRaw = batchStartRaw;
                    UINT64 insRem = batchBytes;
                    for (UINT32 i = 0u; i < gotPages; ++i) {
                        const UINT64 chunk = (std::min)(insRem, 0x10000ull - (insRaw & 0xFFFFull));
                        const UINT64 subDelta = (insRaw & 0xFFFFull) >> 12u;
                        const UINT64 pg = alignedBatchStart + (static_cast<UINT64>(i) << 16u);
                        if (batchEntries[i].physicalPfn > subDelta) {
                            ReadbackSectionRangeEpoch pgEp{};
                            if (useBulkEp) {
                                insertPfns[i] = batchEntries[i].physicalPfn - subDelta;
                                insertEpochs[i] = rangeSecEp;
                                anyInsert = true;
                            } else if (extraApi.querySectionEpoch(pg, 0x10000u, &pgEp) != FALSE &&
                                       pgEp.mappingGen == batchGen && pgEp.chunkCount == 1u) {
                                insertPfns[i] = batchEntries[i].physicalPfn - subDelta;
                                insertEpochs[i] = pgEp;
                                anyInsert = true;
                            }
                        }
                        insRaw += chunk;
                        insRem -= chunk;
                    }
                    if (anyInsert) {
                        ReadbackPageIdentityCache::Instance().InsertRun(
                            alignedBatchStart, static_cast<size_t>(gotPages), insertPfns, insertEpochs);
                    }
                }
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
    out.capRevalOk = s.profCapRevalOk.load(std::memory_order_relaxed);
    out.capRevalFail = s.profCapRevalFail.load(std::memory_order_relaxed);
    out.capFp0Hits = s.profCapFp0Hits.load(std::memory_order_relaxed);
    out.capFp0ProbeFails = s.profCapFp0ProbeFails.load(std::memory_order_relaxed);
    out.capFp1Ok = s.profCapFp1Ok.load(std::memory_order_relaxed);
    out.capFp1Priv = s.profCapFp1Priv.load(std::memory_order_relaxed);
    out.capFp1Alias = s.profCapFp1Alias.load(std::memory_order_relaxed);
    out.capSlowOk = s.profCapSlowOk.load(std::memory_order_relaxed);
    out.capFp1IdTicks = s.profCapFp1IdTicks.load(std::memory_order_relaxed);
    out.capFp1VqTicks = s.profCapFp1VqTicks.load(std::memory_order_relaxed);
    out.capFp1SecEpTicks = s.profCapFp1SecEpTicks.load(std::memory_order_relaxed);
    out.capSlowTicks = s.profCapSlowTicks.load(std::memory_order_relaxed);
    return out;
}

bool PlacedBufferReadback::RevalidateTemplateForCurrentGeneration(UINT64 expectedMappingGen) noexcept
{
    const bool profEnabled = IsReadbackProfEnabled();
    if ((!hasCapturedSectionEpoch_ && !capturedAllPrivateMem_) ||
        !resolvedCpuPages_ || resolvedCpuPages_->empty() ||
        expectedMappingGen == 0ull || selectivePhysicalLayout_) {
        if (profEnabled) {
            GlobalReadbackTelemetry().profCapRevalFail.fetch_add(1ull, std::memory_order_relaxed);
        }
        return false;
    }
    const auto backing = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(titleBacking));
    const UINT64 span = DestinationSpan();
    if (!backing || !span || destinationOffset > UINTPTR_MAX - backing ||
        span > UINTPTR_MAX - backing - destinationOffset) {
        if (profEnabled) {
            GlobalReadbackTelemetry().profCapRevalFail.fetch_add(1ull, std::memory_order_relaxed);
        }
        return false;
    }
    const UINT64 startVa = backing + destinationOffset;
    const auto extraApi = ResolveReadbackXmemExtraApi();
    if (hasCapturedSectionEpoch_) {
        if (!extraApi.isSectionRangeUnchanged ||
            extraApi.isSectionRangeUnchanged(&capturedSectionEpoch_) == FALSE) {
            if (profEnabled) {
                GlobalReadbackTelemetry().profCapRevalFail.fetch_add(1ull, std::memory_order_relaxed);
            }
            return false;
        }
    } else {
        // Non-pool MEM_PRIVATE template: confirm lock-free that the range is still
        // direct-mapped outside XMem physical pools before reusing resolvedCpuPages_.
        constexpr UINT32 kMaxRevalPages = 64u;
        if (!extraApi.queryIdentityRange ||
            resolvedCpuPages_->size() > kMaxRevalPages ||
            span > (std::numeric_limits<SIZE_T>::max)()) {
            if (profEnabled) {
                GlobalReadbackTelemetry().profCapRevalFail.fetch_add(1ull, std::memory_order_relaxed);
            }
            return false;
        }
        XMemCompatPageIdentityEntryAbi batchEntries[kMaxRevalPages]{};
        UINT32 gotPages = 0u;
        UINT64 batchGen = 0ull;
        if (!extraApi.queryIdentityRange(
                startVa, static_cast<SIZE_T>(span),
                batchEntries, kMaxRevalPages, &gotPages, &batchGen) ||
            gotPages != static_cast<UINT32>(resolvedCpuPages_->size())) {
            if (profEnabled) {
                GlobalReadbackTelemetry().profCapRevalFail.fetch_add(1ull, std::memory_order_relaxed);
            }
            return false;
        }
        UINT64 cur = startVa;
        UINT64 rem = span;
        for (UINT32 i = 0u; i < gotPages; ++i) {
            const UINT64 chunk = (std::min)(rem, 0x10000ull - (cur & 0xFFFFull));
            if (batchEntries[i].cpuVa != cur || batchEntries[i].physicalPfn != 0ull) {
                if (profEnabled) {
                    GlobalReadbackTelemetry().profCapRevalFail.fetch_add(1ull, std::memory_order_relaxed);
                }
                return false;
            }
            cur += chunk;
            rem -= chunk;
        }
    }
    if (!ProbeReadablePages4kGuarded(startVa, span)) {
        if (profEnabled) {
            GlobalReadbackTelemetry().profCapRevalFail.fetch_add(1ull, std::memory_order_relaxed);
        }
        return false;
    }
    UINT64 postGen = 0ull;
    if (!mapped_identity::TryGetStableMappingGeneration(postGen) || postGen != expectedMappingGen) {
        if (profEnabled) {
            GlobalReadbackTelemetry().profCapRevalFail.fetch_add(1ull, std::memory_order_relaxed);
        }
        return false;
    }
    capturedMappingGen_ = expectedMappingGen;
    if (hasCapturedSectionEpoch_) {
        capturedSectionEpoch_.mappingGen = expectedMappingGen;
    }
    if (profEnabled) {
        GlobalReadbackTelemetry().profCapRevalOk.fetch_add(1ull, std::memory_order_relaxed);
    }
    return true;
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
    const bool profEnabled = IsReadbackProfEnabled();
    CachedCpuAccessRegion accessCache{};

    // Fast path 0: lock-free 64 KiB page-identity cache for direct-mapped XMem physical pages.
    // Validates section epochs via pure atomic loads + zero-syscall SEH readability probe,
    // eliminating XMem mappingLock/physicalLock + VirtualQuery on transient sub-page slices.
    constexpr UINT32 kMaxBatchCapturePages = 64u;
    const UINT64 alignedStart = startVa & ~0xFFFFull;
    const UINT64 alignedSpan = static_cast<UINT64>(expectedPages) << 16u;
    if (extraApi.isSectionRangeUnchanged && api.write &&
        expectedPages > 0u && expectedPages <= kMaxBatchCapturePages) {
        UINT64 preGen = 0ull;
        if (mapped_identity::TryGetStableMappingGeneration(preGen) && preGen != 0ull) {
            UINT64 cachedPfns[kMaxBatchCapturePages]{};
            ReadbackSectionRangeEpoch sharedSecEp{};
            bool hasSharedSecEp = false;
            if (ReadbackPageIdentityCache::Instance().TryLookupRun(
                    alignedStart, expectedPages, extraApi.isSectionRangeUnchanged,
                    cachedPfns, sharedSecEp, hasSharedSecEp)) {
                if (ProbeReadablePages4kGuarded(startVa, span)) {
                    UINT64 postGen = 0ull;
                    if (mapped_identity::TryGetStableMappingGeneration(postGen) && postGen == preGen) {
                        auto pages = std::make_shared<std::vector<ReadbackPageSnapshot>>();
                        pages->reserve(expectedPages);
                        UINT64 cur = startVa;
                        UINT64 rem = span;
                        for (size_t i = 0u; i < expectedPages; ++i) {
                            const UINT64 chunk = (std::min)(rem, 0x10000ull - (cur & 0xFFFFull));
                            const UINT64 subPageDelta = (cur & 0xFFFFull) >> 12u;
                            pages->push_back({cur, cachedPfns[i] + subPageDelta});
                            cur += chunk;
                            rem -= chunk;
                        }
                        resolvedCpuPages_ = std::move(pages);
                        capturedMappingGen_ = postGen;
                        capturedAllPrivateMem_ = false;
                        if (hasSharedSecEp) {
                            sharedSecEp.mappingGen = postGen;
                            capturedSectionEpoch_ = sharedSecEp;
                            hasCapturedSectionEpoch_ = true;
                        }
                        if (profEnabled) {
                            GlobalReadbackTelemetry().profCapFp0Hits.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        return true;
                    }
                } else {
                    if (profEnabled) {
                        GlobalReadbackTelemetry().profCapFp0ProbeFails.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    ReadbackPageIdentityCache::Instance().InvalidateRange(alignedStart, expectedPages);
                }
            }
        }
    }

    // Fast path 1: capture all 64 KiB page identities + atomic mappingGen in ONE
    // XMemCompatQueryMappedIdentityRange call (0 locks for non-pool MEM_PRIVATE buffers,
    // 1 mappingLock + 1 lazy physicalLock for physical pool buffers, and no post-gen loop).
    if (extraApi.queryIdentityRange && api.write &&
        expectedPages > 0u && expectedPages <= kMaxBatchCapturePages &&
        span <= (std::numeric_limits<SIZE_T>::max)()) {
        XMemCompatPageIdentityEntryAbi batchEntries[kMaxBatchCapturePages]{};
        UINT32 gotPages = 0u;
        UINT64 batchGen = 0ull;
        const UINT64 idStart = profEnabled ? ReadbackQpcNow() : 0ull;
        const BOOL idOk = extraApi.queryIdentityRange(
            startVa, static_cast<SIZE_T>(span),
            batchEntries, kMaxBatchCapturePages, &gotPages, &batchGen);
        if (profEnabled) {
            GlobalReadbackTelemetry().profCapFp1IdTicks.fetch_add(
                ReadbackQpcNow() - idStart, std::memory_order_relaxed);
        }
        if (idOk && gotPages == static_cast<UINT32>(expectedPages)) {
            const UINT64 vqStart = profEnabled ? ReadbackQpcNow() : 0ull;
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
                bool readable = false;
                if (batchEntries[i].physicalPfn != 0ull) {
                    // XMemCompatQueryMappedIdentityRange already verified active mapping,
                    // committed section pages, and live PFN; use zero-syscall PTE read
                    // probe first to eliminate ::VirtualQuery AddressCreationLock stalls.
                    segPrivate = false;
                    readable = ProbeReadablePages4kGuarded(resolved, chunk);
                    if (!readable && extraApi.commitMappedRange &&
                        extraApi.commitMappedRange(resolved, static_cast<SIZE_T>(chunk)) != FALSE) {
                        accessCache = {};
                        readable = VerifyCpuRangeReadableCached(
                            resolved, chunk, accessCache, &segPrivate);
                    }
                } else {
                    // XMemCompatQueryMappedIdentityRange already proved this range is not
                    // in any XMem physical pool; use zero-syscall SEH 4 KiB read probe
                    // first (falling back to commit + ::VirtualQuery only on SEH fault)
                    // to eliminate EPROCESS::AddressCreationLock storms on MEM_PRIVATE UAVs.
                    segPrivate = (resolved == cur);
                    readable = ProbeReadablePages4kGuarded(resolved, chunk);
                    if (!readable && extraApi.commitMappedRange &&
                        extraApi.commitMappedRange(resolved, static_cast<SIZE_T>(chunk)) != FALSE) {
                        accessCache = {};
                        segPrivate = true;
                        readable = VerifyCpuRangeReadableCached(
                            resolved, chunk, accessCache, &segPrivate);
                    }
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
            if (profEnabled) {
                GlobalReadbackTelemetry().profCapFp1VqTicks.fetch_add(
                    ReadbackQpcNow() - vqStart, std::memory_order_relaxed);
            }
            if (allReadable) {
                auto pages = std::make_shared<std::vector<ReadbackPageSnapshot>>();
                pages->reserve(expectedPages);
                bool allDirectPhysicalAnyCount = (gotPages > 0u);
                bool anyPhysicalPfn = false;
                UINT64 checkRaw = startVa;
                UINT64 checkRem = span;
                for (UINT32 i = 0u; i < gotPages; ++i) {
                    const UINT64 chunk = (std::min)(checkRem, 0x10000ull - (checkRaw & 0xffffull));
                    if (batchEntries[i].physicalPfn != 0ull) {
                        anyPhysicalPfn = true;
                    }
                    if (batchEntries[i].physicalPfn == 0ull || batchEntries[i].cpuVa != checkRaw) {
                        allDirectPhysicalAnyCount = false;
                    }
                    pages->push_back({batchEntries[i].cpuVa, batchEntries[i].physicalPfn});
                    checkRaw += chunk;
                    checkRem -= chunk;
                }
                resolvedCpuPages_ = std::move(pages);
                capturedMappingGen_ = batchGen;
                capturedAllPrivateMem_ = allPrivateNoGuard;
                ReadbackSectionRangeEpoch rangeSecEp{};
                bool haveRangeSecEp = false;
                const UINT64 secStart = profEnabled ? ReadbackQpcNow() : 0ull;
                if (allDirectPhysicalAnyCount && extraApi.querySectionEpoch &&
                    span <= (std::numeric_limits<SIZE_T>::max)()) {
                    if (extraApi.querySectionEpoch(startVa, static_cast<SIZE_T>(span), &rangeSecEp) != FALSE &&
                        rangeSecEp.mappingGen == batchGen) {
                        haveRangeSecEp = true;
                        capturedSectionEpoch_ = rangeSecEp;
                        hasCapturedSectionEpoch_ = true;
                    }
                }
                // Populate ReadbackPageIdentityCache directly from verified batchEntries:
                // XMem physical pages are always >= 64 KiB aligned with contiguous 4 KiB PFNs,
                // so basePfn = pfn - ((checkRaw & 0xFFFF) >> 12) avoids a failing second full-64K
                // queryIdentityRange/VirtualQuery on partially-committed demand-commit sections.
                // Subsequent lookups still run ProbeReadablePages4kGuarded on the exact sub-span.
                if (allDirectPhysicalAnyCount && extraApi.querySectionEpoch && extraApi.isSectionRangeUnchanged &&
                    alignedSpan <= (std::numeric_limits<SIZE_T>::max)() &&
                    alignedSpan <= UINTPTR_MAX - alignedStart) {
                    const bool useBulkEp = haveRangeSecEp && rangeSecEp.chunkCount == 1u;
                    UINT64 insertPfns[kMaxBatchCapturePages]{};
                    ReadbackSectionRangeEpoch insertEpochs[kMaxBatchCapturePages]{};
                    bool anyInsert = false;
                    UINT64 insRaw = startVa;
                    UINT64 insRem = span;
                    for (size_t i = 0u; i < expectedPages; ++i) {
                        const UINT64 chunk = (std::min)(insRem, 0x10000ull - (insRaw & 0xffffull));
                        const UINT64 subDelta = (insRaw & 0xffffull) >> 12u;
                        const UINT64 pg = alignedStart + (static_cast<UINT64>(i) << 16u);
                        if (batchEntries[i].physicalPfn > subDelta) {
                            ReadbackSectionRangeEpoch pgEp{};
                            if (useBulkEp) {
                                pgEp = rangeSecEp;
                                insertPfns[i] = batchEntries[i].physicalPfn - subDelta;
                                insertEpochs[i] = pgEp;
                                anyInsert = true;
                            } else if (extraApi.querySectionEpoch(pg, 0x10000u, &pgEp) != FALSE &&
                                       pgEp.mappingGen == batchGen && pgEp.chunkCount == 1u) {
                                insertPfns[i] = batchEntries[i].physicalPfn - subDelta;
                                insertEpochs[i] = pgEp;
                                anyInsert = true;
                            }
                        }
                        insRaw += chunk;
                        insRem -= chunk;
                    }
                    if (anyInsert) {
                        ReadbackPageIdentityCache::Instance().InsertRun(
                            alignedStart, expectedPages, insertPfns, insertEpochs);
                    }
                }
                if (profEnabled) {
                    auto& stats = GlobalReadbackTelemetry();
                    stats.profCapFp1SecEpTicks.fetch_add(
                        ReadbackQpcNow() - secStart, std::memory_order_relaxed);
                    stats.profCapFp1Ok.fetch_add(1ull, std::memory_order_relaxed);
                    if (!anyPhysicalPfn) {
                        stats.profCapFp1Priv.fetch_add(1ull, std::memory_order_relaxed);
                    } else if (!allDirectPhysicalAnyCount) {
                        stats.profCapFp1Alias.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
                return true;
            }
            return false;
        }
    }

    const UINT64 slowStart = profEnabled ? ReadbackQpcNow() : 0ull;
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
        bool readable = VerifyCpuRangeReadableCached(
            resolved, chunk, accessCache, &segPrivate);
        if (!readable && extraApi.commitMappedRange &&
            extraApi.commitMappedRange(resolved, static_cast<SIZE_T>(chunk)) != FALSE) {
            // A freshly bulk-mapped (>= 128 MiB) SEC_RESERVE physical pool view may
            // be uncommitted before first CPU touch; commit only this readback span.
            accessCache = {};
            segPrivate = true;
            readable = VerifyCpuRangeReadableCached(
                resolved, chunk, accessCache, &segPrivate);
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
    if (extraApi.querySectionEpoch && span <= (std::numeric_limits<SIZE_T>::max)()) {
        bool allDirectPhysicalAnyCount = !resolvedCpuPages_->empty();
        UINT64 checkRaw = startVa;
        UINT64 checkRem = span;
        for (const auto& saved : *resolvedCpuPages_) {
            const UINT64 chunk = (std::min)(checkRem, 0x10000ull - (checkRaw & 0xffffull));
            if (saved.physicalPfn == 0ull || saved.cpuVa != checkRaw) {
                allDirectPhysicalAnyCount = false;
                break;
            }
            checkRaw += chunk;
            checkRem -= chunk;
        }
        if (allDirectPhysicalAnyCount) {
            ReadbackSectionRangeEpoch secEp{};
            const bool haveSecEp =
                (extraApi.querySectionEpoch(startVa, static_cast<SIZE_T>(span), &secEp) != FALSE &&
                 secEp.mappingGen == postGen);
            if (haveSecEp) {
                capturedSectionEpoch_ = secEp;
                hasCapturedSectionEpoch_ = true;
            }
            if (expectedPages > 0u &&
                extraApi.isSectionRangeUnchanged &&
                alignedSpan <= (std::numeric_limits<SIZE_T>::max)() &&
                alignedSpan <= UINTPTR_MAX - alignedStart) {
                const bool useBulkEp = haveSecEp && secEp.chunkCount == 1u;
                UINT64 insertPfns[kMaxBatchCapturePages]{};
                ReadbackSectionRangeEpoch insertEpochs[kMaxBatchCapturePages]{};
                UINT64 insRaw = startVa;
                UINT64 insRem = span;
                for (size_t baseIdx = 0u; baseIdx < expectedPages; baseIdx += kMaxBatchCapturePages) {
                    const size_t batchCount = (std::min)(
                        static_cast<size_t>(kMaxBatchCapturePages), expectedPages - baseIdx);
                    bool anyInsert = false;
                    for (size_t i = 0u; i < batchCount; ++i) {
                        insertPfns[i] = 0ull;
                        insertEpochs[i] = {};
                        const UINT64 chunk = (std::min)(insRem, 0x10000ull - (insRaw & 0xffffull));
                        const UINT64 subDelta = (insRaw & 0xffffull) >> 12u;
                        const UINT64 pg = alignedStart + (static_cast<UINT64>(baseIdx + i) << 16u);
                        const auto& saved = (*resolvedCpuPages_)[baseIdx + i];
                        if (saved.physicalPfn > subDelta) {
                            ReadbackSectionRangeEpoch pgEp{};
                            if (useBulkEp) {
                                pgEp = secEp;
                                insertPfns[i] = saved.physicalPfn - subDelta;
                                insertEpochs[i] = pgEp;
                                anyInsert = true;
                            } else if (extraApi.querySectionEpoch(pg, 0x10000u, &pgEp) != FALSE &&
                                       pgEp.mappingGen == postGen && pgEp.chunkCount == 1u) {
                                insertPfns[i] = saved.physicalPfn - subDelta;
                                insertEpochs[i] = pgEp;
                                anyInsert = true;
                            }
                        }
                        insRaw += chunk;
                        insRem -= chunk;
                    }
                    if (anyInsert) {
                        ReadbackPageIdentityCache::Instance().InsertRun(
                            alignedStart + (static_cast<UINT64>(baseIdx) << 16u),
                            batchCount, insertPfns, insertEpochs);
                    }
                }
            }
        }
    }
    if (profEnabled) {
        auto& stats = GlobalReadbackTelemetry();
        stats.profCapSlowTicks.fetch_add(ReadbackQpcNow() - slowStart, std::memory_order_relaxed);
        stats.profCapSlowOk.fetch_add(1ull, std::memory_order_relaxed);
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
                roGuard.DisarmRangeForReadback(tp.rawStart & ~0xFFFFull, 0x10000ull);
            }
        } else {
            roGuard.DisarmRangeForReadback(verifyStart, verifySpan);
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
            // Verify ONLY mapping/PFN identity for the distinct touched 64 KiB pages;
            // writability is preflighted below strictly on the exact distinct 4 KiB pages
            // touched by tlDiffRuns (avoiding ::VirtualQuery stalls and avoiding
            // MEM_WRITE_WATCH faults on untouched middle 4 KiB pages).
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
                        *resolvedCpuPages_, capturedMappingGen_,
                        /*requireWritable=*/false,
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
                *resolvedCpuPages_, capturedMappingGen_,
                /*requireWritable=*/true,
                profEnabled, &localIdTicks, &localVqTicks);
        }
    }
    bool physicalDestinationWritable = true;
    if (preVerifiedOk && differential) {
        const bool single4kPage =
            ((verifyStart >> 12u) == ((verifyStart + verifySpan - 1ull) >> 12u));
        const bool needPhysPreflight =
            !single4kPage && (exactBytes && api.write && !capturedAllPrivateMem_);
        const bool needPrivPreflight = !allTouchedPhysical;
        if (single4kPage && needPrivPreflight) {
            const UINT64 accessStart = profEnabled ? ReadbackQpcNow() : 0ull;
            const UINT64 pageIdx = (verifyStart >> 16u) - (destRawStart >> 16u);
            if (pageIdx >= resolvedCpuPages_->size()) {
                preVerifiedOk = false;
            } else {
                const auto& expected = (*resolvedCpuPages_)[static_cast<size_t>(pageIdx)];
                if (expected.physicalPfn == 0ull) {
                    const UINT64 pageStart = (std::max)(destRawStart, verifyStart & ~0xffffull);
                    const UINT64 dstStart = expected.cpuVa + (verifyStart - pageStart);
                    if (!ProbeWritablePages4kGuarded(dstStart, 1u)) {
                        preVerifiedOk = false;
                    }
                }
            }
            if (profEnabled) localVqTicks += ReadbackQpcNow() - accessStart;
        } else if (needPhysPreflight || needPrivPreflight) {
            // Collect ONLY the exact distinct 4 KiB pages touched by tlDiffRuns and probe
            // them inside ONE zero-syscall SEH frame (no ::VirtualQuery stalls, no faults on
            // untouched gap 4 KiB pages, atomic all-or-nothing cross-page RO rejection).
            const UINT64 accessStart = profEnabled ? ReadbackQpcNow() : 0ull;
            static thread_local std::vector<UINT64> tlProbePriv4k;
            static thread_local std::vector<UINT64> tlProbePhys4k;
            tlProbePriv4k.clear();
            tlProbePhys4k.clear();
            UINT64 lastPriv4k = UINT64_MAX;
            UINT64 lastPhys4k = UINT64_MAX;
            bool probeCollectFallbackOk = true;
            for (const auto& run : tlDiffRuns) {
                UINT64 raw = destRawStart + run.startByte;
                UINT64 remaining = run.runBytes;
                while (remaining) {
                    const UINT64 chunk = (std::min)(remaining, 0x10000ull - (raw & 0xffffull));
                    const UINT64 pageIdx = (raw >> 16u) - (destRawStart >> 16u);
                    if (pageIdx >= resolvedCpuPages_->size()) {
                        preVerifiedOk = false;
                        break;
                    }
                    const UINT64 pageStart = (std::max)(destRawStart, raw & ~0xffffull);
                    const auto& expected = (*resolvedCpuPages_)[static_cast<size_t>(pageIdx)];
                    const bool isPhys = (expected.physicalPfn != 0ull);
                    if ((isPhys && needPhysPreflight) || (!isPhys && needPrivPreflight)) {
                        const UINT64 dstStart = expected.cpuVa + (raw - pageStart);
                        const UINT64 first4k = dstStart & ~0xFFFull;
                        const UINT64 last4k = (dstStart + chunk - 1ull) & ~0xFFFull;
                        auto& dstVec = isPhys ? tlProbePhys4k : tlProbePriv4k;
                        UINT64& last4kSeen = isPhys ? lastPhys4k : lastPriv4k;
                        for (UINT64 pg = first4k; ; pg += 0x1000ull) {
                            if (pg != last4kSeen) {
                                try {
                                    dstVec.push_back(pg);
                                    last4kSeen = pg;
                                } catch (...) {
                                    if (!ProbeWritablePages4kGuarded(pg, 0x1000ull)) {
                                        if (isPhys) {
                                            physicalDestinationWritable = false;
                                        } else {
                                            preVerifiedOk = false;
                                        }
                                        probeCollectFallbackOk = false;
                                        break;
                                    }
                                    last4kSeen = pg;
                                }
                            }
                            if (pg >= last4k) {
                                break;
                            }
                        }
                        if (!probeCollectFallbackOk) {
                            break;
                        }
                    }
                    raw += chunk;
                    remaining -= chunk;
                }
                if (!preVerifiedOk || !physicalDestinationWritable) {
                    break;
                }
            }
            if (preVerifiedOk && !tlProbePriv4k.empty() &&
                !ProbeWritablePageListGuarded(tlProbePriv4k.data(), tlProbePriv4k.size())) {
                preVerifiedOk = false;
            }
            if (preVerifiedOk && physicalDestinationWritable && !tlProbePhys4k.empty() &&
                !ProbeWritablePageListGuarded(tlProbePhys4k.data(), tlProbePhys4k.size())) {
                physicalDestinationWritable = false;
            }
            if (profEnabled) localVqTicks += ReadbackQpcNow() - accessStart;
        }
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

namespace {

DXGI_FORMAT ResolveConcreteMappedTextureCopyFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_UNKNOWN:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_NV12:
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016:
    case DXGI_FORMAT_420_OPAQUE:
    case DXGI_FORMAT_YUY2:
    case DXGI_FORMAT_Y210:
    case DXGI_FORMAT_Y216:
    case DXGI_FORMAT_NV11:
    case DXGI_FORMAT_AI44:
    case DXGI_FORMAT_IA44:
    case DXGI_FORMAT_P8:
    case DXGI_FORMAT_A8P8:
    case DXGI_FORMAT_P208:
    case DXGI_FORMAT_V208:
    case DXGI_FORMAT_V408:
        return DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_UINT;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
        return DXGI_FORMAT_R32G32B32_UINT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_UINT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_UINT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UINT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UINT;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_UINT;
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_UINT;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return DXGI_FORMAT_R8G8_UINT;
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_UINT;
    case DXGI_FORMAT_R8_TYPELESS:
        return DXGI_FORMAT_R8_UINT;
    case DXGI_FORMAT_BC1_TYPELESS:
        return DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS:
        return DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS:
        return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC4_TYPELESS:
        return DXGI_FORMAT_BC4_UNORM;
    case DXGI_FORMAT_BC5_TYPELESS:
        return DXGI_FORMAT_BC5_UNORM;
    case DXGI_FORMAT_BC6H_TYPELESS:
        return DXGI_FORMAT_BC6H_UF16;
    case DXGI_FORMAT_BC7_TYPELESS:
        return DXGI_FORMAT_BC7_UNORM;
    default:
        return fmt;
    }
}

struct MappedTexReadbackEntry {
    ID3D12Device* deviceRaw = nullptr;
    ID3D12Resource* nativeRaw = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> readbackBuffer;
    std::shared_ptr<PhysicalMemoryAccount> budget;
    void* mappedPtr = nullptr;
    UINT64 bufferBytes = 0ull;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 lastCopiedWriteEpoch = 0ull;
    UINT64 lastCopiedUnknownUavEpoch = 0ull;
    UINT64 deferredWriteEpoch = 0ull;
    UINT64 lastCopiedDeferredWriteEpoch = 0ull;
    bool isUavTarget = false;
    bool needsInitialCopy = true;
    bool forgotten = false;

    [[nodiscard]] bool NeedsCopy(UINT64 writeEpoch, UINT64 unknownUavEpoch) const noexcept
    {
        return needsInitialCopy || deferredWriteEpoch != lastCopiedDeferredWriteEpoch ||
            writeEpoch != lastCopiedWriteEpoch ||
            (isUavTarget && unknownUavEpoch != lastCopiedUnknownUavEpoch);
    }

    ~MappedTexReadbackEntry() noexcept
    {
        if (readbackBuffer && mappedPtr) {
            const D3D12_RANGE emptyWritten{0u, 0u};
            readbackBuffer->Unmap(0u, &emptyWritten);
            mappedPtr = nullptr;
        }
        if (budget && bufferBytes > 0ull) {
            budget->RecordStagingFree(bufferBytes);
        }
    }
};

class MappedTextureReadbackKeepAlive final : public IUnknown {
public:
    struct Copy {
        Microsoft::WRL::ComPtr<ID3D12Resource> source;
        std::shared_ptr<MappedTexReadbackEntry> entry;
        D3D12_RESOURCE_STATES sourceState = D3D12_RESOURCE_STATE_COMMON;
        UINT64 writeEpoch = 0ull;
        UINT64 deferredWriteEpoch = 0ull;
    };

    std::vector<Copy> copies;
    UINT64 unknownUavEpoch = 0ull;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override
    {
        if (!ppvObject) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (riid == IID_IUnknown) {
            *ppvObject = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG prev = refs_.fetch_sub(1u, std::memory_order_acq_rel);
        if (prev == 1u) {
            delete this;
            return 0u;
        }
        return prev - 1u;
    }

private:
    std::atomic<ULONG> refs_{1u};
};

void* MappedTextureReadbackAcquireCallback(
    ID3D12Resource* nativeTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    UINT subresource,
    const D3D12_RANGE* readRange,
    bool hasReadRange) noexcept
{
    return MappedTextureReadbackHub::Instance().AcquireMappedPtr(
        nativeTexture, scarlettDesc, subresource, readRange, hasReadRange);
}

void MappedTextureReadbackForgetCallback(ID3D12Resource* nativeTexture) noexcept
{
    MappedTextureReadbackHub::Instance().Forget(nativeTexture);
}

struct ReadbackLayoutDiagSample {
    bool enrolled = false;
    UINT dim = 0u;
    UINT width = 0u;
    UINT height = 0u;
    UINT depthOrArray = 0u;
    UINT mips = 0u;
    UINT fmt = 0u;
    UINT scarlettFlags = 0u;
    UINT rawLayout = 0u;
    UINT resolvedSwizzle = 0xFFu;
    UINT pcRowPitch = 0u;
    UINT scarlettRowPitch = 0u;
};

struct ReadbackLayoutDiagState {
    static constexpr size_t kMaxSamples = 8u;
    SRWLOCK lock = SRWLOCK_INIT;
    std::array<ReadbackLayoutDiagSample, kMaxSamples> samples{};
    size_t sampleCount = 0u;
    std::atomic<UINT64> skippedNonLinear{0ull};
};

ReadbackLayoutDiagState& ReadbackLayoutDiag() noexcept
{
    static ReadbackLayoutDiagState s_diag;
    return s_diag;
}

void RecordReadbackLayoutDiagSample(
    bool enrolled,
    const D3D12_RESOURCE_DESC& nativeDesc,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    UINT resolvedSwizzle,
    UINT pcRowPitch,
    UINT scarlettRowPitch) noexcept
{
    auto& diag = ReadbackLayoutDiag();
    if (!enrolled) {
        diag.skippedNonLinear.fetch_add(1ull, std::memory_order_relaxed);
    }
    const ReadbackLayoutDiagSample cand{
        enrolled,
        static_cast<UINT>(nativeDesc.Dimension),
        static_cast<UINT>(nativeDesc.Width),
        nativeDesc.Height,
        static_cast<UINT>(nativeDesc.DepthOrArraySize),
        static_cast<UINT>(nativeDesc.MipLevels),
        static_cast<UINT>(nativeDesc.Format),
        static_cast<UINT>(scarlettDesc.Flags),
        static_cast<UINT>(scarlettDesc.Layout),
        resolvedSwizzle,
        pcRowPitch,
        scarlettRowPitch,
    };
    bool shouldLog = false;
    AcquireSRWLockExclusive(&diag.lock);
    bool duplicate = false;
    for (size_t i = 0u; i < diag.sampleCount; ++i) {
        const auto& s = diag.samples[i];
        if (s.enrolled == cand.enrolled &&
            s.dim == cand.dim &&
            s.width == cand.width &&
            s.height == cand.height &&
            s.depthOrArray == cand.depthOrArray &&
            s.fmt == cand.fmt &&
            s.rawLayout == cand.rawLayout &&
            s.resolvedSwizzle == cand.resolvedSwizzle) {
            duplicate = true;
            break;
        }
    }
    if (!duplicate && diag.sampleCount < ReadbackLayoutDiagState::kMaxSamples) {
        diag.samples[diag.sampleCount++] = cand;
        shouldLog = true;
    }
    ReleaseSRWLockExclusive(&diag.lock);

    if (shouldLog) {
        char dbg[256]{};
        std::snprintf(
            dbg, sizeof(dbg),
            "[pc_compat][rbhub_layout_sample] %s d=%u %ux%ux%u m=%u fmt=%u flg=0x%X lay=0x%X swz=%u rp=%u/%u\n",
            cand.enrolled ? "ENR" : "SKIP",
            cand.dim, cand.width, cand.height, cand.depthOrArray, cand.mips,
            cand.fmt, cand.scarlettFlags, cand.rawLayout, cand.resolvedSwizzle,
            cand.pcRowPitch, cand.scarlettRowPitch);
        ::OutputDebugStringA(dbg);
    }
}

} // namespace

struct MappedTextureReadbackHub::Impl {
    static constexpr size_t kHotSlots = 32u;

    mutable SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<const ID3D12Resource*, std::shared_ptr<MappedTexReadbackEntry>> entries;
    std::array<std::atomic<const ID3D12Resource*>, kHotSlots> hotNative{};
    std::atomic<UINT32> hotOverflowCount{0u};
    UINT64 liveBytes = 0ull;

    std::atomic<UINT64> enrolledTotal{0ull};
    std::atomic<UINT64> mapHits{0ull};
    std::atomic<UINT64> nonZeroMapReads{0ull};
    std::atomic<UINT64> copiesRecorded{0ull};
    std::atomic<UINT64> copiedBytes{0ull};
    std::atomic<UINT64> skippedWriteOnly{0ull};
    std::atomic<UINT64> skippedOffset{0ull};
    std::atomic<UINT64> skippedSubresource{0ull};
    std::atomic<UINT64> skippedNotTitleTarget{0ull};
    std::atomic<UINT64> skippedTooLarge{0ull};
    std::atomic<UINT64> skippedCap{0ull};
    std::atomic<UINT64> skippedFormat{0ull};
    std::atomic<UINT64> retiredCount{0ull};
    std::array<std::atomic<UINT32>, 4u> lastTinyF32Bits{};
};

MappedTextureReadbackHub& MappedTextureReadbackHub::Instance() noexcept
{
    static auto* const s_inst = new MappedTextureReadbackHub();
    return *s_inst;
}

MappedTextureReadbackHub::Impl& MappedTextureReadbackHub::State() noexcept
{
    static auto* const s_state = new Impl();
    return *s_state;
}

bool MappedTextureReadbackHub::IsEnrolledFast(const ID3D12Resource* native) const noexcept
{
    if (!native || !HasEnrolledTextures()) {
        return false;
    }
    const auto& st = State();
    for (size_t i = 0u; i < Impl::kHotSlots; ++i) {
        if (st.hotNative[i].load(std::memory_order_relaxed) == native) {
            return true;
        }
    }
    if (st.hotOverflowCount.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    AcquireSRWLockShared(&st.lock);
    const bool found = (st.entries.find(native) != st.entries.end());
    ReleaseSRWLockShared(&st.lock);
    return found;
}

void MappedTextureReadbackHub::NoteCandidateWriteSlow(
    std::vector<ID3D12Resource*>& listWrites,
    ID3D12Resource* native) const noexcept
{
    if (!IsEnrolledFast(native)) {
        return;
    }
    for (ID3D12Resource* existing : listWrites) {
        if (existing == native) {
            return;
        }
    }
    try {
        listWrites.push_back(native);
    } catch (...) {
    }
}

void* MappedTextureReadbackHub::AcquireMappedPtr(
    ID3D12Resource* nativeTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    UINT subresource,
    const D3D12_RANGE* readRange,
    bool hasReadRange) noexcept
{
    if (!nativeTexture) {
        return nullptr;
    }
    auto& st = State();
    // Strictly require the title's own Scarlett resource flags to declare RT or UAV.
    // BoxPCXS synthetically injects ALLOW_UNORDERED_ACCESS onto nativeDesc.Flags for
    // non-BC/non-sRGB DEFAULT textures, including CPU-written textures (0x300000);
    // checking nativeDesc.Flags would hijack CPU writes away from titleAddress_.
    constexpr UINT kWriteTargetMask =
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const bool scarlettIsWriteTarget = (static_cast<UINT>(scarlettDesc.Flags) & kWriteTargetMask) != 0u;
    const bool scarlettIsDepthStencil =
        (static_cast<UINT>(scarlettDesc.Flags) & static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0u;
    if (!scarlettIsWriteTarget || scarlettIsDepthStencil) {
        st.skippedNotTitleTarget.fetch_add(1ull, std::memory_order_relaxed);
        return nullptr;
    }
    if (subresource != 0u) {
        st.skippedSubresource.fetch_add(1ull, std::memory_order_relaxed);
        return nullptr;
    }
    if (hasReadRange && readRange) {
        if (readRange->End <= readRange->Begin) {
            st.skippedWriteOnly.fetch_add(1ull, std::memory_order_relaxed);
            return nullptr;
        }
        if (readRange->Begin != 0u) {
            st.skippedOffset.fetch_add(1ull, std::memory_order_relaxed);
            return nullptr;
        }
    }

    // Fast path: already enrolled.
    if (HasEnrolledTextures()) {
        AcquireSRWLockShared(&st.lock);
        const auto it = st.entries.find(nativeTexture);
        if (it != st.entries.end() && it->second && !it->second->forgotten && it->second->mappedPtr) {
            void* const ptr = it->second->mappedPtr;
            const UINT64 bytes = it->second->bufferBytes;
            const DXGI_FORMAT fmt = it->second->footprint.Footprint.Format;
            ReleaseSRWLockShared(&st.lock);
            st.mapHits.fetch_add(1ull, std::memory_order_relaxed);
            const size_t probeBytes = static_cast<size_t>((std::min)(bytes, 16ull));
            const auto* raw = static_cast<const uint8_t*>(ptr);
            bool anyNz = false;
            for (size_t i = 0u; i < probeBytes; ++i) {
                if (raw[i] != 0u) {
                    anyNz = true;
                    break;
                }
            }
            if (anyNz) {
                st.nonZeroMapReads.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (bytes == 256ull &&
                (fmt == DXGI_FORMAT_R32G32B32A32_FLOAT || fmt == DXGI_FORMAT_R32G32B32A32_UINT)) {
                UINT32 bits[4]{};
                std::memcpy(bits, ptr, sizeof(bits));
                for (size_t k = 0u; k < 4u; ++k) {
                    st.lastTinyF32Bits[k].store(bits[k], std::memory_order_relaxed);
                }
            }
            return ptr;
        }
        ReleaseSRWLockShared(&st.lock);
    }

    const D3D12_RESOURCE_DESC nativeDesc = nativeTexture->GetDesc();
    if ((nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
         nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) ||
        nativeDesc.SampleDesc.Count != 1u) {
        return nullptr;
    }
    const bool nativeIsDepthStencil =
        (static_cast<UINT>(nativeDesc.Flags) & static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0u;
    if (nativeIsDepthStencil) {
        return nullptr;
    }

    const DXGI_FORMAT copyFormat = ResolveConcreteMappedTextureCopyFormat(nativeDesc.Format);
    if (copyFormat == DXGI_FORMAT_UNKNOWN) {
        st.skippedFormat.fetch_add(1ull, std::memory_order_relaxed);
        return nullptr;
    }

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(nativeTexture->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
        return nullptr;
    }

    D3D12_RESOURCE_DESC queryDesc = nativeDesc;
    queryDesc.Format = copyFormat;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT numRows = 0u;
    UINT64 totalBytes = 0ull;
    device->GetCopyableFootprints(&queryDesc, 0u, 1u, 0ull, &fp, &numRows, nullptr, &totalBytes);
    if (totalBytes == 0ull || totalBytes == UINT64_MAX || numRows == 0u || fp.Footprint.RowPitch == 0u) {
        st.skippedFormat.fetch_add(1ull, std::memory_order_relaxed);
        return nullptr;
    }
    const UINT64 depth = static_cast<UINT64>((std::max)(1u, fp.Footprint.Depth));
    const UINT64 fullRowBytes =
        static_cast<UINT64>(fp.Footprint.RowPitch) * static_cast<UINT64>(numRows) * depth;
    const UINT64 rawBytes = (std::max)(totalBytes, fullRowBytes);
    const UINT64 paddedBytes = (rawBytes + 255ull) & ~255ull;
    if (paddedBytes == 0ull || paddedBytes > kMaxSingleTextureReadbackBytes) {
        st.skippedTooLarge.fetch_add(1ull, std::memory_order_relaxed);
        return nullptr;
    }
    fp.Offset = 0ull;
    fp.Footprint.Format = copyFormat;

    // Require either a 1x1x1 single-texel target (offset 0 under every swizzle)
    // or a verified Scarlett LINEAR layout whose mip-0 offset, row pitch, and
    // volume depth stride match PC CopyTextureRegion verbatim. Returning linear
    // PC bytes for a tiled multi-texel Scarlett texture corrupts CPU reads or
    // hijacks CPU writes away from titleAddress_.
    D3D12_RESOURCE_DESC layoutDesc = scarlettDesc;
    layoutDesc.Dimension = nativeDesc.Dimension;
    layoutDesc.Width = nativeDesc.Width;
    layoutDesc.Height = nativeDesc.Height;
    layoutDesc.DepthOrArraySize = nativeDesc.DepthOrArraySize;
    layoutDesc.MipLevels = nativeDesc.MipLevels;
    layoutDesc.Format = copyFormat;
    layoutDesc.SampleDesc = nativeDesc.SampleDesc;

    ScarlettTextureLayout scarlettLay{};
    const HRESULT layHr = ComputeScarlettTextureLayout(layoutDesc, scarlettLay);
    const UINT resolvedSwz = SUCCEEDED(layHr) ? static_cast<UINT>(scarlettLay.swizzleMode) : 0xFFu;
    const UINT scarlettRowPitch = (SUCCEEDED(layHr) && scarlettLay.mipLevels > 0u)
        ? scarlettLay.mips[0].rowPitchBytes
        : 0u;
    const bool isSingleTexel =
        nativeDesc.Width == 1ull &&
        nativeDesc.Height == 1u &&
        nativeDesc.DepthOrArraySize == 1u &&
        nativeDesc.MipLevels <= 1u;
    const UINT64 pcSliceStride =
        static_cast<UINT64>(fp.Footprint.RowPitch) * static_cast<UINT64>(numRows);
    const bool scarlettIsMatchingLinear =
        SUCCEEDED(layHr) &&
        scarlettLay.swizzleMode == XG_SWIZZLE_MODE_LINEAR &&
        scarlettLay.pattern2d == nullptr &&
        scarlettLay.pattern3d == nullptr &&
        scarlettLay.mipLevels > 0u &&
        scarlettLay.mips[0].offsetBytes == 0u &&
        scarlettLay.mips[0].rowPitchBytes == fp.Footprint.RowPitch &&
        (!scarlettLay.volume || depth <= 1ull ||
         static_cast<UINT64>(scarlettLay.LinearDepthStrideBytes(scarlettLay.mips[0])) == pcSliceStride);
    if (!isSingleTexel && !scarlettIsMatchingLinear) {
        RecordReadbackLayoutDiagSample(
            false, nativeDesc, scarlettDesc, resolvedSwz, fp.Footprint.RowPitch, scarlettRowPitch);
        st.skippedFormat.fetch_add(1ull, std::memory_order_relaxed);
        return nullptr;
    }

    D3D12_HEAP_PROPERTIES rbHeap{};
    rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
    rbHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    rbHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    rbHeap.CreationNodeMask = 1u;
    rbHeap.VisibleNodeMask = 1u;

    D3D12_RESOURCE_DESC rbDesc{};
    rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbDesc.Alignment = 0ull;
    rbDesc.Width = paddedBytes;
    rbDesc.Height = 1u;
    rbDesc.DepthOrArraySize = 1u;
    rbDesc.MipLevels = 1u;
    rbDesc.Format = DXGI_FORMAT_UNKNOWN;
    rbDesc.SampleDesc = {1u, 0u};
    rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rbDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    Microsoft::WRL::ComPtr<ID3D12Resource> rbBuf;
    if (FAILED(device->CreateCommittedResource(
            &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(rbBuf.GetAddressOf()))) || !rbBuf) {
        return nullptr;
    }
    void* mapped = nullptr;
    if (FAILED(rbBuf->Map(0u, nullptr, &mapped)) || !mapped) {
        return nullptr;
    }
    std::memset(mapped, 0, static_cast<size_t>(paddedBytes));

    std::shared_ptr<MappedTexReadbackEntry> entry;
    try {
        entry = std::make_shared<MappedTexReadbackEntry>();
    } catch (...) {
        const D3D12_RANGE emptyWritten{0u, 0u};
        rbBuf->Unmap(0u, &emptyWritten);
        return nullptr;
    }
    entry->deviceRaw = device.Get();
    entry->nativeRaw = nativeTexture;
    entry->readbackBuffer = std::move(rbBuf);
    entry->mappedPtr = mapped;
    entry->bufferBytes = paddedBytes;
    entry->footprint = fp;
    entry->lastCopiedWriteEpoch = GpuWrittenResourceTracker::Instance().QueryWriteEpoch(nativeTexture);
    entry->lastCopiedUnknownUavEpoch = UnknownTextureUavWriteEpoch();
    entry->isUavTarget =
        (static_cast<UINT>(scarlettDesc.Flags) & static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0u;
    entry->needsInitialCopy = true;
    entry->forgotten = false;
    if (auto budget = PhysicalMemoryAccount::GetPrimaryAccount()) {
        budget->RecordStagingAlloc(paddedBytes);
        entry->budget = std::move(budget);
    }

    void* resultPtr = nullptr;
    bool inserted = false;
    AcquireSRWLockExclusive(&st.lock);
    const auto existingIt = st.entries.find(nativeTexture);
    if (existingIt != st.entries.end() && existingIt->second && !existingIt->second->forgotten) {
        resultPtr = existingIt->second->mappedPtr;
    } else if (st.liveBytes <= kMaxTotalTextureReadbackBytes &&
               paddedBytes <= kMaxTotalTextureReadbackBytes - st.liveBytes) {
        try {
            st.entries[nativeTexture] = entry;
            st.liveBytes += paddedBytes;
            bool placedHot = false;
            for (size_t i = 0u; i < Impl::kHotSlots; ++i) {
                const ID3D12Resource* expected = nullptr;
                if (st.hotNative[i].compare_exchange_strong(
                        expected, nativeTexture, std::memory_order_release, std::memory_order_relaxed)) {
                    placedHot = true;
                    break;
                }
            }
            if (!placedHot) {
                st.hotOverflowCount.fetch_add(1u, std::memory_order_release);
            }
            sLiveCount_.fetch_add(1u, std::memory_order_release);
            inserted = true;
            resultPtr = entry->mappedPtr;
        } catch (...) {
            resultPtr = nullptr;
        }
    } else {
        st.skippedCap.fetch_add(1ull, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&st.lock);

    if (inserted) {
        st.enrolledTotal.fetch_add(1ull, std::memory_order_relaxed);
        st.mapHits.fetch_add(1ull, std::memory_order_relaxed);
        RecordReadbackLayoutDiagSample(
            true, nativeDesc, scarlettDesc, resolvedSwz, fp.Footprint.RowPitch, scarlettRowPitch);
    } else if (resultPtr != nullptr) {
        st.mapHits.fetch_add(1ull, std::memory_order_relaxed);
    }
    return resultPtr;
}

void MappedTextureReadbackHub::Forget(ID3D12Resource* nativeTexture) noexcept
{
    if (!nativeTexture || !HasEnrolledTextures()) {
        return;
    }
    auto& st = State();
    std::shared_ptr<MappedTexReadbackEntry> retired;
    AcquireSRWLockExclusive(&st.lock);
    const auto it = st.entries.find(nativeTexture);
    if (it != st.entries.end()) {
        retired = std::move(it->second);
        st.entries.erase(it);
        if (retired) {
            retired->forgotten = true;
            if (st.liveBytes >= retired->bufferBytes) {
                st.liveBytes -= retired->bufferBytes;
            } else {
                st.liveBytes = 0ull;
            }
        }
        bool clearedHot = false;
        for (size_t i = 0u; i < Impl::kHotSlots; ++i) {
            if (st.hotNative[i].load(std::memory_order_relaxed) == nativeTexture) {
                st.hotNative[i].store(nullptr, std::memory_order_release);
                clearedHot = true;
                break;
            }
        }
        if (!clearedHot) {
            UINT32 ov = st.hotOverflowCount.load(std::memory_order_relaxed);
            while (ov > 0u && !st.hotOverflowCount.compare_exchange_weak(
                       ov, ov - 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {}
        }
        UINT32 lc = sLiveCount_.load(std::memory_order_relaxed);
        while (lc > 0u && !sLiveCount_.compare_exchange_weak(
                   lc, lc - 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {}
        st.retiredCount.fetch_add(1ull, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&st.lock);
    // retired is destroyed outside lock (or kept alive by any in-flight GPU KeepAlive).
}

bool MappedTextureReadbackHub::HasPendingWorkForSubmit(
    ID3D12Device* device,
    std::span<ID3D12Resource* const> batchWrittenTextures,
    bool includeInitialOrEpochWrites,
    SourceStateResolver sourceStates) const noexcept
{
    if (!device || !HasEnrolledTextures() || !sourceStates.resolve) {
        return false;
    }
    const auto& st = State();
    const auto& tracker = GpuWrittenResourceTracker::Instance();
    bool hasWork = false;
    AcquireSRWLockShared(&st.lock);
    const auto canCopy = [&sourceStates](ID3D12Resource* native) noexcept {
        D3D12_RESOURCE_STATES state{};
        return sourceStates.resolve(sourceStates.context, native, state);
    };
    if (!batchWrittenTextures.empty()) {
        for (ID3D12Resource* tex : batchWrittenTextures) {
            if (!tex) continue;
            const auto it = st.entries.find(tex);
            if (it != st.entries.end() && it->second && !it->second->forgotten &&
                it->second->deviceRaw == device && canCopy(tex)) {
                hasWork = true;
                break;
            }
        }
    }
    if (!hasWork && includeInitialOrEpochWrites) {
        const UINT64 curUnknownUavEpoch = UnknownTextureUavWriteEpoch();
        for (const auto& kv : st.entries) {
            const auto& e = kv.second;
            if (!e || e->forgotten || e->deviceRaw != device) continue;
            if (e->NeedsCopy(tracker.QueryWriteEpoch(e->nativeRaw), curUnknownUavEpoch) &&
                canCopy(e->nativeRaw)) {
                hasWork = true;
                break;
            }
        }
    }
    ReleaseSRWLockShared(&st.lock);
    return hasWork;
}

HRESULT MappedTextureReadbackHub::RecordPendingCopies(
    ID3D12GraphicsCommandList& list,
    ID3D12Device* device,
    D3D12_COMMAND_LIST_TYPE listType,
    std::span<ID3D12Resource* const> batchWrittenTextures,
    bool includeInitialOrEpochWrites,
    SourceStateResolver sourceStates,
    Microsoft::WRL::ComPtr<IUnknown>& outKeepAlive,
    UINT* outRecordedCount) noexcept
{
    outKeepAlive.Reset();
    if (outRecordedCount) {
        *outRecordedCount = 0u;
    }
    if (!device || !HasEnrolledTextures() || !sourceStates.resolve) {
        return S_FALSE;
    }

    Microsoft::WRL::ComPtr<MappedTextureReadbackKeepAlive> keepAlive;
    keepAlive.Attach(new (std::nothrow) MappedTextureReadbackKeepAlive());
    if (!keepAlive) {
        return E_OUTOFMEMORY;
    }

    auto& st = State();
    const auto& tracker = GpuWrittenResourceTracker::Instance();
    keepAlive->unknownUavEpoch = UnknownTextureUavWriteEpoch();
    HRESULT hr = S_OK;
    AcquireSRWLockShared(&st.lock);
    try {
        const auto addEntryLocked = [&](const std::shared_ptr<MappedTexReadbackEntry>& e, UINT64 curEpoch) {
            if (!e || e->forgotten || e->deviceRaw != device || !e->nativeRaw || !e->readbackBuffer) {
                return;
            }
            for (const auto& existing : keepAlive->copies) {
                if (existing.entry.get() == e.get()) {
                    return;
                }
            }
            D3D12_RESOURCE_STATES sourceState{};
            if (!sourceStates.resolve(sourceStates.context, e->nativeRaw, sourceState)) {
                return;
            }
            keepAlive->copies.push_back({e->nativeRaw, e, sourceState, curEpoch, e->deferredWriteEpoch});
        };

        for (ID3D12Resource* tex : batchWrittenTextures) {
            if (!tex) continue;
            const auto it = st.entries.find(tex);
            if (it != st.entries.end() && it->second) {
                const UINT64 curEpoch = tracker.QueryWriteEpoch(it->second->nativeRaw);
                addEntryLocked(it->second, curEpoch);
            }
        }
        if (includeInitialOrEpochWrites) {
            for (const auto& kv : st.entries) {
                const auto& e = kv.second;
                if (!e || e->forgotten || e->deviceRaw != device) continue;
                const UINT64 curEpoch = tracker.QueryWriteEpoch(e->nativeRaw);
                if (e->NeedsCopy(curEpoch, keepAlive->unknownUavEpoch)) {
                    addEntryLocked(e, curEpoch);
                }
            }
        }
    } catch (...) {
        hr = E_OUTOFMEMORY;
    }
    ReleaseSRWLockShared(&st.lock);

    if (FAILED(hr)) {
        return hr;
    }
    const size_t count = keepAlive->copies.size();
    if (count == 0u) {
        return S_FALSE;
    }

    std::vector<D3D12_RESOURCE_BARRIER> preBarriers;
    std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
    try {
        preBarriers.reserve(count + 1u);
        postBarriers.reserve(count);
        if (listType != D3D12_COMMAND_LIST_TYPE_COPY) {
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            uav.UAV.pResource = nullptr;
            preBarriers.push_back(uav);
        }
        for (const auto& copy : keepAlive->copies) {
            // A read-state combination can already include COPY_SOURCE.
            if ((copy.sourceState & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0u) {
                continue;
            }
            D3D12_RESOURCE_BARRIER toCopy{};
            toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCopy.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            toCopy.Transition.pResource = copy.source.Get();
            toCopy.Transition.Subresource = 0u;
            toCopy.Transition.StateBefore = copy.sourceState;
            toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            preBarriers.push_back(toCopy);

            D3D12_RESOURCE_BARRIER restore = toCopy;
            restore.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            restore.Transition.StateAfter = copy.sourceState;
            postBarriers.push_back(restore);
        }
    } catch (...) {
        return E_OUTOFMEMORY;
    }

    if (!preBarriers.empty()) {
        list.ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());
    }
    UINT64 batchCopiedBytes = 0ull;
    for (const auto& copy : keepAlive->copies) {
        const auto& e = copy.entry;
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = e->readbackBuffer.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = e->footprint;

        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = copy.source.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = 0u;

        list.CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        batchCopiedBytes += e->bufferBytes;
    }
    if (!postBarriers.empty()) {
        list.ResourceBarrier(static_cast<UINT>(postBarriers.size()), postBarriers.data());
    }

    st.copiesRecorded.fetch_add(static_cast<UINT64>(count), std::memory_order_relaxed);
    st.copiedBytes.fetch_add(batchCopiedBytes, std::memory_order_relaxed);
    outKeepAlive = keepAlive;
    if (outRecordedCount) {
        *outRecordedCount = static_cast<UINT>(count);
    }
    return S_OK;
}

void MappedTextureReadbackHub::NoteSubmittedCopies(
    ID3D12Device* device,
    std::span<ID3D12Resource* const> batchWrittenTextures,
    IUnknown* recordedCopies) noexcept
{
    if (!recordedCopies && batchWrittenTextures.empty()) {
        return;
    }
    auto* const recorded = static_cast<MappedTextureReadbackKeepAlive*>(recordedCopies);
    auto& st = State();
    AcquireSRWLockExclusive(&st.lock);
    for (ID3D12Resource* tex : batchWrittenTextures) {
        const auto it = st.entries.find(tex);
        if (it == st.entries.end() || !it->second || it->second->forgotten ||
            it->second->deviceRaw != device) {
            continue;
        }
        const auto& entry = it->second;
        const bool copied = recorded && std::any_of(recorded->copies.begin(), recorded->copies.end(),
            [&entry](const auto& copy) noexcept { return copy.entry.get() == entry.get(); });
        if (!copied) {
            // Batch-only writes may have no tracker epoch, so retain a pending version.
            ++entry->deferredWriteEpoch;
        }
    }
    if (recorded) {
        for (const auto& copy : recorded->copies) {
            auto& e = *copy.entry;
            if (e.forgotten) continue;
            e.needsInitialCopy = false;
            e.lastCopiedWriteEpoch = (std::max)(e.lastCopiedWriteEpoch, copy.writeEpoch);
            e.lastCopiedUnknownUavEpoch = (std::max)(e.lastCopiedUnknownUavEpoch, recorded->unknownUavEpoch);
            e.lastCopiedDeferredWriteEpoch = (std::max)(e.lastCopiedDeferredWriteEpoch, copy.deferredWriteEpoch);
        }
    }
    ReleaseSRWLockExclusive(&st.lock);
}

MappedTextureReadbackStats MappedTextureReadbackHub::SnapshotStats() const noexcept
{
    const auto& st = State();
    MappedTextureReadbackStats out{};
    out.enrolledTotal = st.enrolledTotal.load(std::memory_order_relaxed);
    out.liveCount = static_cast<UINT64>(sLiveCount_.load(std::memory_order_acquire));
    AcquireSRWLockShared(&st.lock);
    out.liveBytes = st.liveBytes;
    ReleaseSRWLockShared(&st.lock);
    out.mapHits = st.mapHits.load(std::memory_order_relaxed);
    out.nonZeroMapReads = st.nonZeroMapReads.load(std::memory_order_relaxed);
    out.copiesRecorded = st.copiesRecorded.load(std::memory_order_relaxed);
    out.copiedBytes = st.copiedBytes.load(std::memory_order_relaxed);
    out.skippedWriteOnly = st.skippedWriteOnly.load(std::memory_order_relaxed);
    out.skippedOffset = st.skippedOffset.load(std::memory_order_relaxed);
    out.skippedSubresource = st.skippedSubresource.load(std::memory_order_relaxed);
    out.skippedNotTitleTarget = st.skippedNotTitleTarget.load(std::memory_order_relaxed);
    out.skippedTooLarge = st.skippedTooLarge.load(std::memory_order_relaxed);
    out.skippedCap = st.skippedCap.load(std::memory_order_relaxed);
    out.skippedFormat = st.skippedFormat.load(std::memory_order_relaxed);
    out.retiredCount = st.retiredCount.load(std::memory_order_relaxed);
    for (size_t k = 0u; k < 4u; ++k) {
        const UINT32 bits = st.lastTinyF32Bits[k].load(std::memory_order_relaxed);
        std::memcpy(&out.lastTinyF32[k], &bits, sizeof(float));
    }
    return out;
}

void InstallMappedTextureReadbackHooks() noexcept
{
    static std::once_flag s_once;
    std::call_once(s_once, []() noexcept {
        ScarlettResource::SetMappedTextureReadbackHooks(
            &MappedTextureReadbackAcquireCallback,
            &MappedTextureReadbackForgetCallback);
    });
}

void AppendMappedTextureReadbackLayoutDiag(std::string& out) noexcept
{
    auto& diag = ReadbackLayoutDiag();
    std::array<ReadbackLayoutDiagSample, ReadbackLayoutDiagState::kMaxSamples> snap{};
    size_t count = 0u;
    AcquireSRWLockShared(&diag.lock);
    count = diag.sampleCount;
    for (size_t i = 0u; i < count; ++i) {
        snap[i] = diag.samples[i];
    }
    ReleaseSRWLockShared(&diag.lock);
    const UINT64 skippedNonLinear = diag.skippedNonLinear.load(std::memory_order_relaxed);
    if (skippedNonLinear == 0ull && count == 0u) {
        return;
    }
    char hdr[128]{};
    const int hn = std::snprintf(
        hdr, sizeof(hdr),
        "[pc_compat][rbhub_layout_diag] skippedNonLinear=%llu samples=%zu",
        static_cast<unsigned long long>(skippedNonLinear),
        count);
    if (hn > 0) {
        try {
            out.append(hdr, (std::min)(static_cast<size_t>(hn), sizeof(hdr) - 1u));
            for (size_t i = 0u; i < count; ++i) {
                const auto& s = snap[i];
                char item[160]{};
                const int in = std::snprintf(
                    item, sizeof(item),
                    " #%zu(%s d=%u %ux%ux%u fmt=%u flg=0x%X lay=0x%X swz=%u rp=%u/%u)",
                    i + 1u,
                    s.enrolled ? "ENR" : "SKIP",
                    s.dim, s.width, s.height, s.depthOrArray,
                    s.fmt, s.scarlettFlags, s.rawLayout, s.resolvedSwizzle,
                    s.pcRowPitch, s.scarlettRowPitch);
                if (in > 0) {
                    out.append(item, (std::min)(static_cast<size_t>(in), sizeof(item) - 1u));
                }
            }
            out.push_back('\n');
        } catch (...) {
        }
    }
}

} // namespace pc_compat
