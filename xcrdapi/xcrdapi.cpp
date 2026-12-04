#include "xcrdapi_internal.h"
#include "../debug_trace.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

// Compact v2 audit header (~56 B); entries[] (6.5 MiB) are lazily VirtualAlloc'd
// ONLY when PC_COMPAT_XCRDAPI_AUDIT=1 or PC_COMPAT_XMEM_AUDIT=1 is enabled.
extern "C" pc_compat::XcrdapiAuditRing g_xcrdapiAuditRing{};

namespace {
struct XcrdapiAuditRingHeaderInit {
    XcrdapiAuditRingHeaderInit() noexcept {
        const DWORD savedError = GetLastError();
        g_xcrdapiAuditRing.magic = pc_compat::kXcrdapiAuditMagic;
        g_xcrdapiAuditRing.version = pc_compat::kPageAuditVersion;
        g_xcrdapiAuditRing.capacity = 0u;
        auto readFlag = [](const wchar_t* name) noexcept -> bool {
            wchar_t buf[4]{};
            return GetEnvironmentVariableW(name, buf, 4u) == 1u && buf[0] == L'1';
        };
        if (readFlag(L"PC_COMPAT_XCRDAPI_AUDIT") || readFlag(L"PC_COMPAT_XMEM_AUDIT")) {
            const SIZE_T bytes =
                static_cast<SIZE_T>(pc_compat::kXcrdapiAuditCapacity) * sizeof(pc_compat::XcrdapiAuditEntry);
            void* mem = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (mem) {
                g_xcrdapiAuditRing.capacity = pc_compat::kXcrdapiAuditCapacity;
                g_xcrdapiAuditRing.entriesAddress.store(
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mem)),
                    std::memory_order_release);
            }
        }
        SetLastError(savedError);
    }
} g_xcrdapiAuditRingHeaderInit;
} // namespace

namespace xcrdapi_internal {

std::atomic<UINT64> g_nextReadTraceId{0};

const ReadTraceFilter& GetReadTraceFilter() noexcept {
    static const ReadTraceFilter filter = [] {
        const DWORD lastError = GetLastError();
        ReadTraceFilter config{};
        const DWORD length = GetEnvironmentVariableW(
            L"XCRDAPI_READ_TRACE", config.filename, ARRAYSIZE(config.filename));
        SetLastError(lastError);
        if (length == 0 || length >= ARRAYSIZE(config.filename)) return ReadTraceFilter{};

        wchar_t* next = std::wcschr(config.filename, L'@');
        if (next) {
            if (next == config.filename) return ReadTraceFilter{};
            *next++ = L'\0';
            for (auto& offset : config.offsets) {
                if (!*next || !std::wcschr(L"0123456789abcdefABCDEF", *next)) return ReadTraceFilter{};
                wchar_t* end = nullptr;
                offset = std::wcstoull(next, &end, 16);
                if (offset > UINT64_MAX - kTraceSampleSize) return ReadTraceFilter{};
                ++config.count;
                if (!*end) break;
                if (*end != L',' || config.count == ARRAYSIZE(config.offsets)) return ReadTraceFilter{};
                next = end + 1;
            }
        }
        char line[384]{};
        std::snprintf(line, sizeof(line),
            "[xcrdapi-read] enabled file=%ls windows=%u off0=0x%llx off1=0x%llx\n",
            config.filename, config.count, config.offsets[0], config.offsets[1]);
        OutputDebugStringA(line);
        SetLastError(lastError);
        return config;
    }();
    return filter;
}

const wchar_t* FileBasename(const std::wstring& path) noexcept {
    const size_t separator = path.find_last_of(L"/\\");
    return path.c_str() + (separator == std::wstring::npos ? 0 : separator + 1);
}

void TraceReadSample(const void* queue, UINT64 request, UINT64 fileOffset,
                     const uint8_t* address, UINT32 size) noexcept {
    uint8_t bytes[kTraceSampleSize]{};
    char head[kTraceSampleSize * 2 + 1] = "-";
    MEMORY_BASIC_INFORMATION mapping{};
    if (VirtualQuery(address, &mapping, sizeof(mapping)) && mapping.State == MEM_COMMIT &&
        !(mapping.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
        size <= mapping.RegionSize - (reinterpret_cast<UINT_PTR>(address) -
                                      reinterpret_cast<UINT_PTR>(mapping.BaseAddress)) &&
        ReadProcessMemory(GetCurrentProcess(), address, bytes, size, nullptr)) {
        constexpr char hex[] = "0123456789abcdef";
        for (UINT32 i = 0; i < size; ++i) {
            head[2 * i] = hex[bytes[i] >> 4];
            head[2 * i + 1] = hex[bytes[i] & 0x0F];
        }
        head[2 * size] = '\0';
    }
    char line[192]{};
    std::snprintf(line, sizeof(line),
                  "[xcrdapi-read] sample q=%p id=%llu off=0x%llx addr=%p type=0x%lx base=%p head=%s\n",
                  queue, request, fileOffset, address, mapping.Type, mapping.AllocationBase, head);
    OutputDebugStringA(line);
}

XMemPhysicalBridge ResolveXMemPhysicalBridge() noexcept {
    static std::atomic<bool> s_ready{false};
    static SRWLOCK s_lock = SRWLOCK_INIT;
    static XMemPhysicalBridge s_cachedBridge{};

    if (s_ready.load(std::memory_order_acquire)) {
        return s_cachedBridge;
    }

    HMODULE xmem = GetModuleHandleW(L"xmem.dll");
    if (!xmem) {
        return {};
    }

    XMemPhysicalBridge resolved{};
    resolved.querySpan = reinterpret_cast<XMemPhysicalBridge::QuerySpanFn>(
        GetProcAddress(xmem, "XMemCompatQueryPhysicalPageSpan"));
    resolved.writePages = reinterpret_cast<XMemPhysicalBridge::WritePagesFn>(
        GetProcAddress(xmem, "XMemCompatWritePhysicalPages"));
    resolved.readPages = reinterpret_cast<XMemPhysicalBridge::ReadPagesFn>(
        GetProcAddress(xmem, "XMemCompatReadPhysicalPages"));
    resolved.enumMappedRanges = reinterpret_cast<XMemPhysicalBridge::EnumMappedRangesFn>(
        GetProcAddress(xmem, "XMemCompatEnumMappedRangesForPhysicalPages"));
    resolved.translateAlias = reinterpret_cast<XMemPhysicalBridge::TranslateAliasFn>(
        GetProcAddress(xmem, "XMemCompatTranslateAliasAddress"));

    if (!resolved.Available()) {
        return resolved;
    }

    AcquireSRWLockExclusive(&s_lock);
    if (!s_ready.load(std::memory_order_relaxed)) {
        HMODULE pinned = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"xmem.dll", &pinned)) {
            s_cachedBridge = resolved;
            s_ready.store(true, std::memory_order_release);
        }
    }
    const XMemPhysicalBridge result =
        s_ready.load(std::memory_order_relaxed) ? s_cachedBridge : resolved;
    ReleaseSRWLockExclusive(&s_lock);
    return result;
}

WorkerScratch::WorkerScratch() noexcept
    : ioEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

WorkerScratch::~WorkerScratch() {
    if (ioEvent) {
        CloseHandle(ioEvent);
        ioEvent = nullptr;
    }
}

WorkerScratch& GetThreadLocalScratch() noexcept {
    thread_local WorkerScratch scratch;
    return scratch;
}

bool TrySafeMemcpyToDest(void* dst, const void* src, size_t size, DWORD* outExceptionCode) noexcept {
    __try {
        std::memcpy(dst, src, size);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                             : EXCEPTION_CONTINUE_SEARCH) {
        if (outExceptionCode) {
            *outExceptionCode = GetExceptionCode();
        }
        return false;
    }
}

bool TrySafeMemmove(void* dst, const void* src, size_t size, DWORD* outExceptionCode) noexcept {
    __try {
        std::memmove(dst, src, size);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                             : EXCEPTION_CONTINUE_SEARCH) {
        if (outExceptionCode) {
            *outExceptionCode = GetExceptionCode();
        }
        return false;
    }
}

HRESULT SnapshotPhysicalPages(const ULONG_PTR* pageArray, UINT16 offset, UINT32 size,
                              std::vector<ULONG_PTR>& pages) noexcept {
    if (!pageArray) {
        return E_DSTORAGE_ACCESS_VIOLATION;
    }
    const auto bridge = ResolveXMemPhysicalBridge();
    if (!bridge.Available()) {
        return E_NOTIMPL;
    }
    SIZE_T count = 0;
    if (!bridge.querySpan(pageArray, offset, size, &count)) {
        return GetLastError() == ERROR_NOT_READY ? HRESULT_FROM_WIN32(ERROR_NOT_READY)
                                                : E_DSTORAGE_ACCESS_VIOLATION;
    }
    if (!count) {
        return E_DSTORAGE_ACCESS_VIOLATION;
    }
    try {
        pages.resize(count);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    return TrySafeMemcpyToDest(pages.data(), pageArray, count * sizeof(ULONG_PTR), nullptr)
        ? S_OK : E_DSTORAGE_ACCESS_VIOLATION;
}

namespace {

constexpr uint32_t kWriteNotifyRingCapacity = 16384u;
static_assert((kWriteNotifyRingCapacity & (kWriteNotifyRingCapacity - 1u)) == 0u);
constexpr uint32_t kWriteNotifyRingMask = kWriteNotifyRingCapacity - 1u;
// Serialize publication and snapshots; a sequence check alone cannot protect
// non-atomic payloads from a producer overwriting a wrapped slot.
SRWLOCK g_writeNotifyRingLock = SRWLOCK_INIT;

struct WriteNotifySlot {
    void* destVa = nullptr;
    uint64_t byteSize = 0ull;
};

std::atomic<bool> g_writeNotifyActive{false};
std::atomic<bool> g_writeNotifyRingActive{false};
std::atomic<bool> g_writeNotifyCallbackActive{false};
std::atomic<uint64_t> g_writeNotifyWriteSeq{0ull};
WriteNotifySlot g_writeNotifyRing[kWriteNotifyRingCapacity]{};

SRWLOCK g_writeNotifyCallbackLock = SRWLOCK_INIT;
XcrdapiWriteNotifyCallbackFn g_writeNotifyCallback = nullptr;
void* g_writeNotifyCallbackCtx = nullptr;

SRWLOCK g_writeNotifySharedCursorLock = SRWLOCK_INIT;
uint64_t g_writeNotifySharedCursor = 0ull;

void UpdateWriteNotifyActiveFlagLocked() noexcept {
    const bool active =
        g_writeNotifyRingActive.load(std::memory_order_acquire) ||
        g_writeNotifyCallbackActive.load(std::memory_order_acquire);
    g_writeNotifyActive.store(active, std::memory_order_release);
}

uint32_t DrainWriteNotifyRingFromCursor(
    XcrdapiWriteRange* outRanges,
    uint32_t maxRanges,
    uint64_t& cursor) noexcept {
    if (!outRanges || maxRanges == 0u) {
        return 0u;
    }
    AcquireSRWLockShared(&g_writeNotifyRingLock);
    const uint64_t writeSeq = g_writeNotifyWriteSeq.load(std::memory_order_relaxed);
    if (cursor > writeSeq) {
        cursor = writeSeq;
    }
    if (writeSeq - cursor > kWriteNotifyRingCapacity) {
        cursor = writeSeq - kWriteNotifyRingCapacity;
    }

    uint32_t count = 0u;
    while (count < maxRanges && cursor < writeSeq) {
        const WriteNotifySlot& slot = g_writeNotifyRing[cursor & kWriteNotifyRingMask];
        outRanges[count].destVa = slot.destVa;
        outRanges[count].byteSize = slot.byteSize;
        ++count;
        ++cursor;
    }
    ReleaseSRWLockShared(&g_writeNotifyRingLock);
    return count;
}

} // namespace

bool IsWriteNotifyActive() noexcept {
    return g_writeNotifyActive.load(std::memory_order_acquire);
}

void NotifyCompletedWriteRanges(const XcrdapiWriteRange* ranges, size_t count) noexcept {
    if (!ranges || count == 0u || !g_writeNotifyActive.load(std::memory_order_acquire)) {
        return;
    }
    if (g_writeNotifyRingActive.load(std::memory_order_relaxed)) {
        AcquireSRWLockExclusive(&g_writeNotifyRingLock);
        uint64_t seq = g_writeNotifyWriteSeq.load(std::memory_order_relaxed);
        for (size_t i = 0u; i < count; ++i) {
            if (!ranges[i].destVa || ranges[i].byteSize == 0ull) {
                continue;
            }
            WriteNotifySlot& slot = g_writeNotifyRing[seq & kWriteNotifyRingMask];
            slot.destVa = ranges[i].destVa;
            slot.byteSize = ranges[i].byteSize;
            ++seq;
        }
        g_writeNotifyWriteSeq.store(seq, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_writeNotifyRingLock);
    }
    if (g_writeNotifyCallbackActive.load(std::memory_order_acquire)) {
        AcquireSRWLockShared(&g_writeNotifyCallbackLock);
        const XcrdapiWriteNotifyCallbackFn cb = g_writeNotifyCallback;
        void* const ctx = g_writeNotifyCallbackCtx;
        if (cb) {
            for (size_t i = 0u; i < count; ++i) {
                if (!ranges[i].destVa || ranges[i].byteSize == 0ull) {
                    continue;
                }
                cb(ranges[i].destVa, ranges[i].byteSize, ctx);
            }
        }
        ReleaseSRWLockShared(&g_writeNotifyCallbackLock);
    }
}

} // namespace xcrdapi_internal

extern "C" BOOL WINAPI XcrdapiRegisterWriteNotifyCallback(
    XcrdapiWriteNotifyCallbackFn callback,
    void* userContext) {
    AcquireSRWLockExclusive(&xcrdapi_internal::g_writeNotifyCallbackLock);
    xcrdapi_internal::g_writeNotifyCallback = callback;
    xcrdapi_internal::g_writeNotifyCallbackCtx = callback ? userContext : nullptr;
    xcrdapi_internal::g_writeNotifyCallbackActive.store(callback != nullptr, std::memory_order_release);
    if (callback != nullptr) {
        xcrdapi_internal::g_writeNotifyRingActive.store(true, std::memory_order_release);
    }
    xcrdapi_internal::UpdateWriteNotifyActiveFlagLocked();
    ReleaseSRWLockExclusive(&xcrdapi_internal::g_writeNotifyCallbackLock);
    return TRUE;
}

extern "C" uint32_t WINAPI XcrdapiDrainCompletedWriteRanges(
    XcrdapiWriteRange* outRanges,
    uint32_t maxRanges,
    uint64_t* ioCursor) {
    if (!xcrdapi_internal::g_writeNotifyRingActive.load(std::memory_order_acquire)) {
        xcrdapi_internal::g_writeNotifyRingActive.store(true, std::memory_order_release);
        xcrdapi_internal::g_writeNotifyActive.store(true, std::memory_order_release);
    }
    if (!outRanges || maxRanges == 0u) {
        if (ioCursor) {
            *ioCursor = xcrdapi_internal::g_writeNotifyWriteSeq.load(std::memory_order_acquire);
        }
        return 0u;
    }
    if (ioCursor) {
        uint64_t cursor = *ioCursor;
        const uint32_t n = xcrdapi_internal::DrainWriteNotifyRingFromCursor(outRanges, maxRanges, cursor);
        *ioCursor = cursor;
        return n;
    }
    AcquireSRWLockExclusive(&xcrdapi_internal::g_writeNotifySharedCursorLock);
    const uint32_t n = xcrdapi_internal::DrainWriteNotifyRingFromCursor(
        outRanges, maxRanges, xcrdapi_internal::g_writeNotifySharedCursor);
    ReleaseSRWLockExclusive(&xcrdapi_internal::g_writeNotifySharedCursorLock);
    return n;
}

extern "C" HRESULT WINAPI DStorageGetFactory(REFIID riid, _COM_Outptr_ void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    xcrdapi_internal::GetReadTraceFilter();
    const HRESULT hr = xcrdapi_internal::GetFactorySingleton()->QueryInterface(riid, ppv);
    pc_compat::Trace("[pc_compat] DStorageGetFactory IID=%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X -> 0x%08lX",
        riid.Data1, static_cast<unsigned>(riid.Data2), static_cast<unsigned>(riid.Data3),
        static_cast<unsigned>(riid.Data4[0]), static_cast<unsigned>(riid.Data4[1]),
        static_cast<unsigned>(riid.Data4[2]), static_cast<unsigned>(riid.Data4[3]),
        static_cast<unsigned>(riid.Data4[4]), static_cast<unsigned>(riid.Data4[5]),
        static_cast<unsigned>(riid.Data4[6]), static_cast<unsigned>(riid.Data4[7]), static_cast<DWORD>(hr));
    return hr;
}
