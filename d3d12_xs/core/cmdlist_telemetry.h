#pragma once

#include "../../common/srw_lock.h"

#include <windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>

struct ID3D12PipelineState;

namespace pc_compat::translated_shader_cache { struct TranslatedGraphicsPlan; }

namespace pc_compat::d3d12_internal {
struct ActivePassSharedState;
struct ScarlettCommandList;
enum class TranslatedGraphicsOperation : uint8_t;

namespace cmdlist_telemetry {

namespace shutdown_detail {

constexpr bool IsProcessTerminationDetach(DWORD reason, const void* reserved) noexcept
{
    return reason == DLL_PROCESS_DETACH && reserved != nullptr;
}

template<class Action>
void RunAutomaticTelemetryShutdownIfLive(const std::atomic_bool& processTerminating, Action action) noexcept
{
    if (processTerminating.load(std::memory_order_acquire)) return;
    action();
}

// In-place construction avoids making the collector an extra allocation.
// The byte storage has no automatic T destructor to run when the OS has
// stopped peer threads, any of which may have been changing T.
template<class T>
class ProcessTerminationStorage final {
public:
    template<class Factory>
    ProcessTerminationStorage(const std::atomic_bool& processTerminating, Factory factory) noexcept
        : processTerminating_(processTerminating),
          value_(::new (static_cast<void*>(storage_)) T(factory()))
    {
    }

    ProcessTerminationStorage(const ProcessTerminationStorage&) = delete;
    ProcessTerminationStorage& operator=(const ProcessTerminationStorage&) = delete;

    ~ProcessTerminationStorage() noexcept
    {
        if (processTerminating_.load(std::memory_order_acquire)) return;
        value_->~T();
    }

    T& Get() noexcept { return *value_; }
    const T& Get() const noexcept { return *value_; }

private:
    alignas(T) std::byte storage_[sizeof(T)];
    const std::atomic_bool& processTerminating_;
    T* const value_;
};

} // namespace shutdown_detail

// Called only from the real DLL's process-termination notification, before
// its CRT on-exit callbacks and static destructors.
void NoteProcessTermination() noexcept;

struct UmaCopySyncTelemetry {
    std::atomic<UINT64> bufCpuSrc{0ull};
    std::atomic<UINT64> bufGpuSrc{0ull};
    std::atomic<UINT64> bufDstMirror{0ull};
    std::atomic<UINT64> texCpuSrc{0ull};
    std::atomic<UINT64> texGpuSrc{0ull};
    std::atomic<UINT64> texSubSrc{0ull};
    std::atomic<UINT64> cpuBytes{0ull};
    std::atomic<UINT64> gpuUploadSlabs{0ull};
    std::atomic<UINT64> stdUploadSlabs{0ull};
    std::atomic<UINT64> barCopyBytes{0ull};
    std::atomic<UINT64> systemCopyBytes{0ull};
    std::atomic<UINT64> bufRejProxy{0ull};
    std::atomic<UINT64> bufRejGpuWr{0ull};
    std::atomic<UINT64> bufRejDesc{0ull};
    std::atomic<UINT64> bufRejCpuBnd{0ull};
    std::atomic<UINT64> bufRejCpuAcc{0ull};
    std::atomic<UINT64> bufRejStage{0ull};
    std::atomic<UINT64> texPlacedRejProxy{0ull};
    std::atomic<UINT64> texPlacedRejGpuWr{0ull};
    std::atomic<UINT64> texPlacedRejDesc{0ull};
    std::atomic<UINT64> texPlacedRejCpuBnd{0ull};
    std::atomic<UINT64> texPlacedRejCpuAcc{0ull};
    std::atomic<UINT64> texPlacedRejStage{0ull};
};

extern UmaCopySyncTelemetry g_umaCopySyncTelemetry;

struct OpenListOptTelemetry {
    std::atomic<UINT64> keptOpen{0ull};
    std::atomic<UINT64> resetSkips{0ull};
    std::atomic<UINT64> closedByMismatch{0ull};
    std::atomic<UINT64> closedByExec{0ull};
    std::atomic<UINT64> closedByDestroy{0ull};
};

extern OpenListOptTelemetry g_openListOptTelemetry;

// Fast cached environment-flag queries and debug-trace gating for command lists.
bool IsPhaseProfileEnabledFast() noexcept;
bool IsTraceListIdentityEnabledFast() noexcept;
bool ShouldEmitHotDebugTrace() noexcept;
void RecordQuadSampleMaskDraw(const ScarlettCommandList& list,
    const translated_shader_cache::TranslatedGraphicsPlan& plan,
    ID3D12PipelineState* pipeline, TranslatedGraphicsOperation operation, bool indirect,
    void* caller) noexcept;

void IncRecordingFailures(UINT slot, HRESULT hr) noexcept;
void IncClearRtvs() noexcept;
void IncClearDsvs() noexcept;
void IncBarriers() noexcept;
void IncCopyMem() noexcept;
void NoteSubmittedImportedCopies(UINT64 count, UINT64 bytes) noexcept;
void IncFrameMarkers() noexcept;
void IncDeferredFrameValue(std::uint8_t reason) noexcept;
void IncCompletions() noexcept;
void IncTimestamps() noexcept;
void OnClose(const ActivePassSharedState* shared, bool failed) noexcept;
void Flush(bool isExit) noexcept;

} // namespace cmdlist_telemetry

namespace cmdlist_support {

inline UINT64 QueryPerfNow() noexcept
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart > 0 ? static_cast<UINT64>(now.QuadPart) : 0ull;
}

using pc_compat::SrwExclusiveGuard;
using pc_compat::SrwSharedGuard;

} // namespace cmdlist_support
} // namespace pc_compat::d3d12_internal
