#include "xapu_abi.h"
#include "../acphal/acphal_abi.h"
#include "../chad/chad_abi.h"
#include "pc_compat_audio/audio_decoders.h"
#include "../audio_backend/tests/opus_test_packet.h"
#include "pc_compat_audio/audio_shared_host.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <latch>
#include <thread>
#include <vector>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "Line %d: %s\n", __LINE__, #expr); std::abort(); \
} } while (false)

template<class T>
T load(HMODULE dll, const char* name) {
    const FARPROC address = GetProcAddress(dll, name);
    CHECK(address != nullptr);
    static_assert(sizeof(T) == sizeof(address));
    T function{};
    std::memcpy(&function, &address, sizeof(function));
    return function;
}

// The SDK dequeue API is nonblocking. Tests that require a completion poll with a deadline.
HRESULT WaitDequeue(PFN_XApuDequeueResult dequeue, XAPU_HANDLE session, XAPU_RESULT* result) {
    const ULONGLONG deadline = GetTickCount64() + 5000u;
    HRESULT hr;
    while ((hr = dequeue(session, result)) == XAPU_E_PENDING_RESULTS && GetTickCount64() < deadline) {
        SwitchToThread();
    }
    return hr;
}

uint32_t WaitReadyCount(PFN_XApuGetResultCount count, XAPU_HANDLE session, uint32_t* total, uint32_t expected) {
    const ULONGLONG deadline = GetTickCount64() + 5000u;
    uint32_t ready;
    while ((ready = count(session, total)) < expected && GetTickCount64() < deadline) {
        SwitchToThread();
    }
    return ready;
}

void testOpus(PFN_XApuConnect connect, PFN_XApuDisconnect disconnect, PFN_XApuEnqueueCommand enqueue,
              PFN_XApuGetResultCount count, PFN_XApuDequeueResult dequeue) {
    using namespace pc_compat::audio;
    constexpr uint32_t frames = 960u;
    constexpr uint32_t testSeq = 0x1Au;
    constexpr uint32_t testOpts = XAPU_CMD_OPT_NONE;
    void* const testCtx = reinterpret_cast<void*>(static_cast<uintptr_t>(0x123456789ABCDEF0ULL));
    constexpr uint32_t voice = 7u;
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", L"1"));
    XAPU_HANDLE session{};
    XAPU_SHARED_MEMORY shared{};
    CHECK(connect(nullptr, &shared, &session) == S_OK && session && shared.baseAddress);
    CHECK(shared.resultReadyEvent == nullptr);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", L"0")); // Mode is latched at Connect.
    auto* base = static_cast<uint8_t*>(shared.baseAddress);
    auto* packetSlot = base + 2u * XAPU_INPUT_SLOT_STRIDE;
    auto* outputSlot = base + XAPU_OUTPUT_REGION_OFFSET;
    constexpr size_t slotBytes = XAPU_OUTPUT_SLOT_STRIDE;

    uint32_t expectedTotalCmds = 0u;
    const auto submit = [&](const void* command, uint32_t opcode, HRESULT status) {
        uint32_t totalCmd = 0u;
        CHECK(enqueue(session, command, &totalCmd) == S_OK);
        ++expectedTotalCmds;
        CHECK(totalCmd == expectedTotalCmds);
        uint32_t totalRes = 0u;
        CHECK(WaitReadyCount(count, session, &totalRes, 1u) == 1u && totalRes == expectedTotalCmds);
        XAPU_RESULT result{};
        CHECK(WaitDequeue(dequeue, session, &result) == S_OK);
        CHECK(result.opcode == opcode && result.voiceIndex == voice);
        CHECK(result.sequence == testSeq && result.options == testOpts && result.context == testCtx);
        CHECK(result.errorCode == status);
        uint32_t totalAfter = 0u;
        CHECK(count(session, &totalAfter) == 0u && totalAfter == expectedTotalCmds);
        return result;
    };
    const auto open = [&](uint32_t channels, HRESULT status) {
        std::array<uint8_t, 0x38> cmd{};
        const XAPU_COMMAND_HEADER header{XAPU_CMD_OPEN_STREAM, voice, testSeq, testOpts, testCtx};
        std::memcpy(cmd.data(), &header, sizeof(header));
        std::memcpy(cmd.data() + 0x18u, &channels, sizeof(channels));
        submit(cmd.data(), header.opcode, status);
    };
    const auto fillOutput = [&] {
        std::memset(outputSlot, 0x7F, slotBytes);
        outputSlot[-1] = 0xCC;
        outputSlot[slotBytes] = 0xCC;
    };
    const auto checkGuards = [&] {
        CHECK(outputSlot[-1] == 0xCC && outputSlot[slotBytes] == 0xCC);
    };
    const auto silence = [&](const XAPU_DECODE_COMMAND& command, HRESULT status) {
        fillOutput();
        const auto result = submit(&command, XAPU_CMD_DECODE_PACKET, status);
        CHECK(result.outputPtr == command.outputPtr && result.outputBytes == command.outputBytes);
        CHECK(std::all_of(outputSlot, outputSlot + command.outputBytes, [](uint8_t b) { return b == 0u; }));
        CHECK(std::all_of(outputSlot + command.outputBytes, outputSlot + slotBytes,
                          [](uint8_t b) { return b == 0x7Fu; }));
        checkGuards();
    };

    const auto encode = [](uint32_t channels, uint32_t packetIndex) {
        std::vector<float> pcm(static_cast<size_t>(frames) * channels);
        for (uint32_t i = 0; i < frames; ++i) {
            const double time = static_cast<double>(packetIndex * frames + i) / 48000.0;
            pcm[i * channels] = static_cast<float>(0.45 * std::sin(6.283185307179586 * 440.0 * time));
            if (channels == 2u) {
                pcm[i * channels + 1u] = static_cast<float>(0.35 * std::sin(6.283185307179586 * 1200.0 * time));
            }
        }
        std::vector<uint8_t> packet;
        CHECK(Succeeded(EncodeTestOpusCelt20msPacket(pcm.data(), channels, packet)));
        CHECK(!packet.empty() && packet.size() <= XAPU_INPUT_SLOT_STRIDE);
        return packet;
    };
    const auto packet0 = encode(2u, 0u);
    const auto packet1 = encode(2u, 1u);
    XAPU_DECODE_COMMAND decode{};
    decode.opcode = XAPU_CMD_DECODE_PACKET;
    decode.voiceIndex = voice;
    decode.sequence = testSeq;
    decode.options = testOpts;
    decode.context = testCtx;
    decode.sampleRateOrPitch = 48000.0f;
    decode.frameSamples = frames;
    decode.inputPtr = packetSlot;
    decode.outputPtr = outputSlot;
    decode.outputBytes = XAPU_OUTPUT_SLOT_STRIDE;
    const auto putPacket = [&](const std::vector<uint8_t>& packet) {
        std::memcpy(packetSlot, packet.data(), packet.size());
        decode.inputBytes = static_cast<uint32_t>(packet.size());
    };

    OpusStreamDecoder reference;
    const auto checkPcm = [&](const std::vector<uint8_t>& packet, uint32_t channels) {
        putPacket(packet);
        fillOutput();
        const auto result = submit(&decode, decode.opcode, S_OK);
        const auto sampleCount = static_cast<size_t>(frames) * channels;
        CHECK(result.outputPtr == outputSlot && result.outputBytes == sampleCount * sizeof(float));
        CHECK(result.outputFrameCount == frames && result.inputData == packetSlot &&
              result.inputDataLength == decode.inputBytes);
        std::vector<float> expected(sampleCount);
        uint32_t decodedFrames = 0u;
        CHECK(Succeeded(reference.DecodeFloat(packet.data(), packet.size(), expected.data(), frames, decodedFrames)));
        CHECK(decodedFrames == frames);
        std::vector<float> actual(sampleCount);
        std::memcpy(actual.data(), outputSlot, result.outputBytes);
        double energy[2]{};
        for (size_t i = 0; i < sampleCount; ++i) {
            CHECK(std::isfinite(actual[i]) && std::abs(actual[i] - expected[i]) < 1.e-6f);
            energy[i % channels] += static_cast<double>(actual[i]) * actual[i];
        }
        for (uint32_t channel = 0; channel < channels; ++channel) {
            CHECK(std::sqrt(energy[channel] / frames) > 0.10);
        }
        CHECK(std::all_of(outputSlot + result.outputBytes, outputSlot + slotBytes,
                          [](uint8_t b) { return b == 0u; }));
        checkGuards();
    };
    putPacket(packet0);
    open(6u, E_NOTIMPL);
    silence(decode, HRESULT_FROM_WIN32(ERROR_INVALID_STATE));
    open(2u, S_OK);
    CHECK(Succeeded(reference.Initialize(48000u, 2u)));
    checkPcm(packet0, 2u);
    checkPcm(packet1, 2u);

    auto invalid = decode;
    invalid.inputBytes = 0u;
    silence(invalid, E_INVALIDARG);
    invalid.inputBytes = 2u;
    invalid.inputPtr = packetSlot + XAPU_INPUT_SLOT_STRIDE - 1u;
    silence(invalid, E_INVALIDARG);
    invalid.inputPtr = outputSlot;
    silence(invalid, E_INVALIDARG);
    invalid.inputPtr = packetSlot;
    packetSlot[0] = 0xF1u; // Two 10 ms CBR frames with an odd payload byte count.
    packetSlot[1] = 0xFFu;
    OpusPacketInfo info{};
    CHECK(InspectOpusPacket(packetSlot, 2u, 48000u, info) && info.totalSamples == frames);
    silence(invalid, E_INVALIDARG);
    packetSlot[0] = 0xF0u; // One 10 ms frame.
    silence(invalid, E_NOTIMPL);

    putPacket(packet0);
    invalid = decode;
    invalid.streamParam = 1u;
    // Non-zero streamParam is Opus pre-skip (frames to discard from start of decoded packet).
    fillOutput();
    {
        const auto spResult = submit(&invalid, invalid.opcode, S_OK);
        const uint32_t expectedEmitFrames = frames - 1u;
        const uint32_t expectedEmitBytes = expectedEmitFrames * 2u * static_cast<uint32_t>(sizeof(float));
        CHECK(spResult.outputPtr == outputSlot && spResult.outputBytes == expectedEmitBytes);
        std::vector<float> refPcm(static_cast<size_t>(frames) * 2u);
        uint32_t refDecoded = 0u;
        CHECK(Succeeded(reference.DecodeFloat(packet0.data(), packet0.size(), refPcm.data(), frames, refDecoded)));
        CHECK(refDecoded == frames);
        std::vector<float> spPcm(static_cast<size_t>(expectedEmitFrames) * 2u);
        std::memcpy(spPcm.data(), outputSlot, spResult.outputBytes);
        double spEnergy = 0.0;
        for (size_t i = 0u; i < spPcm.size(); ++i) {
            CHECK(std::isfinite(spPcm[i]));
            CHECK(std::abs(spPcm[i] - refPcm[i + 2u]) < 1.e-6f);
            spEnergy += static_cast<double>(spPcm[i]) * spPcm[i];
        }
        CHECK(std::sqrt(spEnergy / spPcm.size()) > 0.10);
        CHECK(std::all_of(outputSlot + expectedEmitBytes, outputSlot + slotBytes,
                          [](uint8_t b) { return b == 0u; }));
    }
    // Reset reference and decoder state so subsequent continuous checks match cleanly.
    {
        XAPU_COMMAND_HEADER resetHdr{XAPU_CMD_RESET_STREAM, voice, testSeq, testOpts, testCtx};
        submit(&resetHdr, resetHdr.opcode, S_OK);
        reference.Reset();
    }
    putPacket(packet0);
    invalid = decode;
    invalid.sampleRateOrPitch = 1.0f;
    silence(invalid, E_NOTIMPL);
    invalid = decode;
    invalid.outputBytes -= 2u * sizeof(float);
    silence(invalid, E_INVALIDARG);

    std::array<uint8_t, slotBytes> external{};
    external.fill(0xCC);
    invalid = decode;
    invalid.outputPtr = external.data();
    CHECK(submit(&invalid, invalid.opcode, E_INVALIDARG).outputBytes == 0u);
    CHECK(std::all_of(external.begin(), external.end(), [](uint8_t b) { return b == 0xCCu; }));
    fillOutput();
    invalid.outputPtr = outputSlot + sizeof(float);
    CHECK(submit(&invalid, invalid.opcode, E_INVALIDARG).outputBytes == 0u);
    CHECK(std::all_of(outputSlot, outputSlot + slotBytes, [](uint8_t b) { return b == 0x7Fu; }));
    checkGuards();

    DWORD oldProtection{};
    CHECK(VirtualProtect(packetSlot, 1u, PAGE_NOACCESS, &oldProtection));
    silence(decode, E_INVALIDARG);
    CHECK(VirtualProtect(packetSlot, 1u, oldProtection, &oldProtection));
    CHECK(VirtualProtect(outputSlot, 1u, PAGE_NOACCESS, &oldProtection));
    CHECK(submit(&decode, decode.opcode, E_INVALIDARG).outputBytes == 0u);
    CHECK(VirtualProtect(outputSlot, 1u, oldProtection, &oldProtection));
    checkPcm(packet0, 2u); // The rejected commands must leave the decoder ready for this packet.

    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", L"1"));
    XAPU_SHARED_MEMORY otherShared{};
    XAPU_HANDLE otherSession{};
    CHECK(connect(nullptr, &otherShared, &otherSession) == S_OK);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));
    CHECK(otherSession != session && otherShared.baseAddress != shared.baseAddress);
    auto* otherBase = static_cast<uint8_t*>(otherShared.baseAddress);
    auto otherDecode = decode;
    otherDecode.inputPtr = otherBase;
    otherDecode.outputPtr = otherBase + XAPU_OUTPUT_REGION_OFFSET;
    std::memcpy(otherBase, packet0.data(), packet0.size());
    uint32_t otherTotal = 0u;
    CHECK(enqueue(otherSession, &otherDecode, &otherTotal) == S_OK && otherTotal == 1u && count(session, nullptr) == 0u);
    XAPU_RESULT otherResult{};
    CHECK(WaitDequeue(dequeue, otherSession, &otherResult) == S_OK);
    CHECK(otherResult.voiceIndex == voice && otherResult.errorCode == HRESULT_FROM_WIN32(ERROR_INVALID_STATE));
    CHECK(disconnect(otherSession) == S_OK);

    XAPU_COMMAND_HEADER command{XAPU_CMD_RESET_STREAM, voice, testSeq, testOpts, testCtx};
    submit(&command, command.opcode, S_OK);
    reference.Reset();
    checkPcm(packet0, 2u);
    command.opcode = XAPU_CMD_CLOSE_STREAM;
    submit(&command, command.opcode, S_OK);
    silence(decode, HRESULT_FROM_WIN32(ERROR_INVALID_STATE));
    open(1u, S_OK);
    CHECK(Succeeded(reference.Initialize(48000u, 1u)));
    checkPcm(encode(1u, 0u), 1u);
    command.opcode = 99u;
    submit(&command, command.opcode, E_NOTIMPL);
    std::puts("PASS: Opus mono/stereo PCM, decoder continuity, session isolation, and buffer guards");

    constexpr uint32_t extraResults = 9u;
    for (uint32_t i = 0; i < 2u + extraResults; ++i) {
        command.sequence = i;
        CHECK(enqueue(session, &command, nullptr) ==
              (i < 2u ? S_OK : XAPU_E_QUEUE_FULL));
    }
    CHECK(count(session, nullptr) == 2u);
    CHECK(dequeue(session, reinterpret_cast<XAPU_RESULT*>(1)) == E_INVALIDARG);
    for (uint32_t i = 0; i < 2u; ++i) {
        XAPU_RESULT result{};
        CHECK(WaitDequeue(dequeue, session, &result) == S_OK);
        CHECK(result.sequence == i && result.opcode == command.opcode && result.errorCode == E_NOTIMPL);
    }
    XAPU_RESULT result{};
    CHECK(dequeue(session, &result) == XAPU_E_PENDING_RESULTS);
    CHECK(enqueue(session, &command, nullptr) == S_OK);
    CHECK(WaitDequeue(dequeue, session, &result) == S_OK && result.sequence == command.sequence);
    CHECK(disconnect(session) == S_OK);
    CHECK(dequeue(session, &result) == E_HANDLE && enqueue(session, &decode, nullptr) == E_HANDLE);
    CHECK(disconnect(session) == E_HANDLE && count(session, nullptr) == 0u);
    std::puts("PASS: Opus result ring wrap, failed dequeue retention, and session teardown");
}

void testDefaultOnAndDisableToggle(PFN_XApuConnect connect, PFN_XApuDisconnect disconnect,
                                   PFN_XApuEnqueueCommand enqueue, PFN_XApuGetResultCount count,
                                   PFN_XApuDequeueResult dequeue) {
    using namespace pc_compat::audio;
    constexpr uint32_t frames = 960u;
    constexpr uint32_t channels = 2u;
    constexpr uint32_t voice = 3u;

    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));

    XAPU_HANDLE session{};
    XAPU_SHARED_MEMORY shared{};
    CHECK(connect(nullptr, &shared, &session) == S_OK && session && shared.baseAddress);
    auto* base = static_cast<uint8_t*>(shared.baseAddress);
    auto* inputSlot = base;
    auto* outputSlot = base + XAPU_OUTPUT_REGION_OFFSET;

    std::array<uint8_t, 0x38> openCmd{};
    const XAPU_COMMAND_HEADER openHdr{XAPU_CMD_OPEN_STREAM, voice, 0u};
    std::memcpy(openCmd.data(), &openHdr, sizeof(openHdr));
    std::memcpy(openCmd.data() + 0x18u, &channels, sizeof(channels));
    CHECK(enqueue(session, openCmd.data(), nullptr) == S_OK);
    XAPU_RESULT res{};
    CHECK(WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK);

    std::vector<float> pcm(static_cast<size_t>(frames) * channels);
    for (uint32_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / 48000.0;
        pcm[i * channels] = static_cast<float>(0.4 * std::sin(6.283185307179586 * 440.0 * t));
        pcm[i * channels + 1u] = static_cast<float>(0.3 * std::sin(6.283185307179586 * 880.0 * t));
    }
    std::vector<uint8_t> packet;
    CHECK(Succeeded(EncodeTestOpusCelt20msPacket(pcm.data(), channels, packet)));
    std::memcpy(inputSlot, packet.data(), packet.size());

    XAPU_DECODE_COMMAND dec{};
    dec.opcode = XAPU_CMD_DECODE_PACKET;
    dec.voiceIndex = voice;
    dec.sampleRateOrPitch = 48000.0f;
    dec.frameSamples = frames;
    dec.inputBytes = static_cast<uint32_t>(packet.size());
    dec.inputPtr = inputSlot;
    dec.outputBytes = XAPU_OUTPUT_SLOT_STRIDE;
    dec.outputPtr = outputSlot;
    CHECK(enqueue(session, &dec, nullptr) == S_OK);
    CHECK(WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK);
    CHECK(res.outputBytes == frames * channels * sizeof(float));

    OpusStreamDecoder ref;
    CHECK(Succeeded(ref.Initialize(48000u, channels)));
    std::vector<float> expected(static_cast<size_t>(frames) * channels);
    uint32_t refFrames = 0u;
    CHECK(Succeeded(ref.DecodeFloat(packet.data(), packet.size(), expected.data(), frames, refFrames)));
    CHECK(refFrames == frames);
    std::vector<float> actual(expected.size());
    std::memcpy(actual.data(), outputSlot, res.outputBytes);
    for (size_t i = 0; i < actual.size(); ++i) {
        CHECK(std::abs(actual[i] - expected[i]) < 1.e-6f);
    }
    CHECK(disconnect(session) == S_OK);

    // Verify PC_COMPAT_AUDIO_REAL_DSP=0 restores legacy silence stub.
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", L"0"));
    session = nullptr;
    shared = {};
    CHECK(connect(nullptr, &shared, &session) == S_OK && session && shared.baseAddress);
    base = static_cast<uint8_t*>(shared.baseAddress);
    std::memset(base, 0, 120u);
    std::memset(base + XAPU_OUTPUT_REGION_OFFSET, 0x5Au, XAPU_OUTPUT_SLOT_STRIDE);
    dec.inputPtr = base;
    dec.inputBytes = 120u;
    dec.outputPtr = base + XAPU_OUTPUT_REGION_OFFSET;
    CHECK(enqueue(session, &dec, nullptr) == S_OK && WaitReadyCount(count, session, nullptr, 1u) == 1u);
    CHECK(WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK);
    CHECK(std::all_of(base + XAPU_OUTPUT_REGION_OFFSET, base + XAPU_OUTPUT_REGION_OFFSET + XAPU_OUTPUT_SLOT_STRIDE,
                      [](uint8_t b) { return b == 0u; }));
    CHECK(disconnect(session) == S_OK);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));
    std::puts("PASS: Default-ON Opus decode and PC_COMPAT_AUDIO_REAL_DSP=0 legacy fallback");
}

void testMultiRateFrameSizesAndStreamParam(PFN_XApuConnect connect, PFN_XApuDisconnect disconnect,
                                           PFN_XApuEnqueueCommand enqueue, PFN_XApuGetResultCount count,
                                           PFN_XApuDequeueResult dequeue) {
    using namespace pc_compat::audio;
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));

    XAPU_CONNECT_CONFIG cfg{1u, 256u, 2u, 0x200000u, 0u, 1u}; // 2 MiB shared buffer so 2880 stereo fits easily
    XAPU_SHARED_MEMORY shared{};
    XAPU_HANDLE session{};
    CHECK(connect(&cfg, &shared, &session) == S_OK && session && shared.baseAddress);
    auto* base = static_cast<uint8_t*>(shared.baseAddress);
    auto* inputSlot = base;
    auto* outputSlot = base + XAPU_OUTPUT_REGION_OFFSET;

    constexpr uint32_t voice = 9u;
    constexpr uint32_t channels = 2u;
    std::array<uint8_t, 0x38> openCmd{};
    const XAPU_COMMAND_HEADER openHdr{XAPU_CMD_OPEN_STREAM, voice, 0u};
    std::memcpy(openCmd.data(), &openHdr, sizeof(openHdr));
    std::memcpy(openCmd.data() + 0x18u, &channels, sizeof(channels));
    CHECK(enqueue(session, openCmd.data(), nullptr) == S_OK);
    XAPU_RESULT res{};
    CHECK(WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK);

    // Build a 20 ms 48 kHz stereo CELT packet (TOC + payload).
    std::vector<float> srcPcm(960u * 2u);
    for (uint32_t i = 0u; i < 960u; ++i) {
        const double t = static_cast<double>(i) / 48000.0;
        srcPcm[i * 2u] = static_cast<float>(0.45 * std::sin(6.283185307179586 * 440.0 * t));
        srcPcm[i * 2u + 1u] = static_cast<float>(0.35 * std::sin(6.283185307179586 * 880.0 * t));
    }
    std::vector<uint8_t> pkt20ms;
    CHECK(Succeeded(EncodeTestOpusCelt20msPacket(srcPcm.data(), channels, pkt20ms)));
    CHECK(pkt20ms.size() > 2u);

    const auto runCase = [&](float rate, uint32_t frameSamples, const std::vector<uint8_t>& pkt,
                             uint32_t streamParam, bool requireNonZeroEnergy) {
        CHECK(pkt.size() <= XAPU_INPUT_SLOT_STRIDE);
        std::memcpy(inputSlot, pkt.data(), pkt.size());
        const uint32_t outBytes = frameSamples * channels * static_cast<uint32_t>(sizeof(float));
        const uint32_t expectedFrames = (frameSamples > streamParam) ? (frameSamples - streamParam) : 0u;
        const uint32_t expectedBytes = expectedFrames * channels * static_cast<uint32_t>(sizeof(float));
        std::memset(outputSlot, 0x5Au, outBytes);
        XAPU_DECODE_COMMAND dec{};
        dec.opcode = XAPU_CMD_DECODE_PACKET;
        dec.voiceIndex = voice;
        dec.sampleRateOrPitch = rate;
        dec.streamParam = streamParam;
        dec.frameSamples = frameSamples;
        dec.inputBytes = static_cast<uint32_t>(pkt.size());
        dec.inputPtr = inputSlot;
        dec.outputBytes = outBytes;
        dec.outputPtr = outputSlot;
        CHECK(enqueue(session, &dec, nullptr) == S_OK);
        CHECK(WaitReadyCount(count, session, nullptr, 1u) == 1u);
        XAPU_RESULT r{};
        CHECK(WaitDequeue(dequeue, session, &r) == S_OK);
        CHECK(r.errorCode == S_OK && r.outputBytes == expectedBytes);
        std::vector<float> actual(static_cast<size_t>(expectedFrames) * channels);
        if (expectedBytes > 0u) {
            std::memcpy(actual.data(), outputSlot, expectedBytes);
        }
        CHECK(std::all_of(outputSlot + expectedBytes, outputSlot + outBytes,
                          [](uint8_t b) { return b == 0u; }));
        double energy = 0.0;
        for (float s : actual) {
            CHECK(std::isfinite(s));
            energy += static_cast<double>(s) * s;
        }
        if (requireNonZeroEnergy && !actual.empty()) {
            CHECK(std::sqrt(energy / actual.size()) > 0.05);
        }
    };

    // 1. All RFC 6716 sample rates (20 ms CELT packet yields 160/240/320/480/960 samples).
    runCase(8000.0f,  160u, pkt20ms, 0x01u, true);
    runCase(12000.0f, 240u, pkt20ms, 0x02u, true);
    runCase(16000.0f, 320u, pkt20ms, 0x04u, true);
    runCase(24000.0f, 480u, pkt20ms, 0x08u, true);
    runCase(48000.0f, 960u, pkt20ms, 0x10u, true);

    // 2. Standard 48 kHz frame sizes: 120 (2.5ms), 240 (5ms), 480 (10ms), 1920 (40ms), 2880 (60ms).
    const std::vector<uint8_t> pkt120{0xE4u, 0x00u, 0x00u}; // config=28 (CELT FB 2.5ms), stereo, 1 frame
    const std::vector<uint8_t> pkt240{0xECu, 0x00u, 0x00u}; // config=29 (CELT FB 5ms), stereo, 1 frame
    const std::vector<uint8_t> pkt480{0xF4u, 0x00u, 0x00u}; // config=30 (CELT FB 10ms), stereo, 1 frame
    runCase(48000.0f, 120u, pkt120, 0x20u, false);
    runCase(48000.0f, 240u, pkt240, 0x21u, false);
    runCase(48000.0f, 480u, pkt480, 0x22u, false);

    // 40 ms (2 x 20 ms CBR code=1) and 60 ms (3 x 20 ms CBR code=3) packets with real audio energy.
    const size_t payloadBytes = pkt20ms.size() - 1u;
    std::vector<uint8_t> pkt1920(1u + payloadBytes * 2u);
    pkt1920[0] = static_cast<uint8_t>((pkt20ms[0] & 0xFCu) | 0x01u);
    std::memcpy(pkt1920.data() + 1u, pkt20ms.data() + 1u, payloadBytes);
    std::memcpy(pkt1920.data() + 1u + payloadBytes, pkt20ms.data() + 1u, payloadBytes);
    runCase(48000.0f, 1920u, pkt1920, 0x40u, true);

    std::vector<uint8_t> pkt2880(2u + payloadBytes * 3u);
    pkt2880[0] = static_cast<uint8_t>((pkt20ms[0] & 0xFCu) | 0x03u);
    pkt2880[1] = 0x03u; // CBR, 3 frames
    for (size_t f = 0u; f < 3u; ++f) {
        std::memcpy(pkt2880.data() + 2u + f * payloadBytes, pkt20ms.data() + 1u, payloadBytes);
    }
    runCase(48000.0f, 2880u, pkt2880, 0x60u, true);

    CHECK(disconnect(session) == S_OK);
    std::puts("PASS: RFC 6716 rates (8/12/16/24/48 kHz), frame sizes (120/240/480/960/1920/2880), and streamParam!=0 decoded");
}

void testStreamParamPreSkipAndMmcssNoDemote(const std::filesystem::path& xapuDir,
                                            PFN_XApuConnect connect, PFN_XApuDisconnect disconnect,
                                            PFN_XApuEnqueueCommand enqueue, PFN_XApuDequeueResult dequeue) {
    using namespace pc_compat::audio;
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));

    XAPU_SHARED_MEMORY shared{};
    XAPU_HANDLE session{};
    CHECK(connect(nullptr, &shared, &session) == S_OK && session && shared.baseAddress);
    auto* const base = static_cast<uint8_t*>(shared.baseAddress);
    auto* const inputSlot = base;
    auto* const outputSlot = base + XAPU_OUTPUT_REGION_OFFSET;

    constexpr uint32_t voice = 11u;
    constexpr uint32_t channels = 2u;
    constexpr uint32_t frames = 960u;
    std::array<uint8_t, 0x38> openCmd{};
    const XAPU_COMMAND_HEADER openHdr{XAPU_CMD_OPEN_STREAM, voice, 0u};
    std::memcpy(openCmd.data(), &openHdr, sizeof(openHdr));
    std::memcpy(openCmd.data() + 0x18u, &channels, sizeof(channels));
    CHECK(enqueue(session, openCmd.data(), nullptr) == S_OK);
    XAPU_RESULT res{};
    CHECK(WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK);

    auto encodePkt = [](uint32_t pktIdx) {
        std::vector<float> pcm(static_cast<size_t>(frames) * channels);
        for (uint32_t i = 0u; i < frames; ++i) {
            const double t = static_cast<double>(pktIdx * frames + i) / 48000.0;
            pcm[i * 2u] = static_cast<float>(0.45 * std::sin(6.283185307179586 * 440.0 * t));
            pcm[i * 2u + 1u] = static_cast<float>(0.35 * std::sin(6.283185307179586 * 880.0 * t));
        }
        std::vector<uint8_t> pkt;
        CHECK(Succeeded(EncodeTestOpusCelt20msPacket(pcm.data(), channels, pkt)));
        return pkt;
    };
    const auto pkt0 = encodePkt(0u);
    const auto pkt1 = encodePkt(1u);

    // 1. Exact RFC 6716 pre-skip = 312 (0x138).
    OpusStreamDecoder ref;
    CHECK(Succeeded(ref.Initialize(48000u, channels)));
    std::vector<float> ref0(frames * channels), ref1(frames * channels);
    uint32_t refDec = 0u;
    CHECK(Succeeded(ref.DecodeFloat(pkt0.data(), pkt0.size(), ref0.data(), frames, refDec)) && refDec == frames);
    CHECK(Succeeded(ref.DecodeFloat(pkt1.data(), pkt1.size(), ref1.data(), frames, refDec)) && refDec == frames);

    std::memcpy(inputSlot, pkt0.data(), pkt0.size());
    std::memset(outputSlot, 0x5Au, XAPU_OUTPUT_SLOT_STRIDE);
    XAPU_DECODE_COMMAND dec{};
    dec.opcode = XAPU_CMD_DECODE_PACKET;
    dec.voiceIndex = voice;
    dec.sampleRateOrPitch = 48000.0f;
    dec.streamParam = 0x138u; // 312 frames pre-skip
    dec.frameSamples = frames;
    dec.inputBytes = static_cast<uint32_t>(pkt0.size());
    dec.inputPtr = inputSlot;
    dec.outputBytes = XAPU_OUTPUT_SLOT_STRIDE;
    dec.outputPtr = outputSlot;
    CHECK(enqueue(session, &dec, nullptr) == S_OK);
    CHECK(WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK);
    constexpr uint32_t kPreSkip = 312u;
    constexpr uint32_t kEmitBytes312 = (frames - kPreSkip) * channels * static_cast<uint32_t>(sizeof(float));
    CHECK(res.outputBytes == kEmitBytes312);
    std::vector<float> got((frames - kPreSkip) * channels);
    std::memcpy(got.data(), outputSlot, kEmitBytes312);
    for (size_t i = 0u; i < got.size(); ++i) {
        CHECK(std::abs(got[i] - ref0[i + static_cast<size_t>(kPreSkip) * channels]) < 1.e-6f);
    }
    CHECK(std::all_of(outputSlot + kEmitBytes312, outputSlot + XAPU_OUTPUT_SLOT_STRIDE,
                      [](uint8_t b) { return b == 0u; }));

    // 2. Multi-packet pre-skip (1200 frames = skip entire pkt0 (960) + first 240 of pkt1).
    XAPU_COMMAND_HEADER resetHdr{XAPU_CMD_RESET_STREAM, voice, 0u};
    CHECK(enqueue(session, &resetHdr, nullptr) == S_OK && WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK);
    dec.streamParam = 1200u;
    std::memcpy(inputSlot, pkt0.data(), pkt0.size());
    dec.inputBytes = static_cast<uint32_t>(pkt0.size());
    std::memset(outputSlot, 0x5Au, XAPU_OUTPUT_SLOT_STRIDE);
    CHECK(enqueue(session, &dec, nullptr) == S_OK);
    CHECK(WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK && res.outputBytes == 0u);
    CHECK(std::all_of(outputSlot, outputSlot + XAPU_OUTPUT_SLOT_STRIDE, [](uint8_t b) { return b == 0u; }));

    dec.streamParam = 0u;
    std::memcpy(inputSlot, pkt1.data(), pkt1.size());
    dec.inputBytes = static_cast<uint32_t>(pkt1.size());
    CHECK(enqueue(session, &dec, nullptr) == S_OK);
    CHECK(WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK);
    constexpr uint32_t kRemSkip = 240u;
    constexpr uint32_t kEmitBytes240 = (frames - kRemSkip) * channels * static_cast<uint32_t>(sizeof(float));
    CHECK(res.outputBytes == kEmitBytes240);
    std::vector<float> got1((frames - kRemSkip) * channels);
    std::memcpy(got1.data(), outputSlot, kEmitBytes240);
    for (size_t i = 0u; i < got1.size(); ++i) {
        CHECK(std::abs(got1[i] - ref1[i + static_cast<size_t>(kRemSkip) * channels]) < 1.e-6f);
    }

    // 3. RESET clears any remaining pendingSkipFrames.
    dec.streamParam = 1500u;
    std::memcpy(inputSlot, pkt0.data(), pkt0.size());
    dec.inputBytes = static_cast<uint32_t>(pkt0.size());
    CHECK(enqueue(session, &dec, nullptr) == S_OK && WaitDequeue(dequeue, session, &res) == S_OK && res.outputBytes == 0u);
    CHECK(enqueue(session, &resetHdr, nullptr) == S_OK && WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK);
    dec.streamParam = 0u;
    CHECK(enqueue(session, &dec, nullptr) == S_OK && WaitDequeue(dequeue, session, &res) == S_OK &&
          res.errorCode == S_OK && res.outputBytes == frames * channels * sizeof(float));

    // 4. Cross-DLL MMCSS non-demotion test on a dedicated audio worker thread:
    //    xapu.dll -> AcpHal.dll -> chad.dll on the same thread must NEVER demote MMCSS priority down to 2.
    const auto acpHalPath = xapuDir.parent_path().parent_path() / L"acphal" / L"build" / L"AcpHal.dll";
    const auto chadPath   = xapuDir.parent_path().parent_path() / L"chad" / L"build" / L"chad.dll";
    const HMODULE acpHal = LoadLibraryW(acpHalPath.c_str());
    const HMODULE chadDll = LoadLibraryW(chadPath.c_str());
    CHECK(acpHal != nullptr && chadDll != nullptr);
    const auto acpCreate = load<PFN_AcpHalCreate>(acpHal, "AcpHalCreate");
    const auto chadConnect = load<PFN_XDspConnectWithMaximumStreamLimit>(chadDll, "XDspConnectWithMaximumStreamLimit");
    const auto chadActivate = load<PFN_XDspActivate>(chadDll, "XDspActivate");
    const auto chadSubmit = load<PFN_XDspSubmitCommand>(chadDll, "XDspSubmitCommand");
    const auto chadDeactivate = load<PFN_XDspDeactivate>(chadDll, "XDspDeactivate");
    const auto chadDisconnect = load<PFN_XDspDisconnect>(chadDll, "XDspDisconnect");

    auto runChadBlock = [&]() -> int {
        // CHAD enters the scheduler path on the first submission.
        constexpr UINT32 kBlock = 256u;
        alignas(16) std::array<float, kBlock * 2u + 1u> pcm{};
        pcm.back() = 1.0f;
        HANDLE cSess = nullptr;
        CHECK(chadConnect(pcm.data(), static_cast<UINT32>(sizeof(pcm)), 1u, 1u, 1u, &cSess) == S_OK);
        const ::XDspActivateConfig cfg{1u, 0u, kBlock, 1u, 1u, &pcm.back()};
        ::XDspStreamStatus* status = nullptr;
        HANDLE stream = nullptr;
        CHECK(chadActivate(cSess, &cfg, &status, &stream) == S_OK && status && stream);
        const ::XDspSubmitCommandDesc desc{1.0f, 1.0f, pcm.data(), pcm.data() + kBlock, nullptr};
        UINT32 commandId = 0u;
        CHECK(chadSubmit(stream, &desc, &commandId) == S_OK);
        CHECK(commandId != 0u && status->lastProcessedCommandSequence == commandId);
        const int priority = GetThreadPriority(GetCurrentThread());
        CHECK(chadDeactivate(stream) == S_OK);
        CHECK(chadDisconnect(cSess) == S_OK);
        return priority;
    };

    int prioAfterXapu = 0;
    int prioAfterAcp  = 0;
    int prioAfterChad = 0;
    std::thread audioWorker([&]() {
        // Trigger xapu.dll BoostAudioThreadPriorityOnce()
        XAPU_COMMAND_HEADER h{XAPU_CMD_RESET_STREAM, voice, 0u};
        CHECK(enqueue(session, &h, nullptr) == S_OK);
        XAPU_RESULT wr{};
        CHECK(WaitDequeue(dequeue, session, &wr) == S_OK);
        prioAfterXapu = GetThreadPriority(GetCurrentThread());

        // Trigger AcpHal.dll BoostAudioThreadPriorityOnce() on the SAME thread
        ScarlettAcpHal* hal = nullptr;
        CHECK(acpCreate(&hal) == S_OK && hal != nullptr);
        CHECK(hal->vtable->Connect(hal, 64u, 64u) == S_OK);
        const UINT32 dummyPayload = 0u;
        CHECK(hal->vtable->SubmitCommand(hal, 2u, 0u, 0xFFFFFFFFu, &dummyPayload, 0u) == S_OK);
        prioAfterAcp = GetThreadPriority(GetCurrentThread());
        CHECK(hal->vtable->Disconnect(hal) == S_OK);
        hal->vtable->Destroy(hal);

        prioAfterChad = runChadBlock();
    });
    audioWorker.join();
    CHECK(prioAfterXapu != THREAD_PRIORITY_ERROR_RETURN);
    CHECK(prioAfterAcp >= prioAfterXapu);
    CHECK(prioAfterChad >= prioAfterXapu);
    if (prioAfterXapu >= THREAD_PRIORITY_TIME_CRITICAL) {
        CHECK(prioAfterAcp >= THREAD_PRIORITY_TIME_CRITICAL);
        CHECK(prioAfterChad >= THREAD_PRIORITY_TIME_CRITICAL);
    }
    // Start with CHAD on a fresh thread so it has to choose an owner. The
    // callback must survive dropping the caller DLL before that thread exits.
    std::latch chadRetired{1}, workerCanExit{1};
    std::thread chadWorker([&] {
        CHECK(runChadBlock() != THREAD_PRIORITY_ERROR_RETURN);
        chadRetired.count_down();
        workerCanExit.wait();
    });
    chadRetired.wait();
    CHECK(FreeLibrary(chadDll));
    CHECK(GetModuleHandleW(L"chad.dll") == nullptr);
    CHECK(FreeLibrary(acpHal));
    CHECK(GetModuleHandleW(L"AcpHal.dll") == acpHal);
    workerCanExit.count_down();
    chadWorker.join();
    CHECK(disconnect(session) == S_OK);
    std::printf("PASS: Opus streamParam pre-skip (312 / multi-packet 1200 / reset) & cross-DLL MMCSS no-demote (prio=%d->%d->%d)\n",
                prioAfterXapu, prioAfterAcp, prioAfterChad);
}

void testCrossDllSharedHost(const std::filesystem::path& xapuPath, HMODULE xapu,
                            PFN_XApuConnect connect, PFN_XApuDisconnect disconnect,
                            PFN_XApuEnqueueCommand enqueue, PFN_XApuDequeueResult dequeue) {
    namespace audio = pc_compat::audio;
    CHECK(GetModuleHandleW(L"AcpHal.dll") == nullptr);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_OUTPUT", L"auto"));
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_TAP_OFFLOAD", nullptr));

    XAPU_CONNECT_CONFIG cfg{1u, 256u, 2u, XAPU_DEFAULT_SHARED_MEM_BYTES, 0u, 1u};
    XAPU_SHARED_MEMORY mem{};
    XAPU_HANDLE session = nullptr;
    CHECK(connect(&cfg, &mem, &session) == S_OK);
    const auto acpHalPath = xapuPath.parent_path().parent_path().parent_path() / L"acphal" / L"build" / L"AcpHal.dll";
    const HMODULE acpHal = LoadLibraryW(acpHalPath.c_str());
    CHECK(acpHal != nullptr);
    const auto getShared = load<audio::PFN_PcCompatAudioGetSharedHost>(acpHal, "PcCompatAudioGetSharedHost");
    const audio::PcCompatAudioSharedHostV1* shared = getShared(audio::kPcCompatAudioSharedHostAbiVersion);
    CHECK(shared != nullptr && shared->GetTelemetrySnapshot != nullptr);

    audio::PcCompatAudioTelemetrySnapshot before{};
    CHECK(shared->GetTelemetrySnapshot(&before) == 0);
    CHECK(FreeLibrary(acpHal));
    CHECK(GetModuleHandleW(L"AcpHal.dll") == acpHal);
    auto* const bytes = static_cast<uint8_t*>(mem.baseAddress);

    alignas(8) uint8_t openBuf[0x38]{};
    const uint32_t opOpen = XAPU_CMD_OPEN_STREAM;
    const uint32_t voiceIdx = 5u;
    const uint32_t channels = 1u;
    std::memcpy(openBuf + 0x00, &opOpen, sizeof(opOpen));
    std::memcpy(openBuf + 0x04, &voiceIdx, sizeof(voiceIdx));
    std::memcpy(openBuf + 0x18, &channels, sizeof(channels));
    CHECK(enqueue(session, openBuf, nullptr) == S_OK);
    XAPU_RESULT res{};
    CHECK(WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK);

    std::vector<uint8_t> pkt(24u, 0u);
    pkt[0] = 0xF8u; // CELT FB 20 ms mono, 1 frame
    pkt[1] = 0x7Fu;
    pkt[2] = 0x55u;
    std::memcpy(bytes, pkt.data(), pkt.size());

    XAPU_DECODE_COMMAND cmd{};
    cmd.opcode = XAPU_CMD_DECODE_PACKET;
    cmd.voiceIndex = voiceIdx;
    cmd.sampleRateOrPitch = 48000.0f;
    cmd.frameSamples = 960u;
    cmd.inputBytes = static_cast<uint32_t>(pkt.size());
    cmd.inputPtr = bytes;
    cmd.outputBytes = 960u * sizeof(float);
    cmd.outputPtr = bytes + 0x14000u;
    CHECK(enqueue(session, &cmd, nullptr) == S_OK);
    // Drop the caller's only XAPU reference while the four worker lanes still exist.
    CHECK(FreeLibrary(xapu));
    CHECK(GetModuleHandleW(L"xapu.dll") == xapu);
    CHECK(WaitDequeue(dequeue, session, &res) == S_OK && res.errorCode == S_OK);

    audio::PcCompatAudioTelemetrySnapshot after{};
    CHECK(shared->GetTelemetrySnapshot(&after) == 0);
    CHECK(after.sharedProviderOwner == 1u);
    CHECK(after.xapuFramesDecoded >= before.xapuFramesDecoded + 960u);
    CHECK(after.wasapiActivated == 0u); // Opus memory offload must NOT double-play via WASAPI

    CHECK(disconnect(session) == S_OK);
    CHECK(LoadLibraryW(xapuPath.c_str()) == xapu); // Reacquire main's test reference.
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_OUTPUT", nullptr));
    std::puts("PASS: late-bound AcpHal telemetry, no double-play, and continued async XApu use after FreeLibrary");
}

void testAsyncBatchOrderingAndSlotReuse(PFN_XApuConnect connect, PFN_XApuDisconnect disconnect,
                                       PFN_XApuEnqueueCommand enqueue, PFN_XApuGetResultCount count,
                                       PFN_XApuDequeueResult dequeue, bool unordered) {
    using namespace pc_compat::audio;
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_XAPU_ASYNC_DECODE", nullptr));

    XAPU_CONNECT_CONFIG cfg{1u, 256u, 4u, XAPU_DEFAULT_SHARED_MEM_BYTES, 0u, unordered ? XAPU_CONNECT_OPT_DISABLE_FIFO_ORDERING : XAPU_CONNECT_OPT_NONE};
    XAPU_SHARED_MEMORY shared{};
    XAPU_HANDLE session = nullptr;
    CHECK(connect(&cfg, &shared, &session) == S_OK && session && shared.baseAddress);
    auto* const base = static_cast<uint8_t*>(shared.baseAddress);

    constexpr uint32_t kVoices = 16u;
    constexpr uint32_t kRounds = 4u;
    constexpr uint32_t kFrames = 960u;
    constexpr uint32_t kChannels = 2u;
    constexpr uint32_t kTotalJobs = kVoices * kRounds; // 64 slots (< 128)

    std::array<OpusStreamDecoder, kVoices> refs;
    std::array<std::array<std::vector<uint8_t>, kRounds>, kVoices> packets;
    std::array<std::array<std::vector<float>, kRounds>, kVoices> expectedPcm;

    for (uint32_t v = 0u; v < kVoices; ++v) {
        const uint32_t voiceId = v * 2u; // Even stride exercises lane hash distribution across all 4 workers.
        alignas(8) uint8_t openBuf[0x38]{};
        const XAPU_COMMAND_HEADER openHdr{XAPU_CMD_OPEN_STREAM, voiceId, 0u};
        std::memcpy(openBuf, &openHdr, sizeof(openHdr));
        std::memcpy(openBuf + 0x18u, &kChannels, sizeof(kChannels));
        CHECK(enqueue(session, openBuf, nullptr) == S_OK);
        XAPU_RESULT r{};
        CHECK(WaitDequeue(dequeue, session, &r) == S_OK && r.errorCode == S_OK);
        CHECK(Succeeded(refs[v].Initialize(48000u, kChannels)));

        for (uint32_t round = 0u; round < kRounds; ++round) {
            std::vector<float> src(static_cast<size_t>(kFrames) * kChannels);
            const double fL = 220.0 + 40.0 * static_cast<double>(v);
            const double fR = 440.0 + 55.0 * static_cast<double>(v);
            for (uint32_t i = 0u; i < kFrames; ++i) {
                const double t = static_cast<double>(round * kFrames + i) / 48000.0;
                src[i * 2u] = static_cast<float>(0.40 * std::sin(6.283185307179586 * fL * t));
                src[i * 2u + 1u] = static_cast<float>(0.30 * std::sin(6.283185307179586 * fR * t));
            }
            CHECK(Succeeded(EncodeTestOpusCelt20msPacket(src.data(), kChannels, packets[v][round])));
            expectedPcm[v][round].resize(static_cast<size_t>(kFrames) * kChannels);
            uint32_t decFrames = 0u;
            CHECK(Succeeded(refs[v].DecodeFloat(
                packets[v][round].data(), packets[v][round].size(),
                expectedPcm[v][round].data(), kFrames, decFrames)));
            CHECK(decFrames == kFrames);
        }
    }

    // 1. Batched multi-voice enqueue (64 concurrent in-flight packets) + strict FIFO dequeue + bit-exact PCM check.
    for (uint32_t round = 0u; round < kRounds; ++round) {
        for (uint32_t v = 0u; v < kVoices; ++v) {
            const uint32_t slot = round * kVoices + v;
            auto* inSlot = base + static_cast<size_t>(slot) * XAPU_INPUT_SLOT_STRIDE;
            auto* outSlot = base + XAPU_OUTPUT_REGION_OFFSET + static_cast<size_t>(slot) * XAPU_OUTPUT_SLOT_STRIDE;
            std::memcpy(inSlot, packets[v][round].data(), packets[v][round].size());
            XAPU_DECODE_COMMAND cmd{};
            cmd.opcode = XAPU_CMD_DECODE_PACKET;
            cmd.voiceIndex = v * 2u;
            cmd.sequence = 0x100u + slot;
            cmd.sampleRateOrPitch = 48000.0f;
            cmd.frameSamples = kFrames;
            cmd.inputBytes = static_cast<uint32_t>(packets[v][round].size());
            cmd.inputPtr = inSlot;
            cmd.outputBytes = XAPU_OUTPUT_SLOT_STRIDE;
            cmd.outputPtr = outSlot;
            CHECK(enqueue(session, &cmd, nullptr) == S_OK);
        }
    }
    CHECK(WaitReadyCount(count, session, nullptr, kTotalJobs) == kTotalJobs);
    std::array<uint32_t, kVoices> nextRound{};
    uint32_t reordered = 0u;
    for (uint32_t i = 0u; i < kTotalJobs; ++i) {
        XAPU_RESULT r{};
        CHECK(WaitDequeue(dequeue, session, &r) == S_OK);
        CHECK(r.sequence >= 0x100u && r.sequence < 0x100u + kTotalJobs);
        const uint32_t slot = r.sequence - 0x100u;
        const uint32_t v = slot % kVoices;
        const uint32_t round = slot / kVoices;
        CHECK(round == nextRound[v]++);
        if (slot != i) ++reordered;
        CHECK(unordered || slot == i);
        auto* outSlot = base + XAPU_OUTPUT_REGION_OFFSET + static_cast<size_t>(slot) * XAPU_OUTPUT_SLOT_STRIDE;
        CHECK(r.opcode == XAPU_CMD_DECODE_PACKET && r.voiceIndex == v * 2u &&
              r.errorCode == S_OK && r.outputPtr == outSlot && r.outputBytes == XAPU_OUTPUT_SLOT_STRIDE);
        std::vector<float> got(static_cast<size_t>(kFrames) * kChannels);
        std::memcpy(got.data(), outSlot, XAPU_OUTPUT_SLOT_STRIDE);
        for (size_t sample = 0u; sample < got.size(); ++sample) {
            CHECK(std::abs(got[sample] - expectedPcm[v][round][sample]) < 1.e-6f);
        }
    }
    CHECK(count(session, nullptr) == 0u);

    // 2. Back-to-back same-output-slot reuse + interleaved voice RESET mid-flight.
    auto* sharedOut0 = base + XAPU_OUTPUT_REGION_OFFSET;
    auto* in0 = base;
    std::memcpy(in0, packets[0][0].data(), packets[0][0].size());
    XAPU_DECODE_COMMAND reuseCmd{};
    reuseCmd.opcode = XAPU_CMD_DECODE_PACKET;
    reuseCmd.voiceIndex = 0u;
    reuseCmd.sampleRateOrPitch = 48000.0f;
    reuseCmd.frameSamples = kFrames;
    reuseCmd.inputBytes = static_cast<uint32_t>(packets[0][0].size());
    reuseCmd.inputPtr = in0;
    reuseCmd.outputBytes = XAPU_OUTPUT_SLOT_STRIDE;
    reuseCmd.outputPtr = sharedOut0;
    XAPU_COMMAND_HEADER reset0{XAPU_CMD_RESET_STREAM, 0u, 0u};
    reset0.sequence = 1u;
    CHECK(enqueue(session, &reset0, nullptr) == S_OK);
    reuseCmd.sequence = 2u;
    CHECK(enqueue(session, &reuseCmd, nullptr) == S_OK);
    reset0.sequence = 3u;
    CHECK(enqueue(session, &reset0, nullptr) == S_OK);
    reuseCmd.sequence = 4u;
    CHECK(enqueue(session, &reuseCmd, nullptr) == S_OK);
    for (uint32_t f = 1u; f <= 4u; ++f) {
        XAPU_RESULT r{};
        CHECK(WaitDequeue(dequeue, session, &r) == S_OK && r.errorCode == S_OK && r.sequence == f);
    }
    std::vector<float> afterReset(static_cast<size_t>(kFrames) * kChannels);
    std::memcpy(afterReset.data(), sharedOut0, XAPU_OUTPUT_SLOT_STRIDE);
    for (size_t i = 0u; i < afterReset.size(); ++i) {
        CHECK(std::abs(afterReset[i] - expectedPcm[0][0][i]) < 1.e-6f);
    }

    // A malformed packet after worker startup must publish its error at the
    // reserved result slot, silence the output, and leave the ring reusable.
    reset0.sequence = 5u;
    CHECK(enqueue(session, &reset0, nullptr) == S_OK);
    XAPU_RESULT invalid{};
    CHECK(WaitDequeue(dequeue, session, &invalid) == S_OK && invalid.sequence == 5u && invalid.errorCode == S_OK);
    in0[0] = 0xFBu; // Frame-count code 3 requires a second header byte.
    std::memset(sharedOut0, 0xA5, XAPU_OUTPUT_SLOT_STRIDE);
    reuseCmd.sequence = 6u;
    reuseCmd.inputBytes = 1u;
    CHECK(enqueue(session, &reuseCmd, nullptr) == S_OK);
    CHECK(WaitDequeue(dequeue, session, &invalid) == S_OK && invalid.sequence == 6u &&
          invalid.errorCode == E_INVALIDARG && invalid.outputFrameCount == 0u);
    CHECK(std::all_of(sharedOut0, sharedOut0 + XAPU_OUTPUT_SLOT_STRIDE, [](uint8_t b) { return b == 0u; }));

    std::memcpy(in0, packets[0][0].data(), packets[0][0].size());
    reuseCmd.inputBytes = static_cast<uint32_t>(packets[0][0].size());
    reuseCmd.sequence = 7u;
    CHECK(enqueue(session, &reuseCmd, nullptr) == S_OK);
    CHECK(WaitDequeue(dequeue, session, &invalid) == S_OK && invalid.sequence == 7u && invalid.errorCode == S_OK);
    std::memcpy(afterReset.data(), sharedOut0, XAPU_OUTPUT_SLOT_STRIDE);
    for (size_t i = 0u; i < afterReset.size(); ++i) {
        CHECK(std::abs(afterReset[i] - expectedPcm[0][0][i]) < 1.e-6f);
    }

    CHECK(disconnect(session) == S_OK);
    std::printf("PASS: Async %s 16-voice 64-in-flight batch, per-stream ordering, slot reuse, reordered=%u\n",
                unordered ? "unordered" : "FIFO", reordered);
}

void testConverters(PFN_XApuConnect connect, PFN_XApuDisconnect disconnect,
                    PFN_XApuEnqueueCommand enqueue, PFN_XApuDequeueResult dequeue) {
    using namespace pc_compat::audio;
    for (const uint32_t type : {2u, 3u}) {
        const uint32_t block = type == 2u ? 480u : 256u;
        const uint32_t ch = type == 2u ? 1u : 2u;
        XAPU_CONNECT_CONFIG cfg{type, 4u, 4u, 0x10000u, block,
            XAPU_CONNECT_OPT_DEINTERLEAVED_INPUT | XAPU_CONNECT_OPT_DEINTERLEAVED_OUTPUT};
        XAPU_HANDLE session{};
        XAPU_SHARED_MEMORY shared{};
        CHECK(connect(&cfg, &shared, &session) == S_OK);
        auto* base = static_cast<uint8_t*>(shared.baseAddress);
        auto* input = reinterpret_cast<float*>(base);
        auto* output = reinterpret_cast<float*>(base + 0x2000u);
        auto submit = [&](const void* cmd, HRESULT expected = S_OK) {
            CHECK(enqueue(session, cmd, nullptr) == S_OK);
            XAPU_RESULT result{};
            CHECK(WaitDequeue(dequeue, session, &result) == S_OK);
            CHECK(result.errorCode == expected);
            return result;
        };
        XAPU_ACTIVATE_COMMAND open{};
        open.id.opcode = XAPU_CMD_OPEN_STREAM;
        open.startPitch = 1.0f;
        open.channelCount = ch;
        open.processingBuffer = base + 0x4000u;
        open.processingBufferLength = (1920u + block) * ch * 4u - 16u;
        submit(&open, XAPU_E_BUFFER_TOO_SMALL);
        open.processingBufferLength += 16u;
        submit(&open);
        submit(&open, XAPU_E_ALREADY_ACTIVE);
        XAPU_DECODE_COMMAND process{};
        process.opcode = XAPU_CMD_DECODE_PACKET;
        process.sampleRateOrPitch = 1.0f;
        process.inputPtr = input;
        process.outputPtr = output;
        process.outputBytes = block * ch * 4u;
        if (type == 2u) {
            std::array<float, 960> source{}, reference{};
            for (uint32_t i = 0; i < 960u; ++i)
                source[i] = 0.3f * std::sin(static_cast<float>(i) * 0.07f);
            std::vector<uint8_t> packet;
            CHECK(Succeeded(EncodeTestOpusCelt20msPacket(source.data(), 1u, packet)));
            OpusStreamDecoder decoder;
            CHECK(Succeeded(decoder.Initialize(48000u, 1u)));
            uint32_t decoded = 0u;
            CHECK(Succeeded(decoder.DecodeFloat(packet.data(), packet.size(), reference.data(), 960u, decoded)));
            CHECK(decoded == 960u);
            std::memcpy(input, packet.data(), packet.size());
            process.inputBytes = static_cast<uint32_t>(packet.size());
            process.frameSamples = 0xFFFFFFFFu;
            auto r = submit(&process);
            CHECK(r.outputFrameCount == block && (r.state & XAPU_STATE_MORE_OUTPUT_AVAILABLE));
            for (uint32_t i = 0; i < block; ++i) CHECK(std::abs(output[i] - reference[i]) < 1e-6f);
            process.inputBytes = 0u;
            r = submit(&process);
            CHECK(r.outputFrameCount == block && (r.state & XAPU_STATE_NEED_MORE_INPUT));
            for (uint32_t i = 0; i < block; ++i) CHECK(std::abs(output[i] - reference[block + i]) < 1e-6f);
        } else {
            process.frameSamples = 128u;
            process.inputBytes = process.frameSamples * ch * 4u;
            for (uint32_t part = 0; part < 2u; ++part) {
                for (uint32_t i = 0; i < 128u; ++i) {
                    input[i] = static_cast<float>(part * 128u + i) / 256.0f;
                    input[128u + i] = -input[i];
                }
                const auto r = submit(&process);
                CHECK(r.outputFrameCount == (part ? block : 0u));
            }
            for (uint32_t i = 0; i < block; ++i) {
                CHECK(output[i] == static_cast<float>(i) / 256.0f);
                CHECK(output[block + i] == -output[i]);
            }
            process.options = XAPU_CMD_OPT_FLUSH;
            auto r = submit(&process);
            CHECK(r.outputFrameCount == 128u && r.outputBytes == 1024u);
            for (uint32_t i = 0; i < 128u; ++i) {
                CHECK(output[i] == input[i] && output[block + i] == input[128u + i]);
            }
            XAPU_COMMAND_HEADER reset{XAPU_CMD_RESET_STREAM};
            submit(&reset);
            process.options = 0u;
            process.sampleRateOrPitch = 2.0f;
            process.pitchRampRate = 1.0f;
            process.frameSamples = 512u;
            process.inputBytes = 512u * ch * 4u;
            for (uint32_t i = 0; i < 512u; ++i) {
                input[i] = static_cast<float>(i) / 512.0f;
                input[512u + i] = -input[i];
            }
            r = submit(&process);
            CHECK(r.outputFrameCount == block && r.currentPitch == 2.0f);
            for (uint32_t i = 0; i < block; ++i) {
                const uint32_t frame = i ? i * 2u - 1u : 0u;
                CHECK(output[i] == input[frame] && output[block + i] == -input[frame]);
            }
            process.outputBytes = 16u;
            submit(&process, XAPU_E_BUFFER_TOO_SMALL);
        }
        XAPU_COMMAND_HEADER close{XAPU_CMD_CLOSE_STREAM};
        submit(&close);
        CHECK(disconnect(session) == S_OK);
    }
    std::puts("PASS: DecodeConvertOpus and ConvertPCM, processing buffer, planar output, pitch ramp, partial flush and reset");
}

void testGdkxEventAndCounters(PFN_XApuConnect connect, PFN_XApuDisconnect disconnect,
                              PFN_XApuEnqueueCommand enqueue, PFN_XApuGetResultCount count,
                              PFN_XApuDequeueResult dequeue) {
    // Verify EnableResultReadyEvent returns a real Win32 event HANDLE at +0x08 (never sizeBytes),
    // signals on XAPU_CMD_OPT_SIGNAL_ON_COMPLETION, and totalCommandCount/totalResultCount are monotonic.
    XAPU_CONNECT_CONFIG cfg{1u, 16u, 2u, XAPU_DEFAULT_SHARED_MEM_BYTES, 0u,
                            XAPU_CONNECT_OPT_DISABLE_FIFO_ORDERING | XAPU_CONNECT_OPT_ENABLE_RESULT_READY_EVENT};
    XAPU_SHARED_MEMORY out{};
    XAPU_HANDLE session = nullptr;
    CHECK(connect(&cfg, &out, &session) == S_OK && session != nullptr);
    CHECK(out.baseAddress != nullptr);
    CHECK(out.resultReadyEvent != nullptr);
    CHECK(out.resultReadyEvent != reinterpret_cast<HANDLE>(static_cast<uintptr_t>(XAPU_DEFAULT_SHARED_MEM_BYTES)));
    CHECK(WaitForSingleObject(out.resultReadyEvent, 0u) == WAIT_TIMEOUT);

    // Unwritable totalCommandCount pointer must fail cleanly without mutating queue.
    XAPU_COMMAND_HEADER cmd{XAPU_CMD_RESET_STREAM, 0u, 101u, XAPU_CMD_OPT_NONE, reinterpret_cast<void*>(0xBEEFu)};
    CHECK(enqueue(session, &cmd, reinterpret_cast<uint32_t*>(1)) == E_INVALIDARG);
    uint32_t totalRes = 99u;
    CHECK(count(session, &totalRes) == 0u && totalRes == 0u);

    // Command without SignalOnCompletion must not signal event.
    uint32_t totalCmd = 0u;
    CHECK(enqueue(session, &cmd, &totalCmd) == S_OK && totalCmd == 1u);
    CHECK(WaitForSingleObject(out.resultReadyEvent, 0u) == WAIT_TIMEOUT);
    CHECK(WaitReadyCount(count, session, &totalRes, 1u) == 1u && totalRes == 1u);

    // Command with SignalOnCompletion must signal resultReadyEvent.
    cmd.sequence = 102u;
    cmd.options = XAPU_CMD_OPT_SIGNAL_ON_COMPLETION;
    CHECK(enqueue(session, &cmd, &totalCmd) == S_OK && totalCmd == 2u);
    CHECK(WaitForSingleObject(out.resultReadyEvent, 1000u) == WAIT_OBJECT_0);
    CHECK(count(session, &totalRes) == 2u && totalRes == 2u);

    XAPU_RESULT r{};
    CHECK(WaitDequeue(dequeue, session, &r) == S_OK && r.sequence == 101u && r.options == XAPU_CMD_OPT_NONE &&
          r.context == reinterpret_cast<void*>(0xBEEFu) && r.errorCode == S_OK);
    CHECK(WaitDequeue(dequeue, session, &r) == S_OK && r.sequence == 102u && r.options == XAPU_CMD_OPT_SIGNAL_ON_COMPLETION &&
          r.errorCode == S_OK);
    // totalResultCount remains monotonic (2) even when ready queue is empty (0).
    CHECK(count(session, &totalRes) == 0u && totalRes == 2u);
    CHECK(dequeue(session, &r) == XAPU_E_PENDING_RESULTS);
    CHECK(disconnect(session) == S_OK);
    // Invalid handle writes 0 to totalResultCount.
    totalRes = 77u;
    CHECK(count(session, &totalRes) == 0u && totalRes == 0u);
    std::puts("PASS: GDKX resultReadyEvent signaling and monotonic totalCommandCount/totalResultCount verified");
}

int main() {
    wchar_t executable[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable));
    CHECK(length && length < ARRAYSIZE(executable));
    const auto path = std::filesystem::path(executable).parent_path() / L"xapu.dll";
    const HMODULE dll = LoadLibraryW(path.c_str());
    CHECK(dll);

    const auto connect    = load<PFN_XApuConnect>(dll, "XApuConnect");
    const auto dequeue    = load<PFN_XApuDequeueResult>(dll, "XApuDequeueResult");
    const auto disconnect = load<PFN_XApuDisconnect>(dll, "XApuDisconnect");
    const auto enqueue    = load<PFN_XApuEnqueueCommand>(dll, "XApuEnqueueCommand");
    const auto count      = load<PFN_XApuGetResultCount>(dll, "XApuGetResultCount");
    // Exercise the silence-stub fallback path (PC_COMPAT_AUDIO_REAL_DSP=0) for ABI and queue checks.
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", L"0"));

    // 1. Validate error paths on XApuConnect.
    XAPU_CONNECT_CONFIG cfg{1u, 256u, 8u, 0x104000u, 0u, 1u};
    XAPU_SHARED_MEMORY shared{};
    XAPU_HANDLE session = nullptr;
    CHECK(connect(&cfg, &shared, nullptr) == E_INVALIDARG);
    XAPU_CONNECT_CONFIG badCfg = cfg;
    badCfg.sharedMemoryBytes = XAPU_MAX_SHARED_MEM_BYTES + 4096u;
    CHECK(connect(&badCfg, &shared, &session) == E_INVALIDARG && session == nullptr);

    // 2. Standard Scarlett XApuConnect startup call.
    CHECK(connect(&cfg, &shared, &session) == S_OK);
    CHECK(session != nullptr);
    CHECK(shared.baseAddress != nullptr);
    CHECK(shared.resultReadyEvent == nullptr);

    // Verify shared memory is zero-initialized and writable at both input and output regions.
    auto* sharedBytes = static_cast<uint8_t*>(shared.baseAddress);
    CHECK(sharedBytes[0] == 0 && sharedBytes[0x14000] == 0 && sharedBytes[0x104000 - 1] == 0);
    std::memset(sharedBytes + 0x14000, 0x7Fu, 0x1E00u);

    // 3. Open stream (opcode 1, 0x38 bytes).
    alignas(8) uint8_t openBuf[0x38]{};
    const uint32_t opOpen = XAPU_CMD_OPEN_STREAM;
    const uint32_t voiceIdx = 7u;
    const uint32_t channels = 2u;
    std::memcpy(openBuf + 0x00, &opOpen, sizeof(opOpen));
    std::memcpy(openBuf + 0x04, &voiceIdx, sizeof(voiceIdx));
    std::memcpy(openBuf + 0x18, &channels, sizeof(channels));
    uint32_t totalCmd = 0u;
    CHECK(enqueue(session, openBuf, &totalCmd) == S_OK && totalCmd == 1u);

    // 4. Decode Opus packet (opcode 3, 0x40 bytes).
    XAPU_DECODE_COMMAND decodeCmd{};
    decodeCmd.opcode            = XAPU_CMD_DECODE_PACKET;
    decodeCmd.voiceIndex        = voiceIdx;
    decodeCmd.sampleRateOrPitch = 48000.0f;
    decodeCmd.frameSamples      = 0x3C0u;
    decodeCmd.inputBytes        = 120u;
    decodeCmd.inputPtr          = sharedBytes + (2u * 0x280u);
    decodeCmd.outputBytes       = channels * 0xF00u; // 0x1E00 (7680 bytes = 960 stereo float32)
    decodeCmd.outputPtr         = sharedBytes + 0x14000u;
    CHECK(enqueue(session, &decodeCmd, &totalCmd) == S_OK && totalCmd == 2u);
    // Output region must be zeroed to clean float32 silence.
    for (size_t i = 0; i < 0x1E00u; ++i) {
        CHECK(sharedBytes[0x14000u + i] == 0u);
    }

    // 5. Reset stream (opcode 5, 0x40 bytes).
    alignas(8) uint8_t resetBuf[0x40]{};
    const uint32_t opReset = XAPU_CMD_RESET_STREAM;
    const uint64_t resetFlag = 0x400000000ULL;
    std::memcpy(resetBuf + 0x00, &opReset, sizeof(opReset));
    std::memcpy(resetBuf + 0x04, &voiceIdx, sizeof(voiceIdx));
    std::memcpy(resetBuf + 0x08, &resetFlag, sizeof(resetFlag));
    CHECK(enqueue(session, resetBuf, &totalCmd) == S_OK && totalCmd == 3u);

    // 6. Close stream (opcode 2, strictly 12 bytes at end of committed page).
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    auto* guardPages = static_cast<uint8_t*>(VirtualAlloc(nullptr, 2u * si.dwPageSize, MEM_RESERVE, PAGE_NOACCESS));
    CHECK(guardPages && VirtualAlloc(guardPages, si.dwPageSize, MEM_COMMIT, PAGE_READWRITE));
    uint8_t* closeAtEdge = guardPages + si.dwPageSize - XAPU_MIN_COMMAND_HEADER_BYTES;
    const uint32_t closeHeader3[3]{XAPU_CMD_CLOSE_STREAM, voiceIdx, 0u};
    std::memcpy(closeAtEdge, closeHeader3, sizeof(closeHeader3));
    CHECK(enqueue(session, closeAtEdge, &totalCmd) == S_OK && totalCmd == 4u);
    CHECK(enqueue(session, guardPages + si.dwPageSize, nullptr) == E_INVALIDARG);
    VirtualFree(guardPages, 0, MEM_RELEASE);

    // 7. Unknown opcode handled safely.
    XAPU_COMMAND_HEADER otherCmd{99u, voiceIdx, 0u};
    CHECK(enqueue(session, &otherCmd, &totalCmd) == S_OK && totalCmd == 5u);

    // 8. Exact result count and 2-arg XApuDequeueResult into exact 0x50-byte XAPU_RESULT buffer.
    uint32_t totalRes = 0u;
    CHECK(count(session, &totalRes) == 5u && totalRes == 5u);
    struct CallerStackFrame {
        XAPU_RESULT result;
        uint8_t     tailGuard[16];
    } frame{};
    std::memset(frame.tailGuard, 0xCC, sizeof(frame.tailGuard));

    CHECK(WaitDequeue(dequeue, session, &frame.result) == S_OK);
    CHECK(frame.result.opcode == XAPU_CMD_OPEN_STREAM && frame.result.voiceIndex == voiceIdx && frame.result.errorCode == S_OK);

    CHECK(WaitDequeue(dequeue, session, &frame.result) == S_OK);
    CHECK(frame.result.opcode == XAPU_CMD_DECODE_PACKET && frame.result.voiceIndex == voiceIdx &&
          frame.result.errorCode == S_OK && frame.result.outputFrameCount == 0x3C0u &&
          frame.result.outputBytes == 0x1E00u && frame.result.outputPtr == decodeCmd.outputPtr &&
          frame.result.inputDataLength == decodeCmd.inputBytes && frame.result.inputData == decodeCmd.inputPtr);

    CHECK(WaitDequeue(dequeue, session, &frame.result) == S_OK);
    CHECK(frame.result.opcode == XAPU_CMD_RESET_STREAM && frame.result.voiceIndex == voiceIdx);

    CHECK(WaitDequeue(dequeue, session, &frame.result) == S_OK);
    CHECK(frame.result.opcode == XAPU_CMD_CLOSE_STREAM && frame.result.voiceIndex == voiceIdx);

    CHECK(WaitDequeue(dequeue, session, &frame.result) == S_OK);
    CHECK(frame.result.opcode == 99u && frame.result.voiceIndex == voiceIdx && frame.result.errorCode == S_OK);

    // Ensure guard bytes past 0x50 (80) bytes were never touched.
    for (uint8_t b : frame.tailGuard) {
        CHECK(b == 0xCCu);
    }

    // Empty queue returns 0 count and negative XAPU_E_PENDING_RESULTS.
    CHECK(count(session, &totalRes) == 0u && totalRes == 5u);
    CHECK(dequeue(session, &frame.result) == XAPU_E_PENDING_RESULTS);
    CHECK(dequeue(session, nullptr) == E_INVALIDARG);

    // 9. Disconnect and invalid-handle checks (XApuGetResultCount must return 0 on invalid handle).
    CHECK(disconnect(session) == S_OK);
    for (const auto invalid : {session, static_cast<XAPU_HANDLE>(nullptr), INVALID_HANDLE_VALUE}) {
        CHECK(disconnect(invalid) == E_HANDLE);
        CHECK(enqueue(invalid, &otherCmd, nullptr) == E_HANDLE);
        CHECK(dequeue(invalid, &frame.result) == E_HANDLE);
        CHECK(count(invalid, nullptr) == 0u);
    }

    // 10. Multi-threaded connect/enqueue/dequeue/disconnect stress & ring wrap.
    XAPU_HANDLE mtSession = nullptr;
    XAPU_SHARED_MEMORY mtShared{};
    CHECK(connect(nullptr, &mtShared, &mtSession) == S_OK && mtSession && mtShared.baseAddress);
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            for (uint32_t i = 0; i < 400u; ++i) {
                XAPU_COMMAND_HEADER h{XAPU_CMD_RESET_STREAM, static_cast<uint32_t>(t * 64 + i % 64), 0u};
                const HRESULT hr = enqueue(mtSession, &h, nullptr);
                CHECK(hr == S_OK || hr == XAPU_E_QUEUE_FULL);
            }
        });
    }
    for (auto& th : workers) th.join();
    uint32_t mtTotalRes = 0u;
    const uint32_t remaining = count(mtSession, &mtTotalRes);
    CHECK(remaining == 512u && mtTotalRes == remaining);
    for (uint32_t i = 0; i < remaining; ++i) {
        XAPU_RESULT r{};
        CHECK(WaitDequeue(dequeue, mtSession, &r) == S_OK && r.opcode == XAPU_CMD_RESET_STREAM);
    }
    CHECK(count(mtSession, nullptr) == 0u);
    CHECK(disconnect(mtSession) == S_OK);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr));
    std::puts("PASS: Silence-stub fallback, caller ABI, and concurrent result ring wrap");
    testGdkxEventAndCounters(connect, disconnect, enqueue, count, dequeue);
    testOpus(connect, disconnect, enqueue, count, dequeue);
    testConverters(connect, disconnect, enqueue, dequeue);
    {
        auto utilization = load<decltype(&XApuGetUtilization)>(dll, "XApuGetUtilization");
        CHECK(GetProcAddress(dll, MAKEINTRESOURCEA(6)) == GetProcAddress(dll, "XApuGetUtilization"));
        XAPU_UTILIZATION u{};
        CHECK(utilization(0u, 1u, &u) == E_INVALIDARG);
        CHECK(utilization(1u, 3u, &u) == E_INVALIDARG);
        CHECK(utilization(1u, 2u, &u) == S_OK && u.availableStreamCount == u.maximumStreamCount);
        XAPU_HANDLE a{}, b{};
        XAPU_SHARED_MEMORY sa{}, sb{};
        XAPU_CONNECT_CONFIG capacityCfg{1u, 500u, 1u, 0x10000u, 0u, 0u};
        CHECK(connect(&capacityCfg, &sa, &a) == S_OK && connect(&capacityCfg, &sb, &b) == S_OK);
        XAPU_ACTIVATE_COMMAND open{};
        open.id.opcode = XAPU_CMD_OPEN_STREAM;
        open.channelCount = 2u;
        XAPU_RESULT result{};
        for (uint32_t v = 0; v < XAPU_MAX_STREAM_COUNT; ++v) {
            open.id.voiceIndex = v;
            CHECK(enqueue(a, &open, nullptr) == S_OK);
            CHECK(WaitDequeue(dequeue, a, &result) == S_OK && result.errorCode == S_OK);
        }
        CHECK(utilization(1u, 1u, &u) == S_OK && u.availableStreamCount == 0u);
        open.id.voiceIndex = 0;
        CHECK(enqueue(b, &open, nullptr) == S_OK);
        CHECK(WaitDequeue(dequeue, b, &result) == S_OK && result.errorCode == XAPU_E_NO_DEVICE_RESOURCES);
        CHECK(disconnect(a) == S_OK);
        CHECK(enqueue(b, &open, nullptr) == S_OK);
        CHECK(WaitDequeue(dequeue, b, &result) == S_OK && result.errorCode == S_OK);
        CHECK(utilization(1u, 2u, &u) == S_OK && u.availableStreamCount + 1u == u.maximumStreamCount);
        CHECK(disconnect(b) == S_OK);
        CHECK(utilization(1u, 2u, &u) == S_OK && u.availableStreamCount == u.maximumStreamCount);
        std::puts("PASS: utilization, global software capacity, saturation and reclamation");
    }
    testDefaultOnAndDisableToggle(connect, disconnect, enqueue, count, dequeue);
    testMultiRateFrameSizesAndStreamParam(connect, disconnect, enqueue, count, dequeue);
    testCrossDllSharedHost(path, dll, connect, disconnect, enqueue, dequeue);
    testStreamParamPreSkipAndMmcssNoDemote(path.parent_path(), connect, disconnect, enqueue, dequeue);
    testAsyncBatchOrderingAndSlotReuse(connect, disconnect, enqueue, count, dequeue, false);
    testAsyncBatchOrderingAndSlotReuse(connect, disconnect, enqueue, count, dequeue, true);

    CHECK(FreeLibrary(dll));
    std::puts("ALL XAPU TESTS PASSED");
    return 0;
}
