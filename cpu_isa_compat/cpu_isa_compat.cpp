#include "cpu_isa_compat.h"
#include "../common/pc_compat_hash.h"
#include "../common/runtime_context.h"
#include "../common/sha256.h"
#include "../common/title_hooks_abi.h"

#include <immintrin.h>
#include <intrin.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <limits>
#include <vector>

namespace pc_compat::cpu_isa {
namespace {

constexpr size_t kSse4aTrampolinePageBytes = 4096u;
constexpr size_t kSse4aStubMaxBytes = 96u;
constexpr size_t kSse4aMaxSitesPerPage = kSse4aTrampolinePageBytes / kSse4aStubMaxBytes;

// Process-wide CLZERO compatibility runtime state.
struct SeenAddressTable {
    std::atomic<uint32_t> filledCount{0u};
    std::array<std::atomic<uintptr_t>, kMaxLoggedRvas> slots{};

    void Reset() noexcept {
        filledCount.store(0u, std::memory_order_relaxed);
        for (auto& slot : slots) {
            slot.store(0u, std::memory_order_relaxed);
        }
    }
};

std::atomic<void*> g_vehHandle{nullptr};
std::atomic<uint64_t> g_vehHitCount{0};
SeenAddressTable g_seenAddrs{};
std::atomic<uint64_t> g_mwaitxVehHitCount{0};
SeenAddressTable g_seenMwaitxAddrs{};
std::atomic<uint64_t> g_sse4aVehHitCount{0};
SeenAddressTable g_seenSse4aAddrs{};
std::atomic<uint64_t> g_clwbVehHitCount{0};
SeenAddressTable g_seenClwbAddrs{};
std::atomic<uint64_t> g_rdpruVehHitCount{0};
SeenAddressTable g_seenRdpruAddrs{};
std::atomic<uint64_t> g_rdpidVehHitCount{0};
SeenAddressTable g_seenRdpidAddrs{};

std::atomic<uintptr_t> g_mainExeBase{0};
std::atomic<uintptr_t> g_mainExeEnd{0};
std::atomic<bool> g_vehUseAvx{false};
std::atomic<bool> g_vehHasSse41{false};
std::atomic<bool> g_vehHasRdtscp{false};
std::atomic<uint64_t> g_virtualQueryCount{0};
std::atomic<uint64_t> g_mwaitxDynamicPatchCount{0};
std::atomic<uint64_t> g_clzeroDynamicPatchCount{0};
std::atomic<uint64_t> g_clwbDynamicPatchCount{0};
std::atomic<uint64_t> g_rdpruDynamicPatchCount{0};
std::atomic<uint64_t> g_sse4aDynamicPatchCount{0};
std::atomic<uint64_t> g_rdpidDynamicPatchCount{0};
std::atomic_flag g_dynPatchLock = ATOMIC_FLAG_INIT;
// Tracks a RIP currently being hot-patched so concurrently faulting threads spin
// until the replacement bytes and original page protection are published cleanly.
std::atomic<uintptr_t> g_dynPatchInFlightAddr{0u};

struct CodePatchLock {
    CodePatchLock() noexcept {
        while (g_dynPatchLock.test_and_set(std::memory_order_acquire)) {
            _mm_pause();
        }
    }
    ~CodePatchLock() noexcept {
        g_dynPatchLock.clear(std::memory_order_release);
    }
};

using NtGetNextThreadFn = LONG(NTAPI*)(
    HANDLE ProcessHandle,
    HANDLE ThreadHandle,
    ACCESS_MASK DesiredAccess,
    ULONG HandleAttributes,
    ULONG Flags,
    PHANDLE NewThreadHandle);
std::atomic<NtGetNextThreadFn> g_ntGetNextThread{nullptr};

void ResolveThreadEnumerator() noexcept {
    if (!g_ntGetNextThread.load(std::memory_order_acquire)) {
        if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
            g_ntGetNextThread.store(
                reinterpret_cast<NtGetNextThreadFn>(GetProcAddress(ntdll, "NtGetNextThread")),
                std::memory_order_release);
        }
    }
}

constexpr size_t kMaxSuspendThreads = 1024u;
struct SuspendedThreadList {
    HANDLE handles[kMaxSuspendThreads]{};
    DWORD tids[kMaxSuspendThreads]{};
    size_t count = 0u;
};
// Guarded by g_dynPatchLock; kept out of VEH stack and heap-free.
SuspendedThreadList g_suspendedThreads{};

constexpr size_t kMaxDynPatchedSites = 4096u;
struct DynamicPatchedSiteTable {
    static constexpr size_t kSlotCount = kMaxDynPatchedSites * 2u;
    std::atomic<uint32_t> filledCount{0u};
    std::array<std::atomic<uintptr_t>, kSlotCount> slots{};

    static size_t FirstSlot(uintptr_t addr) noexcept {
        return static_cast<size_t>(pc_compat::hash::SplitMix64(addr)) & (kSlotCount - 1u);
    }

    void Reset() noexcept {
        filledCount.store(0u, std::memory_order_release);
        for (auto& slot : slots) {
            slot.store(0u, std::memory_order_relaxed);
        }
    }

    // Insert under g_dynPatchLock, publish before releasing the quiescent
    // writer. Slots are never removed while the handler is armed.
    void RecordLocked(uintptr_t addr) noexcept {
        const uint32_t count = filledCount.load(std::memory_order_relaxed);
        if (count == kMaxDynPatchedSites) return;
        size_t index = FirstSlot(addr);
        for (size_t probed = 0; probed < kSlotCount; ++probed) {
            const uintptr_t entry = slots[index].load(std::memory_order_relaxed);
            if (entry == addr) {
                return;
            }
            if (entry == 0u) {
                slots[index].store(addr, std::memory_order_release);
                filledCount.store(count + 1u, std::memory_order_relaxed);
                return;
            }
            index = (index + 1u) & (kSlotCount - 1u);
        }
    }

    bool Contains(uintptr_t addr) const noexcept {
        size_t index = FirstSlot(addr);
        for (size_t probed = 0; probed < kSlotCount; ++probed) {
            const uintptr_t entry = slots[index].load(std::memory_order_acquire);
            if (entry == 0u || entry == addr) return entry != 0u;
            index = (index + 1u) & (kSlotCount - 1u);
        }
        return false;
    }
};

DynamicPatchedSiteTable g_dynPatchedSites{};

// Lock-free negative cache for permanently unpatchable sites (e.g. 16-byte straddlers,
// unpadded CLZERO sites, or read-only pages) to avoid repeated lock/VirtualQuery/VirtualProtect churn.
constexpr size_t kMaxUnpatchableSites = 256u;
struct UnpatchableSiteTable {
    std::atomic<uint32_t> highWater{0u};
    std::array<std::atomic<uintptr_t>, kMaxUnpatchableSites> slots{};

    void Reset() noexcept {
        highWater.store(0u, std::memory_order_release);
        for (auto& slot : slots) {
            slot.store(0u, std::memory_order_relaxed);
        }
    }

    void Record(uintptr_t addr) noexcept {
        if (addr == 0u) {
            return;
        }
        const uint32_t hw = highWater.load(std::memory_order_acquire);
        const size_t scanLimit = (hw < kMaxUnpatchableSites) ? static_cast<size_t>(hw) : kMaxUnpatchableSites;
        for (size_t i = 0; i < scanLimit; ++i) {
            if (slots[i].load(std::memory_order_relaxed) == addr) {
                return;
            }
        }
        for (size_t i = 0; i < kMaxUnpatchableSites; ++i) {
            uintptr_t cur = slots[i].load(std::memory_order_acquire);
            if (cur == addr) {
                return;
            }
            if (cur == 0u) {
                if (slots[i].compare_exchange_strong(
                        cur, addr, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    const uint32_t needed = static_cast<uint32_t>(i + 1u);
                    uint32_t prevHw = highWater.load(std::memory_order_relaxed);
                    while (prevHw < needed &&
                           !highWater.compare_exchange_weak(
                               prevHw, needed, std::memory_order_release, std::memory_order_relaxed)) {
                    }
                    return;
                }
                if (cur == addr) {
                    return;
                }
            }
        }
    }

    bool Contains(uintptr_t addr) const noexcept {
        const uint32_t hw = highWater.load(std::memory_order_acquire);
        if (hw == 0u) {
            return false;
        }
        const size_t limit = (hw < kMaxUnpatchableSites) ? static_cast<size_t>(hw) : kMaxUnpatchableSites;
        for (size_t i = 0; i < limit; ++i) {
            if (slots[i].load(std::memory_order_acquire) == addr) {
                return true;
            }
        }
        return false;
    }
};

UnpatchableSiteTable g_unpatchableSites{};

constexpr size_t kDynTrampMaxPages = 8u;
constexpr size_t kDynTrampPageBytes = 4096u;
constexpr size_t kDynTrampSlotBytes = 96u;
struct DynamicTrampolinePage {
    void* base = nullptr;
    size_t usedOffset = 0u;
};
std::array<DynamicTrampolinePage, kDynTrampMaxPages> g_dynTrampPages{};

struct DeferredClzeroStub {
    uintptr_t site = 0u;
    uintptr_t entry = 0u;
    size_t length = 0u;
    std::array<uint8_t, 15u> original{};
};
// Only CLZERO can resume in displaced bytes. Reserve one existing RX slot
// per conflict and retain its identity until the branch is installed.
constexpr size_t kMaxDeferredClzeroStubs = kDynTrampMaxPages * (kDynTrampPageBytes / kDynTrampSlotBytes);
std::array<DeferredClzeroStub, kMaxDeferredClzeroStubs> g_deferredClzeroStubs{};
size_t g_deferredClzeroCount = 0u; // guarded by g_dynPatchLock

struct WritableRegionEntry {
    uintptr_t start = 0;
    uintptr_t end = 0;
};

struct ThreadWritableRegionCache {
    static constexpr size_t kCapacity = 4u;
    static constexpr uint32_t kMaxHits = 4096u;
    std::array<WritableRegionEntry, kCapacity> entries{};
    uint8_t nextSlot = 0u;
    uint32_t hits = 0u;
};

thread_local ThreadWritableRegionCache g_tlsWritableCache{};

void InvalidateThreadWritableCache() noexcept {
    g_tlsWritableCache.entries = {};
    g_tlsWritableCache.nextSlot = 0u;
    g_tlsWritableCache.hits = 0u;
}

SIZE_T QueryMemoryBasicInfo(LPCVOID addr, MEMORY_BASIC_INFORMATION* outMbi) noexcept {
    g_virtualQueryCount.fetch_add(1ULL, std::memory_order_relaxed);
    return VirtualQuery(addr, outMbi, sizeof(*outMbi));
}

Mode g_activeMode = Mode::Auto;
bool g_forceEnable = false;
CpuFeatures g_detectedCpu{};
bool g_hotPatchInstalled = false;
size_t g_hotPatchSize = 0;
bool g_mwaitxHotPatchInstalled = false;
size_t g_mwaitxHotPatchSites = 0;
size_t g_sse4aHotPatchSites = 0;

void EmitDebugLine(const char* fmt, ...) noexcept {
    const DWORD savedError = GetLastError();
    char line[256]{};
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    OutputDebugStringA(line);
    SetLastError(savedError);
}

bool IsProtectSatisfied(DWORD protect, bool requireWritable) noexcept {
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    if (requireWritable) {
        return base == PAGE_READWRITE ||
               base == PAGE_WRITECOPY ||
               base == PAGE_EXECUTE_READWRITE ||
               base == PAGE_EXECUTE_WRITECOPY;
    }
    return base == PAGE_READONLY ||
           base == PAGE_READWRITE ||
           base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READ ||
           base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_EXECUTE_WRITECOPY;
}

bool IsRangeAccessible(uintptr_t addr, size_t len, bool requireWritable) noexcept {
    if (addr == 0 || len == 0) {
        return false;
    }
    if (addr > (std::numeric_limits<uintptr_t>::max)() - len) {
        return false;
    }
    const uintptr_t end = addr + len;
    uintptr_t cur = addr;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (QueryMemoryBasicInfo(reinterpret_cast<LPCVOID>(cur), &mbi) != sizeof(mbi)) {
            return false;
        }
        if (mbi.State != MEM_COMMIT || !IsProtectSatisfied(mbi.Protect, requireWritable)) {
            return false;
        }
        const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (mbi.RegionSize == 0 || cur < regionBase) {
            return false;
        }
        const size_t avail = mbi.RegionSize - static_cast<size_t>(cur - regionBase);
        if (avail >= static_cast<size_t>(end - cur)) {
            return true;
        }
        cur += avail;
    }
    return true;
}

bool IsWritableRangeCached(uintptr_t addr, size_t len, bool& outFromCache) noexcept {
    outFromCache = false;
    if (addr == 0 || len == 0) {
        return false;
    }
    if (addr > (std::numeric_limits<uintptr_t>::max)() - len) {
        return false;
    }
    const uintptr_t end = addr + len;

    if (g_tlsWritableCache.hits < ThreadWritableRegionCache::kMaxHits) {
        for (const auto& entry : g_tlsWritableCache.entries) {
            if (entry.start != 0 && addr >= entry.start && end <= entry.end) {
                ++g_tlsWritableCache.hits;
                outFromCache = true;
                return true;
            }
        }
    } else {
        InvalidateThreadWritableCache();
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (QueryMemoryBasicInfo(reinterpret_cast<LPCVOID>(addr), &mbi) != sizeof(mbi)) {
        return false;
    }
    if (mbi.State != MEM_COMMIT || !IsProtectSatisfied(mbi.Protect, true)) {
        return false;
    }
    const uintptr_t regionStart = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    if (mbi.RegionSize == 0 || addr < regionStart ||
        regionStart > (std::numeric_limits<uintptr_t>::max)() - mbi.RegionSize) {
        return false;
    }
    const uintptr_t regionEnd = regionStart + mbi.RegionSize;
    if (end <= regionEnd) {
        g_tlsWritableCache.entries[g_tlsWritableCache.nextSlot] = {regionStart, regionEnd};
        g_tlsWritableCache.nextSlot =
            static_cast<uint8_t>((g_tlsWritableCache.nextSlot + 1u) % ThreadWritableRegionCache::kCapacity);
        return true;
    }
    return IsRangeAccessible(addr, len, true);
}

bool QueryModulePeBounds(HMODULE module, uintptr_t& outBase, size_t& outSizeOfImage) noexcept {
    const auto range = pc_compat::runtime_context::QueryImageRange(module);
    outBase = range.base;
    outSizeOfImage = range.size;
    return static_cast<bool>(range);
}

// Isolated streaming zero helpers: noinline guarantees VEX code never leaks into SSE2-only paths,
// and Win64 ABI ensures the faulting context (saved/restored by kernel) is never corrupted.
__declspec(noinline) void StreamZeroLine64Avx(void* alignedLine64) noexcept {
    // _mm256_setzero_ps() emits AVX1 vxorps rather than AVX2-only vpxor ymm,
    // keeping this helper valid on both AVX1 and AVX2 CPUs.
    const __m256i zero = _mm256_castps_si256(_mm256_setzero_ps());
    auto* dst = static_cast<__m256i*>(alignedLine64);
    _mm256_stream_si256(dst, zero);
    _mm256_stream_si256(dst + 1, zero);
    _mm_sfence();
    _mm256_zeroupper();
}

__declspec(noinline) void StreamZeroLine64Sse2(void* alignedLine64) noexcept {
    const __m128i zero = _mm_setzero_si128();
    auto* dst = static_cast<__m128i*>(alignedLine64);
    _mm_stream_si128(dst, zero);
    _mm_stream_si128(dst + 1, zero);
    _mm_stream_si128(dst + 2, zero);
    _mm_stream_si128(dst + 3, zero);
    _mm_sfence();
}

__declspec(noinline) bool SafeStreamZeroLine64Seh(void* alignedLine64, bool useAvx) noexcept {
    __try {
        if (useAvx) {
            StreamZeroLine64Avx(alignedLine64);
        } else {
            StreamZeroLine64Sse2(alignedLine64);
        }
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool RecordSeenAddress(SeenAddressTable& table, uintptr_t addr) noexcept {
    // O(1) fast exit once the dedup table has reached capacity.
    if (table.filledCount.load(std::memory_order_relaxed) >= kMaxLoggedRvas) {
        return false;
    }
    for (size_t i = 0; i < kMaxLoggedRvas; ++i) {
        const uintptr_t cur = table.slots[i].load(std::memory_order_acquire);
        if (cur == addr) {
            return false;
        }
        if (cur == 0) {
            uintptr_t expected = 0;
            if (table.slots[i].compare_exchange_strong(
                    expected, addr, std::memory_order_acq_rel, std::memory_order_acquire)) {
                table.filledCount.fetch_add(1u, std::memory_order_relaxed);
                return true;
            }
            if (expected == addr) {
                return false;
            }
        }
    }
    return false;
}

bool SafeReadBytesSeh(void* dst, const void* src, size_t len) noexcept {
    __try {
        std::memcpy(dst, src, len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool FetchCodeWindow(uintptr_t rip, uint8_t (&buf)[15], size_t& outLen) noexcept {
    outLen = 0;
    if (rip == 0) {
        return false;
    }

    // Fast path: RIP just executed and raised #UD, so the 4 KiB page containing RIP
    // is already committed, readable, executable, and non-PAGE_GUARD.
    // Avoid a VirtualQuery kernel syscall for the 99.6%+ case where all 15 bytes fit on this page.
    constexpr uintptr_t kPageMask = 0xFFFu;
    const size_t pageRem = 4096u - static_cast<size_t>(rip & kPageMask);
    const size_t firstChunk = (pageRem < 15u) ? pageRem : 15u;
    if (!SafeReadBytesSeh(buf, reinterpret_cast<const void*>(rip), firstChunk)) {
        return false;
    }
    outLen = firstChunk;
    if (outLen == 15u) {
        return true;
    }

    // Slow path: RIP is within the final 14 bytes of a 4 KiB page.
    // Verify the adjacent page via VirtualQuery before reading so we never strip PAGE_GUARD.
    if (rip > (std::numeric_limits<uintptr_t>::max)() - outLen) {
        return true;
    }
    uintptr_t cur = rip + outLen;
    while (outLen < 15u) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) != sizeof(mbi)) {
            break;
        }
        if (mbi.State != MEM_COMMIT || !IsProtectSatisfied(mbi.Protect, false)) {
            break;
        }
        const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (mbi.RegionSize == 0 || cur < regionBase) {
            break;
        }
        const size_t avail = mbi.RegionSize - static_cast<size_t>(cur - regionBase);
        if (avail == 0) {
            break;
        }
        const size_t need = 15u - outLen;
        const size_t chunk = (avail < need) ? avail : need;
        if (!SafeReadBytesSeh(buf + outLen, reinterpret_cast<const void*>(cur), chunk)) {
            break;
        }
        outLen += chunk;
        if (cur > (std::numeric_limits<uintptr_t>::max)() - chunk) {
            break;
        }
        cur += chunk;
    }
    return outLen > 0u;
}

bool SafeWriteBytesSeh(void* dst, const void* src, size_t len) noexcept {
    __try {
        std::memcpy(dst, src, len);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

void ResumeAndCloseOtherThreadsLocked() noexcept {
    for (size_t i = 0u; i < g_suspendedThreads.count; ++i) {
        ResumeThread(g_suspendedThreads.handles[i]);
    }
    for (size_t i = 0u; i < g_suspendedThreads.count; ++i) {
        CloseHandle(g_suspendedThreads.handles[i]);
        g_suspendedThreads.handles[i] = nullptr;
        g_suspendedThreads.tids[i] = 0u;
    }
    g_suspendedThreads.count = 0u;
}

// Suspends all other threads using lock-free kernel syscalls (no heap/CRT/loader locks)
// and synchronizes via GetThreadContext so no core retains pre-patch fetched bytes in
// its front-end/DSB pipeline (even under Hyper-V where FlushProcessWriteBuffers does
// not guarantee serializing concurrent guest Ring-3 instruction fetch).
template <class Conflicts>
bool SuspendOtherThreadsLocked(Conflicts conflicts) noexcept {
    g_suspendedThreads.count = 0u;

    const NtGetNextThreadFn ntGetNextThread = g_ntGetNextThread.load(std::memory_order_acquire);
    if (!ntGetNextThread) {
        return false;
    }

    const HANDLE selfProc = GetCurrentProcess();
    const DWORD selfTid = GetCurrentThreadId();
    constexpr LONG kNoMoreThreads = static_cast<LONG>(0x8000001Au); // STATUS_NO_MORE_ENTRIES
    bool ok = true;

    // Recheck until a full pass finds no new thread. Each additional pass
    // either consumes a slot in the bounded suspended-thread list or aborts.
    while (ok) {
        bool foundNew = false;
        HANDLE cur = nullptr;
        bool curStored = false;
        while (true) {
            HANDLE next = nullptr;
            const LONG status = ntGetNextThread(
                selfProc,
                cur,
                THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                0u,
                0u,
                &next);
            if (cur != nullptr && !curStored) {
                CloseHandle(cur);
            }
            if (status < 0 || next == nullptr) {
                ok = status == kNoMoreThreads;
                cur = nullptr;
                curStored = false;
                break;
            }

            const DWORD tid = GetThreadId(next);
            bool skip = (tid == 0u || tid == selfTid);
            for (size_t i = 0u; !skip && i < g_suspendedThreads.count; ++i) {
                if (g_suspendedThreads.tids[i] == tid) {
                    skip = true;
                }
            }
            if (skip) {
                cur = next;
                curStored = false;
                continue;
            }

            if (g_suspendedThreads.count >= kMaxSuspendThreads) {
                CloseHandle(next);
                cur = nullptr;
                curStored = false;
                ok = false;
                break;
            }

            if (SuspendThread(next) == static_cast<DWORD>(-1)) {
                DWORD exitCode = STILL_ACTIVE;
                ok = GetExitCodeThread(next, &exitCode) && exitCode != STILL_ACTIVE;
                cur = next;
                curStored = false;
                if (!ok) break;
                continue;
            }

            g_suspendedThreads.handles[g_suspendedThreads.count] = next;
            g_suspendedThreads.tids[g_suspendedThreads.count] = tid;
            ++g_suspendedThreads.count;
            foundNew = true;
            cur = next;
            curStored = true;
        }
        if (cur != nullptr && !curStored) {
            CloseHandle(cur);
        }
        if (!foundNew) {
            break;
        }
    }

    if (ok) {
        // GetThreadContext blocks until each thread's kernel suspend APC completes,
        // ensuring it has left Ring 3 and will serialize via IRETQ/SYSRET on resume.
        alignas(16) CONTEXT ctx{};
        for (size_t i = 0u; i < g_suspendedThreads.count; ++i) {
            ctx.ContextFlags = CONTEXT_CONTROL;
            const HANDLE thread = g_suspendedThreads.handles[i];
            if (GetThreadContext(thread, &ctx)) {
                const uintptr_t thRip = static_cast<uintptr_t>(ctx.Rip);
                if (conflicts(thRip)) {
                    ok = false;
                    break;
                }
            } else {
                DWORD exitCode = STILL_ACTIVE;
                if (!GetExitCodeThread(thread, &exitCode) || exitCode == STILL_ACTIVE) {
                    ok = false;
                    break;
                }
            }
        }
    }

    if (!ok) {
        ResumeAndCloseOtherThreadsLocked();
        return false;
    }
    return true;
}

bool IsExecutableCodeProtect(DWORD protect) noexcept {
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    return base == PAGE_EXECUTE ||
           base == PAGE_EXECUTE_READ ||
           base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_EXECUTE_WRITECOPY;
}

// The caller holds CodePatchLock and has prepared all replacement bytes. Keep
// other threads quiescent through the write, instruction-cache flush and RX restore.
bool IsExecutableCodeRange(uintptr_t address, size_t size) noexcept {
    MEMORY_BASIC_INFORMATION region{};
    return size && VirtualQuery(reinterpret_cast<void*>(address), &region, sizeof(region)) == sizeof(region) &&
        region.State == MEM_COMMIT && IsExecutableCodeProtect(region.Protect) &&
        size <= region.RegionSize - (address - reinterpret_cast<uintptr_t>(region.BaseAddress));
}

void RestoreCodeProtection(void* address, size_t size, DWORD protection) noexcept {
    DWORD ignored = 0;
    if (!VirtualProtect(address, size, protection, &ignored)) {
        (void)VirtualProtect(address, size, protection, &ignored);
    }
}

enum class QuiescentWriteStatus : uint8_t {
    FailedPermanent,
    RipConflict,
    Applied,
};

template <class Write>
QuiescentWriteStatus WriteQuiescentCodeLocked(uintptr_t address, size_t size, Write write) noexcept {
    if (!IsExecutableCodeRange(address, size)) return QuiescentWriteStatus::FailedPermanent;
    auto* const dst = reinterpret_cast<uint8_t*>(address);
    DWORD oldProtect = 0;
    if (!VirtualProtect(dst, size, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return QuiescentWriteStatus::FailedPermanent;
    }

    bool ripConflict = false;
    const bool suspended = SuspendOtherThreadsLocked([&](uintptr_t rip) noexcept {
        ripConflict = rip > address && rip - address < size;
        return ripConflict;
    });
    const bool applied = suspended && write(dst);
    if (applied) {
        FlushInstructionCache(GetCurrentProcess(), dst, size);
    }
    RestoreCodeProtection(dst, size, oldProtect);
    if (suspended) {
        ResumeAndCloseOtherThreadsLocked();
    }
    // An applied branch already owns its trampoline even if restoring RX failed.
    if (applied) return QuiescentWriteStatus::Applied;
    return ripConflict ? QuiescentWriteStatus::RipConflict : QuiescentWriteStatus::FailedPermanent;
}

void EmitMultiByteNops(uint8_t* dst, size_t len) noexcept {
    static constexpr uint8_t kNop1[1] = {0x90u};
    static constexpr uint8_t kNop2[2] = {0x66u, 0x90u};
    static constexpr uint8_t kNop3[3] = {0x0Fu, 0x1Fu, 0x00u};
    static constexpr uint8_t kNop4[4] = {0x0Fu, 0x1Fu, 0x40u, 0x00u};
    static constexpr uint8_t kNop5[5] = {0x0Fu, 0x1Fu, 0x44u, 0x00u, 0x00u};
    static constexpr uint8_t kNop6[6] = {0x66u, 0x0Fu, 0x1Fu, 0x44u, 0x00u, 0x00u};
    static constexpr uint8_t kNop7[7] = {0x0Fu, 0x1Fu, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kNop8[8] = {0x0Fu, 0x1Fu, 0x84u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr uint8_t kNop9[9] = {0x66u, 0x0Fu, 0x1Fu, 0x84u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};

    size_t pos = 0u;
    while (pos < len) {
        const size_t rem = len - pos;
        const uint8_t* seq = kNop1;
        size_t chunk = 1u;
        if (rem >= 9u) {
            seq = kNop9;
            chunk = 9u;
        } else if (rem == 8u) {
            seq = kNop8;
            chunk = 8u;
        } else if (rem == 7u) {
            seq = kNop7;
            chunk = 7u;
        } else if (rem == 6u) {
            seq = kNop6;
            chunk = 6u;
        } else if (rem == 5u) {
            seq = kNop5;
            chunk = 5u;
        } else if (rem == 4u) {
            seq = kNop4;
            chunk = 4u;
        } else if (rem == 3u) {
            seq = kNop3;
            chunk = 3u;
        } else if (rem == 2u) {
            seq = kNop2;
            chunk = 2u;
        }
        std::memcpy(dst + pos, seq, chunk);
        pos += chunk;
    }
}

enum class AtomicPatchOutcome : uint8_t {
    FailedPermanent = 0,
    PatchedNow = 1,
    AlreadyChanged = 2,
    RipConflict = 3,
};

enum class DynPatchResult : uint8_t {
    NotPatched = 0,
    PatchedNow = 1,
    AlreadyPatched = 2,
};

AtomicPatchOutcome TryAtomicPatchBytes16Locked(
    uintptr_t patchAddr,
    const uint8_t* expected,
    const uint8_t* replacement,
    size_t len) noexcept {
    if (!expected || !replacement || len == 0u || len > 16u) {
        return AtomicPatchOutcome::FailedPermanent;
    }
    const size_t offIn16 = static_cast<size_t>(patchAddr & 15u);
    if (offIn16 + len > 16u) {
        return AtomicPatchOutcome::FailedPermanent;
    }

    const uintptr_t aligned16 = patchAddr & ~static_cast<uintptr_t>(15u);
    uint8_t curBytes[16]{};
    if (!SafeReadBytesSeh(curBytes, reinterpret_cast<const void*>(aligned16), sizeof(curBytes))) {
        return AtomicPatchOutcome::FailedPermanent;
    }
    if (std::memcmp(curBytes + offIn16, expected, len) != 0) {
        return AtomicPatchOutcome::AlreadyChanged;
    }

    // Stop all other threads in kernel mode before modifying multi-byte code so no core
    // can splice old opcode prefixes (e.g. 0F 01) with new replacement bytes across XMC.
    // No heap, CRT, or loader-lock calls occur while threads are suspended.
    g_dynPatchInFlightAddr.store(patchAddr, std::memory_order_release);

    const QuiescentWriteStatus status = WriteQuiescentCodeLocked(patchAddr, len, [&](uint8_t* dst) noexcept {
        if (!SafeWriteBytesSeh(dst, replacement, len)) return false;
        g_dynPatchedSites.RecordLocked(patchAddr);
        return true;
    });
    g_dynPatchInFlightAddr.store(0u, std::memory_order_release);
    switch (status) {
    case QuiescentWriteStatus::Applied: return AtomicPatchOutcome::PatchedNow;
    case QuiescentWriteStatus::RipConflict: return AtomicPatchOutcome::RipConflict;
    default: return AtomicPatchOutcome::FailedPermanent;
    }
}

bool TryAtomicPatchBytes16(
    uintptr_t patchAddr,
    const uint8_t* expected,
    const uint8_t* replacement,
    size_t len) noexcept {
    if (len == 0u || len > 16u) {
        return false;
    }
    if (g_unpatchableSites.Contains(patchAddr)) {
        return false;
    }
    const size_t offIn16 = static_cast<size_t>(patchAddr & 15u);
    if (offIn16 + len > 16u) {
        g_unpatchableSites.Record(patchAddr);
        return false;
    }

    const CodePatchLock lock;
    const AtomicPatchOutcome outcome = TryAtomicPatchBytes16Locked(patchAddr, expected, replacement, len);
    if (outcome == AtomicPatchOutcome::FailedPermanent) {
        g_unpatchableSites.Record(patchAddr);
    }
    return outcome == AtomicPatchOutcome::PatchedNow;
}

bool TryDynamicPatchWaitInstruction(uintptr_t rip, bool isMwaitx, bool addr32) noexcept {
    const uint8_t expectedOp = isMwaitx ? 0xFBu : 0xFAu;
    uint8_t expected[4]{};
    uint8_t replacement[4]{};
    size_t len = 3u;
    if (addr32) {
        len = 4u;
        expected[0] = 0x67u;
        expected[1] = 0x0Fu;
        expected[2] = 0x01u;
        expected[3] = expectedOp;
        if (isMwaitx) {
            replacement[0] = 0xF3u;
            replacement[1] = 0x90u;
            replacement[2] = 0x66u;
            replacement[3] = 0x90u;
        } else {
            replacement[0] = 0x0Fu;
            replacement[1] = 0x1Fu;
            replacement[2] = 0x40u;
            replacement[3] = 0x00u;
        }
    } else {
        expected[0] = 0x0Fu;
        expected[1] = 0x01u;
        expected[2] = expectedOp;
        if (isMwaitx) {
            replacement[0] = 0xF3u;
            replacement[1] = 0x90u;
            replacement[2] = 0x90u;
        } else {
            replacement[0] = 0x0Fu;
            replacement[1] = 0x1Fu;
            replacement[2] = 0x00u;
        }
    }

    const bool patchedNow = TryAtomicPatchBytes16(rip, expected, replacement, len);
    if (patchedNow) {
        g_mwaitxDynamicPatchCount.fetch_add(1ULL, std::memory_order_relaxed);
    }
    return patchedNow;
}

bool TryDynamicPatchClwbInstruction(uintptr_t rip, const uint8_t* expected, size_t insnLen) noexcept {
    if (!expected || insnLen < 4u || insnLen > 15u) {
        return false;
    }
    uint8_t nopBuf[15]{};
    EmitMultiByteNops(nopBuf, insnLen);
    const bool patchedNow = TryAtomicPatchBytes16(rip, expected, nopBuf, insnLen);
    if (patchedNow) {
        g_clwbDynamicPatchCount.fetch_add(1ULL, std::memory_order_relaxed);
    }
    return patchedNow;
}

bool TryDynamicPatchRdpruInstruction(uintptr_t rip) noexcept {
    static constexpr uint8_t kExpected[3] = {0x0Fu, 0x01u, 0xFDu};
    static constexpr uint8_t kReplacement[3] = {0x0Fu, 0x31u, 0x90u}; // rdtsc; nop
    const bool patchedNow = TryAtomicPatchBytes16(rip, kExpected, kReplacement, sizeof(kExpected));
    if (patchedNow) {
        g_rdpruDynamicPatchCount.fetch_add(1ULL, std::memory_order_relaxed);
    }
    return patchedNow;
}

bool TryComputeRel32(uintptr_t fromNextRip, uintptr_t toAddr, int32_t& outRel32) noexcept;
void* AllocateNearTrampolinePage(
    uintptr_t moduleBase,
    size_t sizeOfImage,
    const uintptr_t* siteAddrs,
    const size_t* siteLens,
    size_t siteCount) noexcept;
bool EmitInsertqImmTrampolineStub(
    uint8_t* stubDst,
    size_t stubCap,
    uintptr_t stubRuntimeAddr,
    uintptr_t returnAddr,
    uint8_t dstIdx,
    uint8_t srcIdx,
    uint8_t imm0,
    uint8_t imm1,
    size_t& outStubLen) noexcept;
bool EmitExtrqImmTrampolineStub(
    uint8_t* stubDst,
    size_t stubCap,
    uintptr_t stubRuntimeAddr,
    uintptr_t returnAddr,
    uint8_t dstIdx,
    uint8_t imm0,
    uint8_t imm1,
    size_t& outStubLen) noexcept;
bool EmitRdpidTrampolineStub(
    uint8_t* stubDst,
    size_t stubCap,
    uintptr_t stubRuntimeAddr,
    uintptr_t returnAddr,
    uint8_t dstReg,
    size_t& outStubLen) noexcept;

size_t MatchStandardNopLen(const uint8_t* code, size_t codeLen, size_t pos) noexcept {
    if (pos >= codeLen) {
        return 0u;
    }
    const size_t rem = codeLen - pos;
    const uint8_t* p = code + pos;
    if (p[0] == 0x90u) {
        return 1u;
    }
    if (rem >= 2u && p[0] == 0x66u && p[1] == 0x90u) {
        return 2u;
    }
    if (rem >= 3u && p[0] == 0x0Fu && p[1] == 0x1Fu) {
        if (p[2] == 0x00u) {
            return 3u;
        }
        if (rem >= 4u && p[2] == 0x40u && p[3] == 0x00u) {
            return 4u;
        }
        if (rem >= 5u && p[2] == 0x44u && p[3] == 0x00u && p[4] == 0x00u) {
            return 5u;
        }
        if (rem >= 7u && p[2] == 0x80u && p[3] == 0x00u && p[4] == 0x00u && p[5] == 0x00u && p[6] == 0x00u) {
            return 7u;
        }
        if (rem >= 8u && p[2] == 0x84u && p[3] == 0x00u && p[4] == 0x00u && p[5] == 0x00u && p[6] == 0x00u && p[7] == 0x00u) {
            return 8u;
        }
    }
    if (rem >= 6u && p[0] == 0x66u && p[1] == 0x0Fu && p[2] == 0x1Fu) {
        if (p[3] == 0x44u && p[4] == 0x00u && p[5] == 0x00u) {
            return 6u;
        }
        if (rem >= 9u && p[3] == 0x84u && p[4] == 0x00u && p[5] == 0x00u && p[6] == 0x00u && p[7] == 0x00u && p[8] == 0x00u) {
            return 9u;
        }
    }
    if (rem >= 10u && p[0] == 0x66u && p[1] == 0x2Eu && p[2] == 0x0Fu && p[3] == 0x1Fu &&
        p[4] == 0x84u && p[5] == 0x00u && p[6] == 0x00u && p[7] == 0x00u && p[8] == 0x00u && p[9] == 0x00u) {
        return 10u;
    }
    return 0u;
}

size_t MatchSafeLoopInsn(const uint8_t* code, size_t codeLen, size_t pos) noexcept {
    if (pos + 2u > codeLen) {
        return 0u;
    }
    const uint8_t b0 = code[pos];
    const uint8_t b1 = code[pos + 1u];

    // 2-byte 32-bit cmp/test reg32, reg32
    if ((b0 == 0x39u || b0 == 0x3Bu || b0 == 0x85u) && (b1 & 0xC0u) == 0xC0u) {
        return 2u;
    }
    // 2-byte 32-bit dec reg32 (excluding esp)
    if (b0 == 0xFFu && (b1 & 0xF8u) == 0xC8u && (b1 & 0x07u) != 4u) {
        return 2u;
    }

    if (pos + 3u > codeLen) {
        return 0u;
    }
    const uint8_t b2 = code[pos + 2u];

    // 3-byte 32-bit add/sub reg32, imm8 (excluding esp)
    if (b0 == 0x83u && ((b1 & 0xF8u) == 0xC0u || (b1 & 0xF8u) == 0xE8u) && (b1 & 0x07u) != 4u) {
        return 3u;
    }
    // add/sub reg64, imm8 (excluding rsp)
    if ((b0 == 0x48u || b0 == 0x49u) && b1 == 0x83u && pos + 4u <= codeLen) {
        const uint8_t opExt = b2 & 0xF8u;
        const uint8_t rm = b2 & 0x07u;
        if ((opExt == 0xC0u || opExt == 0xE8u) && !(b0 == 0x48u && rm == 4u)) {
            return 4u;
        }
    }
    // lea reg64, [reg64 + disp8] (excluding SIB rm==4 and rsp destination)
    if ((b0 == 0x48u || b0 == 0x49u || b0 == 0x4Cu || b0 == 0x4Du) &&
        b1 == 0x8Du && (b2 & 0xC0u) == 0x40u && (b2 & 0x07u) != 4u &&
        pos + 4u <= codeLen) {
        const bool dstIsRsp = ((b0 & 0x04u) == 0u) && (((b2 >> 3u) & 0x07u) == 4u);
        if (!dstIsRsp) {
            return 4u;
        }
    }
    // mov reg64, reg64 (excluding rsp destination)
    if ((b0 == 0x48u || b0 == 0x49u || b0 == 0x4Cu || b0 == 0x4Du) &&
        (b1 == 0x89u || b1 == 0x8Bu) && (b2 & 0xC0u) == 0xC0u) {
        const bool dstIsRsp = (b1 == 0x89u)
            ? (((b0 & 0x01u) == 0u) && ((b2 & 0x07u) == 4u))
            : (((b0 & 0x04u) == 0u) && (((b2 >> 3u) & 0x07u) == 4u));
        if (!dstIsRsp) {
            return 3u;
        }
    }
    // cmp reg64, reg64 or test reg64, reg64
    if ((b0 == 0x48u || b0 == 0x49u || b0 == 0x4Cu || b0 == 0x4Du) &&
        (b1 == 0x39u || b1 == 0x3Bu || b1 == 0x85u) &&
        (b2 & 0xC0u) == 0xC0u) {
        return 3u;
    }
    // dec reg64 (excluding rsp)
    if ((b0 == 0x48u || b0 == 0x49u) && b1 == 0xFFu && (b2 & 0xF8u) == 0xC8u &&
        !(b0 == 0x48u && (b2 & 0x07u) == 4u)) {
        return 3u;
    }
    return 0u;
}

bool IsBackwardShortBranchToOrBeforeStart(const uint8_t* code, size_t codeLen, size_t pos) noexcept {
    if (pos + 2u > codeLen) {
        return false;
    }
    const uint8_t op = code[pos];
    const bool isShortBranch =
        (op >= 0x72u && op <= 0x77u) ||
        (op >= 0x7Cu && op <= 0x7Fu) ||
        op == 0xEBu;
    if (!isShortBranch) {
        return false;
    }
    const int8_t rel8 = static_cast<int8_t>(code[pos + 1u]);
    if (rel8 >= 0) {
        return false;
    }
    return (static_cast<intptr_t>(pos + 2u) + static_cast<intptr_t>(rel8)) <= 0;
}

bool AnalyzeSafeClzeroPatchSite(
    const uint8_t* code,
    size_t codeLen,
    size_t& outPatchLen,
    size_t& outDispLen) noexcept {
    outPatchLen = 0u;
    outDispLen = 0u;
    if (!code || codeLen < 5u || code[0] != 0x0Fu || code[1] != 0x01u || code[2] != 0xFCu) {
        return false;
    }

    // Case 1: CLZERO followed immediately by >= 2 bytes of standard NOP padding.
    size_t p = 3u;
    while (p < codeLen && p < 5u) {
        const size_t nopLen = MatchStandardNopLen(code, codeLen, p);
        if (nopLen == 0u) {
            break;
        }
        p += nopLen;
    }
    if (p >= 5u && p <= 12u) {
        outPatchLen = p;
        outDispLen = 0u;
        return true;
    }

    // Case 2: Verified tight CLZERO loop body followed by a short backward branch to <= RIP.
    const size_t d1 = MatchSafeLoopInsn(code, codeLen, 3u);
    if (d1 < 2u || d1 > 4u) {
        return false;
    }
    const size_t afterD1 = 3u + d1;
    if (IsBackwardShortBranchToOrBeforeStart(code, codeLen, afterD1)) {
        outPatchLen = afterD1;
        outDispLen = d1;
        return true;
    }
    const size_t d2 = MatchSafeLoopInsn(code, codeLen, afterD1);
    if (d2 > 0u && IsBackwardShortBranchToOrBeforeStart(code, codeLen, afterD1 + d2)) {
        outPatchLen = afterD1;
        outDispLen = d1;
        return true;
    }
    return false;
}

bool EmitClzeroTrampolineStub(
    uint8_t* stubDst,
    size_t stubCap,
    uintptr_t stubRuntimeAddr,
    uintptr_t returnAddr,
    bool useAvx,
    const uint8_t* displacedBytes,
    size_t displacedLen,
    size_t& outStubLen) noexcept {
    outStubLen = 0u;
    if (!stubDst || stubCap < kDynTrampSlotBytes || displacedLen > 4u) {
        return false;
    }

    size_t p = 0u;
    auto emit = [&](uint8_t b) { stubDst[p++] = b; };
    auto emitBytes = [&](const uint8_t* src, size_t n) {
        if (n > 0u) {
            std::memcpy(stubDst + p, src, n);
            p += n;
        }
    };
    auto emit32 = [&](uint32_t v) {
        std::memcpy(stubDst + p, &v, 4u);
        p += 4u;
    };

    if (useAvx) {
        static constexpr uint8_t kAvxBody[] = {
            0x9Cu,                               // pushfq
            0x50u,                               // push rax
            0x48u, 0x83u, 0xECu, 0x20u,          // sub rsp, 32
            0xC5u, 0xFEu, 0x7Fu, 0x04u, 0x24u,   // vmovdqu ymmword ptr [rsp], ymm0
            0x48u, 0x83u, 0xE0u, 0xC0u,          // and rax, -64
            0xC5u, 0xF8u, 0x57u, 0xC0u,          // vxorps xmm0, xmm0, xmm0
            0xC5u, 0xFDu, 0xE7u, 0x00u,          // vmovntdq ymmword ptr [rax], ymm0
            0xC5u, 0xFDu, 0xE7u, 0x40u, 0x20u,   // vmovntdq ymmword ptr [rax + 0x20], ymm0
            0x0Fu, 0xAEu, 0xF8u,                 // sfence
            0xC5u, 0xFEu, 0x6Fu, 0x04u, 0x24u,   // vmovdqu ymm0, ymmword ptr [rsp]
            0x48u, 0x83u, 0xC4u, 0x20u,          // add rsp, 32
            0x58u,                               // pop rax
            0x9Du,                               // popfq
        };
        emitBytes(kAvxBody, sizeof(kAvxBody));
    } else {
        static constexpr uint8_t kSse2Body[] = {
            0x9Cu,                               // pushfq
            0x50u,                               // push rax
            0x48u, 0x83u, 0xECu, 0x10u,          // sub rsp, 16
            0xF3u, 0x0Fu, 0x7Fu, 0x04u, 0x24u,   // movdqu xmmword ptr [rsp], xmm0
            0x48u, 0x83u, 0xE0u, 0xC0u,          // and rax, -64
            0x66u, 0x0Fu, 0xEFu, 0xC0u,          // pxor xmm0, xmm0
            0x66u, 0x0Fu, 0xE7u, 0x00u,          // movntdq xmmword ptr [rax], xmm0
            0x66u, 0x0Fu, 0xE7u, 0x40u, 0x10u,   // movntdq xmmword ptr [rax + 0x10], xmm0
            0x66u, 0x0Fu, 0xE7u, 0x40u, 0x20u,   // movntdq xmmword ptr [rax + 0x20], xmm0
            0x66u, 0x0Fu, 0xE7u, 0x40u, 0x30u,   // movntdq xmmword ptr [rax + 0x30], xmm0
            0x0Fu, 0xAEu, 0xF8u,                 // sfence
            0xF3u, 0x0Fu, 0x6Fu, 0x04u, 0x24u,   // movdqu xmm0, xmmword ptr [rsp]
            0x48u, 0x83u, 0xC4u, 0x10u,          // add rsp, 16
            0x58u,                               // pop rax
            0x9Du,                               // popfq
        };
        emitBytes(kSse2Body, sizeof(kSse2Body));
    }

    emitBytes(displacedBytes, displacedLen);

    int32_t backRel32 = 0;
    if (!TryComputeRel32(stubRuntimeAddr + p + 5u, returnAddr, backRel32)) {
        return false;
    }
    emit(0xE9u);
    emit32(static_cast<uint32_t>(backRel32));

    if (p > stubCap) {
        return false;
    }
    outStubLen = p;
    return true;
}

AtomicPatchOutcome PublishDynamicTrampolineLocked(
    uintptr_t rip, const uint8_t* expectedCode, size_t patchLen, int32_t branchOffset) noexcept {
    uint8_t patchBuf[16]{0xE9u};
    std::memcpy(patchBuf + 1u, &branchOffset, sizeof(branchOffset));
    if (patchLen > 5u) {
        EmitMultiByteNops(patchBuf + 5u, patchLen - 5u);
    }
    return TryAtomicPatchBytes16Locked(rip, expectedCode, patchBuf, patchLen);
}

template <typename EmitStubFn>
DynPatchResult TryInstallDynamicTrampolineStub(
    uintptr_t rip,
    const uint8_t* expectedCode,
    size_t patchLen,
    EmitStubFn&& emitStub,
    uintptr_t* resumeAfterConflict = nullptr) noexcept {
    if (!expectedCode || patchLen < 5u || patchLen > 15u) {
        return DynPatchResult::NotPatched;
    }
    if (g_unpatchableSites.Contains(rip)) {
        return DynPatchResult::NotPatched;
    }
    const size_t offIn16 = static_cast<size_t>(rip & 15u);
    if (offIn16 + patchLen > 16u) {
        g_unpatchableSites.Record(rip);
        return DynPatchResult::NotPatched;
    }

    const CodePatchLock lock;
    DynPatchResult result = DynPatchResult::NotPatched;
    bool permanentFail = false;
    const uintptr_t aligned16 = rip & ~static_cast<uintptr_t>(15u);
    uint8_t curBytes[16]{};
    if (!SafeReadBytesSeh(curBytes, reinterpret_cast<const void*>(aligned16), sizeof(curBytes))) {
        permanentFail = true;
    } else if (std::memcmp(curBytes + offIn16, expectedCode, patchLen) != 0) {
        if (g_dynPatchedSites.Contains(rip)) {
            result = DynPatchResult::AlreadyPatched;
        }
    } else {
        if (resumeAfterConflict) {
            for (size_t i = 0u; i < g_deferredClzeroCount; ++i) {
                const auto& deferred = g_deferredClzeroStubs[i];
                if (deferred.site != rip || deferred.length != patchLen ||
                    std::memcmp(deferred.original.data(), expectedCode, patchLen) != 0) {
                    continue;
                }
                int32_t branchOffset = 0;
                const auto outcome = TryComputeRel32(rip + 5u, deferred.entry, branchOffset)
                    ? PublishDynamicTrampolineLocked(rip, expectedCode, patchLen, branchOffset)
                    : AtomicPatchOutcome::FailedPermanent;
                if (outcome == AtomicPatchOutcome::RipConflict) {
                    *resumeAfterConflict = deferred.entry;
                    return DynPatchResult::NotPatched;
                }
                g_deferredClzeroStubs[i] = g_deferredClzeroStubs[--g_deferredClzeroCount];
                if (outcome == AtomicPatchOutcome::PatchedNow) {
                    return DynPatchResult::PatchedNow;
                }
                if (outcome == AtomicPatchOutcome::AlreadyChanged && g_dynPatchedSites.Contains(rip)) {
                    return DynPatchResult::AlreadyPatched;
                }
                // The emitted slot stays executable for any dispatched thread.
                if (outcome == AtomicPatchOutcome::FailedPermanent) {
                    g_unpatchableSites.Record(rip);
                }
                return DynPatchResult::NotPatched;
            }
        }
        DynamicTrampolinePage* selectedPage = nullptr;
        void* newlyAllocatedPage = nullptr;
        int32_t fwdRel32 = 0;

        for (auto& page : g_dynTrampPages) {
            if (!page.base || page.usedOffset + kDynTrampSlotBytes > kDynTrampPageBytes) {
                continue;
            }
            const uintptr_t candStub = reinterpret_cast<uintptr_t>(page.base) + page.usedOffset;
            int32_t dummyBack = 0;
            if (TryComputeRel32(rip + 5u, candStub, fwdRel32) &&
                TryComputeRel32(candStub + kDynTrampSlotBytes, rip + patchLen, dummyBack)) {
                selectedPage = &page;
                break;
            }
        }

        if (!selectedPage) {
            for (auto& page : g_dynTrampPages) {
                if (page.base != nullptr) {
                    continue;
                }
                const uintptr_t searchBase = rip & ~static_cast<uintptr_t>(0xFFFFu);
                void* const allocPage = AllocateNearTrampolinePage(
                    searchBase, 0x10000u, &rip, &patchLen, 1u);
                if (!allocPage) {
                    break;
                }
                std::memset(allocPage, 0xCC, kDynTrampPageBytes);
                const uintptr_t candStub = reinterpret_cast<uintptr_t>(allocPage);
                int32_t dummyBack = 0;
                if (TryComputeRel32(rip + 5u, candStub, fwdRel32) &&
                    TryComputeRel32(candStub + kDynTrampSlotBytes, rip + patchLen, dummyBack)) {
                    newlyAllocatedPage = allocPage;
                    selectedPage = &page;
                } else {
                    VirtualFree(allocPage, 0, MEM_RELEASE);
                }
                break;
            }
        }

        if (!selectedPage) {
            permanentFail = true;
        } else {
            auto* const trampBase = static_cast<uint8_t*>(
                newlyAllocatedPage ? newlyAllocatedPage : selectedPage->base);
            const size_t stubOffset = newlyAllocatedPage ? 0u : selectedPage->usedOffset;
            const uintptr_t stubAddr = reinterpret_cast<uintptr_t>(trampBase) + stubOffset;
            uint8_t stubBuf[kDynTrampSlotBytes]{};
            std::memset(stubBuf, 0xCC, sizeof(stubBuf));
            size_t stubLen = 0u;
            if (!emitStub(stubBuf, sizeof(stubBuf), stubAddr, stubLen)) {
                if (newlyAllocatedPage) {
                    VirtualFree(newlyAllocatedPage, 0, MEM_RELEASE);
                }
                permanentFail = true;
            } else {
                bool trampReady = false;
                if (newlyAllocatedPage) {
                    // Newly allocated page is still PAGE_READWRITE: copy the first stub
                    // before the single transition to PAGE_EXECUTE_READ.
                    std::memcpy(trampBase, stubBuf, stubLen);
                    DWORD oldTrampProt = 0;
                    if (VirtualProtect(newlyAllocatedPage, kDynTrampPageBytes, PAGE_EXECUTE_READ, &oldTrampProt)) {
                        FlushInstructionCache(GetCurrentProcess(), newlyAllocatedPage, stubLen);
                        selectedPage->base = newlyAllocatedPage;
                        selectedPage->usedOffset = 0u;
                        trampReady = true;
                    } else {
                        VirtualFree(newlyAllocatedPage, 0, MEM_RELEASE);
                    }
                } else {
                    DWORD oldTrampProt = 0;
                    if (VirtualProtect(selectedPage->base, kDynTrampPageBytes, PAGE_EXECUTE_READWRITE, &oldTrampProt)) {
                        std::memcpy(trampBase + stubOffset, stubBuf, stubLen);
                        FlushInstructionCache(GetCurrentProcess(), trampBase + stubOffset, stubLen);
                        DWORD ignoredTrampProt = 0;
                        trampReady = VirtualProtect(selectedPage->base, kDynTrampPageBytes, PAGE_EXECUTE_READ, &ignoredTrampProt) != FALSE;
                    }
                }

                if (!trampReady) {
                    permanentFail = true;
                } else {
                    const AtomicPatchOutcome outcome =
                        PublishDynamicTrampolineLocked(rip, expectedCode, patchLen, fwdRel32);
                    if (outcome == AtomicPatchOutcome::PatchedNow) {
                        selectedPage->usedOffset += kDynTrampSlotBytes;
                        result = DynPatchResult::PatchedNow;
                    } else if (outcome == AtomicPatchOutcome::AlreadyChanged && g_dynPatchedSites.Contains(rip)) {
                        result = DynPatchResult::AlreadyPatched;
                    } else if (outcome == AtomicPatchOutcome::RipConflict && resumeAfterConflict) {
                        // A pending VEH context cannot resume at the old
                        // RIP+3 once another thread installs the branch.
                        // Reserve the prepared fallback; each record owns a
                        // distinct slot so the array is bounded by the pool.
                        auto& deferred = g_deferredClzeroStubs[g_deferredClzeroCount++];
                        deferred.site = rip;
                        deferred.entry = stubAddr;
                        deferred.length = patchLen;
                        std::memcpy(deferred.original.data(), expectedCode, patchLen);
                        selectedPage->usedOffset += kDynTrampSlotBytes;
                        *resumeAfterConflict = stubAddr;
                    } else if (outcome == AtomicPatchOutcome::FailedPermanent) {
                        permanentFail = true;
                    }
                }
            }
        }
    }

    if (permanentFail) {
        g_unpatchableSites.Record(rip);
    }
    return result;
}

DynPatchResult TryDynamicPatchClzeroSite(uintptr_t rip, uintptr_t& resumeAfterConflict) noexcept {
    // Check patched/in-flight state before unpatchable cache so concurrently faulting
    // threads never fall back to Rip += 3 into a freshly patched E9 rel32.
    while (g_dynPatchInFlightAddr.load(std::memory_order_acquire) == rip) {
        _mm_pause();
    }
    if (g_dynPatchedSites.Contains(rip)) {
        return DynPatchResult::AlreadyPatched;
    }
    if (g_unpatchableSites.Contains(rip)) {
        return DynPatchResult::NotPatched;
    }

    // Re-read bytes under g_dynPatchLock before classifying as unpatchable; the
    // caller's unlocked FetchCodeWindow snapshot may observe torn bytes mid-patch.
    while (g_dynPatchLock.test_and_set(std::memory_order_acquire)) {
        _mm_pause();
    }
    if (g_dynPatchedSites.Contains(rip)) {
        g_dynPatchLock.clear(std::memory_order_release);
        return DynPatchResult::AlreadyPatched;
    }
    if (g_unpatchableSites.Contains(rip)) {
        g_dynPatchLock.clear(std::memory_order_release);
        return DynPatchResult::NotPatched;
    }
    uint8_t lockedCode[15]{};
    size_t lockedCodeLen = 0u;
    if (!FetchCodeWindow(rip, lockedCode, lockedCodeLen)) {
        g_unpatchableSites.Record(rip);
        g_dynPatchLock.clear(std::memory_order_release);
        return DynPatchResult::NotPatched;
    }
    size_t patchLen = 0u;
    size_t dispLen = 0u;
    if (!AnalyzeSafeClzeroPatchSite(lockedCode, lockedCodeLen, patchLen, dispLen)) {
        g_unpatchableSites.Record(rip);
        g_dynPatchLock.clear(std::memory_order_release);
        return DynPatchResult::NotPatched;
    }
    g_dynPatchLock.clear(std::memory_order_release);

    const bool useAvx = g_vehUseAvx.load(std::memory_order_relaxed);
    const DynPatchResult res = TryInstallDynamicTrampolineStub(
        rip,
        lockedCode,
        patchLen,
        [&](uint8_t* stubBuf, size_t stubCap, uintptr_t stubAddr, size_t& outStubLen) noexcept {
            return EmitClzeroTrampolineStub(
                stubBuf,
                stubCap,
                stubAddr,
                rip + patchLen,
                useAvx,
                (dispLen > 0u) ? (lockedCode + 3u) : nullptr,
                dispLen,
                outStubLen);
        },
        &resumeAfterConflict);
    if (res == DynPatchResult::PatchedNow) {
        g_clzeroDynamicPatchCount.fetch_add(1ULL, std::memory_order_relaxed);
    }
    return res;
}

bool TryDynamicPatchSse4aInsertqImm(
    uintptr_t rip,
    const uint8_t* code,
    size_t insnLen,
    uint8_t dstIdx,
    uint8_t srcIdx,
    uint8_t imm0,
    uint8_t imm1) noexcept {
    if (insnLen < 5u || insnLen > 15u) {
        return false;
    }
    // Inserting xmmSrc[len-1:0] back into xmmSrc[len-1:0] at bit 0 is an exact no-op.
    if (dstIdx == srcIdx && (imm1 & 0x3Fu) == 0u) {
        uint8_t nopBuf[15]{};
        EmitMultiByteNops(nopBuf, insnLen);
        if (TryAtomicPatchBytes16(rip, code, nopBuf, insnLen)) {
            g_sse4aDynamicPatchCount.fetch_add(1ULL, std::memory_order_relaxed);
            return true;
        }
        return false;
    }
    const DynPatchResult res = TryInstallDynamicTrampolineStub(
        rip,
        code,
        insnLen,
        [&](uint8_t* stubBuf, size_t stubCap, uintptr_t stubAddr, size_t& outStubLen) noexcept {
            return EmitInsertqImmTrampolineStub(
                stubBuf, stubCap, stubAddr, rip + insnLen, dstIdx, srcIdx, imm0, imm1, outStubLen);
        });
    if (res == DynPatchResult::PatchedNow) {
        g_sse4aDynamicPatchCount.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
    }
    return false;
}

bool TryDynamicPatchSse4aExtrqImm(
    uintptr_t rip,
    const uint8_t* code,
    size_t insnLen,
    uint8_t dstIdx,
    uint8_t imm0,
    uint8_t imm1) noexcept {
    if (insnLen < 5u || insnLen > 15u) {
        return false;
    }
    const unsigned len = ((imm0 & 0x3Fu) == 0u) ? 64u : (imm0 & 0x3Fu);
    const unsigned idx = imm1 & 0x3Fu;
    if (len == 64u && idx == 0u) {
        uint8_t nopBuf[15]{};
        EmitMultiByteNops(nopBuf, insnLen);
        if (TryAtomicPatchBytes16(rip, code, nopBuf, insnLen)) {
            g_sse4aDynamicPatchCount.fetch_add(1ULL, std::memory_order_relaxed);
            return true;
        }
        return false;
    }
    const DynPatchResult res = TryInstallDynamicTrampolineStub(
        rip,
        code,
        insnLen,
        [&](uint8_t* stubBuf, size_t stubCap, uintptr_t stubAddr, size_t& outStubLen) noexcept {
            return EmitExtrqImmTrampolineStub(
                stubBuf, stubCap, stubAddr, rip + insnLen, dstIdx, imm0, imm1, outStubLen);
        });
    if (res == DynPatchResult::PatchedNow) {
        g_sse4aDynamicPatchCount.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
    }
    return false;
}

bool TryDynamicPatchRdpidInstruction(
    uintptr_t rip,
    const uint8_t* code,
    size_t insnLen,
    uint8_t dstReg) noexcept {
    if (insnLen < 5u || insnLen > 15u || dstReg == 4u || dstReg >= 16u ||
        !g_vehHasRdtscp.load(std::memory_order_relaxed)) {
        return false;
    }
    const DynPatchResult res = TryInstallDynamicTrampolineStub(
        rip,
        code,
        insnLen,
        [&](uint8_t* stubBuf, size_t stubCap, uintptr_t stubAddr, size_t& outStubLen) noexcept {
            return EmitRdpidTrampolineStub(
                stubBuf, stubCap, stubAddr, rip + insnLen, dstReg, outStubLen);
        });
    if (res == DynPatchResult::PatchedNow) {
        g_rdpidDynamicPatchCount.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
    }
    return false;
}

uint64_t ReadGpr(const CONTEXT& ctx, uint8_t reg) noexcept {
    switch (reg & 0x0Fu) {
        case 0u: return ctx.Rax;
        case 1u: return ctx.Rcx;
        case 2u: return ctx.Rdx;
        case 3u: return ctx.Rbx;
        case 4u: return ctx.Rsp;
        case 5u: return ctx.Rbp;
        case 6u: return ctx.Rsi;
        case 7u: return ctx.Rdi;
        case 8u: return ctx.R8;
        case 9u: return ctx.R9;
        case 10u: return ctx.R10;
        case 11u: return ctx.R11;
        case 12u: return ctx.R12;
        case 13u: return ctx.R13;
        case 14u: return ctx.R14;
        case 15u: return ctx.R15;
        default: return 0ULL;
    }
}

void WriteGpr(CONTEXT& ctx, uint8_t reg, uint64_t val) noexcept {
    switch (reg & 0x0Fu) {
        case 0u: ctx.Rax = val; break;
        case 1u: ctx.Rcx = val; break;
        case 2u: ctx.Rdx = val; break;
        case 3u: ctx.Rbx = val; break;
        case 4u: ctx.Rsp = val; break;
        case 5u: ctx.Rbp = val; break;
        case 6u: ctx.Rsi = val; break;
        case 7u: ctx.Rdi = val; break;
        case 8u: ctx.R8 = val; break;
        case 9u: ctx.R9 = val; break;
        case 10u: ctx.R10 = val; break;
        case 11u: ctx.R11 = val; break;
        case 12u: ctx.R12 = val; break;
        case 13u: ctx.R13 = val; break;
        case 14u: ctx.R14 = val; break;
        case 15u: ctx.R15 = val; break;
        default: break;
    }
}

bool DecodeModRmMemInsnLength(
    const uint8_t* code,
    size_t codeLen,
    size_t& pos,
    uint8_t modrm) noexcept {
    const uint8_t mod = (modrm >> 6u) & 0x03u;
    const uint8_t rmLow = modrm & 0x07u;
    if (mod == 3u) {
        return false;
    }
    if (rmLow == 4u) {
        if (pos + 1u > codeLen || pos + 1u > 15u) {
            return false;
        }
        const uint8_t sib = code[pos++];
        const uint8_t baseLow = sib & 0x07u;
        if (mod == 0u && baseLow == 5u) {
            pos += 4u;
        } else if (mod == 1u) {
            pos += 1u;
        } else if (mod == 2u) {
            pos += 4u;
        }
    } else if (mod == 0u && rmLow == 5u) {
        pos += 4u;
    } else if (mod == 1u) {
        pos += 1u;
    } else if (mod == 2u) {
        pos += 4u;
    }
    return pos <= codeLen && pos <= 15u;
}

bool ComputeModRmEa(
    const CONTEXT& ctx,
    uintptr_t rip,
    const uint8_t* code,
    size_t codeLen,
    size_t& pos,
    uint8_t modrm,
    bool rexX,
    bool rexB,
    bool addr32,
    uintptr_t& outEa) noexcept {
    const uint8_t mod = (modrm >> 6u) & 0x03u;
    const uint8_t rmLow = modrm & 0x07u;
    const uint8_t rm = static_cast<uint8_t>((rexB ? 8u : 0u) | rmLow);

    if (mod == 3u) {
        return false;
    }

    uint64_t baseVal = 0;
    uint64_t indexVal = 0;
    int64_t disp = 0;
    bool isRipRelative = false;

    if (rmLow == 4u) {
        if (pos + 1u > codeLen || pos + 1u > 15u) {
            return false;
        }
        const uint8_t sib = code[pos++];
        const uint8_t scale = static_cast<uint8_t>(1u << ((sib >> 6u) & 0x03u));
        const uint8_t indexLow = (sib >> 3u) & 0x07u;
        const uint8_t indexReg = static_cast<uint8_t>((rexX ? 8u : 0u) | indexLow);
        const uint8_t baseLow = sib & 0x07u;
        const uint8_t baseReg = static_cast<uint8_t>((rexB ? 8u : 0u) | baseLow);

        if (indexReg != 4u) {
            const uint64_t rawIdx = ReadGpr(ctx, indexReg);
            indexVal = addr32
                ? static_cast<uint64_t>(static_cast<uint32_t>(rawIdx) * static_cast<uint32_t>(scale))
                : (rawIdx * static_cast<uint64_t>(scale));
        }

        if (mod == 0u && baseLow == 5u) {
            if (pos + 4u > codeLen || pos + 4u > 15u) {
                return false;
            }
            int32_t d32 = 0;
            std::memcpy(&d32, code + pos, 4u);
            pos += 4u;
            disp = static_cast<int64_t>(d32);
        } else {
            baseVal = ReadGpr(ctx, baseReg);
            if (mod == 1u) {
                if (pos + 1u > codeLen || pos + 1u > 15u) {
                    return false;
                }
                disp = static_cast<int64_t>(static_cast<int8_t>(code[pos++]));
            } else if (mod == 2u) {
                if (pos + 4u > codeLen || pos + 4u > 15u) {
                    return false;
                }
                int32_t d32 = 0;
                std::memcpy(&d32, code + pos, 4u);
                pos += 4u;
                disp = static_cast<int64_t>(d32);
            }
        }
    } else if (mod == 0u && rmLow == 5u) {
        if (pos + 4u > codeLen || pos + 4u > 15u) {
            return false;
        }
        int32_t d32 = 0;
        std::memcpy(&d32, code + pos, 4u);
        pos += 4u;
        disp = static_cast<int64_t>(d32);
        isRipRelative = true;
    } else {
        baseVal = ReadGpr(ctx, rm);
        if (mod == 1u) {
            if (pos + 1u > codeLen || pos + 1u > 15u) {
                return false;
            }
            disp = static_cast<int64_t>(static_cast<int8_t>(code[pos++]));
        } else if (mod == 2u) {
            if (pos + 4u > codeLen || pos + 4u > 15u) {
                return false;
            }
            int32_t d32 = 0;
            std::memcpy(&d32, code + pos, 4u);
            pos += 4u;
            disp = static_cast<int64_t>(d32);
        }
    }

    if (isRipRelative) {
        const uint64_t nextRip = static_cast<uint64_t>(rip) + static_cast<uint64_t>(pos);
        if (addr32) {
            const uint32_t ea32 = static_cast<uint32_t>(nextRip) + static_cast<uint32_t>(static_cast<int32_t>(disp));
            outEa = static_cast<uintptr_t>(ea32);
        } else {
            outEa = static_cast<uintptr_t>(nextRip + static_cast<uint64_t>(disp));
        }
    } else if (addr32) {
        const uint32_t ea32 =
            static_cast<uint32_t>(baseVal) +
            static_cast<uint32_t>(indexVal) +
            static_cast<uint32_t>(static_cast<int32_t>(disp));
        outEa = static_cast<uintptr_t>(ea32);
    } else {
        outEa = static_cast<uintptr_t>(baseVal + indexVal + static_cast<uint64_t>(disp));
    }
    return true;
}

constexpr uint64_t MakeBitMask64(unsigned width) noexcept {
    return (width >= 64u) ? UINT64_MAX : ((1ULL << width) - 1ULL);
}

bool TryEmulateSse4a(
    CONTEXT& context,
    uintptr_t rip,
    const uint8_t* code,
    size_t codeLen) noexcept {
    if ((context.ContextFlags & CONTEXT_FLOATING_POINT) != CONTEXT_FLOATING_POINT) {
        return false;
    }

    size_t pos = 0;
    bool has66 = false;
    bool has67 = false;
    bool hasF2 = false;
    bool hasF3 = false;
    uint8_t repPrefix = 0;

    while (pos < codeLen && pos < 15u) {
        const uint8_t b = code[pos];
        if (b == 0x66u) {
            has66 = true;
            ++pos;
        } else if (b == 0x67u) {
            has67 = true;
            ++pos;
        } else if (b == 0xF2u) {
            hasF2 = true;
            repPrefix = b;
            ++pos;
        } else if (b == 0xF3u) {
            hasF3 = true;
            repPrefix = b;
            ++pos;
        } else if (b == 0x26u || b == 0x2Eu || b == 0x36u || b == 0x3Eu) {
            ++pos;
        } else if (b == 0x64u || b == 0x65u || b == 0xF0u) {
            return false;
        } else {
            break;
        }
    }

    if (hasF2 && hasF3) {
        return false;
    }

    bool rexR = false;
    bool rexX = false;
    bool rexB = false;
    if (pos < codeLen && pos < 15u && (code[pos] & 0xF0u) == 0x40u) {
        const uint8_t rex = code[pos++];
        rexR = (rex & 0x04u) != 0u;
        rexX = (rex & 0x02u) != 0u;
        rexB = (rex & 0x01u) != 0u;
    }

    if (pos + 3u > codeLen || pos + 3u > 15u) {
        return false;
    }
    if (code[pos++] != 0x0Fu) {
        return false;
    }

    const uint8_t op = code[pos++];
    const uint8_t modrm = code[pos++];
    const uint8_t mod = (modrm >> 6u) & 0x03u;
    const uint8_t regField = (modrm >> 3u) & 0x07u;
    const uint8_t rmField = modrm & 0x07u;
    const uint8_t regIdx = static_cast<uint8_t>((rexR ? 8u : 0u) | regField);
    const uint8_t rmIdx = static_cast<uint8_t>((rexB ? 8u : 0u) | rmField);

    const char* opName = nullptr;
    bool dynPatched = false;

    if (op == 0x78u) {
        if (mod != 3u || pos + 2u > codeLen || pos + 2u > 15u) {
            return false;
        }
        const uint8_t imm0 = code[pos++];
        const uint8_t imm1 = code[pos++];
        unsigned len = imm0 & 0x3Fu;
        if (len == 0u) {
            len = 64u;
        }
        const unsigned idx = imm1 & 0x3Fu;
        const uint64_t mask = MakeBitMask64(len);

        if (repPrefix == 0xF2u && !has66) {
            // INSERTQ xmm1(reg), xmm2(rm), imm8(len), imm8(idx)
            const uint64_t srcLow = context.FltSave.XmmRegisters[rmIdx].Low;
            auto& dst = context.FltSave.XmmRegisters[regIdx];
            dst.Low = (dst.Low & ~(mask << idx)) | ((srcLow & mask) << idx);
            opName = "INSERTQ_IMM";
            if (g_activeMode == Mode::Auto) {
                dynPatched = TryDynamicPatchSse4aInsertqImm(rip, code, pos, regIdx, rmIdx, imm0, imm1);
            }
        } else if (repPrefix == 0u && has66 && regField == 0u) {
            // EXTRQ xmm1(rm), imm8(len), imm8(idx)
            auto& dst = context.FltSave.XmmRegisters[rmIdx];
            dst.Low = (dst.Low >> idx) & mask;
            opName = "EXTRQ_IMM";
            if (g_activeMode == Mode::Auto) {
                dynPatched = TryDynamicPatchSse4aExtrqImm(rip, code, pos, rmIdx, imm0, imm1);
            }
        } else {
            return false;
        }
    } else if (op == 0x79u) {
        if (mod != 3u) {
            return false;
        }
        if (repPrefix == 0xF2u && !has66) {
            // INSERTQ xmm1(reg), xmm2(rm)
            const auto& src = context.FltSave.XmmRegisters[rmIdx];
            const uint64_t srcLow = src.Low;
            const uint64_t srcHigh = static_cast<uint64_t>(src.High);
            unsigned len = static_cast<unsigned>(srcHigh & 0x3FULL);
            if (len == 0u) {
                len = 64u;
            }
            const unsigned idx = static_cast<unsigned>((srcHigh >> 8u) & 0x3FULL);
            const uint64_t mask = MakeBitMask64(len);
            auto& dst = context.FltSave.XmmRegisters[regIdx];
            dst.Low = (dst.Low & ~(mask << idx)) | ((srcLow & mask) << idx);
            opName = "INSERTQ_REG";
        } else if (repPrefix == 0u && has66) {
            // EXTRQ xmm1(reg), xmm2(rm)
            const uint64_t srcLow = context.FltSave.XmmRegisters[rmIdx].Low;
            unsigned len = static_cast<unsigned>(srcLow & 0x3FULL);
            if (len == 0u) {
                len = 64u;
            }
            const unsigned idx = static_cast<unsigned>((srcLow >> 8u) & 0x3FULL);
            const uint64_t mask = MakeBitMask64(len);
            auto& dst = context.FltSave.XmmRegisters[regIdx];
            dst.Low = (dst.Low >> idx) & mask;
            opName = "EXTRQ_REG";
        } else {
            return false;
        }
    } else if (op == 0x2Bu) {
        if (mod == 3u || has66 || (repPrefix != 0xF2u && repPrefix != 0xF3u)) {
            return false;
        }
        uintptr_t ea = 0;
        if (!ComputeModRmEa(context, rip, code, codeLen, pos, modrm, rexX, rexB, has67, ea)) {
            return false;
        }
        const size_t writeBytes = (repPrefix == 0xF3u) ? 4u : 8u;
        bool fromCache = false;
        if (!IsWritableRangeCached(ea, writeBytes, fromCache)) {
            return false;
        }
        const uint64_t srcLow = context.FltSave.XmmRegisters[regIdx].Low;
        if (!SafeWriteBytesSeh(reinterpret_cast<void*>(ea), &srcLow, writeBytes)) {
            if (!fromCache) {
                return false;
            }
            InvalidateThreadWritableCache();
            if (!IsRangeAccessible(ea, writeBytes, true) ||
                !SafeWriteBytesSeh(reinterpret_cast<void*>(ea), &srcLow, writeBytes)) {
                return false;
            }
        }
        opName = (repPrefix == 0xF3u) ? "MOVNTSS" : "MOVNTSD";
    } else {
        return false;
    }

    context.Rip += static_cast<DWORD64>(pos);
    const uint64_t total = g_sse4aVehHitCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
    if (RecordSeenAddress(g_seenSse4aAddrs, rip)) {
        const uintptr_t exeBase = g_mainExeBase.load(std::memory_order_relaxed);
        const uintptr_t exeEnd = g_mainExeEnd.load(std::memory_order_relaxed);
        const uint64_t rva = (rip >= exeBase && rip < exeEnd)
            ? static_cast<uint64_t>(rip - exeBase)
            : 0ULL;
        EmitDebugLine(
            "[pc_compat] CPU_COMPAT SSE4A_VEH hit op=%s rva=0x%llX addr=0x%llX len=%zu total=%llu dynPatch=%d",
            opName,
            static_cast<unsigned long long>(rva),
            static_cast<unsigned long long>(rip),
            pos,
            static_cast<unsigned long long>(total),
            dynPatched ? 1 : 0);
    }
    return true;
}

bool TryEmulateClwb(
    CONTEXT& context,
    uintptr_t rip,
    const uint8_t* code,
    size_t codeLen) noexcept {
    size_t pos = 0u;
    bool has66 = false;
    while (pos < codeLen && pos < 15u) {
        const uint8_t b = code[pos];
        if (b == 0x66u) {
            has66 = true;
            ++pos;
        } else if (b == 0x67u || b == 0x26u || b == 0x2Eu || b == 0x36u || b == 0x3Eu || b == 0x64u || b == 0x65u) {
            ++pos;
        } else if (b == 0xF0u || b == 0xF2u || b == 0xF3u) {
            return false;
        } else {
            break;
        }
    }
    if (!has66) {
        return false;
    }
    if (pos < codeLen && pos < 15u && (code[pos] & 0xF0u) == 0x40u) {
        ++pos; // Optional REX prefix
    }
    if (pos + 3u > codeLen || pos + 3u > 15u) {
        return false;
    }
    if (code[pos] != 0x0Fu || code[pos + 1u] != 0xAEu) {
        return false;
    }
    const uint8_t modrm = code[pos + 2u];
    const uint8_t mod = (modrm >> 6u) & 0x03u;
    const uint8_t regField = (modrm >> 3u) & 0x07u;
    if (mod == 3u || regField != 6u) {
        return false;
    }
    pos += 3u;
    if (!DecodeModRmMemInsnLength(code, codeLen, pos, modrm)) {
        return false;
    }

    bool dynPatched = false;
    if (g_activeMode == Mode::Auto) {
        dynPatched = TryDynamicPatchClwbInstruction(rip, code, pos);
    }
    context.Rip += static_cast<DWORD64>(pos);

    const uint64_t total = g_clwbVehHitCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
    if (RecordSeenAddress(g_seenClwbAddrs, rip)) {
        const uintptr_t exeBase = g_mainExeBase.load(std::memory_order_relaxed);
        const uintptr_t exeEnd = g_mainExeEnd.load(std::memory_order_relaxed);
        const uint64_t rva = (rip >= exeBase && rip < exeEnd)
            ? static_cast<uint64_t>(rip - exeBase)
            : 0ULL;
        EmitDebugLine(
            "[pc_compat] CPU_COMPAT CLWB_VEH hit rva=0x%llX addr=0x%llX len=%zu total=%llu dynPatch=%d",
            static_cast<unsigned long long>(rva),
            static_cast<unsigned long long>(rip),
            pos,
            static_cast<unsigned long long>(total),
            dynPatched ? 1 : 0);
    }
    return true;
}

bool TryEmulateRdpid(
    CONTEXT& context,
    uintptr_t rip,
    const uint8_t* code,
    size_t codeLen) noexcept {
    if ((context.ContextFlags & CONTEXT_INTEGER) != CONTEXT_INTEGER) {
        return false;
    }
    size_t pos = 0u;
    bool hasF3 = false;
    while (pos < codeLen && pos < 15u) {
        const uint8_t b = code[pos];
        if (b == 0xF3u) {
            hasF3 = true;
            ++pos;
        } else if (b == 0x67u || b == 0x26u || b == 0x2Eu || b == 0x36u || b == 0x3Eu || b == 0x64u || b == 0x65u) {
            ++pos;
        } else if (b == 0x66u || b == 0xF0u || b == 0xF2u) {
            return false;
        } else {
            break;
        }
    }
    if (!hasF3) {
        return false;
    }
    bool rexB = false;
    if (pos < codeLen && pos < 15u && (code[pos] & 0xF0u) == 0x40u) {
        const uint8_t rex = code[pos++];
        rexB = (rex & 0x01u) != 0u;
    }
    if (pos + 3u > codeLen || pos + 3u > 15u) {
        return false;
    }
    if (code[pos] != 0x0Fu || code[pos + 1u] != 0xC7u) {
        return false;
    }
    const uint8_t modrm = code[pos + 2u];
    if ((modrm & 0xF8u) != 0xF8u) {
        return false;
    }
    pos += 3u;
    const uint8_t dstReg = static_cast<uint8_t>((rexB ? 8u : 0u) | (modrm & 0x07u));

    uint32_t procId = 0u;
    if (g_vehHasRdtscp.load(std::memory_order_relaxed)) {
        unsigned int aux = 0u;
        (void)__rdtscp(&aux);
        procId = static_cast<uint32_t>(aux);
    } else {
        procId = static_cast<uint32_t>(GetCurrentProcessorNumber());
    }
    WriteGpr(context, dstReg, static_cast<uint64_t>(procId));
    bool dynPatched = false;
    if (g_activeMode == Mode::Auto) {
        dynPatched = TryDynamicPatchRdpidInstruction(rip, code, pos, dstReg);
    }
    context.Rip += static_cast<DWORD64>(pos);

    const uint64_t total = g_rdpidVehHitCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
    if (RecordSeenAddress(g_seenRdpidAddrs, rip)) {
        const uintptr_t exeBase = g_mainExeBase.load(std::memory_order_relaxed);
        const uintptr_t exeEnd = g_mainExeEnd.load(std::memory_order_relaxed);
        const uint64_t rva = (rip >= exeBase && rip < exeEnd)
            ? static_cast<uint64_t>(rip - exeBase)
            : 0ULL;
        EmitDebugLine(
            "[pc_compat] CPU_COMPAT RDPID_VEH hit reg=%u rva=0x%llX addr=0x%llX len=%zu total=%llu dynPatch=%d",
            static_cast<unsigned>(dstReg),
            static_cast<unsigned long long>(rva),
            static_cast<unsigned long long>(rip),
            pos,
            static_cast<unsigned long long>(total),
            dynPatched ? 1 : 0);
    }
    return true;
}

bool IsPatchedLeadingSequence(const uint8_t* code, size_t codeLen) noexcept {
    if (!code || codeLen == 0u) {
        return false;
    }
    if (code[0] == 0xE9u || code[0] == 0x90u) {
        return true;
    }
    if (codeLen >= 2u) {
        if (code[0] == 0x66u && (code[1] == 0x90u || code[1] == 0x0Fu)) {
            return true;
        }
        if (code[0] == 0xF3u && code[1] == 0x90u) {
            return true;
        }
        if (code[0] == 0x0Fu && (code[1] == 0x1Fu || code[1] == 0x31u)) {
            return true;
        }
    }
    return false;
}

LONG CALLBACK ClzeroVectoredHandler(PEXCEPTION_POINTERS info) noexcept {
    if (!info || !info->ExceptionRecord || !info->ContextRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD exCode = info->ExceptionRecord->ExceptionCode;
    if (exCode == EXCEPTION_ACCESS_VIOLATION) {
        // When a thread enters KiInvalidOpcodeFault (#UD) right before another thread
        // hot-patches the faulting RIP to a valid instruction (E9/NOP/PAUSE/RDTSC),
        // Windows 11 KiPreprocessFault can rewrite the pending #UD into
        // STATUS_ACCESS_VIOLATION with NumberParameters == 0 (all genuine #PF/#GP faults
        // populate NumberParameters == 2, and patched leading instructions perform no
        // memory access). Retry cleanly at RIP once the patch is published.
        if (info->ExceptionRecord->NumberParameters == 0u) {
            const DWORD savedError = GetLastError();
            const uintptr_t avRip = static_cast<uintptr_t>(info->ContextRecord->Rip);
            while (g_dynPatchInFlightAddr.load(std::memory_order_acquire) == avRip) {
                _mm_pause();
            }
            if (g_dynPatchedSites.Contains(avRip)) {
                uint8_t avCode[15]{};
                size_t avCodeLen = 0u;
                if (FetchCodeWindow(avRip, avCode, avCodeLen) &&
                    IsPatchedLeadingSequence(avCode, avCodeLen)) {
                    SetLastError(savedError);
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
            }
            SetLastError(savedError);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (exCode != EXCEPTION_ILLEGAL_INSTRUCTION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const DWORD savedError = GetLastError();
    const uintptr_t rip = static_cast<uintptr_t>(info->ContextRecord->Rip);
    if (g_dynPatchInFlightAddr.load(std::memory_order_acquire) == rip) {
        while (g_dynPatchInFlightAddr.load(std::memory_order_acquire) == rip) {
            _mm_pause();
        }
        SetLastError(savedError);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    uint8_t code[15]{};
    size_t codeLen = 0;
    if (!FetchCodeWindow(rip, code, codeLen)) {
        SetLastError(savedError);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    size_t opPos = 0u;
    bool addr32 = false;
    if (codeLen >= 4u && code[0] == 0x67u && code[1] == 0x0Fu && code[2] == 0x01u) {
        addr32 = true;
        opPos = 1u;
    } else if (codeLen >= 3u && code[0] == 0x0Fu && code[1] == 0x01u) {
        opPos = 0u;
    } else {
        bool handled = TryEmulateSse4a(*info->ContextRecord, rip, code, codeLen);
        if (!handled) {
            handled = TryEmulateClwb(*info->ContextRecord, rip, code, codeLen);
        }
        if (!handled) {
            handled = TryEmulateRdpid(*info->ContextRecord, rip, code, codeLen);
        }
        if (!handled && IsPatchedLeadingSequence(code, codeLen)) {
            // Another thread atomically hot-patched this site concurrently; retry execution at RIP.
            // If that thread is still between cmpxchg16b and FlushInstructionCache/VirtualProtect,
            // spin briefly so the new code is fully published before resuming execution.
            while (g_dynPatchInFlightAddr.load(std::memory_order_acquire) == rip) {
                _mm_pause();
            }
            if (g_dynPatchedSites.Contains(rip)) {
                handled = true;
            }
        }
        SetLastError(savedError);
        return handled ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
    }

    const uint8_t modrmOp = code[opPos + 2u];
    const size_t insnLen = opPos + 3u;

    if (modrmOp == 0xFCu) {
        if (!addr32 && g_activeMode == Mode::Auto) {
            uintptr_t resumeAfterConflict = 0u;
            const DynPatchResult patchRes = TryDynamicPatchClzeroSite(rip, resumeAfterConflict);
            if (patchRes != DynPatchResult::NotPatched || resumeAfterConflict != 0u) {
                if (resumeAfterConflict != 0u) {
                    info->ContextRecord->Rip = resumeAfterConflict;
                }
                if (patchRes != DynPatchResult::AlreadyPatched) {
                    const uint64_t total = g_vehHitCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
                    if (RecordSeenAddress(g_seenAddrs, rip)) {
                        const uintptr_t exeBase = g_mainExeBase.load(std::memory_order_relaxed);
                        const uintptr_t exeEnd = g_mainExeEnd.load(std::memory_order_relaxed);
                        const uint64_t rva = (rip >= exeBase && rip < exeEnd)
                            ? static_cast<uint64_t>(rip - exeBase)
                            : 0ULL;
                        EmitDebugLine(
                            "[pc_compat] CPU_COMPAT CLZERO_VEH hit rva=0x%llX addr=0x%llX total=%llu dynPatch=%d",
                            static_cast<unsigned long long>(rva),
                            static_cast<unsigned long long>(rip),
                            static_cast<unsigned long long>(total),
                            patchRes == DynPatchResult::PatchedNow ? 1 : 0);
                    }
                }
                // A published branch resumes at the original RIP. A deferred
                // branch already supplied the exact executable fallback.
                SetLastError(savedError);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }

        const uintptr_t rawRax = addr32
            ? static_cast<uintptr_t>(static_cast<uint32_t>(info->ContextRecord->Rax))
            : static_cast<uintptr_t>(info->ContextRecord->Rax);
        const uintptr_t line = rawRax & ~static_cast<uintptr_t>(0x3Fu);
        bool fromCache = false;
        if (!IsWritableRangeCached(line, 64u, fromCache)) {
            SetLastError(savedError);
            return EXCEPTION_CONTINUE_SEARCH;
        }

        const bool useAvx = g_vehUseAvx.load(std::memory_order_relaxed);
        if (!SafeStreamZeroLine64Seh(reinterpret_cast<void*>(line), useAvx)) {
            if (!fromCache) {
                SetLastError(savedError);
                return EXCEPTION_CONTINUE_SEARCH;
            }
            InvalidateThreadWritableCache();
            if (!IsRangeAccessible(line, 64u, true) ||
                !SafeStreamZeroLine64Seh(reinterpret_cast<void*>(line), useAvx)) {
                SetLastError(savedError);
                return EXCEPTION_CONTINUE_SEARCH;
            }
        }

        info->ContextRecord->Rip += static_cast<DWORD64>(insnLen);

        const uint64_t total = g_vehHitCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        if (RecordSeenAddress(g_seenAddrs, rip)) {
            const uintptr_t exeBase = g_mainExeBase.load(std::memory_order_relaxed);
            const uintptr_t exeEnd = g_mainExeEnd.load(std::memory_order_relaxed);
            const uint64_t rva = (rip >= exeBase && rip < exeEnd)
                ? static_cast<uint64_t>(rip - exeBase)
                : 0ULL;
            EmitDebugLine(
                "[pc_compat] CPU_COMPAT CLZERO_VEH hit rva=0x%llX addr=0x%llX total=%llu dynPatch=0",
                static_cast<unsigned long long>(rva),
                static_cast<unsigned long long>(rip),
                static_cast<unsigned long long>(total));
        }

        SetLastError(savedError);
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (modrmOp == 0xFAu || modrmOp == 0xFBu) {
        const bool isMwaitx = (modrmOp == 0xFBu);
        if (isMwaitx) {
            _mm_pause();
        }

        bool dynPatched = false;
        if (g_activeMode == Mode::Auto) {
            dynPatched = TryDynamicPatchWaitInstruction(rip, isMwaitx, addr32);
        }

        info->ContextRecord->Rip += static_cast<DWORD64>(insnLen);

        const uint64_t total = g_mwaitxVehHitCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        if (RecordSeenAddress(g_seenMwaitxAddrs, rip)) {
            const uintptr_t exeBase = g_mainExeBase.load(std::memory_order_relaxed);
            const uintptr_t exeEnd = g_mainExeEnd.load(std::memory_order_relaxed);
            const uint64_t rva = (rip >= exeBase && rip < exeEnd)
                ? static_cast<uint64_t>(rip - exeBase)
                : 0ULL;
            EmitDebugLine(
                "[pc_compat] CPU_COMPAT MWAITX_VEH hit op=%s rva=0x%llX addr=0x%llX total=%llu dynPatch=%d",
                isMwaitx ? "MWAITX" : "MONITORX",
                static_cast<unsigned long long>(rva),
                static_cast<unsigned long long>(rip),
                static_cast<unsigned long long>(total),
                dynPatched ? 1 : 0);
        }

        SetLastError(savedError);
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (modrmOp == 0xFDu && !addr32) {
        const uint32_t regId = static_cast<uint32_t>(info->ContextRecord->Rcx);
        bool dynPatched = false;
        if (regId <= 1u) {
            const uint64_t tsc = __rdtsc();
            info->ContextRecord->Rax = static_cast<DWORD64>(static_cast<uint32_t>(tsc));
            info->ContextRecord->Rdx = static_cast<DWORD64>(static_cast<uint32_t>(tsc >> 32u));
            if (g_activeMode == Mode::Auto) {
                dynPatched = TryDynamicPatchRdpruInstruction(rip);
            }
        } else {
            info->ContextRecord->Rax = 0ULL;
            info->ContextRecord->Rdx = 0ULL;
        }

        info->ContextRecord->Rip += static_cast<DWORD64>(insnLen);

        const uint64_t total = g_rdpruVehHitCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        if (RecordSeenAddress(g_seenRdpruAddrs, rip)) {
            const uintptr_t exeBase = g_mainExeBase.load(std::memory_order_relaxed);
            const uintptr_t exeEnd = g_mainExeEnd.load(std::memory_order_relaxed);
            const uint64_t rva = (rip >= exeBase && rip < exeEnd)
                ? static_cast<uint64_t>(rip - exeBase)
                : 0ULL;
            EmitDebugLine(
                "[pc_compat] CPU_COMPAT RDPRU_VEH hit ecx=%u rva=0x%llX addr=0x%llX total=%llu dynPatch=%d",
                static_cast<unsigned>(regId),
                static_cast<unsigned long long>(rva),
                static_cast<unsigned long long>(rip),
                static_cast<unsigned long long>(total),
                dynPatched ? 1 : 0);
        }

        SetLastError(savedError);
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    SetLastError(savedError);
    return EXCEPTION_CONTINUE_SEARCH;
}

bool TryComputeRel32(uintptr_t fromNextRip, uintptr_t toAddr, int32_t& outRel32) noexcept {
    outRel32 = 0;
    if (toAddr >= fromNextRip) {
        const uint64_t diff = static_cast<uint64_t>(toAddr - fromNextRip);
        if (diff > static_cast<uint64_t>((std::numeric_limits<int32_t>::max)())) {
            return false;
        }
        outRel32 = static_cast<int32_t>(diff);
        return true;
    }
    const uint64_t diff = static_cast<uint64_t>(fromNextRip - toAddr);
    constexpr uint64_t kMinAbs = 0x80000000ULL;
    if (diff > kMinAbs) {
        return false;
    }
    outRel32 = static_cast<int32_t>(-static_cast<int64_t>(diff));
    return true;
}

bool CanTrampolinePageReachSites(
    uintptr_t pageAddr,
    size_t pageSize,
    const uintptr_t* siteAddrs,
    const size_t* siteLens,
    size_t siteCount) noexcept {
    if (pageAddr == 0 || pageSize == 0 || siteCount == 0) {
        return false;
    }
    const uintptr_t pageLast = pageAddr + pageSize - 1u;
    int32_t dummy = 0;
    for (size_t i = 0; i < siteCount; ++i) {
        const uintptr_t siteAddr = siteAddrs[i];
        const uintptr_t siteRet = siteAddr + siteLens[i];
        if (!TryComputeRel32(siteAddr + 5u, pageAddr, dummy) ||
            !TryComputeRel32(siteAddr + 5u, pageLast, dummy) ||
            !TryComputeRel32(pageAddr, siteRet, dummy) ||
            !TryComputeRel32(pageLast + 1u, siteRet, dummy)) {
            return false;
        }
    }
    return true;
}

void* AllocateNearTrampolinePage(
    uintptr_t moduleBase,
    size_t sizeOfImage,
    const uintptr_t* siteAddrs,
    const size_t* siteLens,
    size_t siteCount) noexcept {
    constexpr uintptr_t kGranularity = 0x10000ULL;
    constexpr uintptr_t kMaxSpan = 0x70000000ULL;
    constexpr uintptr_t kMinUserAddr = 0x10000ULL;

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t sysMin = (reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress) + kGranularity - 1u) & ~(kGranularity - 1u);
    const uintptr_t sysMax = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);
    const uintptr_t minAllowed = (moduleBase > kMaxSpan + sysMin) ? ((moduleBase - kMaxSpan) & ~(kGranularity - 1u)) : (sysMin > kMinUserAddr ? sysMin : kMinUserAddr);
    const uintptr_t maxAllowed = (sysMax > moduleBase + kMaxSpan) ? (moduleBase + kMaxSpan) : sysMax;

    // 1. Search downward from moduleBase in 64 KiB steps.
    if (moduleBase >= kGranularity + minAllowed) {
        uintptr_t cur = (moduleBase & ~(kGranularity - 1u)) - kGranularity;
        while (cur >= minAllowed) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) != sizeof(mbi)) {
                break;
            }
            const uintptr_t regionStart = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const uintptr_t regionEnd = regionStart + mbi.RegionSize;
            if (mbi.State == MEM_FREE && mbi.RegionSize >= kSse4aTrampolinePageBytes) {
                const uintptr_t alignedMin = (regionStart + kGranularity - 1u) & ~(kGranularity - 1u);
                const uintptr_t maxCand = (regionEnd >= kSse4aTrampolinePageBytes)
                    ? ((regionEnd - kSse4aTrampolinePageBytes) & ~(kGranularity - 1u))
                    : 0u;
                uintptr_t cand = cur & ~(kGranularity - 1u);
                if (cand > maxCand) {
                    cand = maxCand;
                }
                while (cand >= alignedMin && cand >= minAllowed) {
                    if (cand + kSse4aTrampolinePageBytes <= regionEnd &&
                        CanTrampolinePageReachSites(cand, kSse4aTrampolinePageBytes, siteAddrs, siteLens, siteCount)) {
                        void* const page = VirtualAlloc(
                            reinterpret_cast<LPVOID>(cand),
                            kSse4aTrampolinePageBytes,
                            MEM_RESERVE | MEM_COMMIT,
                            PAGE_READWRITE);
                        if (page != nullptr) {
                            return page;
                        }
                    }
                    if (cand < alignedMin + kGranularity) {
                        break;
                    }
                    cand -= kGranularity;
                }
            }
            const uintptr_t blockBase = (mbi.AllocationBase != nullptr)
                ? reinterpret_cast<uintptr_t>(mbi.AllocationBase)
                : regionStart;
            if (blockBase < minAllowed + kGranularity) {
                break;
            }
            cur = (blockBase - kGranularity) & ~(kGranularity - 1u);
        }
    }

    // 2. Search upward from moduleEnd in 64 KiB steps.
    if (moduleBase <= (std::numeric_limits<uintptr_t>::max)() - sizeOfImage) {
        uintptr_t cur = (moduleBase + sizeOfImage + kGranularity - 1u) & ~(kGranularity - 1u);
        while (cur < maxAllowed) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) != sizeof(mbi)) {
                break;
            }
            const uintptr_t regionStart = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const uintptr_t regionEnd = regionStart + mbi.RegionSize;
            if (mbi.State == MEM_FREE) {
                uintptr_t cand = (cur + kGranularity - 1u) & ~(kGranularity - 1u);
                while (cand + kSse4aTrampolinePageBytes <= regionEnd && cand < maxAllowed) {
                    if (CanTrampolinePageReachSites(cand, kSse4aTrampolinePageBytes, siteAddrs, siteLens, siteCount)) {
                        void* const page = VirtualAlloc(
                            reinterpret_cast<LPVOID>(cand),
                            kSse4aTrampolinePageBytes,
                            MEM_RESERVE | MEM_COMMIT,
                            PAGE_READWRITE);
                        if (page != nullptr) {
                            return page;
                        }
                    }
                    if (cand > (std::numeric_limits<uintptr_t>::max)() - kGranularity) {
                        break;
                    }
                    cand += kGranularity;
                }
            }
            if (mbi.RegionSize == 0 || regionEnd <= cur) {
                break;
            }
            cur = (regionEnd + kGranularity - 1u) & ~(kGranularity - 1u);
        }
    }

    return nullptr;
}

bool HasSse41() noexcept {
    return g_vehHasSse41.load(std::memory_order_relaxed);
}

bool EmitInsertqImmTrampolineStub(
    uint8_t* stubDst,
    size_t stubCap,
    uintptr_t stubRuntimeAddr,
    uintptr_t returnAddr,
    uint8_t dstIdx,
    uint8_t srcIdx,
    uint8_t imm0,
    uint8_t imm1,
    size_t& outStubLen) noexcept {
    outStubLen = 0;
    if (!stubDst || stubCap < kSse4aStubMaxBytes || dstIdx >= 16u || srcIdx >= 16u) {
        return false;
    }

    size_t p = 0;
    auto emit = [&](uint8_t b) { stubDst[p++] = b; };
    auto emit32 = [&](uint32_t v) {
        std::memcpy(stubDst + p, &v, 4u);
        p += 4u;
    };

    unsigned len = imm0 & 0x3Fu;
    if (len == 0u) {
        len = 64u;
    }
    const unsigned idx = imm1 & 0x3Fu;

    auto emitJumpBack = [&]() noexcept -> bool {
        int32_t backRel32 = 0;
        if (!TryComputeRel32(stubRuntimeAddr + p + 5u, returnAddr, backRel32)) {
            return false;
        }
        emit(0xE9u);
        emit32(static_cast<uint32_t>(backRel32));
        if (p > stubCap) {
            return false;
        }
        outStubLen = p;
        return true;
    };

    // Fast path 0: self-insert at bit 0 is an exact no-op.
    if (dstIdx == srcIdx && idx == 0u) {
        return emitJumpBack();
    }

    // Fast path 1: full 64-bit low-lane copy (len==64, idx==0) via register MOVSD.
    // Preserves xmmDst[127:64], ymmDst[255:128], RFLAGS, and all GPRs with zero stack traffic.
    if (len == 64u && idx == 0u) {
        emit(0xF2u);
        const uint8_t rex = static_cast<uint8_t>((dstIdx >= 8u ? 0x04u : 0u) | (srcIdx >= 8u ? 0x01u : 0u));
        if (rex != 0u) {
            emit(static_cast<uint8_t>(0x40u | rex));
        }
        emit(0x0Fu);
        emit(0x10u);
        emit(static_cast<uint8_t>(0xC0u | ((dstIdx & 7u) << 3u) | (srcIdx & 7u)));
        return emitJumpBack();
    }

    // Fast path 2: byte-aligned 8-bit INSERTQ on SSE4.1+ CPUs:
    //   push rax
    //   pextrb eax, xmmSrc, 0       (does not touch RFLAGS or YMM upper)
    //   pinsrb xmmDst, eax, idx/8   (preserves other 15 XMM bytes & YMM[255:128], no RFLAGS)
    //   pop rax
    //   jmp returnAddr
    if (len == 8u && (idx & 7u) == 0u && HasSse41()) {
        const uint8_t byteIdx = static_cast<uint8_t>(idx >> 3u);
        emit(0x50u); // push rax
        // pextrb eax, xmmSrc, 0 (66 [REX.R] 0F 3A 14 ModRM 00)
        emit(0x66u);
        if (srcIdx >= 8u) {
            emit(0x44u);
        }
        emit(0x0Fu);
        emit(0x3Au);
        emit(0x14u);
        emit(static_cast<uint8_t>(0xC0u | ((srcIdx & 7u) << 3u)));
        emit(0x00u);
        // pinsrb xmmDst, eax, byteIdx (66 [REX.R] 0F 3A 20 ModRM imm8)
        emit(0x66u);
        if (dstIdx >= 8u) {
            emit(0x44u);
        }
        emit(0x0Fu);
        emit(0x3Au);
        emit(0x20u);
        emit(static_cast<uint8_t>(0xC0u | ((dstIdx & 7u) << 3u)));
        emit(byteIdx);
        emit(0x58u); // pop rax
        return emitJumpBack();
    }

    // Fast path 3: word-aligned 16-bit INSERTQ on baseline SSE2 (all x64 CPUs):
    //   push rax
    //   pextrw eax, xmmSrc, 0       (66 [REX.B] 0F C5 ModRM 00)
    //   pinsrw xmmDst, eax, idx/16  (66 [REX.R] 0F C4 ModRM imm8)
    //   pop rax
    //   jmp returnAddr
    // Covers common word-aligned 16-bit INSERTQ sites without pushfq/popfq or stack scratch.
    if (len == 16u && (idx & 15u) == 0u) {
        const uint8_t wordIdx = static_cast<uint8_t>(idx >> 4u);
        emit(0x50u); // push rax
        // pextrw eax, xmmSrc, 0 (ModRM.reg=eax(0), ModRM.rm=xmmSrc)
        emit(0x66u);
        if (srcIdx >= 8u) {
            emit(0x41u);
        }
        emit(0x0Fu);
        emit(0xC5u);
        emit(static_cast<uint8_t>(0xC0u | (srcIdx & 7u)));
        emit(0x00u);
        // pinsrw xmmDst, eax, wordIdx (ModRM.reg=xmmDst, ModRM.rm=eax(0))
        emit(0x66u);
        if (dstIdx >= 8u) {
            emit(0x44u);
        }
        emit(0x0Fu);
        emit(0xC4u);
        emit(static_cast<uint8_t>(0xC0u | ((dstIdx & 7u) << 3u)));
        emit(wordIdx);
        emit(0x58u); // pop rax
        return emitJumpBack();
    }

    // Fast path 4: dword-aligned 32-bit INSERTQ on SSE4.1+ CPUs:
    //   push rax
    //   movd   eax, xmmSrc          (66 [REX.R] 0F 7E ModRM)
    //   pinsrd xmmDst, eax, idx/32  (66 [REX.R] 0F 3A 22 ModRM imm8)
    //   pop rax
    //   jmp returnAddr
    if (len == 32u && (idx & 31u) == 0u && HasSse41()) {
        const uint8_t dwordIdx = static_cast<uint8_t>(idx >> 5u);
        emit(0x50u); // push rax
        emit(0x66u);
        if (srcIdx >= 8u) {
            emit(0x44u);
        }
        emit(0x0Fu);
        emit(0x7Eu);
        emit(static_cast<uint8_t>(0xC0u | ((srcIdx & 7u) << 3u)));
        emit(0x66u);
        if (dstIdx >= 8u) {
            emit(0x44u);
        }
        emit(0x0Fu);
        emit(0x3Au);
        emit(0x22u);
        emit(static_cast<uint8_t>(0xC0u | ((dstIdx & 7u) << 3u)));
        emit(dwordIdx);
        emit(0x58u); // pop rax
        return emitJumpBack();
    }

    // General bitfield path: transfer XMM low qwords directly into RAX/RCX via SSE2 MOVQ
    // (eliminating stack spills and store-to-load stalls), and write back via SSE4.1 PINSRQ
    // (preserving xmmDst[127:64] and ymmDst[255:128]) with 8B MOVLPD fallback for pre-SSE4.1.
    emit(0x9Cu);                         // pushfq
    emit(0x50u);                         // push rax
    emit(0x51u);                         // push rcx

    // movq rax, xmmDst (66 REX.W[+R] 0F 7E ModRM)
    emit(0x66u);
    emit(static_cast<uint8_t>(0x48u | (dstIdx >= 8u ? 0x04u : 0u)));
    emit(0x0Fu);
    emit(0x7Eu);
    emit(static_cast<uint8_t>(0xC0u | ((dstIdx & 7u) << 3u) | 0u));

    if (srcIdx == dstIdx) {
        emit(0x48u); emit(0x89u); emit(0xC1u); // mov rcx, rax
    } else {
        // movq rcx, xmmSrc (66 REX.W[+R] 0F 7E ModRM)
        emit(0x66u);
        emit(static_cast<uint8_t>(0x48u | (srcIdx >= 8u ? 0x04u : 0u)));
        emit(0x0Fu);
        emit(0x7Eu);
        emit(static_cast<uint8_t>(0xC0u | ((srcIdx & 7u) << 3u) | 1u));
    }

    const unsigned clearLen = (idx + len <= 64u) ? len : (64u - idx);

    if (clearLen == 64u) {
        // Full 64-bit replacement (len==64, idx==0): rax = rcx.
        emit(0x48u); emit(0x89u); emit(0xC8u);
    } else {
        if (idx + clearLen <= 31u) {
            const uint32_t mask32 = static_cast<uint32_t>(~(((1ULL << clearLen) - 1ULL) << idx));
            emit(0x48u); emit(0x25u); emit32(mask32); // and rax, imm32 (sign-extended)
        } else {
            if (idx != 0u) {
                emit(0x48u); emit(0xC1u); emit(0xC8u); emit(static_cast<uint8_t>(idx)); // ror rax, idx
            }
            if (clearLen <= 31u) {
                const uint32_t mask32 = static_cast<uint32_t>(~((1ULL << clearLen) - 1ULL));
                emit(0x48u); emit(0x25u); emit32(mask32); // and rax, imm32 (sign-extended)
            } else {
                emit(0x48u); emit(0xC1u); emit(0xE8u); emit(static_cast<uint8_t>(clearLen)); // shr rax, clearLen
                emit(0x48u); emit(0xC1u); emit(0xE0u); emit(static_cast<uint8_t>(clearLen)); // shl rax, clearLen
            }
            if (idx != 0u) {
                emit(0x48u); emit(0xC1u); emit(0xC0u); emit(static_cast<uint8_t>(idx)); // rol rax, idx
            }
        }

        if (len <= 31u) {
            const uint32_t srcMask32 = static_cast<uint32_t>((1ULL << len) - 1ULL);
            emit(0x48u); emit(0x81u); emit(0xE1u); emit32(srcMask32); // and rcx, imm32
        } else if (len < 64u) {
            const uint8_t shift = static_cast<uint8_t>(64u - len);
            emit(0x48u); emit(0xC1u); emit(0xE1u); emit(shift); // shl rcx, 64-len
            emit(0x48u); emit(0xC1u); emit(0xE9u); emit(shift); // shr rcx, 64-len
        }
        if (idx != 0u) {
            emit(0x48u); emit(0xC1u); emit(0xE1u); emit(static_cast<uint8_t>(idx)); // shl rcx, idx
        }
        emit(0x48u); emit(0x09u); emit(0xC8u); // or rax, rcx
    }

    if (HasSse41()) {
        // pinsrq xmmDst, rax, 0 -> writes xmmDst[63:0], preserves xmmDst[127:64] & ymmDst[255:128]
        emit(0x66u);
        emit(static_cast<uint8_t>(0x48u | (dstIdx >= 8u ? 0x04u : 0u)));
        emit(0x0Fu);
        emit(0x3Au);
        emit(0x22u);
        emit(static_cast<uint8_t>(0xC0u | ((dstIdx & 7u) << 3u) | 0u));
        emit(0x00u);
    } else {
        emit(0x50u); // push rax
        // movlpd xmmDst, qword ptr [rsp] -> preserves xmmDst[127:64] & ymmDst[255:128]
        emit(0x66u);
        if (dstIdx >= 8u) {
            emit(0x44u);
        }
        emit(0x0Fu);
        emit(0x12u);
        emit(static_cast<uint8_t>(0x04u | ((dstIdx & 7u) << 3u)));
        emit(0x24u);
        emit(0x48u); emit(0x83u); emit(0xC4u); emit(0x08u); // add rsp, 8
    }

    // Restore GPRs, RFLAGS, and jump back to site + insnLen.
    emit(0x59u);                         // pop rcx
    emit(0x58u);                         // pop rax
    emit(0x9Du);                         // popfq

    return emitJumpBack();
}

bool EmitExtrqImmTrampolineStub(
    uint8_t* stubDst,
    size_t stubCap,
    uintptr_t stubRuntimeAddr,
    uintptr_t returnAddr,
    uint8_t dstIdx,
    uint8_t imm0,
    uint8_t imm1,
    size_t& outStubLen) noexcept {
    outStubLen = 0u;
    if (!stubDst || stubCap < kDynTrampSlotBytes || dstIdx >= 16u) {
        return false;
    }

    size_t p = 0u;
    auto emit = [&](uint8_t b) { stubDst[p++] = b; };
    auto emit32 = [&](uint32_t v) {
        std::memcpy(stubDst + p, &v, 4u);
        p += 4u;
    };

    unsigned len = imm0 & 0x3Fu;
    if (len == 0u) {
        len = 64u;
    }
    const unsigned idx = imm1 & 0x3Fu;

    emit(0x9Cu); // pushfq
    emit(0x50u); // push rax

    // movq rax, xmmDst (66 REX.W[+R] 0F 7E ModRM)
    emit(0x66u);
    emit(static_cast<uint8_t>(0x48u | (dstIdx >= 8u ? 0x04u : 0u)));
    emit(0x0Fu);
    emit(0x7Eu);
    emit(static_cast<uint8_t>(0xC0u | ((dstIdx & 7u) << 3u) | 0u));

    if (idx != 0u) {
        emit(0x48u); emit(0xC1u); emit(0xE8u); emit(static_cast<uint8_t>(idx)); // shr rax, idx
    }
    if (len <= 31u) {
        const uint32_t mask32 = static_cast<uint32_t>((1ULL << len) - 1ULL);
        emit(0x25u); emit32(mask32); // and eax, imm32 (zero-extends to rax)
    } else if (len == 32u) {
        emit(0x89u); emit(0xC0u); // mov eax, eax (zero-extends to rax)
    } else if (len < 64u) {
        const uint8_t shift = static_cast<uint8_t>(64u - len);
        emit(0x48u); emit(0xC1u); emit(0xE0u); emit(shift); // shl rax, 64-len
        emit(0x48u); emit(0xC1u); emit(0xE8u); emit(shift); // shr rax, 64-len
    }

    if (HasSse41()) {
        // pinsrq xmmDst, rax, 0 -> preserves xmmDst[127:64] & ymmDst[255:128]
        emit(0x66u);
        emit(static_cast<uint8_t>(0x48u | (dstIdx >= 8u ? 0x04u : 0u)));
        emit(0x0Fu);
        emit(0x3Au);
        emit(0x22u);
        emit(static_cast<uint8_t>(0xC0u | ((dstIdx & 7u) << 3u) | 0u));
        emit(0x00u);
    } else {
        emit(0x50u); // push rax
        emit(0x66u);
        if (dstIdx >= 8u) {
            emit(0x44u);
        }
        emit(0x0Fu);
        emit(0x12u);
        emit(static_cast<uint8_t>(0x04u | ((dstIdx & 7u) << 3u)));
        emit(0x24u);
        emit(0x48u); emit(0x83u); emit(0xC4u); emit(0x08u); // add rsp, 8
    }

    emit(0x58u); // pop rax
    emit(0x9Du); // popfq

    int32_t backRel32 = 0;
    if (!TryComputeRel32(stubRuntimeAddr + p + 5u, returnAddr, backRel32)) {
        return false;
    }
    emit(0xE9u);
    emit32(static_cast<uint32_t>(backRel32));
    if (p > stubCap) {
        return false;
    }
    outStubLen = p;
    return true;
}

bool EmitRdpidTrampolineStub(
    uint8_t* stubDst,
    size_t stubCap,
    uintptr_t stubRuntimeAddr,
    uintptr_t returnAddr,
    uint8_t dstReg,
    size_t& outStubLen) noexcept {
    outStubLen = 0u;
    if (!stubDst || stubCap < kDynTrampSlotBytes || dstReg >= 16u || dstReg == 4u) {
        return false;
    }

    size_t p = 0u;
    auto emit = [&](uint8_t b) { stubDst[p++] = b; };
    auto emit32 = [&](uint32_t v) {
        std::memcpy(stubDst + p, &v, 4u);
        p += 4u;
    };

    // rdtscp writes TSC into EDX:EAX and zero-extended IA32_TSC_AUX into RCX without touching RFLAGS.
    if (dstReg == 1u) {
        emit(0x50u); // push rax
        emit(0x52u); // push rdx
        emit(0x0Fu); emit(0x01u); emit(0xF9u); // rdtscp
        emit(0x5Au); // pop rdx
        emit(0x58u); // pop rax
    } else if (dstReg == 0u) {
        emit(0x52u); // push rdx
        emit(0x51u); // push rcx
        emit(0x0Fu); emit(0x01u); emit(0xF9u); // rdtscp
        emit(0x89u); emit(0xC8u); // mov eax, ecx (zero-extends to rax)
        emit(0x59u); // pop rcx
        emit(0x5Au); // pop rdx
    } else if (dstReg == 2u) {
        emit(0x50u); // push rax
        emit(0x51u); // push rcx
        emit(0x0Fu); emit(0x01u); emit(0xF9u); // rdtscp
        emit(0x89u); emit(0xCAu); // mov edx, ecx (zero-extends to rdx)
        emit(0x59u); // pop rcx
        emit(0x58u); // pop rax
    } else {
        emit(0x50u); // push rax
        emit(0x52u); // push rdx
        emit(0x51u); // push rcx
        emit(0x0Fu); emit(0x01u); emit(0xF9u); // rdtscp
        if (dstReg >= 8u) {
            emit(0x41u); // REX.B
        }
        emit(0x89u);
        emit(static_cast<uint8_t>(0xC8u | (dstReg & 7u))); // mov rDst32, ecx (zero-extends to rDst64)
        emit(0x59u); // pop rcx
        emit(0x5Au); // pop rdx
        emit(0x58u); // pop rax
    }

    int32_t backRel32 = 0;
    if (!TryComputeRel32(stubRuntimeAddr + p + 5u, returnAddr, backRel32)) {
        return false;
    }
    emit(0xE9u);
    emit32(static_cast<uint32_t>(backRel32));

    if (p > stubCap) {
        return false;
    }
    outStubLen = p;
    return true;
}

} // namespace

CpuFeatures DetectCpuFeatures() noexcept {
    CpuFeatures feat{};
    int regs[4]{};

    __cpuid(regs, 0);
    const uint32_t maxStdLeaf = static_cast<uint32_t>(regs[0]);

    if (maxStdLeaf >= 1u) {
        __cpuid(regs, 1);
        const uint32_t ecx1 = static_cast<uint32_t>(regs[2]);
        feat.hasSse41 = (ecx1 & (1u << 19u)) != 0u;
        feat.hasOsxsave = (ecx1 & (1u << 27u)) != 0u;
        feat.hasAvx = (ecx1 & (1u << 28u)) != 0u;
    }

    if (feat.hasOsxsave && feat.hasAvx) {
        const unsigned long long xcr0 = _xgetbv(0);
        feat.osYmmEnabled = (xcr0 & 0x6ULL) == 0x6ULL;
    }

    if (maxStdLeaf >= 7u) {
        __cpuidex(regs, 7, 0);
        const uint32_t ebx7 = static_cast<uint32_t>(regs[1]);
        const uint32_t ecx7 = static_cast<uint32_t>(regs[2]);
        feat.hasAvx2 = feat.osYmmEnabled && ((ebx7 & (1u << 5u)) != 0u);
        feat.hasClwb = (ebx7 & (1u << 24u)) != 0u;
        feat.hasRdpid = (ecx7 & (1u << 22u)) != 0u;
    }

    if (feat.hasAvx && feat.osYmmEnabled) {
        feat.bestIsa = feat.hasAvx2 ? IsaKind::Avx2 : IsaKind::Avx;
    } else {
        feat.bestIsa = IsaKind::Sse2;
    }

    __cpuid(regs, static_cast<int>(0x80000000u));
    const uint32_t maxExtLeaf = static_cast<uint32_t>(regs[0]);
    if (maxExtLeaf >= 0x80000001u) {
        __cpuid(regs, static_cast<int>(0x80000001u));
        const uint32_t ecxExt1 = static_cast<uint32_t>(regs[2]);
        const uint32_t edxExt1 = static_cast<uint32_t>(regs[3]);
        feat.hasSse4a = (ecxExt1 & (1u << 6u)) != 0u;
        feat.hasMwaitx = (ecxExt1 & (1u << 29u)) != 0u;
        feat.hasRdtscp = (edxExt1 & (1u << 27u)) != 0u;
    }
    if (maxExtLeaf >= 0x80000008u) {
        __cpuid(regs, static_cast<int>(0x80000008u));
        const uint32_t ebxExt = static_cast<uint32_t>(regs[1]);
        feat.hasClzero = (ebxExt & (1u << 0u)) != 0u;
        feat.hasRdpru = (ebxExt & (1u << 4u)) != 0u;
    }

    return feat;
}

const char* IsaHotPatchLabel(IsaKind isa) noexcept {
    switch (isa) {
        case IsaKind::Avx2:
            return "AVX2_VMOVNTDQ";
        case IsaKind::Avx:
            return "AVX_VMOVNTDQ";
        case IsaKind::Sse2:
        default:
            return "SSE2_MOVNTDQ";
    }
}

const char* IsaVehLabel(IsaKind isa) noexcept {
    return IsaHotPatchLabel(isa);
}

Mode ParseModeEnv() noexcept {
    const DWORD savedError = GetLastError();
    wchar_t value[32]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_CLZERO_MODE",
        value,
        static_cast<DWORD>(sizeof(value) / sizeof(value[0])));
    SetLastError(savedError);

    if (len == 0 || len >= (sizeof(value) / sizeof(value[0]))) {
        return Mode::Auto;
    }
    if (_wcsicmp(value, L"auto") == 0) {
        return Mode::Auto;
    }
    if (_wcsicmp(value, L"patch") == 0) {
        return Mode::Patch;
    }
    if (_wcsicmp(value, L"veh") == 0) {
        return Mode::Veh;
    }
    if (_wcsicmp(value, L"off") == 0) {
        return Mode::Off;
    }
    return Mode::Auto;
}

bool ParseForceEnableEnv() noexcept {
    const DWORD savedError = GetLastError();
    wchar_t value[8]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_CLZERO_FORCE_ENABLE",
        value,
        static_cast<DWORD>(sizeof(value) / sizeof(value[0])));
    SetLastError(savedError);
    return len == 1 && value[0] == L'1';
}

std::array<uint8_t, 32> Sha256(const uint8_t* data, size_t len) noexcept {
    return pc_compat::ComputeSha256Array(data, len);
}

bool WriteVerifiedCodePatches(const BoxPcXsTitleCodePatchV1* patches, size_t count) noexcept {
    constexpr size_t kMaxPatches = 16;
    if (!patches || !count || count > kMaxPatches) return false;
    ResolveThreadEnumerator();
    const CodePatchLock lock;
    for (size_t i = 0; i < count; ++i) {
        const auto& patch = patches[i];
        if (!patch.expected || !patch.replacement ||
            !IsExecutableCodeRange(reinterpret_cast<uintptr_t>(patch.target), patch.length) ||
            std::memcmp(patch.target, patch.expected, patch.length) != 0) return false;
    }
    DWORD protections[kMaxPatches]{};
    size_t writable = 0;
    for (; writable < count; ++writable) {
        const auto& patch = patches[writable];
        if (!VirtualProtect(patch.target, patch.length, PAGE_EXECUTE_READWRITE, &protections[writable])) break;
    }
    const bool suspended = writable == count && SuspendOtherThreadsLocked([&](uintptr_t rip) noexcept {
        for (size_t i = 0; i < count; ++i) {
            const auto address = reinterpret_cast<uintptr_t>(patches[i].target);
            if (rip > address && rip - address < patches[i].length) return true;
        }
        return false;
    });
    if (suspended) {
        for (size_t i = 0; i < count; ++i) {
            const auto& patch = patches[i];
            std::memcpy(patch.target, patch.replacement, patch.length);
            FlushInstructionCache(GetCurrentProcess(), patch.target, patch.length);
        }
    }
    // Several patches may share a page. Unwind permissions in reverse order.
    while (writable != 0) {
        const auto& patch = patches[--writable];
        RestoreCodeProtection(patch.target, patch.length, protections[writable]);
    }
    if (suspended) ResumeAndCloseOtherThreadsLocked();
    return suspended;
}

bool PatchLeafFunctionInPlace(
    void* targetAddr,
    size_t funcSize,
    const uint8_t expectedSha256[32],
    const uint8_t* patchBytes,
    size_t patchLen,
    IsaKind isa,
    uint64_t logRva,
    size_t* outPatchSize) noexcept {
    if (outPatchSize) {
        *outPatchSize = 0;
    }
    if (!targetAddr || funcSize == 0u || !expectedSha256 || !patchBytes ||
        patchLen == 0u || patchLen > funcSize) {
        return false;
    }

    const uintptr_t addr = reinterpret_cast<uintptr_t>(targetAddr);
    ResolveThreadEnumerator();
    {
        const CodePatchLock lock;
        if (!IsRangeAccessible(addr, funcSize, false)) return false;
        const auto digest = Sha256(reinterpret_cast<const uint8_t*>(addr), funcSize);
        if (std::memcmp(digest.data(), expectedSha256, 32u) != 0) return false;
        if (WriteQuiescentCodeLocked(addr, funcSize, [&](uint8_t* dst) noexcept {
                std::memcpy(dst, patchBytes, patchLen);
                std::memset(dst + patchLen, 0xCC, funcSize - patchLen);
                return true;
            }) != QuiescentWriteStatus::Applied) return false;
    }

    if (outPatchSize) {
        *outPatchSize = patchLen;
    }

    EmitDebugLine(
        "[pc_compat] CPU_COMPAT CLZERO_HOTPATCH installed rva=0x%llX isa=%s size=%zu",
        static_cast<unsigned long long>(logRva),
        IsaHotPatchLabel(isa),
        patchLen);
    return true;
}

bool TryInstallLeafPatchInModule(
    HMODULE module,
    const LeafReplacementSpec& spec,
    IsaKind isa,
    size_t* outPatchSize) noexcept {
    if (outPatchSize) {
        *outPatchSize = 0;
    }
    if (spec.funcSize == 0u || !spec.expectedSha256) {
        return false;
    }
    const bool useAvx = (isa == IsaKind::Avx2 || isa == IsaKind::Avx) &&
                        spec.avxPatch != nullptr && spec.avxPatchSize > 0u;
    const uint8_t* patchBytes = useAvx ? spec.avxPatch : spec.sse2Patch;
    const size_t patchLen = useAvx ? spec.avxPatchSize : spec.sse2PatchSize;
    if (!patchBytes || patchLen == 0u || patchLen > spec.funcSize) {
        return false;
    }
    uintptr_t base = 0;
    size_t sizeOfImage = 0;
    if (!QueryModulePeBounds(module, base, sizeOfImage)) {
        return false;
    }
    if (spec.rva > sizeOfImage || sizeOfImage - spec.rva < spec.funcSize) {
        return false;
    }
    void* const targetAddr = reinterpret_cast<void*>(base + static_cast<uintptr_t>(spec.rva));
    return PatchLeafFunctionInPlace(
        targetAddr, spec.funcSize, spec.expectedSha256, patchBytes, patchLen, isa, spec.rva, outPatchSize);
}

bool PatchByteSitesInPlace(
    void* targetAddr,
    size_t funcSize,
    const uint8_t expectedSha256[32],
    const BytePatchSite* sites,
    size_t siteCount,
    uint64_t logRva,
    size_t* outPatchedSites) noexcept try {
    if (outPatchedSites) {
        *outPatchedSites = 0;
    }
    if (!targetAddr || funcSize == 0u || !expectedSha256 || !sites || siteCount == 0u) {
        return false;
    }

    const uintptr_t addr = reinterpret_cast<uintptr_t>(targetAddr);
    ResolveThreadEnumerator();
    {
        const CodePatchLock lock;
        if (!IsRangeAccessible(addr, funcSize, false)) return false;
        const auto* code = reinterpret_cast<const uint8_t*>(addr);
        size_t pending = 0;
        std::vector<uint8_t> original;
        for (size_t i = 0; i < siteCount; ++i) {
            const auto& site = sites[i];
            if (site.length == 0u || site.length > sizeof(site.expected) ||
                site.offset > funcSize || funcSize - site.offset < site.length) return false;
            if (std::memcmp(code + site.offset, site.expected, site.length) == 0) {
                ++pending;
                continue;
            }
            // A VEH patch can already have installed these exact bytes. Reconstruct
            // only known replaced sites before checking the original full-function hash.
            if (std::memcmp(code + site.offset, site.replacement, site.length) != 0) return false;
            if (original.empty()) original.assign(code, code + funcSize);
            std::memcpy(original.data() + site.offset, site.expected, site.length);
        }
        const auto digest = Sha256(original.empty() ? code : original.data(), funcSize);
        if (std::memcmp(digest.data(), expectedSha256, 32u) != 0) return false;
        if (pending != 0 && WriteQuiescentCodeLocked(addr, funcSize, [&](uint8_t* dst) noexcept {
                for (size_t i = 0; i < siteCount; ++i) {
                    const auto& site = sites[i];
                    std::memcpy(dst + site.offset, site.replacement, site.length);
                    g_dynPatchedSites.RecordLocked(addr + site.offset);
                }
                return true;
            }) != QuiescentWriteStatus::Applied) return false;
    }

    if (outPatchedSites) {
        *outPatchedSites = siteCount;
    }

    EmitDebugLine(
        "[pc_compat] CPU_COMPAT MWAITX_HOTPATCH installed rva=0x%llX sites=%zu",
        static_cast<unsigned long long>(logRva),
        siteCount);
    return true;
}
catch (...) { return false; }

bool TryInstallByteSitesPatchInModule(
    HMODULE module,
    uint64_t rva,
    size_t funcSize,
    const uint8_t expectedSha256[32],
    std::span<const BytePatchSite> sites,
    size_t* outPatchedSites) noexcept {
    if (outPatchedSites) {
        *outPatchedSites = 0;
    }
    uintptr_t base = 0;
    size_t sizeOfImage = 0;
    if (!QueryModulePeBounds(module, base, sizeOfImage)) {
        return false;
    }
    if (rva > sizeOfImage || sizeOfImage - rva < funcSize) {
        return false;
    }
    void* const targetAddr = reinterpret_cast<void*>(base + static_cast<uintptr_t>(rva));
    return PatchByteSitesInPlace(
        targetAddr, funcSize, expectedSha256, sites.data(), sites.size(), rva, outPatchedSites);
}

bool TryInstallSse4aInsertqSitesInModule(
    HMODULE module,
    std::span<const Sse4aInsertqSiteDescriptor> sites,
    size_t* outPatchedSites,
    void** outTrampolinePage) noexcept {
    if (outPatchedSites) {
        *outPatchedSites = 0;
    }
    if (outTrampolinePage) {
        *outTrampolinePage = nullptr;
    }
    const size_t siteCount = sites.size();
    if (siteCount == 0u || siteCount > kSse4aMaxSitesPerPage) {
        return false;
    }

    uintptr_t base = 0;
    size_t sizeOfImage = 0;
    if (!QueryModulePeBounds(module, base, sizeOfImage)) {
        return false;
    }

    ResolveThreadEnumerator();
    const CodePatchLock lock;
    std::vector<size_t> matchedIndices(siteCount);
    std::vector<uintptr_t> matchedAddrs(siteCount);
    std::vector<size_t> matchedLens(siteCount);
    size_t matchCount = 0;

    uintptr_t cachedReadPageStart = 0;
    uintptr_t cachedReadPageEnd = 0;
    for (size_t i = 0; i < siteCount; ++i) {
        const auto& spec = sites[i];
        if (spec.rva < kSse4aWindowPreBytes ||
            spec.insnLen < 5u || spec.insnLen > 8u ||
            sizeOfImage < spec.rva + (kSse4aWindowBytes - kSse4aWindowPreBytes)) {
            continue;
        }
        const uintptr_t windowAddr = base + static_cast<uintptr_t>(spec.rva - kSse4aWindowPreBytes);
        const uintptr_t windowEnd = windowAddr + kSse4aWindowBytes;
        if (!(windowAddr >= cachedReadPageStart && windowEnd <= cachedReadPageEnd)) {
            if (!IsRangeAccessible(windowAddr, kSse4aWindowBytes, false)) {
                continue;
            }
            cachedReadPageStart = windowAddr & ~static_cast<uintptr_t>(0xFFFu);
            cachedReadPageEnd = (windowEnd + 0xFFFu) & ~static_cast<uintptr_t>(0xFFFu);
        }
        if (std::memcmp(reinterpret_cast<const void*>(windowAddr), spec.window, kSse4aWindowBytes) != 0) {
            continue;
        }
        matchedIndices[matchCount] = i;
        matchedAddrs[matchCount] = base + static_cast<uintptr_t>(spec.rva);
        matchedLens[matchCount] = spec.insnLen;
        ++matchCount;
    }

    if (matchCount == 0u) {
        return false;
    }

    void* const trampoline = AllocateNearTrampolinePage(
        base, sizeOfImage, matchedAddrs.data(), matchedLens.data(), matchCount);
    if (!trampoline) {
        return false;
    }

    auto* const trampBytes = static_cast<uint8_t*>(trampoline);
    const uintptr_t trampBaseAddr = reinterpret_cast<uintptr_t>(trampoline);
    std::memset(trampBytes, 0xCC, kSse4aTrampolinePageBytes);

    std::vector<uintptr_t> stubAddrs(matchCount);
    size_t trampOffset = 0;
    for (size_t m = 0; m < matchCount; ++m) {
        const auto& spec = sites[matchedIndices[m]];
        const uintptr_t siteAddr = matchedAddrs[m];
        const uintptr_t stubAddr = trampBaseAddr + trampOffset;
        size_t stubLen = 0;
        if (!EmitInsertqImmTrampolineStub(
                trampBytes + trampOffset,
                kSse4aTrampolinePageBytes - trampOffset,
                stubAddr,
                siteAddr + spec.insnLen,
                spec.dstIdx,
                spec.srcIdx,
                spec.imm0,
                spec.imm1,
                stubLen)) {
            VirtualFree(trampoline, 0, MEM_RELEASE);
            return false;
        }
        stubAddrs[m] = stubAddr;
        trampOffset = (trampOffset + stubLen + 15u) & ~static_cast<size_t>(15u);
    }

    DWORD oldTrampProt = 0;
    if (!VirtualProtect(trampoline, kSse4aTrampolinePageBytes, PAGE_EXECUTE_READ, &oldTrampProt)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), trampoline, kSse4aTrampolinePageBytes);

    // Group matched sites by exact 4 KiB page span so sites sharing a page incur
    // only a single VirtualProtect(RWX) / FlushInstructionCache / VirtualProtect(restore) cycle.
    struct PendingSitePatch {
        uintptr_t siteAddr = 0;
        uintptr_t pageStart = 0;
        uintptr_t pageEnd = 0;
        size_t insnLen = 0;
        std::array<uint8_t, 8> patchBuf{};
    };
    std::vector<PendingSitePatch> pending(matchCount);
    size_t pendingCount = 0;
    for (size_t m = 0; m < matchCount; ++m) {
        const uintptr_t siteAddr = matchedAddrs[m];
        const size_t insnLen = matchedLens[m];
        int32_t fwdRel32 = 0;
        if (!TryComputeRel32(siteAddr + 5u, stubAddrs[m], fwdRel32)) {
            continue;
        }
        PendingSitePatch entry{};
        entry.siteAddr = siteAddr;
        entry.pageStart = siteAddr & ~static_cast<uintptr_t>(0xFFFu);
        entry.pageEnd = (siteAddr + insnLen + 0xFFFu) & ~static_cast<uintptr_t>(0xFFFu);
        entry.insnLen = insnLen;
        entry.patchBuf[0] = 0xE9u;
        std::memcpy(entry.patchBuf.data() + 1u, &fwdRel32, 4u);
        for (size_t k = 5u; k < insnLen; ++k) {
            entry.patchBuf[k] = 0x90u;
        }
        pending[pendingCount++] = entry;
    }

    // Insertion-sort by pageStart/siteAddr (N <= 19) to batch same-page patches without touching gaps.
    for (size_t i = 1u; i < pendingCount; ++i) {
        const PendingSitePatch key = pending[i];
        size_t j = i;
        while (j > 0u && pending[j - 1u].siteAddr > key.siteAddr) {
            pending[j] = pending[j - 1u];
            --j;
        }
        pending[j] = key;
    }

    size_t patchedCount = 0;
    size_t groupStart = 0;
    while (groupStart < pendingCount) {
        const uintptr_t spanStart = pending[groupStart].pageStart;
        uintptr_t spanEnd = pending[groupStart].pageEnd;
        size_t groupEnd = groupStart + 1u;
        while (groupEnd < pendingCount && pending[groupEnd].pageStart == spanStart &&
               pending[groupEnd].pageEnd == spanEnd) {
            ++groupEnd;
        }

        const uintptr_t minWrite = pending[groupStart].siteAddr;
        const uintptr_t maxWrite = pending[groupEnd - 1].siteAddr + pending[groupEnd - 1].insnLen;
        (void)WriteQuiescentCodeLocked(minWrite, maxWrite - minWrite, [&](uint8_t*) noexcept {
            for (size_t k = groupStart; k < groupEnd; ++k) {
                std::memcpy(reinterpret_cast<void*>(pending[k].siteAddr),
                            pending[k].patchBuf.data(), pending[k].insnLen);
                g_dynPatchedSites.RecordLocked(pending[k].siteAddr);
                ++patchedCount;
            }
            return true;
        });
        groupStart = groupEnd;
    }

    if (patchedCount == 0u) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }

    if (outPatchedSites) {
        *outPatchedSites = patchedCount;
    }
    if (outTrampolinePage) {
        *outTrampolinePage = trampoline;
    }

    EmitDebugLine(
        "[pc_compat] CPU_COMPAT SSE4A_HOTPATCH installed sites=%zu",
        patchedCount);
    return true;
}

void RecordExternalHotPatchStatus(
    bool clzeroInstalled,
    size_t clzeroPatchSize,
    bool mwaitxInstalled,
    size_t mwaitxSites,
    size_t sse4aSites) noexcept {
    if (clzeroInstalled) {
        g_hotPatchInstalled = true;
        g_hotPatchSize = clzeroPatchSize;
    }
    if (mwaitxInstalled) {
        g_mwaitxHotPatchInstalled = true;
        g_mwaitxHotPatchSites = mwaitxSites;
    }
    if (sse4aSites > 0u) {
        g_sse4aHotPatchSites = sse4aSites;
    }
}

void Initialize() noexcept {
    const DWORD savedError = GetLastError();

    g_activeMode = ParseModeEnv();
    g_forceEnable = ParseForceEnableEnv();
    g_detectedCpu = DetectCpuFeatures();
    // Publish CPU capabilities before any emitter can hold the patch lock.
    g_vehHasSse41.store(g_detectedCpu.hasSse41, std::memory_order_relaxed);
    g_hotPatchInstalled = false;
    g_hotPatchSize = 0;
    g_mwaitxHotPatchInstalled = false;
    g_mwaitxHotPatchSites = 0;
    g_sse4aHotPatchSites = 0;
    g_vehHitCount.store(0ULL, std::memory_order_relaxed);
    g_seenAddrs.Reset();
    g_mwaitxVehHitCount.store(0ULL, std::memory_order_relaxed);
    g_seenMwaitxAddrs.Reset();
    g_sse4aVehHitCount.store(0ULL, std::memory_order_relaxed);
    g_seenSse4aAddrs.Reset();
    g_clwbVehHitCount.store(0ULL, std::memory_order_relaxed);
    g_seenClwbAddrs.Reset();
    g_rdpruVehHitCount.store(0ULL, std::memory_order_relaxed);
    g_seenRdpruAddrs.Reset();
    g_rdpidVehHitCount.store(0ULL, std::memory_order_relaxed);
    g_seenRdpidAddrs.Reset();
    g_virtualQueryCount.store(0ULL, std::memory_order_relaxed);
    g_mwaitxDynamicPatchCount.store(0ULL, std::memory_order_relaxed);
    g_clzeroDynamicPatchCount.store(0ULL, std::memory_order_relaxed);
    g_clwbDynamicPatchCount.store(0ULL, std::memory_order_relaxed);
    g_rdpruDynamicPatchCount.store(0ULL, std::memory_order_relaxed);
    g_sse4aDynamicPatchCount.store(0ULL, std::memory_order_relaxed);
    g_rdpidDynamicPatchCount.store(0ULL, std::memory_order_relaxed);
    g_dynPatchInFlightAddr.store(0u, std::memory_order_release);
    g_dynPatchedSites.Reset();
    g_unpatchableSites.Reset();
    InvalidateThreadWritableCache();
    ResolveThreadEnumerator();

    if (g_activeMode == Mode::Off) {
        SetLastError(savedError);
        return;
    }

    const bool needClzero = !g_detectedCpu.hasClzero || g_forceEnable;
    const bool needMwaitx = !g_detectedCpu.hasMwaitx || g_forceEnable;
    const bool needSse4a = !g_detectedCpu.hasSse4a || g_forceEnable;
    const bool needClwb = !g_detectedCpu.hasClwb || g_forceEnable;
    const bool needRdpru = !g_detectedCpu.hasRdpru || g_forceEnable;
    const bool needRdpid = !g_detectedCpu.hasRdpid || g_forceEnable;
    if (!needClzero && !needMwaitx && !needSse4a && !needClwb && !needRdpru && !needRdpid) {
        SetLastError(savedError);
        return;
    }

    RefreshTitleImageRange(pc_compat::runtime_context::TitleModule());

    const IsaKind isa = g_detectedCpu.bestIsa;

    // In-process VEH + dynamic cmpxchg16b hot-patcher for CLZERO, MONITORX/MWAITX,
    // SSE4a, CLWB, RDPRU, and RDPID. Optional title-specific static patches are
    // applied outside DllMain via BoxPcXsTitleHooksV1 when PC_COMPAT_TITLE_HOOKS_DLL is set.
    if (g_activeMode == Mode::Auto || g_activeMode == Mode::Veh) {
        g_vehUseAvx.store(isa == IsaKind::Avx2 || isa == IsaKind::Avx, std::memory_order_release);
        g_vehHasRdtscp.store(g_detectedCpu.hasRdtscp, std::memory_order_release);
        void* const handle = AddVectoredExceptionHandler(1u, &ClzeroVectoredHandler);
        if (handle != nullptr) {
            void* const previous = g_vehHandle.exchange(handle, std::memory_order_acq_rel);
            if (previous != nullptr) {
                RemoveVectoredExceptionHandler(previous);
            }
            if (needClzero) {
                EmitDebugLine(
                    "[pc_compat] CPU_COMPAT CLZERO_VEH armed isa=%s",
                    IsaVehLabel(isa));
            }
            if (needMwaitx) {
                EmitDebugLine("[pc_compat] CPU_COMPAT MWAITX_VEH armed");
            }
            if (needSse4a) {
                EmitDebugLine("[pc_compat] CPU_COMPAT SSE4A_VEH armed");
            }
            if (needClwb) {
                EmitDebugLine("[pc_compat] CPU_COMPAT CLWB_VEH armed");
            }
            if (needRdpru) {
                EmitDebugLine("[pc_compat] CPU_COMPAT RDPRU_VEH armed");
            }
            if (needRdpid) {
                EmitDebugLine("[pc_compat] CPU_COMPAT RDPID_VEH armed");
            }
        }
    }

    SetLastError(savedError);
}

void RefreshTitleImageRange(HMODULE module) noexcept {
    const auto range = pc_compat::runtime_context::QueryImageRange(module);
    g_mainExeBase.store(range.base, std::memory_order_release);
    g_mainExeEnd.store(range.base + range.size, std::memory_order_release);
}

void Shutdown() noexcept {
    const DWORD savedError = GetLastError();
    void* const handle = g_vehHandle.exchange(nullptr, std::memory_order_acq_rel);
    if (handle != nullptr) {
        RemoveVectoredExceptionHandler(handle);
    }
    g_hotPatchInstalled = false;
    g_hotPatchSize = 0;
    g_mwaitxHotPatchInstalled = false;
    g_mwaitxHotPatchSites = 0;
    g_sse4aHotPatchSites = 0;
    g_mainExeBase.store(0u, std::memory_order_release);
    g_mainExeEnd.store(0u, std::memory_order_release);
    g_dynPatchInFlightAddr.store(0u, std::memory_order_release);
    g_dynPatchedSites.Reset();
    g_unpatchableSites.Reset();
    SetLastError(savedError);
}

RuntimeStatus GetRuntimeStatus() noexcept {
    RuntimeStatus status{};
    status.mode = g_activeMode;
    status.forceEnable = g_forceEnable;
    status.cpu = g_detectedCpu;
    status.hotPatchInstalled = g_hotPatchInstalled;
    status.hotPatchSize = g_hotPatchSize;
    status.mwaitxHotPatchInstalled = g_mwaitxHotPatchInstalled;
    status.mwaitxHotPatchSites = g_mwaitxHotPatchSites;
    status.sse4aHotPatchSites = g_sse4aHotPatchSites;
    status.vehArmed = g_vehHandle.load(std::memory_order_acquire) != nullptr;
    status.vehHitCount = g_vehHitCount.load(std::memory_order_relaxed);
    status.mwaitxVehHitCount = g_mwaitxVehHitCount.load(std::memory_order_relaxed);
    status.sse4aVehHitCount = g_sse4aVehHitCount.load(std::memory_order_relaxed);
    status.virtualQueryCount = g_virtualQueryCount.load(std::memory_order_relaxed);
    status.mwaitxDynamicPatchCount = g_mwaitxDynamicPatchCount.load(std::memory_order_relaxed);
    status.clzeroDynamicPatchCount = g_clzeroDynamicPatchCount.load(std::memory_order_relaxed);
    status.clwbVehHitCount = g_clwbVehHitCount.load(std::memory_order_relaxed);
    status.clwbDynamicPatchCount = g_clwbDynamicPatchCount.load(std::memory_order_relaxed);
    status.rdpruVehHitCount = g_rdpruVehHitCount.load(std::memory_order_relaxed);
    status.rdpruDynamicPatchCount = g_rdpruDynamicPatchCount.load(std::memory_order_relaxed);
    status.rdpidVehHitCount = g_rdpidVehHitCount.load(std::memory_order_relaxed);
    status.sse4aDynamicPatchCount = g_sse4aDynamicPatchCount.load(std::memory_order_relaxed);
    status.rdpidDynamicPatchCount = g_rdpidDynamicPatchCount.load(std::memory_order_relaxed);
    return status;
}

} // namespace pc_compat::cpu_isa
