#include "acphal_internal.h"

#include <cstring>
#include <new>
#include <type_traits>

namespace pc_compat::acphal_internal {

uint64_t QueryTimestampQpc() noexcept
{
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<uint64_t>(counter.QuadPart);
}

uint32_t QueryTimestampUsec() noexcept
{
    static const uint64_t freq = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? static_cast<uint64_t>(f.QuadPart) : 1ULL;
    }();
    const uint64_t ticks = QueryTimestampQpc();
    const uint64_t whole = ticks / freq;
    const uint64_t rem = ticks % freq;
    return static_cast<uint32_t>(whole * 1000000ULL + (rem * 1000000ULL) / freq);
}

bool RealDspEnabled() noexcept
{
    const DWORD savedLastError = GetLastError();
    wchar_t value[4]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", value, ARRAYSIZE(value));
    SetLastError(savedLastError);
    return !(len == 1u && value[0] == L'0');
}

bool IsReadableBuffer(const void* source, size_t bytes) noexcept
{
    return pc_compat::audio_rt::ProbeReadablePages(source, bytes);
}

bool IsWritableBuffer(void* destination, size_t bytes) noexcept
{
    return pc_compat::audio_rt::ProbeWritablePages(destination, bytes);
}

HRESULT ShapeResult(audio::AudioStatus status) noexcept
{
    switch (status) {
    case audio::AudioStatus::Ok: return S_OK;
    case audio::AudioStatus::InvalidArg:
    case audio::AudioStatus::NotFound: return E_INVALIDARG;
    case audio::AudioStatus::OutOfMemory: return E_OUTOFMEMORY;
    case audio::AudioStatus::MalformedData: return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    case audio::AudioStatus::UnsupportedCodec: return E_NOTIMPL;
    default: return E_FAIL;
    }
}

bool SafeCopyBytes(void* destination, const void* source, size_t bytes) noexcept
{
    if (bytes == 0u) {
        return true;
    }
    if (!destination || !source) {
        return false;
    }
    __try {
        std::memcpy(destination, source, bytes);
        return true;
    } __except (
        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
        GetExceptionCode() == STATUS_GUARD_PAGE_VIOLATION
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

AudioHostController& AudioHostController::Instance() noexcept
{
    static AudioHostController controller;
    return controller;
}

audio::AcpShapeBackend& AudioHostController::AcpShape()
{
    if (auto* const cached = cachedAcpShape_.load(std::memory_order_acquire)) {
        return *cached;
    }
    auto& backend = sharedHost_.Host().AcpShape();
    cachedAcpShape_.store(&backend, std::memory_order_release);
    return backend;
}

const audio::PcCompatAudioSharedHostV1* AudioHostController::GetSharedHostAbi(uint32_t requestedAbiVersion)
{
    if (requestedAbiVersion != audio::kPcCompatAudioSharedHostAbiVersion) {
        return nullptr;
    }
    return sharedHost_.GetAbiTable();
}

void AudioHostController::ReportAcpHalActivity(
    uint64_t framesDecoded,
    uint64_t nonZeroFrames,
    uint32_t activeVoices) noexcept
{
    sharedHost_.ReportSubsystemActivity(
        audio::PcCompatAudioSubsysAcpHal, framesDecoded, nonZeroFrames, activeVoices);
}

void AudioHostController::TapDecodedInt16IfEnabled(
    uint32_t       voiceIdx,
    const int16_t* pcm,
    uint32_t       frameCount,
    uint32_t       sampleRate,
    uint32_t       channels)
{
    if (!pcm || frameCount == 0u || channels == 0u || !tapOffloadEnabled_.load(std::memory_order_relaxed)) {
        return;
    }
    audio::PcmStreamHandle streamHandle = audio::kInvalidPcmStreamHandle;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& slot = tapStreams_[voiceIdx];
        if (slot == audio::kInvalidPcmStreamHandle) {
            slot = sharedHost_.CreatePcmStream(
                sampleRate ? sampleRate : audio::kDefaultSampleRate,
                channels,
                audio::MixBusId::Sfx,
                48000u,
                1.0f);
            if (slot != audio::kInvalidPcmStreamHandle) {
                tapStreamCount_.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        streamHandle = slot;
    }
    if (streamHandle != audio::kInvalidPcmStreamHandle) {
        (void)sharedHost_.PushPcmStreamInt16(streamHandle, pcm, frameCount);
    }
}

void AudioHostController::ReleaseTapVoice(uint32_t voiceIdx)
{
    if (tapStreamCount_.load(std::memory_order_relaxed) == 0u) {
        return;
    }
    audio::PcmStreamHandle streamHandle = audio::kInvalidPcmStreamHandle;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = tapStreams_.find(voiceIdx);
        if (it != tapStreams_.end()) {
            streamHandle = it->second;
            tapStreams_.erase(it);
            if (streamHandle != audio::kInvalidPcmStreamHandle) {
                tapStreamCount_.fetch_sub(1u, std::memory_order_relaxed);
            }
        }
    }
    if (streamHandle != audio::kInvalidPcmStreamHandle) {
        (void)sharedHost_.DestroyPcmStream(streamHandle);
    }
}

HRESULT AudioHostController::RegisterApuMapping(void* virtualBase, APU_ADDRESS apuBase, UINT32 sizeInBytes, UINT32 flags)
{
    const UINT32 backendFlags =
        ((flags & APU_ALLOC_NONCACHED) != 0u) ? audio::kApuAllocNonCached : audio::kApuAllocCached;
    try {
        return ShapeResult(AcpShape().RegisterExternalMapping(virtualBase, apuBase, sizeInBytes, backendFlags));
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

void AudioHostController::UnregisterApuMapping(void* virtualBase)
{
    (void)AcpShape().UnregisterExternalMapping(virtualBase);
}

audio::AudioStatus AudioHostController::EnsureBackendShapeContexts()
{
    std::lock_guard<std::mutex> lock(mutex_);
    audio::AcpShapeBackend& backend = AcpShape();
    if (backend.GetDmaContext(0u) && backend.GetPcmContext(0u) && backend.GetXmaContext(0u)) {
        return audio::AudioStatus::Ok;
    }
    // Reserve high APU range above ApuHeapManager so staging contexts never collide with caller allocations.
    alignas(64) static uint8_t kSentinel[64]{};
    constexpr audio::ApuAddress kBackendShapeBase = 0xE0000000u;
    (void)backend.RegisterExternalMapping(kSentinel, kBackendShapeBase, sizeof(kSentinel),
                                          audio::kApuAllocNonCached);
    (void)backend.UnregisterExternalMapping(kSentinel);
    return backend.AllocateShapeContexts({
        .numDmaContexts = 1u, .numPcmContexts = 1u, .numXmaContexts = 1u
    });
}

void AudioHostController::OnSessionConnected()
{
    std::lock_guard<std::mutex> lock(mutex_);
    const bool timer1msOk = pc_compat::audio_rt::AcquireAudioTimerResolution1ms();
    if (activeSessions_ == 0u && pc_compat::audio_rt::AudioTraceEnabled()) {
        const audio::WasapiEndpointProbe ep = audio::WasapiAudioSink::ProbeDefaultEndpoint();
        const bool spatial48kCompat = ep.available && ep.mixSampleRate == audio::kDefaultSampleRate;
        PC_COMPAT_AUDIO_TRACE(
            "AcpHal.dll", "AudioHostController::EndpointProbe",
            "available=%d rate=%u ch=%u bits=%u float=%d spatial48kCompat=%d timer1ms=%d hr=0x%08lX",
            ep.available ? 1 : 0,
            ep.mixSampleRate,
            ep.mixChannels,
            ep.mixBitsPerSample,
            ep.isFloatFormat ? 1 : 0,
            spatial48kCompat ? 1 : 0,
            timer1msOk ? 1 : 0,
            static_cast<unsigned long>(ep.hresult));
        if (ep.available && !spatial48kCompat) {
            ::pc_compat::Trace(
                "[pc_compat] AUDIO EndpointRateWarning rate=%u expected=48000 "
                "note=Windows ISpatialAudioClient::ActivateSpatialAudioStream returns 0x88890008 on non-48kHz endpoints\n",
                ep.mixSampleRate);
        }
    }
    ++activeSessions_;
    const bool tapEnabled = audio::OffloadTapToMixBusEnabledFromEnv();
    tapOffloadEnabled_.store(tapEnabled, std::memory_order_relaxed);
    if (!RealDspEnabled()) {
        PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "AudioHostController::OnSessionConnected",
                              "sessions=%u mode=disabled reason=PC_COMPAT_AUDIO_REAL_DSP=0",
                              activeSessions_);
        return;
    }
    const audio::PcCompatAudioOutputMode mode = audio::ParseAudioOutputModeFromEnv();
    if (!sharedHost_.IsInitialized() || (mode == audio::PcCompatAudioOutputWasapi && sharedHost_.GetOutputMode() != audio::PcCompatAudioOutputWasapi)) {
        const audio::AudioStatus st = sharedHost_.EnsureInitialized(mode);
        const char* modeName =
            (mode == audio::PcCompatAudioOutputWasapi)  ? "wasapi" :
            (mode == audio::PcCompatAudioOutputOffline) ? "offline" : "auto";
        const std::string diag = sharedHost_.GetSinkDiagnostic();
        PC_COMPAT_AUDIO_TRACE(
            "AcpHal.dll", "AudioHostController::OnSessionConnected",
            "sessions=%u mode=%s status=%d sinkState=%u tapOffload=%d diag=%s",
            activeSessions_,
            modeName,
            static_cast<int>(st),
            static_cast<unsigned>(sharedHost_.GetSinkState()),
            tapEnabled ? 1 : 0,
            diag.c_str());
    }
}

void AudioHostController::OnSessionDisconnected()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (activeSessions_ > 0u) {
        --activeSessions_;
    }
    if (activeSessions_ == 0u) {
        tapStreams_.clear();
        tapStreamCount_.store(0u, std::memory_order_relaxed);
        sharedHost_.Shutdown();
    }
}

void AudioHostController::ShutdownOnDllDetach() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    tapStreams_.clear();
    tapStreamCount_.store(0u, std::memory_order_relaxed);
    cachedAcpShape_.store(nullptr, std::memory_order_release);
    sharedHost_.Shutdown();
    pc_compat::audio_rt::ReleaseAudioTimerResolution1ms();
}

} // namespace pc_compat::acphal_internal

using namespace pc_compat::acphal_internal;

// ---------------------------------------------------------------------------
// DLL Entry Point
// ---------------------------------------------------------------------------

BOOL WINAPI DllMain(HINSTANCE hInstance, DWORD fdwReason, LPVOID lpvReserved)
{
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hInstance);
    } else if (fdwReason == DLL_PROCESS_DETACH && lpvReserved == nullptr) {
        // Clean up active SHAPE contexts and reserved virtual segments on FreeLibrary.
        ShapeContextManager::Instance().Release();
        ApuHeapManager::Instance().Shutdown();
        AudioHostController::Instance().ShutdownOnDllDetach();
    }
    return TRUE;
}

// ---------------------------------------------------------------------------
// Exported C / COM Entry Points (All 9 Required AcpHal.dll Symbols)
// ---------------------------------------------------------------------------

extern "C" {

HRESULT STDAPICALLTYPE ApuCreateHeap(UINT32 cachedSizeInBytes, UINT32 nonCachedSizeInBytes)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ApuCreateHeap ordinal=5", "cachedBytes=%u nonCachedBytes=%u",
                          cachedSizeInBytes, nonCachedSizeInBytes);
    return ApuHeapManager::Instance().CreateHeap(cachedSizeInBytes, nonCachedSizeInBytes);
}

HRESULT STDAPICALLTYPE ApuAlloc(void** virtualAddress,
                                APU_ADDRESS* apuAddress,
                                UINT32 sizeInBytes,
                                UINT32 alignmentInBytes,
                                UINT32 flags)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ApuAlloc ordinal=4",
                          "outVirtual=%p outApu=%p bytes=%u alignment=%u flags=0x%X",
                          virtualAddress, apuAddress, sizeInBytes, alignmentInBytes, flags);
    if ((virtualAddress && !IsWritableBuffer(virtualAddress, sizeof(*virtualAddress))) ||
        (apuAddress && !IsWritableBuffer(apuAddress, sizeof(*apuAddress)))) return E_INVALIDARG;
    void* ptr = nullptr;
    APU_ADDRESS address = APU_INVALID_ADDRESS;
    const HRESULT hr = ApuHeapManager::Instance().Alloc(virtualAddress ? &ptr : nullptr,
        apuAddress ? &address : nullptr, sizeInBytes, alignmentInBytes, flags);
    if ((virtualAddress && !SafeCopyBytes(virtualAddress, &ptr, sizeof(ptr))) ||
        (apuAddress && !SafeCopyBytes(apuAddress, &address, sizeof(address)))) {
        if (ptr) (void)ApuHeapManager::Instance().Free(ptr);
        return E_INVALIDARG;
    }
    return hr;
}

void STDAPICALLTYPE ApuFree(void* virtualAddress)
{
    HRESULT hr = ApuHeapManager::Instance().EnsureInitialized();
    if (SUCCEEDED(hr)) hr = ApuHeapManager::Instance().Free(virtualAddress);
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ApuFree ordinal=6", "virtualAddress=%p hr=0x%08lX",
                          virtualAddress, static_cast<unsigned long>(hr));
}

HRESULT STDAPICALLTYPE ApuHeapGetState(ApuHeapState* state, UINT32 flags)
{
    return ApuHeapManager::Instance().GetState(state, flags);
}

APU_ADDRESS STDAPICALLTYPE ApuMapVirtualAddress(const void* virtualAddress)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ApuMapVirtualAddress ordinal=9", "virtualAddress=%p", virtualAddress);
    if (FAILED(ApuHeapManager::Instance().EnsureInitialized())) return APU_INVALID_ADDRESS;
    return ApuHeapManager::Instance().MapVirtual(virtualAddress);
}

void* STDAPICALLTYPE ApuMapApuAddress(APU_ADDRESS apuAddress)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ApuMapApuAddress ordinal=8", "apuAddress=0x%X", apuAddress);
    if (FAILED(ApuHeapManager::Instance().EnsureInitialized())) return nullptr;
    return ApuHeapManager::Instance().MapApu(apuAddress);
}

bool STDAPICALLTYPE ApuIsVirtualAddressValid(const void* virtualAddress,
                                             UINT32 physicalAlignmentInBytes)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ApuIsVirtualAddressValid ordinal=7",
                          "virtualAddress=%p physicalAlignmentInBytes=%u",
                          virtualAddress, physicalAlignmentInBytes);
    if (FAILED(ApuHeapManager::Instance().EnsureInitialized())) return false;
    return ApuHeapManager::Instance().IsVirtualValid(virtualAddress, physicalAlignmentInBytes);
}

HRESULT STDAPICALLTYPE AcpHalAllocateShapeContexts(ACP_SHAPE_CONTEXTS* contextData)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "AcpHalAllocateShapeContexts ordinal=1", "contextData=%p", contextData);
    const HRESULT init = ApuHeapManager::Instance().EnsureInitialized();
    if (FAILED(init)) return init;
    const HRESULT hr = ShapeContextManager::Instance().Allocate(contextData);
    if (SUCCEEDED(hr) && contextData) {
        PC_COMPAT_AUDIO_TRACE(
            "AcpHal.dll", "AcpHalAllocateShapeContexts ordinal=1 phase=allocated",
            "src=%u eq=%u filt=%u dma=%u slot4_pcmOrScarlettXma=%u slot5_xma=%u hr=0x%08lX",
            contextData->numSrcContexts, contextData->numEqContexts, contextData->numFiltContexts,
            contextData->numDmaContexts, contextData->numPcmContexts, contextData->numXmaContexts,
            static_cast<unsigned long>(hr));
    }
    return hr;
}

HRESULT STDAPICALLTYPE AcpHalReleaseShapeContexts()
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "AcpHalReleaseShapeContexts ordinal=3", "args=%s", "none");
    const HRESULT init = ApuHeapManager::Instance().EnsureInitialized();
    if (FAILED(init)) return init;
    return ShapeContextManager::Instance().Release();
}

HRESULT STDAPICALLTYPE AcpHalCreate(AcpHalFactoryObject** acpHal)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "AcpHalCreate ordinal=2", "out=%p", acpHal);
    if (!acpHal) {
        return E_POINTER;
    }
    *acpHal = nullptr;
    const HRESULT init = ApuHeapManager::Instance().EnsureInitialized();
    if (FAILED(init)) return init;

    try {
#ifdef PC_ACPHAL_DESKTOP_TEST
        AcpHalFactoryObject* instance = new AcpHalImpl();
#else
        AcpHalFactoryObject* instance = new ScarlettAcpHalImpl();
#endif
        *acpHal = instance;
        PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "AcpHalCreate ordinal=2 phase=created",
                              "out=%p object=%p", acpHal, instance);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

const void* STDAPICALLTYPE PcCompatAudioGetSharedHost(UINT32 requestedAbiVersion)
{
    return AudioHostController::Instance().GetSharedHostAbi(requestedAbiVersion);
}

} // extern "C"

static_assert(std::is_same_v<decltype(&AcpHalAllocateShapeContexts), PFN_AcpHalAllocateShapeContexts>);
static_assert(std::is_same_v<decltype(&AcpHalCreate), PFN_AcpHalCreate>);
static_assert(std::is_same_v<decltype(&AcpHalReleaseShapeContexts), PFN_AcpHalReleaseShapeContexts>);
static_assert(std::is_same_v<decltype(&ApuAlloc), PFN_ApuAlloc>);
static_assert(std::is_same_v<decltype(&ApuCreateHeap), PFN_ApuCreateHeap>);
static_assert(std::is_same_v<decltype(&ApuFree), PFN_ApuFree>);
static_assert(std::is_same_v<decltype(&ApuIsVirtualAddressValid), PFN_ApuIsVirtualAddressValid>);
static_assert(std::is_same_v<decltype(&ApuMapApuAddress), PFN_ApuMapApuAddress>);
static_assert(std::is_same_v<decltype(&ApuMapVirtualAddress), PFN_ApuMapVirtualAddress>);
static_assert(std::is_same_v<decltype(&PcCompatAudioGetSharedHost), PFN_PcCompatAudioGetSharedHost>);
