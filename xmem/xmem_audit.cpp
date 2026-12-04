#include "xmem_internal.h"
#include "../common/runtime_context.h"

#include <cstring>
#include <cwchar>
#include <utility>

// Compact v2 audit header (~104 B); entries[] (6 MiB) are lazily VirtualAlloc'd
// ONLY when PC_COMPAT_XMEM_AUDIT or PC_COMPAT_XMEM_AUDIT_BUDDY_FREE is enabled.
extern "C" pc_compat::XMemAuditRing g_xmemPageAuditRing{};

namespace {

thread_local uint64_t t_xmemAuditCallerRvas = 0ull;

pc_compat::XMemAuditEntry* EnsureXMemAuditEntries() noexcept {
    uint64_t addr = g_xmemPageAuditRing.entriesAddress.load(std::memory_order_acquire);
    if (addr != 0ull) {
        return reinterpret_cast<pc_compat::XMemAuditEntry*>(static_cast<uintptr_t>(addr));
    }
    const SIZE_T bytes =
        static_cast<SIZE_T>(pc_compat::kXMemAuditCapacity) * sizeof(pc_compat::XMemAuditEntry);
    void* mem = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) {
        return nullptr;
    }
    const uint64_t newAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mem));
    g_xmemPageAuditRing.capacity = pc_compat::kXMemAuditCapacity;
    uint64_t expected = 0ull;
    if (!g_xmemPageAuditRing.entriesAddress.compare_exchange_strong(
            expected, newAddr, std::memory_order_release, std::memory_order_acquire)) {
        VirtualFree(mem, 0u, MEM_RELEASE);
        return reinterpret_cast<pc_compat::XMemAuditEntry*>(static_cast<uintptr_t>(expected));
    }
    return static_cast<pc_compat::XMemAuditEntry*>(mem);
}

} // namespace

namespace pc_compat::xmem {

std::atomic<bool> g_xmemTraceEnabled{false};
std::atomic<bool> g_xmemAuditEnabled{false};
std::atomic<bool> g_xmemWriteWatchEnabled{true};
std::atomic<bool> g_xmemDeferUnmapEnabled{true};
std::atomic<SIZE_T> g_xmemDeferUnmapMaxBytes{kDefaultDeferUnmapMaxPendingBytes};

void InitXMemDiagFlags() noexcept {
    g_xmemPageAuditRing.magic = pc_compat::kXMemAuditMagic;
    g_xmemPageAuditRing.version = pc_compat::kPageAuditVersion;
    g_xmemPageAuditRing.capacity = 0u;
    const DWORD savedError = GetLastError();
    auto readEnvFlag = [](const wchar_t* name) noexcept -> bool {
        wchar_t buf[4]{};
        return GetEnvironmentVariableW(name, buf, 4u) == 1u && buf[0] == L'1';
    };
    const bool traceOn = readEnvFlag(L"PC_COMPAT_TRACE");
    const bool auditOn =
        readEnvFlag(L"PC_COMPAT_XMEM_AUDIT") ||
        readEnvFlag(L"PC_COMPAT_XMEM_AUDIT_BUDDY_FREE");
    g_xmemTraceEnabled.store(traceOn, std::memory_order_relaxed);
    g_xmemAuditEnabled.store(auditOn, std::memory_order_relaxed);
    if (auditOn) {
        static_cast<void>(EnsureXMemAuditEntries());
    }
    auto readWriteWatchFlag = [](const wchar_t* name) noexcept -> bool {
        constexpr DWORD kBufCap = 16u;
        wchar_t buf[kBufCap]{};
        SetLastError(ERROR_SUCCESS);
        const DWORD len = GetEnvironmentVariableW(name, buf, kBufCap);
        if (len == 0u && GetLastError() == ERROR_ENVVAR_NOT_FOUND) {
            return true;
        }
        if (len == 0u || len >= kBufCap) {
            return false;
        }
        auto eqIgnoreCaseAscii = [&](const char* lit) noexcept -> bool {
            size_t i = 0u;
            while (lit[i] != '\0') {
                if (i >= len) {
                    return false;
                }
                wchar_t c = buf[i];
                if (c >= L'A' && c <= L'Z') {
                    c = static_cast<wchar_t>(c - L'A' + L'a');
                }
                if (c != static_cast<wchar_t>(lit[i])) {
                    return false;
                }
                ++i;
            }
            return i == len;
        };
        return eqIgnoreCaseAscii("1") || eqIgnoreCaseAscii("true") || eqIgnoreCaseAscii("on");
    };
    const bool wwOn = readWriteWatchFlag(L"PC_COMPAT_XMEM_WRITE_WATCH");
    g_xmemWriteWatchEnabled.store(wwOn, std::memory_order_relaxed);
    const bool deferUnmapOn = readWriteWatchFlag(L"PC_COMPAT_XMEM_DEFER_UNMAP");
    g_xmemDeferUnmapEnabled.store(deferUnmapOn, std::memory_order_relaxed);
    {
        wchar_t mbBuf[16]{};
        SetLastError(ERROR_SUCCESS);
        const DWORD mbLen = GetEnvironmentVariableW(L"PC_COMPAT_XMEM_DEFER_UNMAP_MAX_MB", mbBuf, 16u);
        if (mbLen > 0u && mbLen < 16u && mbBuf[0] >= L'0' && mbBuf[0] <= L'9') {
            wchar_t* endPtr = nullptr;
            const unsigned long long mb = std::wcstoull(mbBuf, &endPtr, 10);
            if (endPtr == mbBuf + mbLen && mb > 0ull) {
                const SIZE_T clamped = std::clamp<SIZE_T>(
                    static_cast<SIZE_T>(mb) * 1024u * 1024u,
                    kMinDeferUnmapMaxPendingBytes,
                    kMaxDeferUnmapMaxPendingBytes);
                g_xmemDeferUnmapMaxBytes.store(clamped, std::memory_order_relaxed);
            }
        }
    }
    SetLastError(savedError);
}

uint64_t CaptureMainExeCallerRvas() noexcept {
    const auto image = pc_compat::runtime_context::TitleImageRange();
    if (!image) return 0ull;
    void* frames[8]{};
    const USHORT count = RtlCaptureStackBackTrace(2u, 8u, frames, nullptr);
    uint32_t rvas[2]{0u, 0u};
    size_t found = 0u;
    for (USHORT i = 0u; i < count && found < 2u; ++i) {
        const auto addr = reinterpret_cast<uintptr_t>(frames[i]);
        if (image.Contains(addr)) {
            rvas[found++] = static_cast<uint32_t>(addr - image.base);
        }
    }
    return static_cast<uint64_t>(rvas[0]) | (static_cast<uint64_t>(rvas[1]) << 32u);
}

uint64_t CurrentAuditCallerRvas() noexcept {
    return t_xmemAuditCallerRvas;
}

uint64_t SwapAuditCallerRvas(uint64_t next) noexcept {
    const uint64_t prev = t_xmemAuditCallerRvas;
    t_xmemAuditCallerRvas = next;
    return prev;
}

void RecordXMemAudit(
    uint32_t op,
    uint64_t va,
    uint64_t pfn,
    uint64_t extra,
    uint32_t aux1,
    uint32_t aux2) noexcept {
    if (!IsXMemAuditEnabled()) {
        return;
    }
    pc_compat::XMemAuditEntry* const entries = EnsureXMemAuditEntries();
    if (!entries) {
        return;
    }
    const uint64_t seq = g_xmemPageAuditRing.writeSeq.fetch_add(1ull, std::memory_order_relaxed);
    auto& e = entries[seq & (pc_compat::kXMemAuditCapacity - 1u)];
    e.seq   = seq + 1ull;
    e.va    = va;
    e.pfn   = pfn;
    e.extra = (extra != 0ull) ? extra : t_xmemAuditCallerRvas;
    e.op    = op;
    e.tid   = GetCurrentThreadId();
    e.aux1  = aux1;
    e.aux2  = aux2;
}

bool IsInPoolA(uintptr_t va) noexcept {
    const uint64_t base = g_xmemPageAuditRing.poolABase;
    const uint64_t size = g_xmemPageAuditRing.poolASize;
    return size != 0ull && va >= base && (va - base) < size;
}

} // namespace pc_compat::xmem
