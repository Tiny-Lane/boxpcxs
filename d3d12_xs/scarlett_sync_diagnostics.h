#pragma once

// Opt-in, bounded, process-local diagnostic ring. No debugger, trace mutex,
// per-event file I/O, or changes to command ordering. Readers accept only
// records whose committed sequence matches the expected ring position.
#include <Windows.h>
#include <cstdint>
#include <cwchar>

namespace pc_compat::sync_diag {

enum Kind : UINT32 {
    // Preserve existing event IDs for offline readers.
    CheckWait = 3, Hold = 4, HeldBlocked = 5, HeldReady = 6,
    Producer = 7, PublishWrite = 12, Publication = 13,
    SubmitBegin = 18, SubmitEnd = 19, DependencyFailure = 20,
    DrainBegin = 23, DrainEnd = 24, HeldProducer = 26, ArenaFailure = 27,
    PsoEnqueue = 28, PsoPrepare = 29, PsoCacheHit = 30, PsoCompileBegin = 31,
    PsoCompileEnd = 32, PsoPublish = 33, PsoDemand = 34,
    GfxQueue = 35, GfxCompileBegin = 36, GfxCompileEnd = 37,
    GfxPublish = 38, GfxPendingKey = 39, GfxWaitBegin = 40, GfxWaitEnd = 41,
    GfxPrewarmSubmit = 42, GfxPrewarmReady = 43,
    TitleFenceWait = 44, TitleFenceSignal = 45, RetainedTimeout = 46,
    HeldFront = 47, PublicationPending = 48,
    PublicationBegin = 49, PublicationEnd = 50, PublicationCommit = 51,
    NativeSubmit = 52, NativeWait = 53, NativePublicationList = 54,
    NativeListProgress = 55, NativeProgressSample = 56,
    NativeListIdentity = 57, NativeListRecentOp = 58,
    IndirectInput = 59, IndirectProducer = 60, PendingComputeWork = 61,
    IndirectExecution = 62, IndirectBudgetSample = 63,
    IndirectMeshProbe = 64, IndirectMeshSample = 65
};

// Native submission history must retain the producer of a stalled marker
// even when later UI/queue work continues to be recorded.
constexpr UINT64 kCapacity = 131072;
struct alignas(8) Entry {
    volatile LONG64 sequence;
    UINT64 tick;
    UINT32 tid;
    UINT32 kind;
    UINT64 args[7];
};
static_assert(sizeof(Entry) == 80);
struct Ring {
    volatile LONG64 next;
    UINT64 capacity;
    UINT64 version;
    UINT64 pid;
    Entry entries[kCapacity];
};

inline Ring* Open() noexcept
{
    wchar_t enabled[4]{};
    if (GetEnvironmentVariableW(L"PC_COMPAT_D3D12_SYNC_DIAG", enabled, 4) != 1 ||
        enabled[0] != L'1') return nullptr;
    wchar_t path[32768]{};
    const DWORD n = GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", path, 32768);
    if (!n || n >= 32750) return nullptr;
    constexpr wchar_t suffix[] = L".sync.bin";
    for (size_t i = 0; i < sizeof(suffix) / sizeof(wchar_t); ++i) path[n+i] = suffix[i];
    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER bytes{};
    bytes.QuadPart = sizeof(Ring);
    if (!SetFilePointerEx(file, bytes, nullptr, FILE_BEGIN) || !SetEndOfFile(file)) {
        CloseHandle(file);
        return nullptr;
    }
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    CloseHandle(file);
    if (!mapping) return nullptr;
    auto* ring = static_cast<Ring*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Ring)));
    CloseHandle(mapping);
    if (ring) {
        ring->capacity = kCapacity;
        ring->version = 2;
        ring->pid = GetCurrentProcessId();
    }
    // Process-lifetime mapping: no destructor racing asynchronous callbacks.
    return ring;
}

inline UINT64 Ptr(const void* p) noexcept { return reinterpret_cast<UINT64>(p); }
inline Ring* ActiveRing() noexcept { static Ring* const ring = Open(); return ring; }

inline void Note(Kind kind, UINT64 a=0, UINT64 b=0, UINT64 c=0, UINT64 d=0,
                 UINT64 e=0, UINT64 f=0, UINT64 g=0) noexcept
{
    Ring* const ring = ActiveRing();
    if (!ring) return;
    const LONG64 seq = InterlockedIncrement64(&ring->next);
    auto& row = ring->entries[(static_cast<UINT64>(seq)-1) % kCapacity];
    // A delayed writer must not overwrite an occupied slot after wraparound.
    const LONG64 prior = InterlockedCompareExchange64(&row.sequence, 0, 0);
    if (prior < 0 || prior >= seq ||
        InterlockedCompareExchange64(&row.sequence, -seq, prior) != prior) return;
    row.tick = GetTickCount64();
    row.tid = GetCurrentThreadId();
    row.kind = kind;
    row.args[0]=a; row.args[1]=b; row.args[2]=c; row.args[3]=d;
    row.args[4]=e; row.args[5]=f; row.args[6]=g;
    InterlockedExchange64(&row.sequence, seq);
}

} // namespace pc_compat::sync_diag
