#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pc_compat_audio/audio_decoders.h"
#include "pc_compat_audio/chad_xdsp_backend.h"
#include "../../chad/chad_abi.h"
#include "../../xapu/xapu_abi.h"
#include "../../acphal/acphal_abi.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

double QpcToMs(int64_t ticks, int64_t freq) noexcept {
    return (static_cast<double>(ticks) * 1000.0) / static_cast<double>(freq);
}

std::wstring SiblingPath(const wchar_t* rel) {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        dir.resize(slash);
    }
    return dir + L"\\" + rel;
}

bool BenchChadDll(int64_t qpcFreq) {
    const std::wstring dllPath = SiblingPath(L"..\\..\\chad\\build\\chad.dll");
    HMODULE mod = LoadLibraryW(dllPath.c_str());
    if (!mod) {
        std::fprintf(stderr, "BENCH FAIL: LoadLibrary(%ls) err=%lu\n", dllPath.c_str(), GetLastError());
        return false;
    }

    auto pConnect = reinterpret_cast<PFN_XDspConnectWithMaximumStreamLimit>(
        GetProcAddress(mod, "XDspConnectWithMaximumStreamLimit"));
    auto pDisconnect = reinterpret_cast<PFN_XDspDisconnect>(GetProcAddress(mod, "XDspDisconnect"));
    auto pActivate = reinterpret_cast<PFN_XDspActivate>(GetProcAddress(mod, "XDspActivate"));
    auto pDeactivate = reinterpret_cast<PFN_XDspDeactivate>(GetProcAddress(mod, "XDspDeactivate"));
    auto pSubmit = reinterpret_cast<PFN_XDspSubmitCommand>(GetProcAddress(mod, "XDspSubmitCommand"));
    if (!pConnect || !pDisconnect || !pActivate || !pDeactivate || !pSubmit) {
        FreeLibrary(mod);
        return false;
    }

    constexpr uint32_t kStreams = 16u;
    constexpr uint32_t kBlock = 1024u;
    constexpr uint32_t kIrTaps = 2048u;
    constexpr uint32_t kWarmupBlocks = 8u;
    constexpr uint32_t kBenchBlocks = 200u; // 200 * 21.333ms = 4266.67ms of audio time

    HANDLE session = nullptr;
    if (FAILED(pConnect(nullptr, 0u, 30u, 128u, 1u, &session)) || !session) {
        FreeLibrary(mod);
        return false;
    }

    std::vector<float> ir(kIrTaps, 0.0f);
    for (uint32_t i = 0u; i < kIrTaps; ++i) {
        ir[i] = std::exp(-static_cast<float>(i) / 400.0f) * std::sin(0.17f * static_cast<float>(i)) * 0.1f;
    }

    std::vector<HANDLE> streams(kStreams, nullptr);
    std::vector<XDspStreamStatus*> statuses(kStreams, nullptr);
    XDspActivateConfig cfg{1u, 0u, kBlock, 1u, kIrTaps, ir.data()};
    for (uint32_t s = 0u; s < kStreams; ++s) {
        if (FAILED(pActivate(session, &cfg, &statuses[s], &streams[s]))) {
            pDisconnect(session);
            FreeLibrary(mod);
            return false;
        }
    }

    std::vector<float> activeIn(kBlock, 0.0f);
    for (uint32_t i = 0u; i < kBlock; ++i) {
        activeIn[i] = 0.25f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / 48000.0f);
    }
    std::vector<float> silentIn(kBlock, 0.0f);
    std::vector<float> outBuf(kBlock, 0.0f);

    // 1. All 16 streams active
    for (uint32_t w = 0u; w < kWarmupBlocks; ++w) {
        for (uint32_t s = 0u; s < kStreams; ++s) {
            XDspSubmitCommandDesc d{1.0f, 0.0f, activeIn.data(), outBuf.data(), 0u};
            UINT32 cid = 0u;
            pSubmit(streams[s], &d, &cid);
        }
    }

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    for (uint32_t b = 0u; b < kBenchBlocks; ++b) {
        for (uint32_t s = 0u; s < kStreams; ++s) {
            XDspSubmitCommandDesc d{1.0f, 0.0f, activeIn.data(), outBuf.data(), 0u};
            UINT32 cid = 0u;
            pSubmit(streams[s], &d, &cid);
        }
    }
    QueryPerformanceCounter(&t1);

    const double totalActiveMs = QpcToMs(t1.QuadPart - t0.QuadPart, qpcFreq);
    const double perSubmitActiveMs = totalActiveMs / static_cast<double>(kBenchBlocks * kStreams);
    const double perQuantum16ActiveMs = totalActiveMs / static_cast<double>(kBenchBlocks);
    const double quantumAudioMs = (static_cast<double>(kBlock) * 1000.0) / 48000.0;

    // 2. Drain tails then benchmark 16 silent streams (common idle reverb send buses)
    for (uint32_t w = 0u; w < 8u; ++w) {
        for (uint32_t s = 0u; s < kStreams; ++s) {
            XDspSubmitCommandDesc d{1.0f, 0.0f, silentIn.data(), outBuf.data(), 0u};
            UINT32 cid = 0u;
            pSubmit(streams[s], &d, &cid);
        }
    }

    QueryPerformanceCounter(&t0);
    for (uint32_t b = 0u; b < kBenchBlocks; ++b) {
        for (uint32_t s = 0u; s < kStreams; ++s) {
            XDspSubmitCommandDesc d{1.0f, 0.0f, silentIn.data(), outBuf.data(), 0u};
            UINT32 cid = 0u;
            pSubmit(streams[s], &d, &cid);
        }
    }
    QueryPerformanceCounter(&t1);

    const double totalSilentMs = QpcToMs(t1.QuadPart - t0.QuadPart, qpcFreq);
    const double perSubmitSilentMs = totalSilentMs / static_cast<double>(kBenchBlocks * kStreams);
    const double perQuantum16SilentMs = totalSilentMs / static_cast<double>(kBenchBlocks);

    // 3. Mixed realistic workload: 4 active streams + 12 silent streams
    for (uint32_t w = 0u; w < 4u; ++w) {
        for (uint32_t s = 0u; s < 4u; ++s) {
            XDspSubmitCommandDesc d{1.0f, 0.0f, activeIn.data(), outBuf.data(), 0u};
            UINT32 cid = 0u;
            pSubmit(streams[s], &d, &cid);
        }
    }
    QueryPerformanceCounter(&t0);
    for (uint32_t b = 0u; b < kBenchBlocks; ++b) {
        for (uint32_t s = 0u; s < kStreams; ++s) {
            const float* inPtr = (s < 4u) ? activeIn.data() : silentIn.data();
            XDspSubmitCommandDesc d{1.0f, 0.0f, inPtr, outBuf.data(), 0u};
            UINT32 cid = 0u;
            pSubmit(streams[s], &d, &cid);
        }
    }
    QueryPerformanceCounter(&t1);
    const double perQuantumMixedMs = QpcToMs(t1.QuadPart - t0.QuadPart, qpcFreq) / static_cast<double>(kBenchBlocks);

    std::printf(
        "[BENCH CHAD 16x1024 IR=2048] active_1stream=%.4f ms | 16_active=%.3f ms / %.2f ms (%.2f%% RT) | "
        "16_silent=%.4f ms (%.4f ms/sub, %.2f%% RT) | 4act+12sil=%.3f ms (%.2f%% RT)\n",
        perSubmitActiveMs,
        perQuantum16ActiveMs, quantumAudioMs, (perQuantum16ActiveMs / quantumAudioMs) * 100.0,
        perQuantum16SilentMs, perSubmitSilentMs, (perQuantum16SilentMs / quantumAudioMs) * 100.0,
        perQuantumMixedMs, (perQuantumMixedMs / quantumAudioMs) * 100.0);

    for (HANDLE s : streams) {
        pDeactivate(s);
    }
    pDisconnect(session);
    FreeLibrary(mod);
    return true;
}

bool BenchXApuDll(int64_t qpcFreq) {
    const std::wstring dllPath = SiblingPath(L"..\\..\\xapu\\build\\xapu.dll");
    HMODULE mod = LoadLibraryW(dllPath.c_str());
    if (!mod) {
        std::fprintf(stderr, "BENCH FAIL: LoadLibrary(%ls) err=%lu\n", dllPath.c_str(), GetLastError());
        return false;
    }

    auto pConnect = reinterpret_cast<PFN_XApuConnect>(GetProcAddress(mod, "XApuConnect"));
    auto pDisconnect = reinterpret_cast<PFN_XApuDisconnect>(GetProcAddress(mod, "XApuDisconnect"));
    auto pEnqueue = reinterpret_cast<PFN_XApuEnqueueCommand>(GetProcAddress(mod, "XApuEnqueueCommand"));
    auto pGetCount = reinterpret_cast<PFN_XApuGetResultCount>(GetProcAddress(mod, "XApuGetResultCount"));
    auto pDequeue = reinterpret_cast<PFN_XApuDequeueResult>(GetProcAddress(mod, "XApuDequeueResult"));
    if (!pConnect || !pDisconnect || !pEnqueue || !pGetCount || !pDequeue) {
        FreeLibrary(mod);
        return false;
    }

    // Encode a realistic 48kHz stereo 20ms (960 frames) Opus CELT packet.
    std::vector<float> pcm(960u * 2u, 0.0f);
    for (uint32_t i = 0u; i < 960u; ++i) {
        const float v = 0.35f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / 48000.0f);
        pcm[i * 2u] = v;
        pcm[i * 2u + 1u] = v * 0.8f;
    }
    std::vector<uint8_t> opusPkt;
    if (!pc_compat::audio::Succeeded(pc_compat::audio::EncodeTestOpusCelt20msPacket(pcm.data(), 2u, opusPkt))) {
        FreeLibrary(mod);
        return false;
    }

    XAPU_CONNECT_CONFIG cfg{};
    cfg.codecOrVersion = 1u;
    cfg.maxContexts = 256u;
    cfg.sharedMemoryBytes = XAPU_DEFAULT_SHARED_MEM_BYTES;
    XAPU_SHARED_MEMORY shm{};
    XAPU_HANDLE session = nullptr;
    if (FAILED(pConnect(&cfg, &shm, &session)) || !session) {
        FreeLibrary(mod);
        return false;
    }

    constexpr uint32_t kVoices = 8u;
    constexpr uint32_t kBenchPackets = 4000u; // 4000 * 20ms = 80,000 ms of single-voice audio (10,000 ms for 8 voices)
    for (uint32_t v = 0u; v < kVoices; ++v) {
        uint8_t openCmd[64]{};
        XAPU_COMMAND_HEADER hdr{XAPU_CMD_OPEN_STREAM, v, 0u};
        std::memcpy(openCmd, &hdr, sizeof(hdr));
        uint32_t ch = 2u;
        std::memcpy(openCmd + 0x18u, &ch, sizeof(ch));
        pEnqueue(session, openCmd, 0u);
        XAPU_RESULT res{};
        pDequeue(session, &res);
    }

    auto* base = static_cast<uint8_t*>(shm.baseAddress);
    uint8_t* inPtr = base;
    uint8_t* outPtr = base + pc_compat::audio::kXApuOutputRegionOffset;
    std::memcpy(inPtr, opusPkt.data(), opusPkt.size());

    XAPU_DECODE_COMMAND dec{};
    dec.opcode = XAPU_CMD_DECODE_PACKET;
    dec.voiceIndex = 0u;
    dec.frameSamples = 960u;
    dec.sampleRateOrPitch = 48000.0f;
    dec.inputBytes = static_cast<uint32_t>(opusPkt.size());
    dec.inputPtr = inPtr;
    dec.outputBytes = 960u * 2u * sizeof(float);
    dec.outputPtr = outPtr;

    // Warmup
    for (uint32_t i = 0u; i < 64u; ++i) {
        dec.voiceIndex = i % kVoices;
        pEnqueue(session, &dec, 0u);
        XAPU_RESULT res{};
        pDequeue(session, &res);
    }

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    for (uint32_t i = 0u; i < kBenchPackets; ++i) {
        dec.voiceIndex = i % kVoices;
        pEnqueue(session, &dec, 0u);
        (void)pGetCount(session, 0u);
        XAPU_RESULT res{};
        pDequeue(session, &res);
    }
    QueryPerformanceCounter(&t1);

    const double totalMs = QpcToMs(t1.QuadPart - t0.QuadPart, qpcFreq);
    const double perPktMs = totalMs / static_cast<double>(kBenchPackets);
    const double totalAudioMs = static_cast<double>(kBenchPackets) * 20.0; // each packet = 20ms
    const double rtPct1Voice = (totalMs / totalAudioMs) * 100.0;
    const double rtPct8Voices = rtPct1Voice * 8.0;

    std::printf(
        "[BENCH XAPU Opus 48kHz st 960f] per_pkt=%.4f ms | 1_voice=%.3f%% RT | 8_voices=%.3f%% RT (%u pkts in %.2f ms)\n",
        perPktMs, rtPct1Voice, rtPct8Voices, kBenchPackets, totalMs);

    pDisconnect(session);
    FreeLibrary(mod);
    return true;
}

bool BenchAcpHalDll(int64_t qpcFreq) {
    const std::wstring dllPath = SiblingPath(L"..\\..\\acphal\\build\\AcpHal.dll");
    HMODULE mod = LoadLibraryW(dllPath.c_str());
    if (!mod) {
        std::fprintf(stderr, "BENCH FAIL: LoadLibrary(%ls) err=%lu\n", dllPath.c_str(), GetLastError());
        return false;
    }

    auto pCreate = reinterpret_cast<PFN_AcpHalCreate>(GetProcAddress(mod, "AcpHalCreate"));
    auto pAllocCtx = reinterpret_cast<PFN_AcpHalAllocateShapeContexts>(GetProcAddress(mod, "AcpHalAllocateShapeContexts"));
    auto pRelCtx = reinterpret_cast<PFN_AcpHalReleaseShapeContexts>(GetProcAddress(mod, "AcpHalReleaseShapeContexts"));
    auto pApuAlloc = reinterpret_cast<PFN_ApuAlloc>(GetProcAddress(mod, "ApuAlloc"));
    auto pApuFree = reinterpret_cast<PFN_ApuFree>(GetProcAddress(mod, "ApuFree"));
    if (!pCreate || !pAllocCtx || !pRelCtx || !pApuAlloc || !pApuFree) {
        FreeLibrary(mod);
        return false;
    }

    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_OUTPUT", L"offline");

    ACP_SHAPE_CONTEXTS contexts{};
    contexts.numPcmContexts = 350u;
    void* inBuf = nullptr;
    void* outBuf = nullptr;
    APU_ADDRESS inApu = 0u;
    APU_ADDRESS outApu = 0u;
    AcpHalFactoryObject* hal = nullptr;
    constexpr UINT32 kInputPackets = 32u;
    constexpr UINT32 kInputBytes = kInputPackets * 2048u;
    constexpr UINT32 kRingBlocks = 23u;
    constexpr UINT32 kRingBytes = kRingBlocks * 256u;

    if (FAILED(pCreate(&hal)) || !hal ||
        FAILED(pAllocCtx(&contexts)) || !contexts.aPcmContexts ||
        FAILED(pApuAlloc(&inBuf, &inApu, kInputBytes, 2048u, APU_ALLOC_NONCACHED)) ||
        FAILED(pApuAlloc(&outBuf, &outApu, kRingBytes, 2048u, APU_ALLOC_CACHED))) {
        FreeLibrary(mod);
        return false;
    }

    const auto& vt = *hal->vtable;
    if (FAILED(vt.Connect(hal, 4096u, 4096u))) {
        pApuFree(outBuf);
        pApuFree(inBuf);
        pRelCtx();
        vt.Destroy(hal);
        FreeLibrary(mod);
        return false;
    }

    // Valid mono XMA2 packets (2 frames/packet = 1024 samples @ 32 kHz = 32 ms/packet).
    constexpr std::array<uint8_t, 12> kXmaPktHeader{
        0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x41u, 0x00u, 0x01u, 0x00u, 0x41u, 0x00u, 0x00u
    };
    auto* inBytes = static_cast<uint8_t*>(inBuf);
    std::memset(inBytes, 0, kInputBytes);
    for (UINT32 p = 0u; p < kInputPackets; ++p) {
        std::memcpy(inBytes + p * 2048u, kXmaPktHeader.data(), kXmaPktHeader.size());
    }

    constexpr UINT32 kVoice = 10u;
    auto* const hwWords = reinterpret_cast<uint32_t*>(&contexts.aPcmContexts[kVoice]);
    constexpr uint32_t kIters = 1000u; // 1000 * 5888B (2944 samples @ 32kHz = 92ms) = 92,000 ms audio

    auto resetCtx = [&]() {
        std::memset(hwWords, 0, 64u);
        hwWords[0] = (kInputPackets & 0xFFFu) | (1u << 20u) | (kRingBlocks << 22u);
        hwWords[1] = (1u << 27u) | 0x80000000u;
        hwWords[5] = inApu;
        hwWords[7] = outApu;
        hwWords[9] = 0u;
    };

    // Warmup
    resetCtx();
    vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kVoice, 0u);
    for (uint32_t i = 0u; i < 8u; ++i) {
        if ((hwWords[0] & (1u << 20u)) == 0u) {
            hwWords[0] |= (1u << 20u);
        }
        const SCARLETT_ACP_XMA_CONSUME_PAYLOAD c{kVoice, kRingBlocks};
        vt.SubmitCommand(hal, 0x12u, 0xf1f1f1f1u, 0xffffffffu, &c, 0u);
    }

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    for (uint32_t i = 0u; i < kIters; ++i) {
        if ((hwWords[0] & (1u << 20u)) == 0u) {
            hwWords[0] |= (1u << 20u);
        }
        const SCARLETT_ACP_XMA_CONSUME_PAYLOAD c{kVoice, kRingBlocks};
        vt.SubmitCommand(hal, 0x12u, 0xf1f1f1f1u, 0xffffffffu, &c, 0u);
    }
    QueryPerformanceCounter(&t1);

    const double totalMs = QpcToMs(t1.QuadPart - t0.QuadPart, qpcFreq);
    const double perCmdMs = totalMs / static_cast<double>(kIters);
    // 5888 bytes = 2944 mono int16 samples @ 32kHz = 92.0 ms of audio per ring refill
    const double audioMsPerCmd = (static_cast<double>(kRingBytes / 2u) * 1000.0) / 32000.0;
    const double rtPct1Voice = (perCmdMs / audioMsPerCmd) * 100.0;
    const double rtPct32Voices = rtPct1Voice * 32.0;

    std::printf(
        "[BENCH ACPHAL XMA2 32kHz mono 5888B] per_refill=%.4f ms | 1_voice=%.3f%% RT | 32_voices=%.3f%% RT (%u refills in %.2f ms)\n",
        perCmdMs, rtPct1Voice, rtPct32Voices, kIters, totalMs);

    vt.SubmitCommand(hal, 7u, kVoice + 1u, 0xffffffffu, &kVoice, 0u);
    vt.Disconnect(hal);
    vt.Destroy(hal);
    pApuFree(outBuf);
    pApuFree(inBuf);
    pRelCtx();
    FreeLibrary(mod);
    return true;
}

} // namespace

int main() {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    std::printf("=== pc_compat Audio Microbenchmark (QPC freq=%lld Hz) ===\n", static_cast<long long>(freq.QuadPart));
    if (!BenchChadDll(freq.QuadPart)) return 1;
    if (!BenchXApuDll(freq.QuadPart)) return 1;
    if (!BenchAcpHalDll(freq.QuadPart)) return 1;
    return 0;
}

