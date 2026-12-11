#pragma once

// Opt-in, bounded, process-local diagnostic ring. No debugger, trace mutex,
// per-event file I/O, or changes to command ordering. Readers accept only
// records whose committed sequence matches the expected ring position.
#include <Windows.h>
#include <atomic>
#include <cstdint>
#include <cwchar>
#include <mutex>
#include "scarlett_capture_frames.h"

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
    UmaUploadRecorder = 64, UmaUploadBacking = 65,
    UmaUploadCopyBegin = 66, UmaUploadClose = 67,
    CaptureListSubmit = 68, IndirectMeshProbe = 69, IndirectMeshSample = 70,
    CapturePixelBinding = 71, CaptureHiZBinding = 72,
    RecordValue64 = 73, CommandListFailure = 74, CaptureCullWriteScope = 75,
    IndirectMeshStatistics = 76, IndirectMeshRasterStatistics = 77,
    IndirectMeshUserData = 78, IndirectMeshTitleDescriptor = 79,
    CaptureTitleScissorSet = 80,
    ReadbackStaleDrop = 81, UnscannedUavWriter = 82,
    CaptureGeometryReadBinding = 83, CaptureGeometryCoverage = 84,
    CaptureSkinningWriteScope = 85,
    IndirectComputeProbe = 86, IndirectComputeSample = 87,
    ValuePublicationPending = 88,
    // Deferred frame-value write: args are (reason, queue, address,
    // publication fence, publication value, is64Bit, 1). Joinable with
    // event 88 by (publication fence, publication value).
    DeferredValueWrite = 89,
    // Resolved compute texture view: list, recording, shader prefix, native,
    // registration token, mip/slice, W slice/write/plane.
    ProbeComputeBinding = 90,
    // Graphics table evidence: list, recording, op/root/slot, native, title
    // VA, view window, format/dimension/flags. Coverage explicitly marks gaps.
    ProbeGraphicsTexture = 91, ProbeGraphicsBuffer = 92, ProbeGraphicsCoverage = 93,
    // Early-UI ring, independent of the rolling 3D ring.
    UiDraw = 94, UiTarget = 95, UiScissor = 96, UiViewport = 97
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
template<UINT64 Capacity>
struct DiagnosticBuffer {
    volatile LONG64 next;
    UINT64 capacity;
    UINT64 version;
    UINT64 pid;
    Entry entries[Capacity];
};

using Ring = DiagnosticBuffer<kCapacity>;
// Leave room for several scene ordinals of producer and consumer work between
// arming each archive and recording its matching Present and retirement.
constexpr UINT64 kCaptureCapacity = 8u * kCapacity;
using CaptureBuffer = DiagnosticBuffer<kCaptureCapacity>;

template<UINT64 Capacity>
inline DiagnosticBuffer<Capacity>* OpenBuffer(const wchar_t* path, UINT64 version) noexcept
{
    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER bytes{};
    bytes.QuadPart = sizeof(DiagnosticBuffer<Capacity>);
    if (!SetFilePointerEx(file, bytes, nullptr, FILE_BEGIN) || !SetEndOfFile(file)) {
        CloseHandle(file);
        return nullptr;
    }
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    CloseHandle(file);
    if (!mapping) return nullptr;
    auto* ring = static_cast<DiagnosticBuffer<Capacity>*>(
        MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(DiagnosticBuffer<Capacity>)));
    CloseHandle(mapping);
    if (ring) {
        ring->capacity = Capacity;
        ring->version = version;
        ring->pid = GetCurrentProcessId();
    }
    // Process-lifetime mapping: no destructor racing asynchronous callbacks.
    return ring;
}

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
    return OpenBuffer<kCapacity>(path, 2u);
}

inline UINT64 Ptr(const void* p) noexcept { return reinterpret_cast<UINT64>(p); }
inline Ring* ActiveRing() noexcept { static Ring* const ring = Open(); return ring; }
inline bool IsActive() noexcept { return ActiveRing() != nullptr; }

inline bool UiTraceRequested() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_CAPTURE_UI_TRACE", value, 2u) == 1u &&
            value[0] == L'1';
    }();
    return enabled;
}

inline bool IsUiTraceFrame(UINT scene, UINT64 present) noexcept
{
    // A sampled early UI interval is preserved separately; later 3D traffic
    // cannot evict the terms/setup draws. No GPU work or file I/O per draw.
    return UiTraceRequested() && scene == 1u && present && (present & 31ull) == 1ull;
}

inline Ring* UiRing() noexcept
{
    static Ring* const ring = []() noexcept -> Ring* {
        if (!UiTraceRequested()) return nullptr;
        wchar_t path[32768]{};
        const DWORD n = GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", path, 32768);
        if (!n || n >= 32750) return nullptr;
        constexpr wchar_t suffix[] = L".ui.bin";
        for (size_t i = 0; i < sizeof(suffix) / sizeof(wchar_t); ++i) path[n + i] = suffix[i];
        return OpenBuffer<kCapacity>(path, 2u);
    }();
    return ring;
}

inline bool GeometryBindingsRequested() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_CAPTURE_GEOMETRY_BINDINGS", value, 2u) == 1u && value[0] == L'1';
    }();
    return enabled;
}

struct GeometryCaptureBudget {
    std::atomic<UINT> reads{0u};
    std::atomic<UINT> draws{0u};
    std::atomic<UINT> writes{0u};
};

inline GeometryCaptureBudget& GeometryBudget(UINT selectedIndex) noexcept
{
    static std::array<GeometryCaptureBudget, capture_frames::kMaxTargets> budgets{};
    return budgets[selectedIndex];
}

inline bool WriteEntry(Entry& row, LONG64 seq, UINT64 tick, UINT32 tid, UINT32 kind,
                       const UINT64 (&args)[7]) noexcept
{
    // A delayed writer must not overwrite an occupied slot after wraparound.
    const LONG64 prior = InterlockedCompareExchange64(&row.sequence, 0, 0);
    if (prior < 0 || prior >= seq ||
        InterlockedCompareExchange64(&row.sequence, -seq, prior) != prior) return false;
    row.tick = tick;
    row.tid = tid;
    row.kind = kind;
    for (UINT i = 0; i < 7u; ++i) row.args[i] = args[i];
    InterlockedExchange64(&row.sequence, seq);
    return true;
}

inline void NoteUi(Kind kind, UINT64 a=0, UINT64 b=0, UINT64 c=0, UINT64 d=0,
                   UINT64 e=0, UINT64 f=0, UINT64 g=0) noexcept
{
    auto* ring = UiRing();
    if (!ring) return;
    const LONG64 seq = InterlockedIncrement64(&ring->next);
    auto& row = ring->entries[(static_cast<UINT64>(seq)-1) % kCapacity];
    const UINT64 args[]{a,b,c,d,e,f,g};
    WriteEntry(row, seq, GetTickCount64(), GetCurrentThreadId(), kind, args);
}

struct CaptureWindow {
    std::atomic<bool> started{false};
    std::atomic<CaptureBuffer*> active{nullptr};
    std::mutex lifecycleMutex;
    bool finished = false;
    LONG64 first = 0;
    LONG64 last = 0;
    UINT64 plane0Token = 0;
    UINT64 plane1Token = 0;
    std::atomic<LONG64> presentTail{0};
};

inline std::array<CaptureWindow, capture_frames::kMaxTargets>& CaptureWindows() noexcept
{
    static std::array<CaptureWindow, capture_frames::kMaxTargets> windows{};
    return windows;
}

inline CaptureWindow& CurrentCaptureWindow(UINT index) noexcept
{
    return CaptureWindows()[index];
}

inline bool CaptureWindowActive() noexcept
{
    for (const auto& window : CaptureWindows()) {
        if (window.active.load(std::memory_order_acquire) &&
            window.presentTail.load(std::memory_order_acquire) == 0) return true;
    }
    return false;
}

inline void PreserveEntry(CaptureBuffer& buffer, LONG64 seq, UINT64 tick, UINT32 tid, UINT32 kind,
                          const UINT64 (&args)[7]) noexcept
{
    auto& row = buffer.entries[(static_cast<UINT64>(seq) - 1u) % kCaptureCapacity];
    if (!WriteEntry(row, seq, tick, tid, kind, args)) return;
    LONG64 tail = InterlockedCompareExchange64(&buffer.next, 0, 0);
    while (tail < seq) {
        const LONG64 observed = InterlockedCompareExchange64(&buffer.next, seq, tail);
        if (observed == tail) break;
        tail = observed;
    }
}

// Keep one existing ring of pre-roll plus bounded new notes for each target frame.
// The archive preserves original sequence numbers and never wraps within its window.
inline HRESULT StartCaptureWindow(UINT index, const wchar_t* path, LONG64& first, LONG64& last) noexcept
{
    auto* ring = ActiveRing();
    if (!ring) return S_FALSE;
    if (index >= capture_frames::kMaxTargets) return E_INVALIDARG;
    auto& window = CurrentCaptureWindow(index);
    if (window.started.exchange(true, std::memory_order_acq_rel)) return S_FALSE;
    std::lock_guard guard(window.lifecycleMutex);
    if (window.finished) return S_FALSE;
    auto* out = OpenBuffer<kCaptureCapacity>(path, 3u);
    if (!out) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    const LONG64 tail = InterlockedCompareExchange64(&ring->next, 0, 0);
    first = tail >= static_cast<LONG64>(kCapacity) ? tail - static_cast<LONG64>(kCapacity) + 1 : 1;
    last = first + static_cast<LONG64>(kCaptureCapacity) - 1;
    window.first = first;
    window.last = last;
    window.active.store(out, std::memory_order_release);
    const LONG64 copyTail = InterlockedCompareExchange64(&ring->next, 0, 0);
    const LONG64 copyFirst = copyTail - first >= static_cast<LONG64>(kCapacity)
        ? copyTail - static_cast<LONG64>(kCapacity) + 1 : first;
    // Pin each source slot briefly while copying. This is only a one-time,
    // bounded pre-roll; afterwards writers copy their own note to the archive.
    for (LONG64 seq = copyFirst; seq <= copyTail && seq <= last; ++seq) {
        auto& row = ring->entries[(static_cast<UINT64>(seq) - 1u) % kCapacity];
        if (InterlockedCompareExchange64(&row.sequence, -seq, seq) != seq) continue;
        PreserveEntry(*out, seq, row.tick, row.tid, row.kind, row.args);
        InterlockedExchange64(&row.sequence, seq);
    }
    return S_OK;
}

inline bool FinishCaptureWindow(UINT index, UINT64 plane0Token, UINT64 plane1Token,
                                LONG64& archivedTail, LONG64& liveTail, LONG64& last) noexcept
{
    if (index >= capture_frames::kMaxTargets) return false;
    auto& window = CurrentCaptureWindow(index);
    std::lock_guard guard(window.lifecycleMutex);
    if (window.finished) return false;
    window.finished = true;
    auto* archive = window.active.load(std::memory_order_acquire);
    if (!archive) return false;
    liveTail = InterlockedCompareExchange64(&ActiveRing()->next, 0, 0);
    window.plane0Token = plane0Token;
    window.plane1Token = plane1Token;
    // No new recording or submission events after Present. Allow retirement
    // samples with its title token within the archive's remaining sequence range.
    window.presentTail.store(liveTail ? liveTail : 1, std::memory_order_release);
    archivedTail = InterlockedCompareExchange64(&archive->next, 0, 0);
    last = window.last;
    // Leave the mapping alive for in-flight writers and for the OS to persist.
    return true;
}

inline void Note(Kind kind, UINT64 a=0, UINT64 b=0, UINT64 c=0, UINT64 d=0,
                 UINT64 e=0, UINT64 f=0, UINT64 g=0) noexcept
{
    Ring* const ring = ActiveRing();
    if (!ring) return;
    const LONG64 seq = InterlockedIncrement64(&ring->next);
    auto& row = ring->entries[(static_cast<UINT64>(seq)-1) % kCapacity];
    const UINT64 tick = GetTickCount64();
    const UINT32 tid = GetCurrentThreadId();
    const UINT64 args[]{a, b, c, d, e, f, g};
    WriteEntry(row, seq, tick, tid, kind, args);
    for (const auto& window : CaptureWindows()) {
        auto* archive = window.active.load(std::memory_order_acquire);
        if (!archive) continue;
        if (seq >= window.first && seq <= window.last) {
            const LONG64 presentTail = window.presentTail.load(std::memory_order_acquire);
            if (!presentTail || seq <= presentTail ||
                ((kind == IndirectBudgetSample || kind == IndirectMeshSample || kind == IndirectComputeSample ||
                  kind == IndirectMeshStatistics || kind == IndirectMeshRasterStatistics) &&
                 c && (c == window.plane0Token || c == window.plane1Token))) {
                PreserveEntry(*archive, seq, tick, tid, kind, args);
            }
        }
    }
}

} // namespace pc_compat::sync_diag
