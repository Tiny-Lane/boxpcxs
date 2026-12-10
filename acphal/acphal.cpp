#include "acphal_internal.h"
#include "../common/win32_module_pinning.h"

#include <cstring>
#include <new>
#include <type_traits>

namespace pc_compat::acphal_internal {

namespace {
std::atomic<bool> gProviderPinned{false};

bool PinAcpHalProvider() noexcept
{
    static const bool pinned = pc_compat::PinModuleContainingAddress(&gProviderPinned);
    if (pinned) gProviderPinned.store(true, std::memory_order_release);
    return pinned;
}
} // namespace

uint64_t QueryTimestampQpc() noexcept
{
    return static_cast<uint64_t>(pc_compat::audio_rt::QueryQpcTicks());
}

uint32_t QueryTimestampUsec() noexcept
{
    const uint64_t freq = static_cast<uint64_t>(pc_compat::audio_rt::QueryQpcFreq());
    const uint64_t ticks = QueryTimestampQpc();
    return static_cast<uint32_t>((ticks / freq) * 1000000ULL + ((ticks % freq) * 1000000ULL) / freq);
}

bool RealDspEnabled() noexcept
{
    return !pc_compat::audio_rt::EnvVarEqualsZero(L"PC_COMPAT_AUDIO_REAL_DSP");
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
    return pc_compat::audio_rt::SafeCopyBytes(destination, source, bytes);
}

AudioHostController& AudioHostController::Instance() noexcept
{
    struct Lifetime {
        alignas(AudioHostController) std::byte storage[sizeof(AudioHostController)];
        AudioHostController* controller = new (storage) AudioHostController();

        ~Lifetime() noexcept
        {
            // The pinned provider can still own WASAPI at process exit. The OS reclaims
            // that state; explicit disconnect/stream destruction stops the worker in normal use.
            if (!gProviderPinned.load(std::memory_order_acquire)) controller->~AudioHostController();
        }
    };
    static Lifetime lifetime;
    return *lifetime.controller;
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
    if (requestedAbiVersion != audio::kPcCompatAudioSharedHostAbiVersion || !PinAcpHalProvider()) {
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
        if (!tapOffloadEnabled_.load(std::memory_order_relaxed)) return;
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

audio::AudioStatus AudioHostController::EnsureBackendShapeContexts()
{
    std::lock_guard<std::mutex> lock(mutex_);
    audio::AcpShapeBackend& backend = AcpShape();
    if (backend.GetDmaContext(0u) && backend.GetPcmContext(0u) && backend.GetXmaContext(0u)) {
        return audio::AudioStatus::Ok;
    }
    return backend.AllocateShapeContexts({
        .numDmaContexts = 1u, .numPcmContexts = 1u, .numXmaContexts = 1u
    });
}

HRESULT AudioHostController::OnSessionConnected()
{
    if (!PinAcpHalProvider()) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t sessions = sharedHost_.AddAcpHalSession();
    const bool timer1msOk = (sessions == 1u) && pc_compat::audio_rt::AcquireAudioTimerResolution1ms();
    try {
        if (sessions == 1u && pc_compat::audio_rt::AudioTraceEnabled()) {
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
        const bool tapEnabled = audio::OffloadTapToMixBusEnabledFromEnv();
        tapOffloadEnabled_.store(tapEnabled, std::memory_order_relaxed);
        if (!RealDspEnabled()) {
            PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "AudioHostController::OnSessionConnected",
                                  "sessions=%u mode=disabled reason=PC_COMPAT_AUDIO_REAL_DSP=0",
                                  sessions);
            return S_OK;
        }
        const audio::PcCompatAudioOutputMode mode = audio::ParseAudioOutputModeFromEnv();
        if (!sharedHost_.IsInitialized() || (mode == audio::PcCompatAudioOutputWasapi && sharedHost_.GetOutputMode() != audio::PcCompatAudioOutputWasapi)) {
            const audio::AudioStatus st = sharedHost_.EnsureInitialized(mode);
            const char* modeName =
                (mode == audio::PcCompatAudioOutputWasapi)  ? "wasapi" :
                (mode == audio::PcCompatAudioOutputOffline) ? "offline" : "auto";
            const std::string diag = pc_compat::audio_rt::AudioTraceEnabled() ?
                sharedHost_.GetSinkDiagnostic() : std::string{};
            PC_COMPAT_AUDIO_TRACE(
                "AcpHal.dll", "AudioHostController::OnSessionConnected",
                "sessions=%u mode=%s status=%d sinkState=%u tapOffload=%d diag=%s",
                sessions,
                modeName,
                static_cast<int>(st),
                static_cast<unsigned>(sharedHost_.GetSinkState()),
                tapEnabled ? 1 : 0,
                diag.c_str());
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        if (sharedHost_.RemoveAcpHalSession() == 0u) pc_compat::audio_rt::ReleaseAudioTimerResolution1ms();
        return E_OUTOFMEMORY;
    } catch (...) {
        if (sharedHost_.RemoveAcpHalSession() == 0u) pc_compat::audio_rt::ReleaseAudioTimerResolution1ms();
        return E_FAIL;
    }
}

void AudioHostController::OnSessionDisconnected()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (sharedHost_.RemoveAcpHalSession() == 0u) {
        tapOffloadEnabled_.store(false, std::memory_order_relaxed);
        for (const auto& stream : tapStreams_) {
            if (stream.second != audio::kInvalidPcmStreamHandle) (void)sharedHost_.DestroyPcmStream(stream.second);
        }
        tapStreams_.clear();
        tapStreamCount_.store(0u, std::memory_order_relaxed);
        pc_compat::audio_rt::ReleaseAudioTimerResolution1ms();
    }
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
        // A published or active provider is pinned; only passive heap/SHAPE use can unload.
        ShapeContextManager::Instance().Release();
        ApuHeapManager::Instance().Shutdown();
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
