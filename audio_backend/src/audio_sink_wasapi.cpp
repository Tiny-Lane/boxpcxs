#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <propsys.h>

#include "pc_compat_audio/audio_sink.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pc_compat::audio {

namespace {

// PKEY_Device_FriendlyName defined locally to avoid external uuid/initguid linkage coupling.
const PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254eu, 0xdf1cu, 0x4efdu, {0x80u, 0x20u, 0x67u, 0xd1u, 0x46u, 0xa8u, 0x50u, 0xe0u}},
    14u
};

// Local copies of standard COM CLSID/IIDs to keep pc_compat_audio_backend.lib self-contained.
const CLSID kClsidMMDeviceEnumerator = {
    0xbcde0395u, 0xe52fu, 0x467cu, {0x8eu, 0x3du, 0xc4u, 0x57u, 0x92u, 0x91u, 0x69u, 0x2eu}
};
const IID kIidIMMDeviceEnumerator = {
    0xa95664d2u, 0x9614u, 0x4f35u, {0xa7u, 0x46u, 0xdeu, 0x8du, 0xb6u, 0x36u, 0x17u, 0xe6u}
};
const IID kIidIAudioClient = {
    0x1cb9ad4cu, 0xdbfau, 0x4c32u, {0xb1u, 0x78u, 0xc2u, 0xf5u, 0x68u, 0xa7u, 0x03u, 0xb2u}
};
const IID kIidIAudioRenderClient = {
    0xf294acfcU, 0x3146u, 0x4483u, {0xa7u, 0xbfu, 0xadu, 0xdcu, 0xa7u, 0xc2u, 0x60u, 0xe2u}
};

struct ComScope {
    bool shouldUninit = false;
    HRESULT hr = S_OK;

    ComScope() noexcept {
        hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            shouldUninit = true;
        } else if (hr == RPC_E_CHANGED_MODE) {
            hr = S_OK;
        }
    }

    ~ComScope() noexcept {
        if (shouldUninit) {
            CoUninitialize();
        }
    }

    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
};

template <typename T>
void SafeRelease(T*& ptr) noexcept {
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

std::string FormatHr(const char* stage, HRESULT hr) {
    char buf[192]{};
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT=0x%08lX)", stage, static_cast<unsigned long>(hr));
    return std::string(buf);
}

std::wstring QueryDeviceFriendlyName(IMMDevice* device) {
    if (!device) {
        return {};
    }
    IPropertyStore* store = nullptr;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &store)) || !store) {
        return {};
    }
    PROPVARIANT var;
    PropVariantInit(&var);
    std::wstring result;
    if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal) {
        result = var.pwszVal;
    }
    PropVariantClear(&var);
    store->Release();
    return result;
}

WAVEFORMATEXTENSIBLE BuildStereoFloatFormat(uint32_t sampleRate) noexcept {
    WAVEFORMATEXTENSIBLE fmt{};
    fmt.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    fmt.Format.nChannels       = static_cast<WORD>(kDefaultOutputChannels);
    fmt.Format.nSamplesPerSec  = sampleRate;
    fmt.Format.wBitsPerSample  = 32u;
    fmt.Format.nBlockAlign     = static_cast<WORD>(fmt.Format.nChannels * (fmt.Format.wBitsPerSample / 8u));
    fmt.Format.nAvgBytesPerSec = fmt.Format.nSamplesPerSec * fmt.Format.nBlockAlign;
    fmt.Format.cbSize          = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    fmt.Samples.wValidBitsPerSample = 32u;
    fmt.dwChannelMask          = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    fmt.SubFormat              = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return fmt;
}

bool IsFloatWaveFormat(const WAVEFORMATEX* wf) noexcept {
    if (!wf) return false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22u) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return std::memcmp(&ext->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0;
    }
    return false;
}

struct MmcssScope {
    using PFN_AvSetMmThreadCharacteristicsW = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    using PFN_AvSetMmThreadPriority = BOOL(WINAPI*)(HANDLE, int);
    using PFN_AvRevertMmThreadCharacteristics = BOOL(WINAPI*)(HANDLE);

    HMODULE avrtMod = nullptr;
    HANDLE  taskHandle = nullptr;
    PFN_AvRevertMmThreadCharacteristics pRevert = nullptr;

    MmcssScope() noexcept {
        avrtMod = LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!avrtMod) {
            return;
        }
        const auto pSet = reinterpret_cast<PFN_AvSetMmThreadCharacteristicsW>(
            GetProcAddress(avrtMod, "AvSetMmThreadCharacteristicsW"));
        const auto pPrio = reinterpret_cast<PFN_AvSetMmThreadPriority>(
            GetProcAddress(avrtMod, "AvSetMmThreadPriority"));
        pRevert = reinterpret_cast<PFN_AvRevertMmThreadCharacteristics>(
            GetProcAddress(avrtMod, "AvRevertMmThreadCharacteristics"));
        if (pSet) {
            DWORD taskIndex = 0u;
            taskHandle = pSet(L"Pro Audio", &taskIndex);
            if (taskHandle && pPrio) {
                constexpr int kAvrtPriorityCritical = 2;
                (void)pPrio(taskHandle, kAvrtPriorityCritical);
            }
        }
    }

    ~MmcssScope() noexcept {
        if (taskHandle && pRevert) {
            (void)pRevert(taskHandle);
            taskHandle = nullptr;
        }
        if (avrtMod) {
            FreeLibrary(avrtMod);
            avrtMod = nullptr;
        }
    }

    MmcssScope(const MmcssScope&) = delete;
    MmcssScope& operator=(const MmcssScope&) = delete;
};

struct TimerResolution1msScope {
    using PFN_TimePeriod = UINT(WINAPI*)(UINT);

    HMODULE winmmMod = nullptr;
    PFN_TimePeriod pEndPeriod = nullptr;
    bool active = false;

    TimerResolution1msScope() noexcept {
        winmmMod = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!winmmMod) {
            return;
        }
        const auto pBegin = reinterpret_cast<PFN_TimePeriod>(GetProcAddress(winmmMod, "timeBeginPeriod"));
        pEndPeriod = reinterpret_cast<PFN_TimePeriod>(GetProcAddress(winmmMod, "timeEndPeriod"));
        if (pBegin && pBegin(1u) == 0u) {
            active = true;
        }
    }

    ~TimerResolution1msScope() noexcept {
        if (active && pEndPeriod) {
            (void)pEndPeriod(1u);
            active = false;
        }
        if (winmmMod) {
            FreeLibrary(winmmMod);
            winmmMod = nullptr;
        }
    }

    TimerResolution1msScope(const TimerResolution1msScope&) = delete;
    TimerResolution1msScope& operator=(const TimerResolution1msScope&) = delete;
};

inline void AtomicUpdateMax(std::atomic<uint64_t>& target, uint64_t candidate) noexcept {
    uint64_t cur = target.load(std::memory_order_relaxed);
    while (candidate > cur && !target.compare_exchange_weak(cur, candidate, std::memory_order_relaxed)) {
    }
}

} // namespace

struct WasapiAudioSink::Impl {
    std::atomic<SinkState> state{SinkState::Stopped};
    std::atomic<uint64_t>  renderedFrames{0u};
    std::atomic<long>      lastHr{S_OK};
    std::atomic<bool>      stopRequested{false};
    std::atomic<uint64_t>  underrunCount{0u};
    std::atomic<uint64_t>  lateWakeCount{0u};
    std::atomic<uint64_t>  reinitCount{0u};
    std::atomic<uint64_t>  maxCallbackUs{0u};

    mutable std::mutex     infoMutex;
    std::string            diagnostic = "Not started";
    std::wstring           endpointName;

    AudioRenderCallback    callback;
    HANDLE                 stopEvent = nullptr;
    std::thread            worker;

    void SetInfo(long hr, std::string msg, std::wstring epName = {}) {
        lastHr.store(hr, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(infoMutex);
        diagnostic = std::move(msg);
        if (!epName.empty()) {
            endpointName = std::move(epName);
        }
    }
};

WasapiAudioSink::WasapiAudioSink(uint32_t sampleRate, bool allowHeadlessFallback)
    : sampleRate_(sampleRate > 0u ? sampleRate : kDefaultSampleRate),
      allowHeadlessFallback_(allowHeadlessFallback),
      impl_(std::make_unique<Impl>()) {}

WasapiAudioSink::~WasapiAudioSink() {
    Stop();
}

WasapiEndpointProbe WasapiAudioSink::ProbeDefaultEndpoint() {
    WasapiEndpointProbe probe{};
    ComScope com;
    if (FAILED(com.hr)) {
        probe.hresult = com.hr;
        probe.diagnostic = FormatHr("CoInitializeEx", com.hr);
        return probe;
    }

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(
        kClsidMMDeviceEnumerator,
        nullptr,
        CLSCTX_ALL,
        kIidIMMDeviceEnumerator,
        reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || !enumerator) {
        probe.hresult = hr;
        probe.diagnostic = FormatHr("CoCreateInstance(MMDeviceEnumerator)", hr);
        return probe;
    }

    IMMDevice* device = nullptr;
    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr) || !device) {
        probe.hresult = hr;
        probe.diagnostic = FormatHr("GetDefaultAudioEndpoint", hr);
        SafeRelease(enumerator);
        return probe;
    }

    probe.endpointName = QueryDeviceFriendlyName(device);

    IAudioClient* client = nullptr;
    hr = device->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client));
    if (SUCCEEDED(hr) && client) {
        WAVEFORMATEX* mixFmt = nullptr;
        hr = client->GetMixFormat(&mixFmt);
        if (SUCCEEDED(hr) && mixFmt) {
            probe.available = true;
            probe.hresult = S_OK;
            probe.mixSampleRate = mixFmt->nSamplesPerSec;
            probe.mixChannels = mixFmt->nChannels;
            probe.mixBitsPerSample = mixFmt->wBitsPerSample;
            probe.isFloatFormat = IsFloatWaveFormat(mixFmt);
            probe.diagnostic = "WASAPI default render endpoint available";
            CoTaskMemFree(mixFmt);
        } else {
            probe.hresult = hr;
            probe.diagnostic = FormatHr("IAudioClient::GetMixFormat", hr);
        }
        SafeRelease(client);
    } else {
        probe.hresult = hr;
        probe.diagnostic = FormatHr("IMMDevice::Activate(IAudioClient)", hr);
    }

    SafeRelease(device);
    SafeRelease(enumerator);
    return probe;
}

AudioStatus WasapiAudioSink::Start(AudioRenderCallback callback) {
    if (!callback) {
        return AudioStatus::InvalidArg;
    }
    Stop();

    impl_->callback = std::move(callback);
    impl_->stopRequested.store(false, std::memory_order_relaxed);
    impl_->renderedFrames.store(0u, std::memory_order_relaxed);
    impl_->underrunCount.store(0u, std::memory_order_relaxed);
    impl_->lateWakeCount.store(0u, std::memory_order_relaxed);
    impl_->reinitCount.store(0u, std::memory_order_relaxed);
    impl_->maxCallbackUs.store(0u, std::memory_order_relaxed);
    impl_->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!impl_->stopEvent) {
        impl_->state.store(SinkState::Error, std::memory_order_relaxed);
        impl_->SetInfo(HRESULT_FROM_WIN32(GetLastError()), "CreateEventW(stopEvent) failed");
        return AudioStatus::InternalError;
    }

    struct InitHandshake {
        std::mutex              mtx;
        std::condition_variable cv;
        bool                    done = false;
        AudioStatus             status = AudioStatus::InternalError;
    };
    auto handshake = std::make_shared<InitHandshake>();

    impl_->worker = std::thread([this, handshake]() {
        auto notifyInit = [&](AudioStatus st) {
            std::lock_guard<std::mutex> lock(handshake->mtx);
            handshake->status = st;
            handshake->done = true;
            handshake->cv.notify_one();
        };

        ComScope com;
        MmcssScope mmcss;
        TimerResolution1msScope timer1ms;
        if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL)) {
            (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        }
        LARGE_INTEGER qpcFreq{};
        QueryPerformanceFrequency(&qpcFreq);

        IMMDeviceEnumerator* enumerator = nullptr;
        IMMDevice* device = nullptr;
        IAudioClient* audioClient = nullptr;
        IAudioRenderClient* renderClient = nullptr;
        HANDLE bufferEvent = nullptr;

        auto cleanupWasapi = [&]() {
            if (audioClient) {
                audioClient->Stop();
            }
            if (bufferEvent) {
                CloseHandle(bufferEvent);
                bufferEvent = nullptr;
            }
            SafeRelease(renderClient);
            SafeRelease(audioClient);
            SafeRelease(device);
            SafeRelease(enumerator);
        };

        HRESULT hr = com.hr;
        std::string failStage = "CoInitializeEx";
        std::wstring epName;
        UINT32 bufferFrameCount = 0u;

        auto openAndStartWasapi = [&]() -> bool {
            cleanupWasapi();
            bufferFrameCount = 0u;
            hr = com.hr;
            if (FAILED(hr)) {
                failStage = "CoInitializeEx";
                return false;
            }
            failStage = "CoCreateInstance(MMDeviceEnumerator)";
            hr = CoCreateInstance(
                kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL,
                kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&enumerator));
            if (FAILED(hr)) return false;

            failStage = "GetDefaultAudioEndpoint";
            hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
            if (FAILED(hr)) return false;

            epName = QueryDeviceFriendlyName(device);
            failStage = "IMMDevice::Activate(IAudioClient)";
            hr = device->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&audioClient));
            if (FAILED(hr)) return false;

            WAVEFORMATEXTENSIBLE desired = BuildStereoFloatFormat(sampleRate_);
            // Shared-mode event-driven with automatic Windows sample-rate/channel format conversion.
            constexpr DWORD kStreamFlags =
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            // 40 ms shared-mode buffer prevents crackling/underruns during shader compilation and disk spikes.
            constexpr REFERENCE_TIME kBufferDuration100ns = 400000; // 40 ms
            failStage = "IAudioClient::Initialize";
            hr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                kStreamFlags,
                kBufferDuration100ns,
                0,
                reinterpret_cast<const WAVEFORMATEX*>(&desired),
                nullptr);
            if (FAILED(hr)) return false;

            bufferEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!bufferEvent) {
                hr = HRESULT_FROM_WIN32(GetLastError());
                failStage = "CreateEventW(bufferEvent)";
                return false;
            }
            failStage = "IAudioClient::SetEventHandle";
            hr = audioClient->SetEventHandle(bufferEvent);
            if (FAILED(hr)) return false;

            failStage = "IAudioClient::GetBufferSize";
            hr = audioClient->GetBufferSize(&bufferFrameCount);
            if (FAILED(hr) || bufferFrameCount == 0u) return false;

            failStage = "IAudioClient::GetService(IAudioRenderClient)";
            hr = audioClient->GetService(kIidIAudioRenderClient, reinterpret_cast<void**>(&renderClient));
            if (FAILED(hr)) return false;

            // Pre-roll silence before Start() to avoid startup glitches.
            BYTE* preData = nullptr;
            if (SUCCEEDED(renderClient->GetBuffer(bufferFrameCount, &preData)) && preData) {
                std::memset(preData, 0, static_cast<size_t>(bufferFrameCount) * kDefaultOutputChannels * sizeof(float));
                renderClient->ReleaseBuffer(bufferFrameCount, AUDCLNT_BUFFERFLAGS_SILENT);
            }

            failStage = "IAudioClient::Start";
            hr = audioClient->Start();
            return SUCCEEDED(hr);
        };

        auto runHeadlessLoop = [&]() {
            const uint32_t blockFrames = std::max(64u, sampleRate_ / 100u);
            std::vector<float> discard(static_cast<size_t>(blockFrames) * kDefaultOutputChannels, 0.0f);
            while (!impl_->stopRequested.load(std::memory_order_acquire)) {
                const DWORD waitRes = WaitForSingleObject(impl_->stopEvent, 10u);
                if (waitRes == WAIT_OBJECT_0 || impl_->stopRequested.load(std::memory_order_acquire)) {
                    break;
                }
                impl_->callback(discard.data(), blockFrames);
                impl_->renderedFrames.fetch_add(blockFrames, std::memory_order_relaxed);
            }
        };

        if (!openAndStartWasapi()) {
            cleanupWasapi();
            const std::string diag = FormatHr(failStage.c_str(), hr);
            if (allowHeadlessFallback_) {
                impl_->state.store(SinkState::RunningHeadlessFallback, std::memory_order_release);
                impl_->SetInfo(hr, diag + " (running in headless fallback mode)", epName);
                notifyInit(AudioStatus::Ok);
                runHeadlessLoop();
                return;
            }
            impl_->state.store(SinkState::Error, std::memory_order_release);
            impl_->SetInfo(hr, diag, epName);
            notifyInit(AudioStatus::DeviceUnavailable);
            return;
        }

        impl_->state.store(SinkState::Running, std::memory_order_release);
        impl_->SetInfo(S_OK, "WASAPI shared-mode event-driven render active", epName);
        notifyInit(AudioStatus::Ok);

        bool sawInitialFill = false;
        bool enterHeadlessOnExit = false;
        while (!impl_->stopRequested.load(std::memory_order_acquire)) {
            HANDLE waitHandles[2] = {impl_->stopEvent, bufferEvent};
            const DWORD waitRes = WaitForMultipleObjects(2u, waitHandles, FALSE, 100u);
            if (waitRes == WAIT_OBJECT_0 || impl_->stopRequested.load(std::memory_order_acquire)) {
                break;
            }
            if (waitRes == WAIT_TIMEOUT) {
                impl_->lateWakeCount.fetch_add(1u, std::memory_order_relaxed);
            }

            UINT32 padding = 0u;
            hr = audioClient->GetCurrentPadding(&padding);
            if (SUCCEEDED(hr)) {
                if (padding == 0u && sawInitialFill) {
                    impl_->underrunCount.fetch_add(1u, std::memory_order_relaxed);
                }
                if (padding >= bufferFrameCount) {
                    continue;
                }
                const UINT32 availFrames = bufferFrameCount - padding;
                BYTE* outBytes = nullptr;
                hr = renderClient->GetBuffer(availFrames, &outBytes);
                if (SUCCEEDED(hr) && outBytes) {
                    LARGE_INTEGER t0{}, t1{};
                    QueryPerformanceCounter(&t0);
                    impl_->callback(reinterpret_cast<float*>(outBytes), availFrames);
                    QueryPerformanceCounter(&t1);
                    if (qpcFreq.QuadPart > 0) {
                        const uint64_t elapsedUs = static_cast<uint64_t>(
                            ((t1.QuadPart - t0.QuadPart) * 1000000LL) / qpcFreq.QuadPart);
                        AtomicUpdateMax(impl_->maxCallbackUs, elapsedUs);
                    }
                    hr = renderClient->ReleaseBuffer(availFrames, 0u);
                    if (SUCCEEDED(hr)) {
                        impl_->renderedFrames.fetch_add(availFrames, std::memory_order_relaxed);
                        sawInitialFill = true;
                    } else {
                        failStage = "IAudioRenderClient::ReleaseBuffer";
                    }
                } else {
                    failStage = "IAudioRenderClient::GetBuffer";
                }
            } else {
                failStage = "IAudioClient::GetCurrentPadding";
            }

            if (FAILED(hr)) {
                const std::string errDiag = FormatHr(failStage.c_str(), hr);
                cleanupWasapi();
                impl_->reinitCount.fetch_add(1u, std::memory_order_relaxed);
                bool recovered = false;
                for (int attempt = 0; attempt < 3 && !impl_->stopRequested.load(std::memory_order_acquire); ++attempt) {
                    if (WaitForSingleObject(impl_->stopEvent, 50u) == WAIT_OBJECT_0) {
                        break;
                    }
                    if (openAndStartWasapi()) {
                        recovered = true;
                        sawInitialFill = false;
                        impl_->SetInfo(S_OK, "WASAPI endpoint recovered and active", epName);
                        break;
                    }
                    cleanupWasapi();
                }
                if (recovered) {
                    continue;
                }
                if (impl_->stopRequested.load(std::memory_order_acquire)) {
                    break;
                }
                if (allowHeadlessFallback_) {
                    impl_->state.store(SinkState::RunningHeadlessFallback, std::memory_order_release);
                    impl_->SetInfo(hr, errDiag + " (switched to headless fallback)", epName);
                    enterHeadlessOnExit = true;
                } else {
                    impl_->state.store(SinkState::Error, std::memory_order_release);
                    impl_->SetInfo(hr, errDiag, epName);
                }
                break;
            }
        }

        cleanupWasapi();
        if (enterHeadlessOnExit && !impl_->stopRequested.load(std::memory_order_acquire)) {
            runHeadlessLoop();
        }
    });

    std::unique_lock<std::mutex> lock(handshake->mtx);
    handshake->cv.wait(lock, [&]() { return handshake->done; });
    const AudioStatus initStatus = handshake->status;
    if (!Succeeded(initStatus)) {
        Stop();
    }
    return initStatus;
}

void WasapiAudioSink::Stop() {
    if (!impl_) {
        return;
    }
    impl_->stopRequested.store(true, std::memory_order_release);
    if (impl_->stopEvent) {
        SetEvent(impl_->stopEvent);
    }
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
    if (impl_->stopEvent) {
        CloseHandle(impl_->stopEvent);
        impl_->stopEvent = nullptr;
    }
    impl_->callback = nullptr;
    impl_->state.store(SinkState::Stopped, std::memory_order_release);
}

SinkState WasapiAudioSink::GetState() const noexcept {
    return impl_ ? impl_->state.load(std::memory_order_acquire) : SinkState::Stopped;
}

uint64_t WasapiAudioSink::GetRenderedFrames() const noexcept {
    return impl_ ? impl_->renderedFrames.load(std::memory_order_relaxed) : 0u;
}

long WasapiAudioSink::GetLastHResult() const noexcept {
    return impl_ ? impl_->lastHr.load(std::memory_order_relaxed) : S_OK;
}

std::string WasapiAudioSink::GetDiagnosticMessage() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->infoMutex);
    return impl_->diagnostic;
}

std::wstring WasapiAudioSink::GetEndpointName() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->infoMutex);
    return impl_->endpointName;
}

WasapiRuntimeStats WasapiAudioSink::GetRuntimeStats() const noexcept {
    WasapiRuntimeStats stats{};
    if (impl_) {
        stats.underrunCount = impl_->underrunCount.load(std::memory_order_relaxed);
        stats.lateWakeCount = impl_->lateWakeCount.load(std::memory_order_relaxed);
        stats.reinitCount   = impl_->reinitCount.load(std::memory_order_relaxed);
        stats.maxCallbackUs = impl_->maxCallbackUs.load(std::memory_order_relaxed);
    }
    return stats;
}

} // namespace pc_compat::audio
