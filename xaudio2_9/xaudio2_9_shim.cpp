#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <objbase.h>
#include <xaudio2.h>
#include <x3daudio.h>

struct SHARED_SHAPE_CONTEXTS;

#include "../common/audio_rt_common.h"
#include "../common/win32_module_pinning.h"
#include "pc_compat_audio/audio_shared_host.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <mutex>
#include <new>
#include <type_traits>

namespace {

constexpr UINT32 kScarlettDefaultSampleRate = 48000u;
HMODULE gSelfModule = nullptr;

// IID_IXAudio2 (XAudio 2.9): {2B02E3CF-2E0B-4EC3-BE45-1B2A3FE7210D}
constexpr IID kIidIXAudio2 = {
    0x2B02E3CFu, 0x2E0Bu, 0x4EC3u,
    {0xBEu, 0x45u, 0x1Bu, 0x2Au, 0x3Fu, 0xE7u, 0x21u, 0x0Du}
};

using PFN_XAudio2Create = HRESULT(WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
using PFN_XAudio2CreateWithVersionInfo = HRESULT(WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR, DWORD);
using PFN_XAudio2CreateWithSharedContexts = HRESULT(WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR, SHARED_SHAPE_CONTEXTS*);
using PFN_CreateApo = HRESULT(WINAPI*)(IUnknown**);
using PFN_CreateFX = HRESULT(WINAPI*)(REFCLSID, IUnknown**, const void*, UINT32);
using PFN_X3DAudioInitialize = decltype(&X3DAudioInitialize);
using PFN_X3DAudioCalculate = decltype(&X3DAudioCalculate);

struct SystemXAudio2 {
    std::once_flag once;
    HMODULE mod = nullptr;
    PFN_XAudio2Create pXAudio2Create = nullptr;
    PFN_XAudio2Create pXAudio2CreateV2_9 = nullptr;
    PFN_XAudio2CreateWithVersionInfo pXAudio2CreateWithVersionInfo = nullptr;
    PFN_XAudio2CreateWithSharedContexts pXAudio2CreateWithSharedContexts = nullptr;
    PFN_CreateApo pCreateAudioReverb = nullptr;
    PFN_CreateApo pCreateAudioReverbV2_8 = nullptr;
    PFN_CreateApo pCreateAudioVolumeMeter = nullptr;
    PFN_CreateFX pCreateFX = nullptr;
    PFN_X3DAudioInitialize pX3DAudioInitialize = nullptr;
    PFN_X3DAudioCalculate pX3DAudioCalculate = nullptr;

    static SystemXAudio2& Instance() noexcept {
        static SystemXAudio2 s;
        return s;
    }

    bool EnsureLoaded() noexcept {
        std::call_once(once, [this]() noexcept {
            const DWORD savedErr = GetLastError();
            wchar_t sysPath[MAX_PATH + 32]{};
            const UINT dirLen = GetSystemDirectoryW(sysPath, MAX_PATH);
            if (dirLen > 0u && dirLen < MAX_PATH) {
                constexpr wchar_t kDllSuffix[] = L"\\XAudio2_9.dll";
                const std::size_t rem = (sizeof(sysPath) / sizeof(sysPath[0])) - dirLen;
                if (sysPath[dirLen - 1u] == L'\\') {
                    (void)wcscpy_s(sysPath + dirLen, rem, kDllSuffix + 1);
                } else {
                    (void)wcscpy_s(sysPath + dirLen, rem, kDllSuffix);
                }
                HMODULE loaded = LoadLibraryExW(sysPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                if (loaded == gSelfModule) {
                    FreeLibrary(loaded);
                    loaded = nullptr;
                }
                mod = loaded;
            }
            if (mod) {
                auto load = [&](auto& fn, const char* name) noexcept {
                    fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(mod, name));
                };
                load(pXAudio2Create, "XAudio2Create");
                load(pXAudio2CreateV2_9, "XAudio2CreateV2_9");
                load(pXAudio2CreateWithVersionInfo, "XAudio2CreateWithVersionInfo");
                load(pXAudio2CreateWithSharedContexts, "XAudio2CreateWithSharedContexts");
                load(pCreateAudioReverb, "CreateAudioReverb");
                load(pCreateAudioReverbV2_8, "CreateAudioReverbV2_8");
                load(pCreateAudioVolumeMeter, "CreateAudioVolumeMeter");
                load(pCreateFX, "CreateFX");
                load(pX3DAudioInitialize, "X3DAudioInitialize");
                load(pX3DAudioCalculate, "X3DAudioCalculate");
            }
            SetLastError(savedErr);
        });
        return mod != nullptr;
    }
};

UINT32 ResolvePreferredMasteringSampleRate() noexcept {
    const DWORD savedErr = GetLastError();
    wchar_t buf[32]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_XAUDIO2_SAMPLE_RATE", buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    SetLastError(savedErr);
    if (len > 0u && len < 32u) {
        wchar_t* endPtr = nullptr;
        const unsigned long parsed = std::wcstoul(buf, &endPtr, 10);
        if (endPtr != buf) {
            if (parsed == 0ul) {
                return 0u; // Explicit pass-through opt-out
            }
            if (parsed >= 8000ul && parsed <= 192000ul) {
                return static_cast<UINT32>(parsed);
            }
        }
    }
    return kScarlettDefaultSampleRate;
}

class XAudio2CompatWrapper final : public IXAudio2 {
public:
    explicit XAudio2CompatWrapper(IXAudio2* inner) noexcept
        : inner_(inner), refCount_(1u) {
        const DWORD savedError = GetLastError();
        // The resolver pins the optional provider before exposing callbacks.
        const auto* host = pc_compat::audio::ResolveProcessSharedAudioHost();
        if (host && host->abiSize >= pc_compat::audio::kPcCompatAudioSharedHostV1TimerSize &&
            host->AcquireTimerResolution1ms && host->ReleaseTimerResolution1ms) {
            (void)timer_.Acquire(host->AcquireTimerResolution1ms, host->ReleaseTimerResolution1ms);
        } else {
            (void)timer_.Acquire();
        }
        SetLastError(savedError);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvInterface) override {
        if (!ppvInterface) {
            return E_POINTER;
        }
        *ppvInterface = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIidIXAudio2)) {
            AddRef();
            *ppvInterface = static_cast<IXAudio2*>(this);
            return S_OK;
        }
        return inner_->QueryInterface(riid, ppvInterface);
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refCount_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = refCount_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (next == 0u) {
            IXAudio2* inner = inner_;
            inner_ = nullptr;
            if (inner) {
                inner->Release();
            }
            delete this;
        }
        return next;
    }

    HRESULT STDMETHODCALLTYPE RegisterForCallbacks(IXAudio2EngineCallback* pCallback) override {
        return inner_->RegisterForCallbacks(pCallback);
    }

    void STDMETHODCALLTYPE UnregisterForCallbacks(IXAudio2EngineCallback* pCallback) override {
        inner_->UnregisterForCallbacks(pCallback);
    }

    HRESULT STDMETHODCALLTYPE CreateSourceVoice(
        IXAudio2SourceVoice** ppSourceVoice,
        const WAVEFORMATEX* pSourceFormat,
        UINT32 Flags,
        float MaxFrequencyRatio,
        IXAudio2VoiceCallback* pCallback,
        const XAUDIO2_VOICE_SENDS* pSendList,
        const XAUDIO2_EFFECT_CHAIN* pEffectChain) override {
        return inner_->CreateSourceVoice(
            ppSourceVoice, pSourceFormat, Flags, MaxFrequencyRatio, pCallback, pSendList, pEffectChain);
    }

    HRESULT STDMETHODCALLTYPE CreateSubmixVoice(
        IXAudio2SubmixVoice** ppSubmixVoice,
        UINT32 InputChannels,
        UINT32 InputSampleRate,
        UINT32 Flags,
        UINT32 ProcessingStage,
        const XAUDIO2_VOICE_SENDS* pSendList,
        const XAUDIO2_EFFECT_CHAIN* pEffectChain) override {
        return inner_->CreateSubmixVoice(
            ppSubmixVoice, InputChannels, InputSampleRate, Flags, ProcessingStage, pSendList, pEffectChain);
    }

    HRESULT STDMETHODCALLTYPE CreateMasteringVoice(
        IXAudio2MasteringVoice** ppMasteringVoice,
        UINT32 InputChannels,
        UINT32 InputSampleRate,
        UINT32 Flags,
        LPCWSTR szDeviceId,
        const XAUDIO2_EFFECT_CHAIN* pEffectChain,
        AUDIO_STREAM_CATEGORY StreamCategory) override {
        const UINT32 preferredRate = ResolvePreferredMasteringSampleRate();
        const UINT32 effectiveRate =
            (InputSampleRate == XAUDIO2_DEFAULT_SAMPLERATE && preferredRate != 0u)
                ? preferredRate
                : InputSampleRate;

        HRESULT hr = inner_->CreateMasteringVoice(
            ppMasteringVoice,
            InputChannels,
            effectiveRate,
            Flags,
            szDeviceId,
            pEffectChain,
            StreamCategory);
        if (FAILED(hr) && effectiveRate != InputSampleRate) {
            hr = inner_->CreateMasteringVoice(
                ppMasteringVoice,
                InputChannels,
                InputSampleRate,
                Flags,
                szDeviceId,
                pEffectChain,
                StreamCategory);
        }

        UINT32 actualCh = 0u;
        UINT32 actualRate = 0u;
        if (SUCCEEDED(hr) && ppMasteringVoice && *ppMasteringVoice) {
            XAUDIO2_VOICE_DETAILS vd{};
            (*ppMasteringVoice)->GetVoiceDetails(&vd);
            actualCh = vd.InputChannels;
            actualRate = vd.InputSampleRate;
        }
        PC_COMPAT_AUDIO_TRACE(
            "XAudio2_9.dll", "IXAudio2::CreateMasteringVoice",
            "reqCh=%u reqRate=%u effRate=%u actualCh=%u actualRate=%u cat=%d hr=0x%08lX",
            InputChannels,
            InputSampleRate,
            effectiveRate,
            actualCh,
            actualRate,
            static_cast<int>(StreamCategory),
            static_cast<unsigned long>(hr));
        return hr;
    }

    HRESULT STDMETHODCALLTYPE StartEngine() override {
        return inner_->StartEngine();
    }

    void STDMETHODCALLTYPE StopEngine() override {
        inner_->StopEngine();
    }

    HRESULT STDMETHODCALLTYPE CommitChanges(UINT32 OperationSet) override {
        return inner_->CommitChanges(OperationSet);
    }

    void STDMETHODCALLTYPE GetPerformanceData(XAUDIO2_PERFORMANCE_DATA* pPerfData) override {
        inner_->GetPerformanceData(pPerfData);
    }

    void STDMETHODCALLTYPE SetDebugConfiguration(
        const XAUDIO2_DEBUG_CONFIGURATION* pDebugConfiguration,
        void* pReserved) override {
        inner_->SetDebugConfiguration(pDebugConfiguration, pReserved);
    }

private:
    IXAudio2* inner_;
    std::atomic<ULONG> refCount_;
    pc_compat::audio_rt::AudioTimerResolutionLease timer_;
};

HRESULT WrapCreatedXAudio2(HRESULT hr, IXAudio2** ppXAudio2) noexcept {
    if (FAILED(hr) || !ppXAudio2 || !*ppXAudio2) {
        return hr;
    }
    IXAudio2* inner = *ppXAudio2;
    static const bool pinned = pc_compat::PinModuleContainingAddress(&gSelfModule);
    if (!pinned) {
        inner->Release();
        *ppXAudio2 = nullptr;
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }
    auto* wrapper = new (std::nothrow) XAudio2CompatWrapper(inner);
    if (!wrapper) {
        inner->Release();
        *ppXAudio2 = nullptr;
        return E_OUTOFMEMORY;
    }
    *ppXAudio2 = wrapper;
    return hr;
}

template <typename FnPtr, typename... Args>
HRESULT ForwardSystemXAudio2(FnPtr SystemXAudio2::* member, Args... args) noexcept {
    auto& sys = SystemXAudio2::Instance();
    if (!sys.EnsureLoaded() || !(sys.*member)) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }
    return (sys.*member)(args...);
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hInstance, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        gSelfModule = hInstance;
        DisableThreadLibraryCalls(hInstance);
    }
    return TRUE;
}

extern "C" {

HRESULT WINAPI Shim_XAudio2Create(IXAudio2** ppXAudio2, UINT32 Flags, XAUDIO2_PROCESSOR XAudio2Processor) {
    const HRESULT hr = ForwardSystemXAudio2(&SystemXAudio2::pXAudio2Create, ppXAudio2, Flags, XAudio2Processor);
    PC_COMPAT_AUDIO_TRACE("XAudio2_9.dll", "XAudio2Create ordinal=1",
                          "flags=0x%X proc=0x%X hr=0x%08lX",
                          Flags, XAudio2Processor, static_cast<unsigned long>(hr));
    return WrapCreatedXAudio2(hr, ppXAudio2);
}

HRESULT WINAPI Shim_XAudio2CreateV2_9(IXAudio2** ppXAudio2, UINT32 Flags, XAUDIO2_PROCESSOR XAudio2Processor) {
    return WrapCreatedXAudio2(
        ForwardSystemXAudio2(&SystemXAudio2::pXAudio2CreateV2_9, ppXAudio2, Flags, XAudio2Processor),
        ppXAudio2);
}

HRESULT WINAPI Shim_XAudio2CreateWithVersionInfo(
    IXAudio2** ppXAudio2,
    UINT32 Flags,
    XAUDIO2_PROCESSOR XAudio2Processor,
    DWORD ntddiVersion) {
    return WrapCreatedXAudio2(
        ForwardSystemXAudio2(&SystemXAudio2::pXAudio2CreateWithVersionInfo, ppXAudio2, Flags, XAudio2Processor, ntddiVersion),
        ppXAudio2);
}

HRESULT WINAPI Shim_XAudio2CreateWithSharedContexts(
    IXAudio2** ppXAudio2,
    UINT32 Flags,
    XAUDIO2_PROCESSOR XAudio2Processor,
    SHARED_SHAPE_CONTEXTS* pSharedContexts) {
    auto& sys = SystemXAudio2::Instance();
    if (!sys.EnsureLoaded()) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    if (!sys.pXAudio2CreateWithSharedContexts) {
        if (ppXAudio2) *ppXAudio2 = nullptr;
        return E_NOTIMPL;
    }
    return WrapCreatedXAudio2(
        sys.pXAudio2CreateWithSharedContexts(ppXAudio2, Flags, XAudio2Processor, pSharedContexts),
        ppXAudio2);
}

HRESULT WINAPI Shim_CreateAudioReverb(IUnknown** ppApo) {
    return ForwardSystemXAudio2(&SystemXAudio2::pCreateAudioReverb, ppApo);
}

HRESULT WINAPI Shim_CreateAudioReverbV2_8(IUnknown** ppApo) {
    return ForwardSystemXAudio2(&SystemXAudio2::pCreateAudioReverbV2_8, ppApo);
}

HRESULT WINAPI Shim_CreateAudioVolumeMeter(IUnknown** ppApo) {
    return ForwardSystemXAudio2(&SystemXAudio2::pCreateAudioVolumeMeter, ppApo);
}

HRESULT WINAPI Shim_CreateFX(REFCLSID clsid, IUnknown** pEffect, const void* pInitDat, UINT32 InitDataByteSize) {
    return ForwardSystemXAudio2(&SystemXAudio2::pCreateFX, clsid, pEffect, pInitDat, InitDataByteSize);
}

HRESULT WINAPI Shim_X3DAudioInitialize(UINT32 SpeakerChannelMask, float SpeedOfSound, BYTE* Instance) {
    return ForwardSystemXAudio2(&SystemXAudio2::pX3DAudioInitialize, SpeakerChannelMask, SpeedOfSound, Instance);
}

void WINAPI Shim_X3DAudioCalculate(
    const BYTE* Instance,
    const X3DAUDIO_LISTENER* pListener,
    const X3DAUDIO_EMITTER* pEmitter,
    UINT32 Flags,
    X3DAUDIO_DSP_SETTINGS* pDSPSettings) {
    auto& sys = SystemXAudio2::Instance();
    if (sys.EnsureLoaded() && sys.pX3DAudioCalculate) {
        sys.pX3DAudioCalculate(Instance, pListener, pEmitter, Flags, pDSPSettings);
    }
}

} // extern "C"
