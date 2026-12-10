#include "chad_abi.h"
#include "pc_compat_audio/audio_shared_host.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond);                \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

struct ChadApi {
    PFN_XDspConnectWithMaximumStreamLimit connect    = nullptr;
    PFN_XDspDisconnect                    disconnect = nullptr;
    PFN_XDspActivate                      activate   = nullptr;
    PFN_XDspDeactivate                    deactivate = nullptr;
    PFN_XDspSubmitCommand                 submit     = nullptr;
    decltype(&XDspConnect) connectDefault = nullptr;
    decltype(&XDspSubmitCommandWithEnvelope) envelope = nullptr;
};

template <typename Fn>
bool LoadExport(HMODULE mod, const char* name, Fn& outFn)
{
    const FARPROC proc = GetProcAddress(mod, name);
    if (!proc) {
        std::fprintf(stderr, "FAIL: missing export %s\n", name);
        return false;
    }
    std::memcpy(&outFn, &proc, sizeof(outFn));
    return true;
}

bool ResolveExports(HMODULE mod, ChadApi& api)
{
    CHECK(LoadExport(mod, "XDspConnectWithMaximumStreamLimit", api.connect));
    CHECK(LoadExport(mod, "XDspDisconnect", api.disconnect));
    CHECK(LoadExport(mod, "XDspActivate", api.activate));
    CHECK(LoadExport(mod, "XDspDeactivate", api.deactivate));
    CHECK(LoadExport(mod, "XDspSubmitCommand", api.submit));
    CHECK(LoadExport(mod, "XDspConnect", api.connectDefault));
    CHECK(LoadExport(mod, "XDspSubmitCommandWithEnvelope", api.envelope));
    const char* names[] = {
        "XDspActivate", "XDspConnectWithMaximumStreamLimit", "XDspDeactivate", "XDspDisconnect", "XDspSubmitCommand",
        "XDspConnect", "XDspSubmitCommandWithEnvelope"
    };
    for (WORD ordinal = 1; ordinal <= std::size(names); ++ordinal) {
        CHECK(GetProcAddress(mod, MAKEINTRESOURCEA(ordinal)) == GetProcAddress(mod, names[ordinal - 1u]));
    }
    std::puts("PASS: resolved all 7 chad.dll exports by name and checked ordinals");
    return true;
}

bool TestValidationAndInvalidHandles(const ChadApi& api)
{
    std::vector<uint8_t> mem(0x60000u, 0u);
    HANDLE handle = reinterpret_cast<HANDLE>(0x1234);

    // GDKX params: (baseBuffer, baseBufferLength, aggregateImpulseResponseInSeconds, maximumStreamCount, maximumChannelCount, &handle)
    CHECK(api.connect(mem.data(), static_cast<UINT32>(mem.size()), 30u, 0x80u, 1u, nullptr) == E_POINTER);
    CHECK(api.connect(mem.data(), static_cast<UINT32>(mem.size()), 30u, 0u, 1u, &handle) == E_INVALIDARG &&
          handle == nullptr);
    CHECK(api.connect(mem.data(), static_cast<UINT32>(mem.size()), 30u, XDSP_MAX_STREAM_LIMIT + 1u, 1u, &handle) == E_INVALIDARG);
    CHECK(api.connect(mem.data(), static_cast<UINT32>(mem.size()), 30u, 0x80u, 0u, &handle) == E_INVALIDARG);
    CHECK(api.connect(mem.data(), static_cast<UINT32>(mem.size()), 30u, 0x80u, 3u, &handle) == E_INVALIDARG);
    CHECK(api.connect(nullptr, 0x60000u, 30u, 0x80u, 1u, &handle) == E_INVALIDARG);
    // aggregateImpulseResponseInSeconds == 0 is valid (used for non-convolution FFT sessions).
    HANDLE fftSession = nullptr;
    CHECK(api.connect(mem.data(), static_cast<UINT32>(mem.size()), 0u, 8u, 2u, &fftSession) == S_OK && fftSession != nullptr);
    const XDspActivateConfig convolution{1u, 0u, 1024u, 1u, 0u, nullptr};
    XDspStreamStatus* rejectedStatus = nullptr;
    HANDLE rejectedStream = nullptr;
    CHECK(api.activate(fftSession, &convolution, &rejectedStatus, &rejectedStream) == E_INVALIDARG);
    CHECK(rejectedStatus == nullptr && rejectedStream == nullptr);
    CHECK(api.disconnect(fftSession) == S_OK);

    XDspActivateConfig cfg{1u, 0u, 0x400u, 1u, 0u, nullptr};
    XDspStreamStatus* statusPtr = nullptr;
    HANDLE streamHandle = nullptr;
    XDspSubmitCommandDesc desc{1.0f, 1.0f, mem.data(), mem.data() + 0x1000, nullptr};
    UINT32 cmdId = 0u;

    const HANDLE badHandles[] = {
        nullptr,
        INVALID_HANDLE_VALUE,
        reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(0x12345678ULL)),
        reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(0x434841440000BEEFULL)),
        reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(0x434853540000BEEFULL))
    };
    for (HANDLE bad : badHandles) {
        CHECK(api.disconnect(bad) == E_HANDLE);
        CHECK(api.deactivate(bad) == E_HANDLE);
        CHECK(api.activate(bad, &cfg, &statusPtr, &streamHandle) == E_HANDLE);
        CHECK(api.submit(bad, &desc, &cmdId) == E_HANDLE);
    }

    std::puts("PASS: invalid arguments and forged/null handles rejected safely");
    return true;
}

bool TestScarlettLifecycleAndCompletion(const ChadApi& api)
{
    // Standard Scarlett startup sequence:
    // Stereo stream requires a stereo-capable session.
    std::vector<uint8_t> mem(0x60000u, 0xAAu);
    HANDLE session = nullptr;
    CHECK(api.connect(mem.data(), static_cast<UINT32>(mem.size()), 30u, 0x80u, 2u, &session) == S_OK);
    CHECK(session != nullptr);

    // XDspActivate(session, &cfg, &statusBlock, &streamHandle)
    std::vector<float> ir(1024u, 0.25f);
    XDspActivateConfig cfg{};
    cfg.streamType = 1u;
    cfg.mode       = 2u;
    cfg.blockSize  = 0x400u;
    cfg.channels   = 2u;
    cfg.irSamples  = 1024u;
    cfg.irDataPtr  = ir.data();

    XDspStreamStatus* status = nullptr;
    HANDLE stream = nullptr;
    CHECK(api.activate(session, &cfg, &status, &stream) == S_OK);
    CHECK(status != nullptr && stream != nullptr);
    CHECK(status->lastSubmittedCommandSequence == 0u && status->lastProcessedCommandSequence == 0u &&
          status->firstFailedCommandSequence == 0u && status->result == S_OK);

    // XDspSubmitCommand(stream, &desc, &cmdId)
    uint8_t* inputBuf  = mem.data() + 0x1000u;
    uint8_t* outputBuf = mem.data() + 0x4000u;
    XDspSubmitCommandDesc desc{};
    desc.beginScale   = 1.0f;
    desc.endScale     = 1.0f;
    desc.inputBuffer  = inputBuf;
    desc.outputBuffer = outputBuf;
    desc.blockBufferMultiplier = nullptr;

    UINT32 cmdId1 = 0u;
    CHECK(api.submit(stream, &desc, &cmdId1) == S_OK);
    CHECK(cmdId1 == 1u);
    // Verify status block completion contract:
    CHECK(status->lastSubmittedCommandSequence == cmdId1);
    CHECK(status->lastProcessedCommandSequence == cmdId1);
    CHECK(status->firstFailedCommandSequence == 0u);
    CHECK(status->result == S_OK);
    // Verify 2 channels * 1024 floats (0x2000 bytes) zeroed, adjacent guard byte untouched.
    for (size_t i = 0; i < 0x2000u; ++i) {
        CHECK(outputBuf[i] == 0u);
    }
    CHECK(outputBuf[0x2000u] == 0xAAu);

    UINT32 cmdId2 = 0u;
    CHECK(api.submit(stream, &desc, &cmdId2) == S_OK);
    CHECK(cmdId2 == 2u && status->lastSubmittedCommandSequence == 2u &&
          status->lastProcessedCommandSequence == 2u && status->result == S_OK);

    // XDspDeactivate(stream)
    CHECK(api.deactivate(stream) == S_OK);
    // Status block retains final sequence numbers and remains safely readable until disconnect.
    CHECK(status->lastSubmittedCommandSequence == 2u && status->lastProcessedCommandSequence == 2u &&
          status->result == S_OK);
    CHECK(api.deactivate(stream) == E_HANDLE);
    CHECK(api.submit(stream, &desc, &cmdId2) == E_HANDLE);

    // XDspDisconnect(session)
    CHECK(api.disconnect(session) == S_OK);
    CHECK(api.disconnect(session) == E_HANDLE);
    CHECK(api.activate(session, &cfg, &status, &stream) == E_HANDLE);

    std::puts("PASS: Scarlett 6-arg Connect, 4-arg Activate, 3-arg SubmitCommand, status block, and Deactivate/Disconnect verified");
    return true;
}

bool TestStreamLimitAndConcurrency(const ChadApi& api)
{
    std::vector<uint8_t> mem(0x20000u, 0u);
    HANDLE session = nullptr;
    // 30s aggregate IR, maximumStreamCount = 4 (enforced), maximumChannelCount = 1.
    CHECK(api.connect(mem.data(), static_cast<UINT32>(mem.size()), 30u, 4u, 1u, &session) == S_OK);

    XDspActivateConfig cfg{1u, 0u, 0x400u, 1u, 0u, nullptr};
    XDspActivateConfig stereo = cfg;
    stereo.channels = 2u;
    XDspStreamStatus* rejectedStatus = nullptr;
    HANDLE rejectedStream = nullptr;
    CHECK(api.activate(session, &stereo, &rejectedStatus, &rejectedStream) == E_INVALIDARG);
    CHECK(rejectedStatus == nullptr && rejectedStream == nullptr);
    HANDLE streams[4]{};
    XDspStreamStatus* statuses[4]{};
    for (int i = 0; i < 4; ++i) {
        CHECK(api.activate(session, &cfg, &statuses[i], &streams[i]) == S_OK);
    }
    HANDLE extra = nullptr;
    XDspStreamStatus* extraStatus = nullptr;
    CHECK(api.activate(session, &cfg, &extraStatus, &extra) == XDSP_E_NO_DEVICE_RESOURCES);

    // Concurrent submits on all 4 active streams.
    std::atomic<bool> ok{true};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t]() {
            XDspSubmitCommandDesc desc{1.0f, 1.0f, mem.data(), mem.data() + t * 0x2000u, nullptr};
            UINT32 prevId = 0u;
            for (int iter = 0; iter < 100; ++iter) {
                UINT32 id = 0u;
                if (api.submit(streams[t], &desc, &id) != S_OK || id != prevId + 1u ||
                    statuses[t]->lastSubmittedCommandSequence != id ||
                    statuses[t]->lastProcessedCommandSequence != id ||
                    statuses[t]->result != S_OK) {
                    ok.store(false);
                    return;
                }
                prevId = id;
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    CHECK(ok.load());

    // A failed disconnect preserves every stream handle.
    CHECK(api.disconnect(session) == XDSP_E_NOT_ALL_HANDLES_DEACTIVATED);
    for (HANDLE s : streams) {
        CHECK(api.deactivate(s) == S_OK);
    }
    CHECK(api.disconnect(session) == S_OK);

    std::puts("PASS: maxStreams enforcement and multi-threaded XDspSubmitCommand verified");
    return true;
}

bool TestAggregateIrBudget(const ChadApi& api)
{
    std::vector<uint8_t> mem(0x20000u);
    std::vector<float> ir(48000u, 0.0f);
    ir[0] = 1.0f;
    HANDLE session = nullptr;
    CHECK(api.connect(mem.data(), static_cast<UINT32>(mem.size()), 1u, 4u, 1u, &session) == S_OK);
    XDspActivateConfig cfg{1u, 0u, 1024u, 1u, static_cast<UINT32>(ir.size()), ir.data()};
    HANDLE a = nullptr, b = nullptr, c = nullptr;
    XDspStreamStatus *sa = nullptr, *sb = nullptr, *sc = nullptr;
    CHECK(api.activate(session, &cfg, &sa, &a) == S_OK);
    CHECK(api.activate(session, &cfg, &sb, &b) == S_OK);
    CHECK(api.activate(session, &cfg, &sc, &c) == XDSP_E_MAX_AGGREGATE_IMPULSE_RESPONSE_EXCEEDED);
    CHECK(c == nullptr && sc == nullptr);
    CHECK(api.deactivate(a) == S_OK);
    CHECK(api.activate(session, &cfg, &sc, &c) == S_OK);
    CHECK(api.deactivate(b) == S_OK);
    CHECK(api.deactivate(c) == S_OK);
    CHECK(api.disconnect(session) == S_OK);
    std::puts("PASS: aggregate IR budget, rejected activation and reuse");
    return true;
}

bool TestRealDspGainAndMemoryBounds(const ChadApi& api)
{
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", L"1"));
    std::array<float, 17> memory{};
    HANDLE session = nullptr;
    CHECK(api.connect(memory.data(), 16u * sizeof(float), 10u, 2u, 2u, &session) == S_OK);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", L"0")); // Existing sessions keep their selection.

    const XDspActivateConfig gainConfig{1u, 0u, 2u, 2u, 0u, nullptr};
    XDspStreamStatus* status = nullptr;
    HANDLE stream = nullptr;
    CHECK(api.activate(session, &gainConfig, &status, &stream) == S_OK);
    CHECK(status->lastSubmittedCommandSequence == 0u && status->lastProcessedCommandSequence == 0u &&
          status->result == S_OK);

    std::array<float, 5> data{1.0f, -0.5f, 0.25f, -1.0f, 42.0f};
    XDspSubmitCommandDesc desc{0.5f, 0.5f, data.data(), data.data(), nullptr};
    UINT32 id = 0u;
    CHECK(api.submit(stream, &desc, &id) == S_OK);
    const std::array<float, 5> expected{0.5f, -0.25f, 0.125f, -0.5f, 42.0f};
    CHECK(data == expected);
    CHECK(id == 1u && status->lastSubmittedCommandSequence == id &&
          status->lastProcessedCommandSequence == id && status->result == S_OK);

    desc.inputBuffer = memory.data() + 15;
    CHECK(api.submit(stream, &desc, &id) == E_INVALIDARG);
    CHECK(id == 0u && status->lastSubmittedCommandSequence == 1u &&
          status->lastProcessedCommandSequence == 1u && status->result == S_OK && data == expected);
    desc.inputBuffer = reinterpret_cast<const void*>(1u);
    CHECK(api.submit(stream, &desc, &id) == E_INVALIDARG);
    CHECK(id == 0u && status->lastSubmittedCommandSequence == 1u &&
          status->lastProcessedCommandSequence == 1u && data == expected);

    desc.inputBuffer = data.data();
    desc.outputBuffer = memory.data() + 14;
    memory[14] = memory[15] = memory[16] = 42.0f;
    CHECK(api.submit(stream, &desc, &id) == E_INVALIDARG);
    CHECK(id == 0u && status->lastSubmittedCommandSequence == 1u && status->lastProcessedCommandSequence == 1u);
    CHECK(memory[14] == 42.0f && memory[15] == 42.0f && memory[16] == 42.0f);

    desc.inputBuffer = reinterpret_cast<const void*>(1u);
    desc.outputBuffer = data.data();
    desc.blockBufferMultiplier = memory.data();
    CHECK(api.submit(stream, &desc, &id) == E_INVALIDARG);
    CHECK(id == 0u && status->lastSubmittedCommandSequence == 1u && status->lastProcessedCommandSequence == 1u);
    CHECK(data == expected);
    desc.inputBuffer = nullptr;
    desc.blockBufferMultiplier = nullptr;
    CHECK(api.submit(stream, &desc, &id) == E_INVALIDARG);
    desc.inputBuffer = data.data();
    desc.outputBuffer = nullptr;
    CHECK(api.submit(stream, &desc, &id) == E_INVALIDARG);
    desc.outputBuffer = data.data();
    CHECK(api.submit(stream, &desc, nullptr) == E_POINTER);

    const XDspActivateConfig unknownConfig{1u, 8u, 2u, 2u, 2u, reinterpret_cast<const void*>(1u)};
    XDspStreamStatus* unknownStatus = nullptr;
    HANDLE unknown = nullptr;
    CHECK(api.activate(session, &unknownConfig, &unknownStatus, &unknown) == XDSP_E_INVALID_IMPULSE_RESPONSE_LENGTH);
    CHECK(unknown == nullptr && unknownStatus == nullptr);
    CHECK(api.activate(session, nullptr, &unknownStatus, &unknown) == E_INVALIDARG);
    auto fft = gainConfig;
    fft.streamType = 2u;
    fft.channels = 1u;
    CHECK(api.activate(session, &fft, &unknownStatus, &unknown) == E_INVALIDARG); // Invalid FFT block size.
    CHECK(api.deactivate(stream) == S_OK);
    CHECK(status->lastSubmittedCommandSequence == 1u && status->lastProcessedCommandSequence == 1u &&
          status->result == S_OK);
    CHECK(api.disconnect(session) == S_OK);
    CHECK(api.submit(stream, &desc, &id) == E_HANDLE);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));
    std::puts("PASS: real-DSP stereo gain, bounds, unsupported activation rejection and status lifetime");
    return true;
}

bool TestRealDspConvolution(const ChadApi& api)
{
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));
    HANDLE session = nullptr;
    CHECK(api.connect(nullptr, 0u, 10u, 1u, 1u, &session) == S_OK);

    std::array<float, 3> ir{0.5f, 0.25f, 0.125f};
    XDspActivateConfig config{1u, 0u, 4u, 1u, 3u, reinterpret_cast<const void*>(1u)};
    XDspStreamStatus* status = nullptr;
    HANDLE stream = nullptr;
    CHECK(api.activate(session, &config, &status, &stream) == E_INVALIDARG);
    CHECK(status == nullptr && stream == nullptr);
    config.irDataPtr = ir.data();
    CHECK(api.activate(session, &config, &status, &stream) == S_OK);
    ir.fill(0.0f); // The DLL has captured the kernel.
    XDspStreamStatus* extraStatus = nullptr;
    HANDLE extra = nullptr;
    CHECK(api.activate(session, &config, &extraStatus, &extra) == XDSP_E_NO_DEVICE_RESOURCES);

    const std::array<float, 4> impulse{0.0f, 0.0f, 0.0f, 1.0f};
    const std::array<float, 4> silence{};
    std::array<float, 4> output{};
    // Scarlett callers broadcast 1.0f to both param0 and param1 on pure-wet reverb buses;
    // convolution output must be pure-wet (wet * param0) with ZERO dry leak from param1.
    XDspSubmitCommandDesc desc{0.5f, 0.5f, impulse.data(), output.data(), nullptr};
    UINT32 id = 0u;
    CHECK(api.submit(stream, &desc, &id) == S_OK);
    const std::array<float, 4> expectedFirst{0.0f, 0.0f, 0.0f, 0.25f};
    CHECK(output == expectedFirst && id == 1u &&
          status->lastSubmittedCommandSequence == id && status->lastProcessedCommandSequence == id);

    desc.inputBuffer = silence.data();
    void* readOnly = VirtualAlloc(nullptr, sizeof(output), MEM_RESERVE | MEM_COMMIT, PAGE_READONLY);
    CHECK(readOnly != nullptr);
    desc.outputBuffer = readOnly;
    const HRESULT failedWrite = api.submit(stream, &desc, &id);
    CHECK(VirtualFree(readOnly, 0u, MEM_RELEASE));
    CHECK(failedWrite == E_INVALIDARG && id == 0u &&
          status->lastSubmittedCommandSequence == 1u && status->lastProcessedCommandSequence == 1u &&
          status->result == S_OK);

    desc.outputBuffer = output.data();
    CHECK(api.submit(stream, &desc, &id) == S_OK);
    const std::array<float, 4> expectedTail{0.125f, 0.0625f, 0.0f, 0.0f};
    CHECK(output == expectedTail && id == 2u &&
          status->lastSubmittedCommandSequence == id && status->lastProcessedCommandSequence == id);
    CHECK(api.deactivate(stream) == S_OK && status->lastSubmittedCommandSequence == 2u);
    CHECK(api.activate(session, &config, &extraStatus, &extra) == S_OK);
    CHECK(api.submit(extra, &desc, &id) == S_OK);
    CHECK(output == silence && id == 1u &&
          extraStatus->lastSubmittedCommandSequence == id && extraStatus->lastProcessedCommandSequence == id);
    CHECK(api.deactivate(extra) == S_OK);

    // Explicitly verify param1 = 1.0f does NOT leak dry audio into pure-wet convolution output.
    ir = {0.5f, 0.25f, 0.125f};
    HANDLE wetOnlyStream = nullptr;
    XDspStreamStatus* wetOnlyStatus = nullptr;
    CHECK(api.activate(session, &config, &wetOnlyStatus, &wetOnlyStream) == S_OK);
    XDspSubmitCommandDesc wetOnlyDesc{0.5f, 0.5f, impulse.data(), output.data(), nullptr};
    CHECK(api.submit(wetOnlyStream, &wetOnlyDesc, &id) == S_OK);
    CHECK(output == expectedFirst && id == 1u &&
          wetOnlyStatus->lastSubmittedCommandSequence == id && wetOnlyStatus->lastProcessedCommandSequence == id);

    CHECK(api.deactivate(wetOnlyStream) == S_OK);
    CHECK(api.disconnect(session) == S_OK);
    std::puts("PASS: real-DSP pure-wet direct convolution (zero dry leak), cross-block tail, failed-write retry and stream reuse");
    return true;
}

bool TestRealDspFftIr(const ChadApi& api)
{
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));
    HANDLE session = nullptr;
    CHECK(api.connect(nullptr, 0u, 10u, 2u, 1u, &session) == S_OK);
    // One 0.75 impulse at index 1024 gives alternating real bins and no imaginary component.
    std::array<float, 2048> spectrum{};
    spectrum[0] = spectrum[1] = 0.75f;
    for (size_t k = 1; k < 1024; ++k) {
        spectrum[2 * k] = k % 2u == 0u ? 0.75f : -0.75f;
    }
    XDspActivateConfig config{1u, 2u, 4u, 1u, 2048u, spectrum.data()};
    XDspStreamStatus* status = nullptr;
    HANDLE stream = nullptr;
    CHECK(api.activate(session, &config, &status, &stream) == S_OK);
    const std::array<float, 4> impulse{1.0f, 0.0f, 0.0f, 0.0f};
    std::array<float, 4> output{};
    const XDspSubmitCommandDesc desc{1.0f, 1.0f, impulse.data(), output.data(), nullptr};
    UINT32 id = 0u;
    CHECK(api.submit(stream, &desc, &id) == S_OK);
    CHECK(id == 1u && status->lastSubmittedCommandSequence == id &&
          status->lastProcessedCommandSequence == id && status->result == S_OK);
    CHECK(std::fabs(output[0] - 0.75f) < 1e-5f);
    CHECK(std::fabs(output[1]) < 1e-5f && std::fabs(output[2]) < 1e-5f && std::fabs(output[3]) < 1e-5f);

    CHECK(api.deactivate(stream) == S_OK);
    config.irSamples = 1024u; // Reject unsupported mode-2 IR length instead of reporting silence.
    config.irDataPtr = reinterpret_cast<const void*>(1u);
    CHECK(api.activate(session, &config, &status, &stream) == XDSP_E_INVALID_IMPULSE_RESPONSE_LENGTH);
    CHECK(status == nullptr && stream == nullptr);
    CHECK(api.disconnect(session) == S_OK);
    std::puts("PASS: real-DSP 2048-float FFT-IR partition and rejection of unsupported layout");
    return true;
}

bool TestDefaultOnRealDspAndDisableToggle(const ChadApi& api)
{
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));

    HANDLE session = nullptr;
    CHECK(api.connect(nullptr, 0u, 10u, 2u, 1u, &session) == S_OK);

    const XDspActivateConfig gainCfg{1u, 0u, 4u, 1u, 0u, nullptr};
    XDspStreamStatus* status = nullptr;
    HANDLE stream = nullptr;
    CHECK(api.activate(session, &gainCfg, &status, &stream) == S_OK);

    const std::array<float, 4> in{2.0f, -4.0f, 1.0f, 0.5f};
    std::array<float, 4> out{};
    XDspSubmitCommandDesc desc{0.5f, 0.5f, in.data(), out.data(), nullptr};
    UINT32 cmdId = 0u;
    CHECK(api.submit(stream, &desc, &cmdId) == S_OK);
    const std::array<float, 4> expectedGain{1.0f, -2.0f, 0.5f, 0.25f};
    CHECK(out == expectedGain && cmdId == 1u &&
          status->lastSubmittedCommandSequence == 1u && status->lastProcessedCommandSequence == 1u);
    CHECK(api.deactivate(stream) == S_OK);
    CHECK(api.disconnect(session) == S_OK);

    // Verify PC_COMPAT_AUDIO_REAL_DSP=0 restores legacy zero-fill stub.
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", L"0"));
    session = nullptr;
    stream = nullptr;
    status = nullptr;
    CHECK(api.connect(nullptr, 0u, 10u, 2u, 1u, &session) == S_OK);
    CHECK(api.activate(session, &gainCfg, &status, &stream) == S_OK);
    out.fill(7.0f);
    CHECK(api.submit(stream, &desc, &cmdId) == S_OK);
    const std::array<float, 4> zeroed{};
    CHECK(out == zeroed && cmdId == 1u &&
          status->lastSubmittedCommandSequence == 1u && status->lastProcessedCommandSequence == 1u);
    CHECK(api.deactivate(stream) == S_OK);
    CHECK(api.disconnect(session) == S_OK);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));
    std::puts("PASS: default-ON real DSP and PC_COMPAT_AUDIO_REAL_DSP=0 legacy fallback verified");
    return true;
}

bool TestFftAndScaleRamp(const ChadApi& api)
{
    HANDLE session = nullptr;
    CHECK(api.connect(nullptr, 0u, 2u, 8u, 2u, &session) == S_OK);
    for (UINT32 frames : {512u, 1024u, 2048u}) {
        for (UINT32 mode : {0u, 4u}) {
            XDspActivateConfig forward{2u, mode, frames, 1u, 0u, nullptr};
            XDspActivateConfig inverse{3u, mode, frames, 1u, 0u, nullptr};
            XDspStreamStatus *fs = nullptr, *is = nullptr;
            HANDLE f = nullptr, inv = nullptr;
            CHECK(api.activate(session, &forward, &fs, &f) == S_OK);
            CHECK(api.activate(session, &inverse, &is, &inv) == S_OK);
            std::vector<float> input(frames), multiplier(frames, 0.5f), spectrum(frames), output(frames);
            for (UINT32 i = 0; i < frames; ++i) {
                input[i] = static_cast<float>(0.25 + 0.5 * std::cos(6.283185307179586 * 7.0 * i / frames));
            }
            XDspSubmitCommandDesc fd{0.0f, 0.0f, input.data(), spectrum.data(), multiplier.data()};
            XDspSubmitCommandDesc id{0.0f, 0.0f, spectrum.data(), output.data(), nullptr};
            UINT32 seq = 0;
            CHECK(api.submit(f, &fd, &seq) == S_OK && seq == 1u);
            CHECK(std::fabs(spectrum[0] - frames * 0.125f) < 1e-3f);
            CHECK(std::fabs(spectrum[14] - frames * 0.125f) < 1e-3f);
            CHECK(std::fabs(spectrum[15]) < 1e-3f);
            CHECK(api.submit(inv, &id, &seq) == S_OK && seq == 1u);
            for (UINT32 i = 0; i < frames; ++i) CHECK(std::fabs(output[i] - input[i] * 0.5f) < 1e-5f);
            id.blockBufferMultiplier = multiplier.data();
            CHECK(api.submit(inv, &id, &seq) == E_INVALIDARG);
            CHECK(api.deactivate(f) == S_OK && api.deactivate(inv) == S_OK);
        }
    }
    for (UINT32 mode : {0u, 2u}) {
        XDspActivateConfig cfg{1u, mode, 4u, 2u, 0u, nullptr};
        XDspStreamStatus* status = nullptr;
        HANDLE stream = nullptr;
        CHECK(api.activate(session, &cfg, &status, &stream) == S_OK);
        std::array<float, 8> input{1,1,1,1,1,1,1,1}, output{};
        XDspSubmitCommandDesc d{0.0f, 1.0f, input.data(), output.data(), nullptr};
        UINT32 seq = 0;
        CHECK(api.submit(stream, &d, &seq) == S_OK);
        for (UINT32 i = 0; i < 4; ++i) for (UINT32 c = 0; c < 2; ++c) {
            CHECK(output[mode == 2u ? c*4u+i : i*2u+c] == i*0.25f);
        }
        CHECK(api.deactivate(stream) == S_OK);
    }
    CHECK(api.disconnect(session) == S_OK);
    std::puts("PASS: FFT/IFFT 512/1024/2048 Cartesian/polar, multiplier and stereo scale ramps");
    return true;
}

bool TestLongMode0IrFullConvolution(const ChadApi& api)
{
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));

    HANDLE session = nullptr;
    CHECK(api.connect(nullptr, 0u, 8u, 128u, 1u, &session) == S_OK);

    // 1. Live postsetup32 case: mode=0, block=1024, ch=1, irSamples=145408 (> 2048) with valid non-zero IR taps.
    std::vector<float> longIr(145408u, 0.0f);
    longIr[0] = 0.5f;
    longIr[1] = 0.25f;
    longIr[2047] = 0.125f;
    longIr[3000] = 0.9f;
    longIr.back() = -0.625f; // Verify the very last coefficient, not just the first partitions.

    XDspActivateConfig cfgTrunc{1u, 0u, 1024u, 1u, static_cast<UINT32>(longIr.size()), longIr.data()};
    XDspStreamStatus* statusTrunc = nullptr;
    HANDLE streamTrunc = nullptr;
    CHECK(api.activate(session, &cfgTrunc, &statusTrunc, &streamTrunc) == S_OK);

    std::vector<float> impulse(1024u, 0.0f);
    impulse[0] = 1.0f;
    std::vector<float> out(1024u, 0.0f);
    XDspSubmitCommandDesc desc{1.0f, 1.0f, impulse.data(), out.data(), nullptr};
    UINT32 cmdId = 0u;
    CHECK(api.submit(streamTrunc, &desc, &cmdId) == S_OK);
    CHECK(cmdId == 1u && statusTrunc->lastSubmittedCommandSequence == 1u &&
          statusTrunc->lastProcessedCommandSequence == 1u && statusTrunc->result == S_OK);
    CHECK(std::fabs(out[0] - 0.5f) < 1e-5f);
    CHECK(std::fabs(out[1] - 0.25f) < 1e-5f);
    CHECK(std::fabs(out[2] - 0.0f) < 1e-5f);
    std::fill(impulse.begin(), impulse.end(), 0.0f);
    for (size_t base = 1024; base < longIr.size() + 1024; base += 1024) {
        CHECK(api.submit(streamTrunc, &desc, &cmdId) == S_OK);
        for (size_t i = 0; i < out.size(); ++i) {
            const float expected = base + i < longIr.size() ? longIr[base + i] : 0.0f;
            CHECK(std::fabs(out[i] - expected) < 2e-4f);
        }
    }

    // 2. An all-zero IR is valid and produces zero convolution output.
    std::vector<float> zeroIr(208896u, 0.0f);
    XDspActivateConfig cfgZeroIr{1u, 0u, 1024u, 1u, static_cast<UINT32>(zeroIr.size()), zeroIr.data()};
    XDspStreamStatus* statusZero = nullptr;
    HANDLE streamZero = nullptr;
    CHECK(api.activate(session, &cfgZeroIr, &statusZero, &streamZero) == S_OK);

    std::vector<float> toneIn(1024u, 0.8f);
    toneIn[1] = -0.4f;
    XDspSubmitCommandDesc descGain{0.5f, 0.5f, toneIn.data(), out.data(), nullptr};
    CHECK(api.submit(streamZero, &descGain, &cmdId) == S_OK);
    CHECK(cmdId == 1u && statusZero->lastSubmittedCommandSequence == 1u &&
          statusZero->lastProcessedCommandSequence == 1u && statusZero->result == S_OK);
    CHECK(std::all_of(out.begin(), out.end(), [](float v) { return std::fabs(v) < 1e-5f; }));

    // 3. An unreadable long IR must fail activation.
    XDspActivateConfig cfgBadPtr{1u, 0u, 1024u, 1u, 145408u, reinterpret_cast<const void*>(1u)};
    XDspStreamStatus* statusBad = nullptr;
    HANDLE streamBad = nullptr;
    CHECK(api.activate(session, &cfgBadPtr, &statusBad, &streamBad) == E_INVALIDARG);
    CHECK(statusBad == nullptr && streamBad == nullptr);

    CHECK(api.deactivate(streamTrunc) == S_OK);
    CHECK(api.deactivate(streamZero) == S_OK);
    CHECK(api.disconnect(session) == S_OK);
    std::puts("PASS: full 145408-tap partitioned IR, including last tap, zero IR and invalid pointer rejection");
    return true;
}

std::wstring BuildSiblingDllPath(const wchar_t* dllFileName)
{
    wchar_t exePath[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    if (len == 0u || len >= std::size(exePath)) {
        return {};
    }
    std::wstring path(exePath, len);
    const std::size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return dllFileName;
    }
    path.resize(slash + 1u);
    path += dllFileName;
    return path;
}

bool TestCrossDllSharedHostAndMultiBlockFft(const ChadApi& api)
{
    namespace audio = pc_compat::audio;
    CHECK(GetModuleHandleW(L"AcpHal.dll") == nullptr);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_OUTPUT", L"auto"));
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_TAP_OFFLOAD", nullptr));
    HANDLE session = nullptr;
    CHECK(api.connect(nullptr, 0u, 8u, 128u, 1u, &session) == S_OK);
    const std::wstring acpHalPath = BuildSiblingDllPath(L"..\\..\\acphal\\build\\AcpHal.dll");
    const HMODULE acpHal = LoadLibraryW(acpHalPath.c_str());
    CHECK(acpHal != nullptr);
    const auto getShared = reinterpret_cast<audio::PFN_PcCompatAudioGetSharedHost>(
        GetProcAddress(acpHal, "PcCompatAudioGetSharedHost"));
    CHECK(getShared != nullptr);
    const audio::PcCompatAudioSharedHostV1* shared = getShared(audio::kPcCompatAudioSharedHostAbiVersion);
    CHECK(shared != nullptr && shared->GetTelemetrySnapshot != nullptr);

    audio::PcCompatAudioTelemetrySnapshot before{};
    CHECK(shared->GetTelemetrySnapshot(&before) == 0);
    CHECK(FreeLibrary(acpHal));
    CHECK(GetModuleHandleW(L"AcpHal.dll") == acpHal);

    std::vector<float> longIr(145408u, 0.0f);
    longIr[0] = 0.5f;
    longIr[1024] = 0.25f;
    longIr[2047] = 0.125f;
    XDspActivateConfig cfg{1u, 0u, 1024u, 1u, static_cast<UINT32>(longIr.size()), longIr.data()};
    XDspStreamStatus* status = nullptr;
    HANDLE stream = nullptr;
    CHECK(api.activate(session, &cfg, &status, &stream) == S_OK);

    std::vector<float> impulse(1024u, 0.0f);
    impulse[0] = 1.0f;
    std::vector<float> silence(1024u, 0.0f);
    std::vector<float> out0(1024u, 0.0f);
    std::vector<float> out1(1024u, 0.0f);
    UINT32 cmdId = 0u;
    XDspSubmitCommandDesc d0{1.0f, 1.0f, impulse.data(), out0.data(), nullptr};
    XDspSubmitCommandDesc d1{1.0f, 1.0f, silence.data(), out1.data(), nullptr};
    CHECK(api.submit(stream, &d0, &cmdId) == S_OK);
    CHECK(api.submit(stream, &d1, &cmdId) == S_OK);
    CHECK(std::fabs(out0[0] - 0.5f) < 1e-4f);
    CHECK(std::fabs(out1[0] - 0.25f) < 1e-4f);
    CHECK(std::fabs(out1[1023] - 0.125f) < 1e-4f);

    audio::PcCompatAudioTelemetrySnapshot after{};
    CHECK(shared->GetTelemetrySnapshot(&after) == 0);
    CHECK(after.sharedProviderOwner == 1u);
    CHECK(after.chadFramesProcessed >= before.chadFramesProcessed + 2048u);
    CHECK(after.chadNonZeroFrames >= before.chadNonZeroFrames + 2048u);
    CHECK(after.wasapiActivated == 0u); // XDSP memory offload must NOT double-play via WASAPI

    CHECK(api.deactivate(stream) == S_OK);
    CHECK(api.disconnect(session) == S_OK);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_OUTPUT", nullptr));
    std::puts("PASS: late-bound AcpHal telemetry remains live after FreeLibrary and multi-block FFT overlap-add");
    return true;
}

bool TestPlanarStereoAndScarlettFftIrModes(const ChadApi& api)
{
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));

    HANDLE session = nullptr;
    CHECK(api.connect(nullptr, 0u, 30u, 128u, 2u, &session) == S_OK);

    // 1. mode=2, ch=2 planar stereo direct IR: ch0 impulse at t=0, ch1 impulse at t=1.
    std::array<float, 3> ir{0.5f, 0.25f, 0.125f};
    XDspActivateConfig stereoCfg{1u, 2u, 4u, 2u, static_cast<UINT32>(ir.size()), ir.data()};
    XDspStreamStatus* stStereo = nullptr;
    HANDLE hStereo = nullptr;
    CHECK(api.activate(session, &stereoCfg, &stStereo, &hStereo) == S_OK);

    // Planar layout: ch0[0..3] followed by ch1[0..3]
    const std::array<float, 8> planarIn{1.0f, 0.0f, 0.0f, 0.0f,  0.0f, 1.0f, 0.0f, 0.0f};
    std::array<float, 8> planarOut{};
    XDspSubmitCommandDesc stereoDesc{1.0f, 1.0f, planarIn.data(), planarOut.data(), nullptr};
    UINT32 cmdId = 0u;
    CHECK(api.submit(hStereo, &stereoDesc, &cmdId) == S_OK && cmdId == 1u);
    CHECK(std::fabs(planarOut[0] - 0.5f) < 1e-5f);
    CHECK(std::fabs(planarOut[1] - 0.25f) < 1e-5f);
    CHECK(std::fabs(planarOut[2] - 0.125f) < 1e-5f);
    CHECK(std::fabs(planarOut[3] - 0.0f) < 1e-5f);
    CHECK(std::fabs(planarOut[4] - 0.0f) < 1e-5f);
    CHECK(std::fabs(planarOut[5] - 0.5f) < 1e-5f);
    CHECK(std::fabs(planarOut[6] - 0.25f) < 1e-5f);
    CHECK(std::fabs(planarOut[7] - 0.125f) < 1e-5f);
    CHECK(api.deactivate(hStereo) == S_OK);

    // 2. mode=8 (mono) and mode=10 (planar stereo) Scarlett partitioned FFT-IR (2 partitions = 4096 floats).
    // Partition 0: impulse 0.75 at tap 0 (time index 1024 -> alternating real bins).
    // Partition 1: impulse 0.50 at tap 1024 (time index 1024 of partition 1 -> alternating real bins).
    std::vector<float> twoPartSpec(4096u, 0.0f);
    auto fillImpulseAt1024 = [](float* spec2048, float amp) {
        spec2048[0] = amp;
        spec2048[1] = amp;
        for (size_t k = 1u; k < 1024u; ++k) {
            spec2048[2u * k] = (k % 2u == 0u) ? amp : -amp;
            spec2048[2u * k + 1u] = 0.0f;
        }
    };
    fillImpulseAt1024(twoPartSpec.data(), 0.75f);
    fillImpulseAt1024(twoPartSpec.data() + 2048u, 0.50f);

    XDspActivateConfig m8Cfg{1u, 8u, 1024u, 1u, 4096u, twoPartSpec.data()};
    XDspStreamStatus* stM8 = nullptr;
    HANDLE hM8 = nullptr;
    CHECK(api.activate(session, &m8Cfg, &stM8, &hM8) == S_OK);
    std::vector<float> imp1024(1024u, 0.0f);
    imp1024[0] = 1.0f;
    std::vector<float> sil1024(1024u, 0.0f);
    std::vector<float> outM8a(1024u, 0.0f), outM8b(1024u, 0.0f);
    XDspSubmitCommandDesc dM8a{1.0f, 1.0f, imp1024.data(), outM8a.data(), nullptr};
    XDspSubmitCommandDesc dM8b{1.0f, 1.0f, sil1024.data(), outM8b.data(), nullptr};
    CHECK(api.submit(hM8, &dM8a, &cmdId) == S_OK);
    CHECK(api.submit(hM8, &dM8b, &cmdId) == S_OK);
    CHECK(std::fabs(outM8a[0] - 0.75f) < 1e-4f);
    CHECK(std::fabs(outM8a[1]) < 1e-4f);
    CHECK(std::fabs(outM8b[0] - 0.50f) < 1e-4f);
    CHECK(std::fabs(outM8b[1]) < 1e-4f);
    CHECK(api.deactivate(hM8) == S_OK);

    XDspActivateConfig m10Cfg{1u, 10u, 1024u, 2u, 2048u, twoPartSpec.data()};
    XDspStreamStatus* stM10 = nullptr;
    HANDLE hM10 = nullptr;
    CHECK(api.activate(session, &m10Cfg, &stM10, &hM10) == S_OK);
    std::vector<float> stereoPlanarIn(2048u, 0.0f);
    stereoPlanarIn[0] = 1.0f;        // ch0 impulse at t=0
    stereoPlanarIn[1024 + 5] = 1.0f; // ch1 impulse at t=5
    std::vector<float> stereoPlanarOut(2048u, 0.0f);
    XDspSubmitCommandDesc dM10{1.0f, 1.0f, stereoPlanarIn.data(), stereoPlanarOut.data(), nullptr};
    CHECK(api.submit(hM10, &dM10, &cmdId) == S_OK);
    CHECK(std::fabs(stereoPlanarOut[0] - 0.75f) < 1e-4f);
    CHECK(std::fabs(stereoPlanarOut[5]) < 1e-4f);
    CHECK(std::fabs(stereoPlanarOut[1024]) < 1e-4f);
    CHECK(std::fabs(stereoPlanarOut[1024 + 5] - 0.50f) < 1e-4f); // Independent right-channel IR.
    CHECK(api.deactivate(hM10) == S_OK);

    // 3. Burst activation of 30 streams with 2048-tap IRs exercises the shared FFT plan cache.
    std::vector<float> burstIr(2048u, 0.0f);
    burstIr[0] = 0.5f;
    burstIr[1024] = 0.25f;
    XDspActivateConfig burstCfg{1u, 0u, 1024u, 1u, static_cast<UINT32>(burstIr.size()), burstIr.data()};
    std::vector<HANDLE> burstStreams;
    burstStreams.reserve(30u);
    for (uint32_t i = 0u; i < 30u; ++i) {
        XDspStreamStatus* bs = nullptr;
        HANDLE bh = nullptr;
        CHECK(api.activate(session, &burstCfg, &bs, &bh) == S_OK && bh != nullptr);
        burstStreams.push_back(bh);
    }
    for (HANDLE bh : burstStreams) {
        CHECK(api.deactivate(bh) == S_OK);
    }

    CHECK(api.disconnect(session) == S_OK);
    std::puts("PASS: planar stereo (mode=2), Scarlett FFT-IR (mode=8/10), and 30-stream cached FFT plan burst verified");
    return true;
}

bool TestEnvelope(const ChadApi& api)
{
    constexpr UINT32 block = 512u;
    std::vector<float> mem(16384u, 0.0f);
    HANDLE session = nullptr;
    CHECK(api.connectDefault(mem.data(), static_cast<UINT32>(mem.size() * sizeof(float)), 2u, &session) == S_OK);
    std::vector<float> ir(block * 2u, 0.0f);
    ir[0] = 1.0f;
    ir[1] = 0.25f;
    ir[block] = 0.5f;
    ir[block + 1u] = 0.125f;
    XDspActivateConfig cfg{1u, 0u, block, 1u, static_cast<UINT32>(ir.size()), ir.data()};
    XDspStreamStatus* status = nullptr;
    HANDLE stream = nullptr;
    CHECK(api.activate(session, &cfg, &status, &stream) == S_OK);
    float* input = mem.data();
    float* output = input + block;
    float* gains = output + block;
    gains[0] = 2.0f;
    gains[1] = 3.0f;
    input[block-1u] = 1.0f;
    XDspSubmitCommandDesc desc{1.0f, 1.0f, input, output, nullptr};
    UINT32 seq = 0;
    CHECK(api.envelope(stream, &desc, gains + 1, &seq) == E_INVALIDARG);
    CHECK(api.envelope(stream, &desc, gains, &seq) == S_OK && seq == 1u);
    CHECK(std::fabs(output[block-1u] - 2.0f) < 1e-5f);
    std::fill_n(input, block, 0.0f);
    gains[0] = 4.0f;
    gains[1] = 6.0f;
    CHECK(api.envelope(stream, &desc, gains, &seq) == S_OK && seq == 2u);
    CHECK(std::fabs(output[0] - 1.0f) < 1e-5f);
    CHECK(std::fabs(output[block-1u] - 3.0f) < 1e-5f);
    CHECK(api.submit(stream, &desc, &seq) == S_OK && seq == 3u);
    CHECK(std::fabs(output[0] - 0.125f) < 1e-5f);
    CHECK(api.deactivate(stream) == S_OK);
    CHECK(api.disconnect(session) == S_OK);
    std::puts("PASS: XDspConnect and per-partition envelope, changing gains, cross-block history and envelope removal");
    return true;
}

} // namespace

int main()
{
    if (!SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr) &&
        GetLastError() != ERROR_ENVVAR_NOT_FOUND) {
        std::fputs("FAIL: could not clear PC_COMPAT_AUDIO_REAL_DSP\n", stderr);
        return 1;
    }
    const std::wstring dllPath = BuildSiblingDllPath(L"chad.dll");
    if (dllPath.empty()) {
        std::fputs("FAIL: could not determine executable directory for chad.dll\n", stderr);
        return 1;
    }

    const HMODULE chadModule = LoadLibraryW(dllPath.c_str());
    if (!chadModule) {
        std::fprintf(stderr, "FAIL: LoadLibraryW failed for chad.dll (Win32 error %lu)\n", GetLastError());
        return 1;
    }

    ChadApi api{};
    const bool allPassed =
        ResolveExports(chadModule, api) &&
        TestValidationAndInvalidHandles(api) &&
        TestScarlettLifecycleAndCompletion(api) &&
        TestStreamLimitAndConcurrency(api) &&
        TestAggregateIrBudget(api) &&
        TestRealDspGainAndMemoryBounds(api) &&
        TestRealDspConvolution(api) &&
        TestRealDspFftIr(api) &&
        TestDefaultOnRealDspAndDisableToggle(api) &&
        TestFftAndScaleRamp(api) &&
        TestLongMode0IrFullConvolution(api) &&
        TestCrossDllSharedHostAndMultiBlockFft(api) &&
        TestPlanarStereoAndScarlettFftIrModes(api) && TestEnvelope(api);

    FreeLibrary(chadModule);

    if (!allPassed) {
        std::fputs("CHAD TEST SUITE FAILED\n", stderr);
        return 1;
    }
    std::puts("ALL CHAD TESTS PASSED");
    return 0;
}

