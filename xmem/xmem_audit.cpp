#include "xmem_internal.h"

#include <cstring>
#include <cwchar>
#include <utility>

extern "C" pc_compat::XMemAuditRing g_xmemPageAuditRing = {
    pc_compat::kXMemAuditMagic,
    pc_compat::kPageAuditVersion,
    pc_compat::kXMemAuditCapacity,
    0u,
    {0ull},
    {0ull},
    0ull, 0ull,
    0ull, 0ull,
    0ull, 0ull, 0ull, {0ull},
    {}
};

namespace {

thread_local uint64_t t_xmemAuditCallerRvas = 0ull;

} // namespace

namespace pc_compat::xmem {

std::atomic<bool> g_xmemTraceEnabled{false};
std::atomic<bool> g_xmemAuditEnabled{false};
std::atomic<bool> g_xmemWriteWatchEnabled{true};
std::atomic<bool> g_xmemDeferUnmapEnabled{true};
std::atomic<SIZE_T> g_xmemDeferUnmapMaxBytes{kDefaultDeferUnmapMaxPendingBytes};

void InitXMemDiagFlags() noexcept {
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
    static const auto exeRange = []() noexcept -> std::pair<uintptr_t, uintptr_t> {
        HMODULE exe = GetModuleHandleW(nullptr);
        if (!exe) {
            return {0u, 0u};
        }
        const auto base = reinterpret_cast<uintptr_t>(exe);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
            return {base, base + 0x20000000u};
        }
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + static_cast<uintptr_t>(dos->e_lfanew));
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.SizeOfImage == 0u) {
            return {base, base + 0x20000000u};
        }
        return {base, base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage)};
    }();
    if (exeRange.first == 0u || exeRange.second <= exeRange.first) {
        return 0ull;
    }
    void* frames[8]{};
    const USHORT count = RtlCaptureStackBackTrace(2u, 8u, frames, nullptr);
    uint32_t rvas[2]{0u, 0u};
    size_t found = 0u;
    for (USHORT i = 0u; i < count && found < 2u; ++i) {
        const auto addr = reinterpret_cast<uintptr_t>(frames[i]);
        if (addr >= exeRange.first && addr < exeRange.second) {
            rvas[found++] = static_cast<uint32_t>(addr - exeRange.first);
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
    const uint64_t seq = g_xmemPageAuditRing.writeSeq.fetch_add(1ull, std::memory_order_relaxed);
    auto& e = g_xmemPageAuditRing.entries[seq & (pc_compat::kXMemAuditCapacity - 1u)];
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
