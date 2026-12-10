#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <propvarutil.h>
#include <spatialaudioclient.h>
#include <xaudio2.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int gFailures = 0;

#define CHECK(cond, msg)                                                                        \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__);              \
            ++gFailures;                                                                        \
        }                                                                                       \
    } while (false)

using PFN_XAudio2Create = HRESULT(WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
using PFN_CreateApo = HRESULT(WINAPI*)(IUnknown**);
using PFN_X3DAudioInitialize = HRESULT(WINAPI*)(UINT32, float, BYTE*);

struct VoiceDoneCallback final : public IXAudio2VoiceCallback {
    HANDLE doneEvent = nullptr;
    explicit VoiceDoneCallback(HANDLE ev) noexcept : doneEvent(ev) {}
    void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) override {}
    void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnStreamEnd() override {
        if (doneEvent) SetEvent(doneEvent);
    }
    void STDMETHODCALLTYPE OnBufferStart(void*) override {}
    void STDMETHODCALLTYPE OnBufferEnd(void*) override {}
    void STDMETHODCALLTYPE OnLoopEnd(void*) override {}
    void STDMETHODCALLTYPE OnVoiceError(void*, HRESULT) override {}
};

struct SpatialCadenceResult {
    bool spatialAvailable = false;
    HRESULT activateHr = S_OK;
    UINT32 endpointRate = 0u;
    UINT32 ticks = 0u;
    UINT32 underruns = 0u;
    UINT32 mixQuanta = 0u;
};

// Reproduces a typical Scarlett 5.333 ms single-threaded spatial audio mixer loop:
// - Ring capacity = 1024 frames (4096 bytes/ch)
// - Mix quantum = 256 frames (1024 bytes/ch = 5.333 ms @ 48 kHz)
// - WaitForSingleObject(hSpatialEvent, 4) between quanta
// - At Spatial Audio event (~10 ms, 480 frames = 1920 B): skips buffer if 1920 >= bytesAvailable
SpatialCadenceResult RunSpatialAudioLoopSimulation(UINT32 targetTicks) {
    SpatialCadenceResult out{};
    IMMDeviceEnumerator* pEnum = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&pEnum))) || !pEnum) {
        return out;
    }
    IMMDevice* pDev = nullptr;
    if (FAILED(pEnum->GetDefaultAudioEndpoint(eRender, eConsole, &pDev)) || !pDev) {
        pEnum->Release();
        return out;
    }

    IAudioClient* pAc = nullptr;
    if (SUCCEEDED(pDev->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(&pAc))) && pAc) {
        WAVEFORMATEX* wfx = nullptr;
        if (SUCCEEDED(pAc->GetMixFormat(&wfx)) && wfx) {
            out.endpointRate = wfx->nSamplesPerSec;
            CoTaskMemFree(wfx);
        }
        pAc->Release();
    }

    ISpatialAudioClient* pSac = nullptr;
    if (FAILED(pDev->Activate(__uuidof(ISpatialAudioClient), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(&pSac))) || !pSac) {
        pDev->Release();
        pEnum->Release();
        return out;
    }

    IAudioFormatEnumerator* pFmtEnum = nullptr;
    WAVEFORMATEX* pFmt = nullptr;
    if (SUCCEEDED(pSac->GetSupportedAudioObjectFormatEnumerator(&pFmtEnum)) && pFmtEnum &&
        SUCCEEDED(pFmtEnum->GetFormat(0u, &pFmt)) && pFmt) {
        HANDLE hEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        SpatialAudioObjectRenderStreamActivationParams params{};
        params.ObjectFormat = pFmt;
        params.StaticObjectTypeMask = AudioObjectType_FrontLeft | AudioObjectType_FrontRight;
        params.Category = AudioCategory_GameEffects;
        params.EventHandle = hEv;

        PROPVARIANT pv{};
        PropVariantInit(&pv);
        pv.vt = VT_BLOB;
        pv.blob.cbSize = sizeof(params);
        pv.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

        ISpatialAudioObjectRenderStream* pStream = nullptr;
        out.activateHr = pSac->ActivateSpatialAudioStream(
            &pv, __uuidof(ISpatialAudioObjectRenderStream), reinterpret_cast<void**>(&pStream));
        if (SUCCEEDED(out.activateHr) && pStream) {
            out.spatialAvailable = true;
            if (SUCCEEDED(pStream->Start())) {
                constexpr UINT32 kRingCapBytes = 4096u; // 1024 samples * 4B
                constexpr UINT32 kQuantumBytes = 1024u; // 256 samples * 4B (5.333 ms)
                UINT32 availBytes = 2u * kQuantumBytes;

                UINT32 measuredTicks = 0u;
                constexpr UINT32 kWarmupTicks = 3u;
                while (measuredTicks < targetTicks + kWarmupTicks) {
                    if (kRingCapBytes - availBytes >= kQuantumBytes) {
                        availBytes += kQuantumBytes;
                        ++out.mixQuanta;
                    }
                    const DWORD w = WaitForSingleObject(hEv, 4u);
                    if (w == WAIT_OBJECT_0) {
                        UINT32 dyn = 0u;
                        UINT32 fc = 0u;
                        if (SUCCEEDED(pStream->BeginUpdatingAudioObjects(&dyn, &fc))) {
                            const UINT32 needBytes = fc * 4u;
                            ++measuredTicks;
                            if (needBytes >= availBytes) {
                                if (measuredTicks > kWarmupTicks) {
                                    ++out.underruns;
                                }
                            } else {
                                availBytes -= needBytes;
                            }
                            (void)pStream->EndUpdatingAudioObjects();
                        }
                    }
                }
                out.ticks = targetTicks;
                (void)pStream->Stop();
            }
            pStream->Release();
        }
        if (hEv) CloseHandle(hEv);
    }
    if (pFmtEnum) pFmtEnum->Release();
    pSac->Release();
    pDev->Release();
    pEnum->Release();
    return out;
}

void TestExportsAndOrdinals(HMODULE shim) {
    struct Expected {
        WORD ord;
        const char* name;
    };
    const Expected table[] = {
        {1u, "XAudio2Create"},
        {2u, "CreateAudioReverb"},
        {3u, "CreateAudioVolumeMeter"},
        {4u, "CreateFX"},
        {5u, "X3DAudioCalculate"},
        {6u, "X3DAudioInitialize"},
        {7u, "CreateAudioReverbV2_8"},
        {8u, "XAudio2CreateV2_9"},
        {9u, "XAudio2CreateWithVersionInfo"},
        {10u, "XAudio2CreateWithSharedContexts"},
    };
    for (const auto& e : table) {
        const FARPROC byName = GetProcAddress(shim, e.name);
        const FARPROC byOrd = GetProcAddress(shim, MAKEINTRESOURCEA(e.ord));
        CHECK(byName != nullptr, e.name);
        CHECK(byOrd != nullptr, "ordinal lookup");
        CHECK(byName == byOrd, "ordinal matches named export");
    }
}

void TestMasteringVoiceAndTiming(HMODULE shim) {
    const auto fnCreate = reinterpret_cast<PFN_XAudio2Create>(GetProcAddress(shim, MAKEINTRESOURCEA(1)));
    CHECK(fnCreate != nullptr, "XAudio2Create ordinal #1 resolved");
    if (!fnCreate) return;

    // 1. Test Bink2Scarlett's exact call: XAudio2Create(0x400, 1) + CreateMasteringVoice(0, 0)
    IXAudio2* xa = nullptr;
    HRESULT hr = fnCreate(&xa, 0x400u, 1u);
    CHECK(SUCCEEDED(hr) && xa != nullptr, "XAudio2Create(0x400, 1) succeeded");
    if (SUCCEEDED(hr) && xa) {
        constexpr IID kIidIXAudio2 = {
            0x2B02E3CFu, 0x2E0Bu, 0x4EC3u,
            {0xBEu, 0x45u, 0x1Bu, 0x2Au, 0x3Fu, 0xE7u, 0x21u, 0x0Du}
        };
        IXAudio2* qiPtr = nullptr;
        CHECK(SUCCEEDED(xa->QueryInterface(kIidIXAudio2, reinterpret_cast<void**>(&qiPtr))) && qiPtr == xa,
              "QueryInterface(IID_IXAudio2) preserves wrapper");
        if (qiPtr) qiPtr->Release();

        IXAudio2MasteringVoice* mv = nullptr;
        hr = xa->CreateMasteringVoice(
            &mv,
            XAUDIO2_DEFAULT_CHANNELS,
            XAUDIO2_DEFAULT_SAMPLERATE,
            0u,
            nullptr,
            nullptr,
            AudioCategory_GameEffects);
        CHECK(SUCCEEDED(hr) && mv != nullptr, "CreateMasteringVoice(0, 0) succeeded");
        if (SUCCEEDED(hr) && mv) {
            XAUDIO2_VOICE_DETAILS vd{};
            mv->GetVoiceDetails(&vd);
            std::printf("[XAudio2_9 Test] MasteringVoice(0,0) -> ch=%u rate=%u\n",
                        vd.InputChannels, vd.InputSampleRate);
            CHECK(vd.InputSampleRate == 48000u, "MasteringVoice normalized to 48000 Hz");

            // 2. Live 48 kHz sine timing test (240 ms at -42 dBFS)
            constexpr UINT32 kRate = 48000u;
            constexpr UINT32 kChannels = 2u;
            constexpr UINT32 kFrames = kRate * 240u / 1000u;
            WAVEFORMATEX wf{};
            wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            wf.nChannels = kChannels;
            wf.nSamplesPerSec = kRate;
            wf.wBitsPerSample = 32u;
            wf.nBlockAlign = static_cast<WORD>(kChannels * sizeof(float));
            wf.nAvgBytesPerSec = kRate * wf.nBlockAlign;

            HANDLE hDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            VoiceDoneCallback cb(hDone);
            IXAudio2SourceVoice* sv = nullptr;
            hr = xa->CreateSourceVoice(&sv, &wf, 0u, XAUDIO2_DEFAULT_FREQ_RATIO, &cb, nullptr, nullptr);
            CHECK(SUCCEEDED(hr) && sv != nullptr, "CreateSourceVoice(48kHz stereo float) succeeded");
            if (SUCCEEDED(hr) && sv) {
                std::vector<float> pcm(static_cast<size_t>(kFrames) * kChannels, 0.0f);
                constexpr double kTwoPi = 6.2831853071795864769;
                for (UINT32 i = 0u; i < kFrames; ++i) {
                    const float s = static_cast<float>(0.008 * std::sin(kTwoPi * 440.0 * static_cast<double>(i) / 48000.0));
                    pcm[i * 2u] = s;
                    pcm[i * 2u + 1u] = s;
                }
                XAUDIO2_BUFFER buf{};
                buf.Flags = XAUDIO2_END_OF_STREAM;
                buf.AudioBytes = static_cast<UINT32>(pcm.size() * sizeof(float));
                buf.pAudioData = reinterpret_cast<const BYTE*>(pcm.data());

                LARGE_INTEGER freq{}, t0{}, t1{};
                QueryPerformanceFrequency(&freq);
                CHECK(SUCCEEDED(sv->SubmitSourceBuffer(&buf)), "SubmitSourceBuffer succeeded");
                QueryPerformanceCounter(&t0);
                CHECK(SUCCEEDED(sv->Start(0u)), "SourceVoice::Start succeeded");
                const DWORD waitRes = WaitForSingleObject(hDone, 1000u);
                QueryPerformanceCounter(&t1);
                const double elapsedMs =
                    static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
                std::printf("[XAudio2_9 Test] 240ms @ 48kHz playback elapsed=%.2fms (wait=%lu)\n",
                            elapsedMs, static_cast<unsigned long>(waitRes));
                CHECK(waitRes == WAIT_OBJECT_0, "48kHz buffer completed on time");
                CHECK(elapsedMs >= 190.0 && elapsedMs <= 340.0, "48kHz playback duration within 1.0x tolerance");
                sv->DestroyVoice();
            }
            if (hDone) CloseHandle(hDone);
            mv->DestroyVoice();
        }
        xa->Release();
    }

    // 3. Forwarded FX / X3DAudio smoke checks
    const auto fnVol = reinterpret_cast<PFN_CreateApo>(GetProcAddress(shim, "CreateAudioVolumeMeter"));
    const auto fnRev = reinterpret_cast<PFN_CreateApo>(GetProcAddress(shim, "CreateAudioReverb"));
    const auto fnX3d = reinterpret_cast<PFN_X3DAudioInitialize>(GetProcAddress(shim, "X3DAudioInitialize"));
    IUnknown* apo = nullptr;
    CHECK(fnVol && SUCCEEDED(fnVol(&apo)) && apo != nullptr, "CreateAudioVolumeMeter forwarded");
    if (apo) { apo->Release(); apo = nullptr; }
    CHECK(fnRev && SUCCEEDED(fnRev(&apo)) && apo != nullptr, "CreateAudioReverb forwarded");
    if (apo) { apo->Release(); apo = nullptr; }
    BYTE x3dHandle[20]{};
    CHECK(fnX3d && SUCCEEDED(fnX3d(0x3u, 343.5f, x3dHandle)), "X3DAudioInitialize forwarded");
}

void TestSharedTimerLease(HMODULE shim) {
    if (GetModuleHandleW(L"AcpHal.dll")) {
        CHECK(false, "standalone XAudio2 did not load AcpHal");
        return;
    }
    const HMODULE provider = LoadLibraryW(L"timer_fixture\\AcpHal.dll");
    CHECK(provider != nullptr, "loaded timer provider fixture");
    if (!provider) return;

    using CountTimerCalls = uint32_t(WINAPI*)(BOOL releases);
    const auto count = reinterpret_cast<CountTimerCalls>(GetProcAddress(provider, "PcCompatTestTimerCalls"));
    const auto create = reinterpret_cast<PFN_XAudio2Create>(GetProcAddress(shim, "XAudio2Create"));
    if (!count || !create) {
        CHECK(false, "resolved fixture counter and XAudio2Create");
        FreeLibrary(provider);
        return;
    }

    IXAudio2* engines[3]{};
    for (IXAudio2*& engine : engines) {
        CHECK(SUCCEEDED(create(&engine, 0u, XAUDIO2_DEFAULT_PROCESSOR)) && engine,
              "created an XAudio2 engine with timer provider available");
    }
    CHECK(count(FALSE) == 3u && count(TRUE) == 0u, "each live engine consulted the shared lease provider");
    CHECK(FreeLibrary(provider), "released the test's provider reference before freeing engines");
    const bool retained = GetModuleHandleW(L"AcpHal.dll") == provider;
    CHECK(retained, "callback provider remains resident for outstanding leases");
    for (IXAudio2* engine : engines) {
        if (engine) engine->Release();
    }
    if (retained) {
        CHECK(count(TRUE) == 2u, "only the two successful timer acquisitions were released");
    }
}

} // namespace

int main() {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    CHECK(SUCCEEDED(hrCom), "CoInitializeEx succeeded");

    // Phase 1: Baseline Spatial Audio loop BEFORE loading shim (default Windows 15.6ms timer)
    const SpatialCadenceResult before = RunSpatialAudioLoopSimulation(30u);
    std::printf("[Spatial Cadence BEFORE 1ms timer] avail=%d epRate=%u hr=0x%08lX ticks=%u underruns=%u mixQuanta=%u\n",
                before.spatialAvailable ? 1 : 0,
                before.endpointRate,
                static_cast<unsigned long>(before.activateHr),
                before.ticks,
                before.underruns,
                before.mixQuanta);

    // Phase 2: Load our local XAudio2_9.dll shim (from current build dir)
    HMODULE shim = LoadLibraryW(L"XAudio2_9.dll");
    CHECK(shim != nullptr, "LoadLibraryW(XAudio2_9.dll) succeeded");
    if (shim) {
        TestExportsAndOrdinals(shim);
        TestMasteringVoiceAndTiming(shim);

        // Hold an engine reference throughout the cadence test. Releasing the final
        // IXAudio2 reference also releases the shim's timer request.
        const auto create = reinterpret_cast<PFN_XAudio2Create>(GetProcAddress(shim, "XAudio2Create"));
        IXAudio2* cadenceEngine = nullptr;
        CHECK(create && SUCCEEDED(create(&cadenceEngine, 0u, XAUDIO2_DEFAULT_PROCESSOR)) && cadenceEngine,
              "Created a live engine for the 1ms timer cadence test");
        const SpatialCadenceResult after = cadenceEngine ? RunSpatialAudioLoopSimulation(30u) : SpatialCadenceResult{};
        if (cadenceEngine) cadenceEngine->Release();
        std::printf("[Spatial Cadence AFTER  1ms timer] avail=%d epRate=%u hr=0x%08lX ticks=%u underruns=%u mixQuanta=%u\n",
                    after.spatialAvailable ? 1 : 0,
                    after.endpointRate,
                    static_cast<unsigned long>(after.activateHr),
                    after.ticks,
                    after.underruns,
                    after.mixQuanta);
        if (after.spatialAvailable) {
            CHECK(after.underruns == 0u, "Zero Spatial Audio underruns with 1ms timer active");
            CHECK(after.mixQuanta >= 56u, "1ms timer sustains full 48kHz mix quanta throughput");
            if (before.spatialAvailable) {
                CHECK(after.underruns <= before.underruns, "1ms timer underruns <= baseline underruns");
            }
        }
        TestSharedTimerLease(shim);
        FreeLibrary(shim);
    }

    CoUninitialize();
    if (gFailures == 0) {
        std::printf("ALL XAUDIO2_9 + SPATIAL CADENCE TESTS PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "TOTAL FAILURES: %d\n", gFailures);
    return 1;
}
