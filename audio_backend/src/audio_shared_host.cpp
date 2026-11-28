#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pc_compat_audio/audio_backend.h"
#include "pc_compat_audio/audio_shared_host.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwctype>
#include <mutex>

namespace pc_compat::audio {

namespace {

bool EqualsIgnoreCaseAscii(const wchar_t* a, const wchar_t* b) noexcept {
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        if (std::towlower(*a) != std::towlower(*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == L'\0' && *b == L'\0';
}

std::atomic<ProcessSharedAudioHost*> gBoundAbiHost{nullptr};

ProcessSharedAudioHost* ActiveAbiHost() noexcept {
    ProcessSharedAudioHost* h = gBoundAbiHost.load(std::memory_order_acquire);
    return h ? h : &ProcessSharedAudioHost::LocalInstance();
}

uint32_t __stdcall AbiGetOutputMode() {
    return static_cast<uint32_t>(ActiveAbiHost()->GetOutputMode());
}

uint32_t __stdcall AbiGetSinkState() {
    return static_cast<uint32_t>(ActiveAbiHost()->GetSinkState());
}

int32_t __stdcall AbiEnsureOutputStarted() {
    auto* self = ActiveAbiHost();
    if (!self->IsInitialized()) {
        const AudioStatus st = self->EnsureInitializedFromEnv();
        if (!Succeeded(st)) {
            return static_cast<int32_t>(st);
        }
    }
    return static_cast<int32_t>(self->ActivateWasapiIfAuto());
}

uint32_t __stdcall AbiCreatePcmStream(
    uint32_t sourceSampleRate,
    uint32_t channels,
    uint32_t busId,
    uint32_t ringCapacityFrames,
    float    gain)
{
    const MixBusId bus = (busId < static_cast<uint32_t>(MixBusId::Count))
        ? static_cast<MixBusId>(busId)
        : MixBusId::Sfx;
    return ActiveAbiHost()->CreatePcmStream(sourceSampleRate, channels, bus, ringCapacityFrames, gain);
}

uint32_t __stdcall AbiPushPcmStreamFloat(
    uint32_t     streamHandle,
    const float* interleavedSamples,
    uint32_t     frameCount)
{
    return ActiveAbiHost()->PushPcmStreamFloat(streamHandle, interleavedSamples, frameCount);
}

uint32_t __stdcall AbiPushPcmStreamInt16(
    uint32_t       streamHandle,
    const int16_t* interleavedSamples,
    uint32_t       frameCount)
{
    return ActiveAbiHost()->PushPcmStreamInt16(streamHandle, interleavedSamples, frameCount);
}

int32_t __stdcall AbiClearPcmStream(uint32_t streamHandle) {
    return ActiveAbiHost()->ClearPcmStream(streamHandle) ? 1 : 0;
}

int32_t __stdcall AbiDestroyPcmStream(uint32_t streamHandle) {
    return ActiveAbiHost()->DestroyPcmStream(streamHandle) ? 1 : 0;
}

void __stdcall AbiReportSubsystemActivity(
    uint32_t subsystemId,
    uint64_t framesDelta,
    uint64_t nonZeroFramesDelta,
    uint32_t activeCount)
{
    if (subsystemId < static_cast<uint32_t>(PcCompatAudioSubsysCount)) {
        ActiveAbiHost()->ReportSubsystemActivity(
            static_cast<PcCompatAudioSubsystemId>(subsystemId),
            framesDelta,
            nonZeroFramesDelta,
            activeCount);
    }
}

int32_t __stdcall AbiGetTelemetrySnapshot(PcCompatAudioTelemetrySnapshot* outSnapshot) {
    if (!outSnapshot) {
        return static_cast<int32_t>(AudioStatus::InvalidArg);
    }
    ActiveAbiHost()->GetTelemetrySnapshot(*outSnapshot);
    return static_cast<int32_t>(AudioStatus::Ok);
}

void* __stdcall AbiGetHostIdentity() {
    return static_cast<void*>(ActiveAbiHost());
}

const PcCompatAudioSharedHostV1 kSharedHostV1Table = {
    sizeof(PcCompatAudioSharedHostV1),
    kPcCompatAudioSharedHostAbiVersion,
    &AbiGetOutputMode,
    &AbiGetSinkState,
    &AbiEnsureOutputStarted,
    &AbiCreatePcmStream,
    &AbiPushPcmStreamFloat,
    &AbiPushPcmStreamInt16,
    &AbiClearPcmStream,
    &AbiDestroyPcmStream,
    &AbiReportSubsystemActivity,
    &AbiGetTelemetrySnapshot,
    &AbiGetHostIdentity,
};

} // namespace

PcCompatAudioOutputMode ParseAudioOutputModeFromEnv() noexcept {
    const DWORD savedLastError = GetLastError();
    wchar_t value[32]{};
    const DWORD outLen = GetEnvironmentVariableW(L"PC_COMPAT_AUDIO_OUTPUT", value, ARRAYSIZE(value));
    if (outLen > 0u && outLen < ARRAYSIZE(value)) {
        SetLastError(savedLastError);
        if (EqualsIgnoreCaseAscii(value, L"wasapi") || EqualsIgnoreCaseAscii(value, L"1")) {
            return PcCompatAudioOutputWasapi;
        }
        if (EqualsIgnoreCaseAscii(value, L"offline") || EqualsIgnoreCaseAscii(value, L"0") ||
            EqualsIgnoreCaseAscii(value, L"headless")) {
            return PcCompatAudioOutputOffline;
        }
        if (EqualsIgnoreCaseAscii(value, L"auto")) {
            return PcCompatAudioOutputAuto;
        }
    }

    wchar_t headless[8]{};
    const DWORD hLen = GetEnvironmentVariableW(L"PC_COMPAT_AUDIO_HEADLESS", headless, ARRAYSIZE(headless));
    if (hLen == 1u && headless[0] == L'1') {
        SetLastError(savedLastError);
        return PcCompatAudioOutputOffline;
    }

    wchar_t ownWasapi[8]{};
    const DWORD wLen = GetEnvironmentVariableW(L"PC_COMPAT_ACPHAL_OWN_WASAPI", ownWasapi, ARRAYSIZE(ownWasapi));
    SetLastError(savedLastError);
    if (wLen == 1u && ownWasapi[0] == L'1') {
        return PcCompatAudioOutputWasapi;
    }

    return PcCompatAudioOutputAuto;
}

bool OffloadTapToMixBusEnabledFromEnv() noexcept {
    const DWORD savedLastError = GetLastError();
    wchar_t value[8]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_AUDIO_TAP_OFFLOAD", value, ARRAYSIZE(value));
    SetLastError(savedLastError);
    return len == 1u && value[0] == L'1';
}

ProcessSharedAudioHost& ProcessSharedAudioHost::LocalInstance() noexcept {
    static ProcessSharedAudioHost instance(false);
    return instance;
}

ProcessSharedAudioHost::ProcessSharedAudioHost(bool isPrimaryProvider)
    : isPrimaryProvider_(isPrimaryProvider) {}

ProcessSharedAudioHost::~ProcessSharedAudioHost() {
    ProcessSharedAudioHost* expected = this;
    gBoundAbiHost.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    Shutdown();
    std::unique_lock<std::shared_mutex> lock(mutex_);
    delete host_;
    host_ = nullptr;
}

void ProcessSharedAudioHost::EnsureHostAllocatedLocked() {
    if (!host_) {
        host_ = new AudioBackendHost();
    }
}

AudioStatus ProcessSharedAudioHost::EnsureInitialized(PcCompatAudioOutputMode mode) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    EnsureHostAllocatedLocked();
    if (host_->IsInitialized()) {
        if (mode == PcCompatAudioOutputWasapi && !wasapiActivated_) {
            const AudioStatus upSt = host_->UpgradeOfflineToWasapi(true);
            if (Succeeded(upSt)) {
                wasapiActivated_ = true;
                outputMode_ = PcCompatAudioOutputWasapi;
                needAutoUpgrade_.store(false, std::memory_order_release);
            }
            return upSt;
        }
        initialized_.store(true, std::memory_order_release);
        needAutoUpgrade_.store(outputMode_ == PcCompatAudioOutputAuto && !wasapiActivated_, std::memory_order_release);
        return AudioStatus::Ok;
    }

    outputMode_ = mode;
    AudioBackendHostConfig cfg{};
    cfg.outputSampleRate = kDefaultSampleRate;
    cfg.allowHeadlessFallback = true;
    cfg.tapAcpShapeToMixBus = (mode == PcCompatAudioOutputWasapi);
    cfg.tapXApuToMixBus = false;
    cfg.tapChadXdspToMixBus = false;

    if (mode == PcCompatAudioOutputWasapi) {
        const AudioStatus st = host_->InitializeWithWasapi(cfg);
        wasapiActivated_ = Succeeded(st);
        initialized_.store(Succeeded(st), std::memory_order_release);
        needAutoUpgrade_.store(false, std::memory_order_release);
        return st;
    }

    wasapiActivated_ = false;
    const AudioStatus st = host_->InitializeOffline(cfg);
    initialized_.store(Succeeded(st), std::memory_order_release);
    needAutoUpgrade_.store(Succeeded(st) && mode == PcCompatAudioOutputAuto, std::memory_order_release);
    return st;
}

AudioStatus ProcessSharedAudioHost::EnsureInitializedFromEnv() {
    return EnsureInitialized(ParseAudioOutputModeFromEnv());
}

void ProcessSharedAudioHost::ResetForSession(PcCompatAudioOutputMode mode) {
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        if (host_ && host_->IsInitialized()) {
            host_->Shutdown();
        }
        wasapiActivated_ = false;
        activeMixStreams_ = 0u;
        initialized_.store(false, std::memory_order_release);
        needAutoUpgrade_.store(false, std::memory_order_release);
    }
    (void)EnsureInitialized(mode);
}

void ProcessSharedAudioHost::Shutdown() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (host_ && host_->IsInitialized()) {
        host_->Shutdown();
    }
    wasapiActivated_ = false;
    activeMixStreams_ = 0u;
    initialized_.store(false, std::memory_order_release);
    needAutoUpgrade_.store(false, std::memory_order_release);
}

AudioStatus ProcessSharedAudioHost::ActivateWasapiIfAuto() {
    if (!needAutoUpgrade_.load(std::memory_order_acquire) && initialized_.load(std::memory_order_acquire)) {
        return AudioStatus::Ok;
    }
    std::unique_lock<std::shared_mutex> lock(mutex_);
    EnsureHostAllocatedLocked();
    if (!host_->IsInitialized()) {
        outputMode_ = ParseAudioOutputModeFromEnv();
        AudioBackendHostConfig cfg{};
        cfg.outputSampleRate = kDefaultSampleRate;
        cfg.allowHeadlessFallback = true;
        cfg.tapAcpShapeToMixBus = (outputMode_ != PcCompatAudioOutputOffline);
        if (outputMode_ == PcCompatAudioOutputOffline) {
            wasapiActivated_ = false;
            const AudioStatus st = host_->InitializeOffline(cfg);
            initialized_.store(Succeeded(st), std::memory_order_release);
            needAutoUpgrade_.store(false, std::memory_order_release);
            return st;
        }
        const AudioStatus st = host_->InitializeWithWasapi(cfg);
        wasapiActivated_ = Succeeded(st);
        initialized_.store(Succeeded(st), std::memory_order_release);
        needAutoUpgrade_.store(false, std::memory_order_release);
        return st;
    }
    if (outputMode_ == PcCompatAudioOutputOffline || wasapiActivated_) {
        needAutoUpgrade_.store(false, std::memory_order_release);
        return AudioStatus::Ok;
    }
    const AudioStatus st = host_->UpgradeOfflineToWasapi(true);
    if (Succeeded(st)) {
        wasapiActivated_ = true;
        needAutoUpgrade_.store(false, std::memory_order_release);
    }
    return st;
}

AudioBackendHost& ProcessSharedAudioHost::Host() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    EnsureHostAllocatedLocked();
    return *host_;
}

bool ProcessSharedAudioHost::IsInitialized() const noexcept {
    return initialized_.load(std::memory_order_acquire);
}

PcCompatAudioOutputMode ProcessSharedAudioHost::GetOutputMode() const noexcept {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return outputMode_;
}

SinkState ProcessSharedAudioHost::GetSinkState() const noexcept {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (!host_ || !host_->IsInitialized() || !host_->ActiveSink()) {
        return SinkState::Stopped;
    }
    return host_->ActiveSink()->GetState();
}

std::string ProcessSharedAudioHost::GetSinkDiagnostic() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (!host_ || !host_->IsInitialized()) {
        return "uninitialized";
    }
    if (const auto* w = host_->WasapiSink()) {
        return w->GetDiagnosticMessage();
    }
    if (outputMode_ == PcCompatAudioOutputAuto) {
        return "auto standby (no silent idle WASAPI stream)";
    }
    return "offline capture sink";
}

PcmStreamHandle ProcessSharedAudioHost::CreatePcmStream(
    uint32_t sourceSampleRate,
    uint32_t channels,
    MixBusId bus,
    uint32_t ringCapacityFrames,
    float    gain)
{
    if (!IsInitialized()) {
        if (!Succeeded(EnsureInitializedFromEnv())) {
            return kInvalidPcmStreamHandle;
        }
    }
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!host_ || !host_->IsInitialized()) {
        return kInvalidPcmStreamHandle;
    }
    const uint32_t safeCap = (ringCapacityFrames > 0u) ? ringCapacityFrames : 48000u;
    const PcmStreamHandle handle = host_->CreateDirectPcmStream(sourceSampleRate, channels, bus, safeCap, gain);
    if (handle != kInvalidPcmStreamHandle) {
        ++activeMixStreams_;
    }
    return handle;
}

uint32_t ProcessSharedAudioHost::PushPcmStreamFloat(
    PcmStreamHandle handle,
    const float*    interleavedSamples,
    uint32_t        frameCount)
{
    if (handle == kInvalidPcmStreamHandle || !interleavedSamples || frameCount == 0u) {
        return 0u;
    }
    if (needAutoUpgrade_.load(std::memory_order_acquire)) {
        (void)ActivateWasapiIfAuto();
    }
    uint32_t pushed = 0u;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        if (host_ && host_->IsInitialized()) {
            pushed = host_->MixBus().PushPcmStreamFloat(handle, interleavedSamples, frameCount);
        }
    }
    if (pushed > 0u) {
        directPcmFrames_.fetch_add(pushed, std::memory_order_relaxed);
    }
    return pushed;
}

uint32_t ProcessSharedAudioHost::PushPcmStreamInt16(
    PcmStreamHandle handle,
    const int16_t*  interleavedSamples,
    uint32_t        frameCount)
{
    if (handle == kInvalidPcmStreamHandle || !interleavedSamples || frameCount == 0u) {
        return 0u;
    }
    if (needAutoUpgrade_.load(std::memory_order_acquire)) {
        (void)ActivateWasapiIfAuto();
    }
    uint32_t pushed = 0u;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        if (host_ && host_->IsInitialized()) {
            pushed = host_->MixBus().PushPcmStreamInt16(handle, interleavedSamples, frameCount);
        }
    }
    if (pushed > 0u) {
        directPcmFrames_.fetch_add(pushed, std::memory_order_relaxed);
    }
    return pushed;
}

bool ProcessSharedAudioHost::ClearPcmStream(PcmStreamHandle handle) {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (!host_ || !host_->IsInitialized()) {
        return false;
    }
    return host_->MixBus().ClearPcmStream(handle);
}

bool ProcessSharedAudioHost::DestroyPcmStream(PcmStreamHandle handle) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!host_ || !host_->IsInitialized()) {
        return false;
    }
    const bool ok = host_->MixBus().DestroyPcmStream(handle);
    if (ok && activeMixStreams_ > 0u) {
        --activeMixStreams_;
    }
    return ok;
}

void ProcessSharedAudioHost::ReportSubsystemActivity(
    PcCompatAudioSubsystemId subsystem,
    uint64_t                 framesDelta,
    uint64_t                 nonZeroFramesDelta,
    uint32_t                 activeCount) noexcept
{
    switch (subsystem) {
        case PcCompatAudioSubsysAcpHal:
            if (framesDelta) acphalFrames_.fetch_add(framesDelta, std::memory_order_relaxed);
            if (nonZeroFramesDelta) acphalNonZero_.fetch_add(nonZeroFramesDelta, std::memory_order_relaxed);
            acphalActive_.store(activeCount, std::memory_order_relaxed);
            break;
        case PcCompatAudioSubsysXApu:
            if (framesDelta) xapuFrames_.fetch_add(framesDelta, std::memory_order_relaxed);
            if (nonZeroFramesDelta) xapuNonZero_.fetch_add(nonZeroFramesDelta, std::memory_order_relaxed);
            xapuActive_.store(activeCount, std::memory_order_relaxed);
            break;
        case PcCompatAudioSubsysChad:
            if (framesDelta) chadFrames_.fetch_add(framesDelta, std::memory_order_relaxed);
            if (nonZeroFramesDelta) chadNonZero_.fetch_add(nonZeroFramesDelta, std::memory_order_relaxed);
            chadActive_.store(activeCount, std::memory_order_relaxed);
            break;
        case PcCompatAudioSubsysDirect:
            if (framesDelta) directPcmFrames_.fetch_add(framesDelta, std::memory_order_relaxed);
            break;
        default:
            break;
    }
}

void ProcessSharedAudioHost::GetTelemetrySnapshot(PcCompatAudioTelemetrySnapshot& outSnapshot) const noexcept {
    std::memset(&outSnapshot, 0, sizeof(outSnapshot));
    outSnapshot.abiSize = sizeof(PcCompatAudioTelemetrySnapshot);
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        outSnapshot.outputMode = static_cast<uint32_t>(outputMode_);
        outSnapshot.wasapiActivated = wasapiActivated_ ? 1u : 0u;
        outSnapshot.activeMixStreams = activeMixStreams_;
        if (host_ && host_->IsInitialized() && host_->ActiveSink()) {
            outSnapshot.sinkState = static_cast<uint32_t>(host_->ActiveSink()->GetState());
            outSnapshot.sinkRenderedFrames = host_->ActiveSink()->GetRenderedFrames();
        }
    }
    outSnapshot.acphalFramesDecoded = acphalFrames_.load(std::memory_order_relaxed);
    outSnapshot.acphalNonZeroFrames = acphalNonZero_.load(std::memory_order_relaxed);
    outSnapshot.acphalActiveVoices  = acphalActive_.load(std::memory_order_relaxed);

    outSnapshot.xapuFramesDecoded   = xapuFrames_.load(std::memory_order_relaxed);
    outSnapshot.xapuNonZeroFrames   = xapuNonZero_.load(std::memory_order_relaxed);
    outSnapshot.xapuActiveVoices    = xapuActive_.load(std::memory_order_relaxed);

    outSnapshot.chadFramesProcessed = chadFrames_.load(std::memory_order_relaxed);
    outSnapshot.chadNonZeroFrames   = chadNonZero_.load(std::memory_order_relaxed);
    outSnapshot.chadActiveStreams   = chadActive_.load(std::memory_order_relaxed);

    outSnapshot.directPcmFramesPushed = directPcmFrames_.load(std::memory_order_relaxed);
    outSnapshot.sharedProviderOwner   = isPrimaryProvider_ ? 1u : 0u;
}

void ProcessSharedAudioHost::ResetTelemetry() noexcept {
    acphalFrames_.store(0u, std::memory_order_relaxed);
    acphalNonZero_.store(0u, std::memory_order_relaxed);
    acphalActive_.store(0u, std::memory_order_relaxed);
    xapuFrames_.store(0u, std::memory_order_relaxed);
    xapuNonZero_.store(0u, std::memory_order_relaxed);
    xapuActive_.store(0u, std::memory_order_relaxed);
    chadFrames_.store(0u, std::memory_order_relaxed);
    chadNonZero_.store(0u, std::memory_order_relaxed);
    chadActive_.store(0u, std::memory_order_relaxed);
    directPcmFrames_.store(0u, std::memory_order_relaxed);
}

const PcCompatAudioSharedHostV1* ProcessSharedAudioHost::GetAbiTable() const noexcept {
    gBoundAbiHost.store(const_cast<ProcessSharedAudioHost*>(this), std::memory_order_release);
    return &kSharedHostV1Table;
}

const PcCompatAudioSharedHostV1* ResolveProcessSharedAudioHost() noexcept {
    const HMODULE acpHalMod = GetModuleHandleW(L"AcpHal.dll");
    if (acpHalMod) {
        const auto getter = reinterpret_cast<PFN_PcCompatAudioGetSharedHost>(
            GetProcAddress(acpHalMod, "PcCompatAudioGetSharedHost"));
        if (getter) {
            const PcCompatAudioSharedHostV1* shared = getter(kPcCompatAudioSharedHostAbiVersion);
            if (shared &&
                shared->abiVersion == kPcCompatAudioSharedHostAbiVersion &&
                shared->abiSize >= sizeof(PcCompatAudioSharedHostV1)) {
                return shared;
            }
        }
    }
    return ProcessSharedAudioHost::LocalInstance().GetAbiTable();
}

} // namespace pc_compat::audio

