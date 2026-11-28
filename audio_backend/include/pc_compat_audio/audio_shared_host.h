#pragma once

#include "audio_mixer.h"
#include "audio_types.h"
#include "audio_sink.h"

#include <atomic>
#include <cstdint>
#include <shared_mutex>

namespace pc_compat::audio {

// Versioned pure C-ABI contract for sharing ONE process-wide AudioBackendHost /
// AudioMixBus / telemetry state across /MT-compiled DLLs (AcpHal.dll, xapu.dll, chad.dll).
// No C++ STL objects or cross-CRT heap ownership ever cross this boundary.

inline constexpr uint32_t kPcCompatAudioSharedHostAbiVersion = 1u;

enum PcCompatAudioOutputMode : uint32_t {
    PcCompatAudioOutputAuto    = 0u, // Standby MixBus; lazily activates WASAPI on first final-mix PCM push
    PcCompatAudioOutputWasapi  = 1u, // Eagerly activates WASAPI (with headless fallback)
    PcCompatAudioOutputOffline = 2u, // Strictly offline capture sink (never touches audio devices)
};

enum PcCompatAudioSubsystemId : uint32_t {
    PcCompatAudioSubsysAcpHal = 0u,
    PcCompatAudioSubsysXApu   = 1u,
    PcCompatAudioSubsysChad   = 2u,
    PcCompatAudioSubsysDirect = 3u,
    PcCompatAudioSubsysCount  = 4u,
};

struct PcCompatAudioTelemetrySnapshot {
    uint32_t abiSize;
    uint32_t outputMode;          // PcCompatAudioOutputMode
    uint32_t sinkState;           // SinkState
    uint32_t wasapiActivated;     // 1 if WASAPI sink was started (live or headless fallback)
    uint64_t sinkRenderedFrames;

    uint64_t acphalFramesDecoded;
    uint64_t acphalNonZeroFrames;
    uint32_t acphalActiveVoices;
    uint32_t reserved0;

    uint64_t xapuFramesDecoded;
    uint64_t xapuNonZeroFrames;
    uint32_t xapuActiveVoices;
    uint32_t reserved1;

    uint64_t chadFramesProcessed;
    uint64_t chadNonZeroFrames;
    uint32_t chadActiveStreams;
    uint32_t reserved2;

    uint64_t directPcmFramesPushed;
    uint32_t activeMixStreams;
    uint32_t sharedProviderOwner; // 1 = AcpHal process provider, 0 = local fallback
};

struct PcCompatAudioSharedHostV1 {
    uint32_t abiSize;
    uint32_t abiVersion;

    uint32_t (__stdcall* GetOutputMode)();
    uint32_t (__stdcall* GetSinkState)();
    int32_t  (__stdcall* EnsureOutputStarted)();

    uint32_t (__stdcall* CreatePcmStream)(
        uint32_t sourceSampleRate,
        uint32_t channels,
        uint32_t busId,
        uint32_t ringCapacityFrames,
        float    gain);

    uint32_t (__stdcall* PushPcmStreamFloat)(
        uint32_t     streamHandle,
        const float* interleavedSamples,
        uint32_t     frameCount);

    uint32_t (__stdcall* PushPcmStreamInt16)(
        uint32_t       streamHandle,
        const int16_t* interleavedSamples,
        uint32_t       frameCount);

    int32_t (__stdcall* ClearPcmStream)(uint32_t streamHandle);
    int32_t (__stdcall* DestroyPcmStream)(uint32_t streamHandle);

    void (__stdcall* ReportSubsystemActivity)(
        uint32_t subsystemId,
        uint64_t framesDelta,
        uint64_t nonZeroFramesDelta,
        uint32_t activeCount);

    int32_t (__stdcall* GetTelemetrySnapshot)(PcCompatAudioTelemetrySnapshot* outSnapshot);
    void*   (__stdcall* GetHostIdentity)();
};

using PFN_PcCompatAudioGetSharedHost = const PcCompatAudioSharedHostV1* (__stdcall*)(uint32_t requestedAbiVersion);

// Parses PC_COMPAT_AUDIO_OUTPUT=wasapi|offline|auto with backwards-compatible fallbacks:
//   - PC_COMPAT_AUDIO_HEADLESS=1 -> Offline
//   - PC_COMPAT_ACPHAL_OWN_WASAPI=1 -> Wasapi
//   - default -> Auto
PcCompatAudioOutputMode ParseAudioOutputModeFromEnv() noexcept;

// Opt-in diagnostic switch (PC_COMPAT_AUDIO_TAP_OFFLOAD=1) to tap co-processor
// offload outputs (XAPU Opus / CHAD XDSP / Scarlett XMA2) into the shared MixBus.
// Defaults to false so offload streams are NOT double-played alongside the game's mixer.
bool OffloadTapToMixBusEnabledFromEnv() noexcept;

class AudioBackendHost;

// Single-module provider implementing PcCompatAudioSharedHostV1 on top of one AudioBackendHost.
// AcpHal.dll exports ProcessSharedAudioHost::Primary() via PcCompatAudioGetSharedHost.
// Other DLLs call ResolveProcessSharedAudioHost() to bind to AcpHal.dll's live instance
// (or safely fall back to a local instance if AcpHal.dll is not loaded in standalone tests).
class ProcessSharedAudioHost {
public:
    static ProcessSharedAudioHost& LocalInstance() noexcept;

    explicit ProcessSharedAudioHost(bool isPrimaryProvider = false);
    ~ProcessSharedAudioHost();

    ProcessSharedAudioHost(const ProcessSharedAudioHost&) = delete;
    ProcessSharedAudioHost& operator=(const ProcessSharedAudioHost&) = delete;

    // Ensures the underlying AudioBackendHost is initialized according to mode.
    AudioStatus EnsureInitialized(PcCompatAudioOutputMode mode);
    AudioStatus EnsureInitializedFromEnv();

    // Reconfigures output mode (used when a new AcpHal session starts after previous disconnect).
    void ResetForSession(PcCompatAudioOutputMode mode);
    void Shutdown();

    // Activates WASAPI on demand if currently in Auto standby (no-op in Offline or already Wasapi).
    AudioStatus ActivateWasapiIfAuto();

    AudioBackendHost& Host();
    bool              IsInitialized() const noexcept;
    PcCompatAudioOutputMode GetOutputMode() const noexcept;
    SinkState         GetSinkState() const noexcept;
    std::string       GetSinkDiagnostic() const;

    PcmStreamHandle CreatePcmStream(
        uint32_t sourceSampleRate,
        uint32_t channels,
        MixBusId bus,
        uint32_t ringCapacityFrames,
        float    gain);
    uint32_t PushPcmStreamFloat(PcmStreamHandle handle, const float* interleavedSamples, uint32_t frameCount);
    uint32_t PushPcmStreamInt16(PcmStreamHandle handle, const int16_t* interleavedSamples, uint32_t frameCount);
    bool     ClearPcmStream(PcmStreamHandle handle);
    bool     DestroyPcmStream(PcmStreamHandle handle);

    void ReportSubsystemActivity(
        PcCompatAudioSubsystemId subsystem,
        uint64_t                 framesDelta,
        uint64_t                 nonZeroFramesDelta,
        uint32_t                 activeCount) noexcept;

    void GetTelemetrySnapshot(PcCompatAudioTelemetrySnapshot& outSnapshot) const noexcept;
    void ResetTelemetry() noexcept;

    const PcCompatAudioSharedHostV1* GetAbiTable() const noexcept;

private:
    void EnsureHostAllocatedLocked();

    bool                              isPrimaryProvider_ = false;
    mutable std::shared_mutex         mutex_;
    AudioBackendHost*                 host_              = nullptr;
    PcCompatAudioOutputMode           outputMode_        = PcCompatAudioOutputAuto;
    bool                              wasapiActivated_   = false;
    uint32_t                          activeMixStreams_  = 0u;
    std::atomic<bool>                 initialized_{false};
    std::atomic<bool>                 needAutoUpgrade_{false};

    std::atomic<uint64_t>             acphalFrames_{0u};
    std::atomic<uint64_t>             acphalNonZero_{0u};
    std::atomic<uint32_t>             acphalActive_{0u};

    std::atomic<uint64_t>             xapuFrames_{0u};
    std::atomic<uint64_t>             xapuNonZero_{0u};
    std::atomic<uint32_t>             xapuActive_{0u};

    std::atomic<uint64_t>             chadFrames_{0u};
    std::atomic<uint64_t>             chadNonZero_{0u};
    std::atomic<uint32_t>             chadActive_{0u};

    std::atomic<uint64_t>             directPcmFrames_{0u};
};

// Discovers the process-wide shared host exported by AcpHal.dll via
// GetModuleHandleW(L"AcpHal.dll") + GetProcAddress("PcCompatAudioGetSharedHost").
// Falls back safely to ProcessSharedAudioHost::LocalInstance() if AcpHal.dll is not loaded.
const PcCompatAudioSharedHostV1* ResolveProcessSharedAudioHost() noexcept;

} // namespace pc_compat::audio

