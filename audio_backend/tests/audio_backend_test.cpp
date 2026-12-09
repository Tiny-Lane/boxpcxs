#include "pc_compat_audio/audio_backend.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

using namespace pc_compat::audio;

namespace {

constexpr double kTwoPi = 6.283185307179586476925286766559;

int gPassed = 0;
int gFailed = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::printf("[FAIL] line %d: %s\n", line, expr);
        ++gFailed;
    }
}

#define EXPECT(cond) Check((cond), #cond, __LINE__)

void GenerateSineInterleaved(
    std::vector<float>& out,
    uint32_t            frames,
    uint32_t            channels,
    uint32_t            sampleRate,
    double              freqHz,
    float               amplitude,
    double              phaseOffsetRad = 0.0)
{
    out.resize(static_cast<size_t>(frames) * channels);
    for (uint32_t i = 0u; i < frames; ++i) {
        const float s = amplitude * static_cast<float>(
            std::sin(phaseOffsetRad + kTwoPi * freqHz * static_cast<double>(i) / static_cast<double>(sampleRate)));
        for (uint32_t c = 0u; c < channels; ++c) {
            out[static_cast<size_t>(i) * channels + c] = s;
        }
    }
}

// Builds a spec-valid 2048-byte mono XMA2 packet containing 2 complete 512-sample WMA Pro MDCT frames.
// Frame 0 primes overlap-add; Frame 1 emits 512 samples -> 448 samples after the 64-sample XMA2 skip.
std::vector<uint8_t> BuildValidMonoXma2Packet() {
    std::vector<uint8_t> pkt(2048u, 0u);
    // 32-bit BE XMA2 packet header: frameCount=2 (bits 31..26), firstFrameOffsetBits=0 (bits 25..11)
    pkt[0] = 0x08u;
    pkt[1] = 0x00u;
    pkt[2] = 0x00u;
    pkt[3] = 0x00u;
    // Frame 0 (32 bits MSB): flen=32 (15b) | fixedLayout=1 | sfLen512(0) | drc(8b=0) | trim(0) | fill(0) | flag(0) | txCoefs(0) | pad(2b=0) | more=1
    // Bits: 000000000100000_1_0_00000000_0_0_0_0_00_1 = 0x00410001
    pkt[4] = 0x00u;
    pkt[5] = 0x41u;
    pkt[6] = 0x00u;
    pkt[7] = 0x01u;
    // Frame 1 (32 bits MSB): identical with more=0 -> 0x00410000
    pkt[8] = 0x00u;
    pkt[9] = 0x41u;
    pkt[10] = 0x00u;
    pkt[11] = 0x00u;
    return pkt;
}

void TestLockFreeRingBuffer() {
    std::printf("--- Test 1: LockFreePcmRingBuffer (wraparound + concurrent SPSC) ---\n");
    LockFreePcmRingBuffer ring;
    EXPECT(ring.Initialize(100u, 2u)); // Rounds up to 128 frames
    EXPECT(ring.CapacityFrames() == 128u);
    EXPECT(ring.Channels() == 2u);
    EXPECT(ring.AvailableReadFrames() == 0u);
    EXPECT(ring.AvailableWriteFrames() == 128u);

    std::vector<float> in(96u * 2u);
    for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<float>(i) * 0.001f;
    EXPECT(ring.PushInterleavedFloat(in.data(), 96u) == 96u);
    EXPECT(ring.AvailableReadFrames() == 96u);

    std::vector<float> out(64u * 2u, 0.0f);
    EXPECT(ring.PopInterleavedFloat(out.data(), 64u) == 64u);
    for (size_t i = 0; i < out.size(); ++i) {
        EXPECT(std::fabs(out[i] - in[i]) < 1e-6f);
    }

    // Wraparound push + overflow drop count check
    std::vector<float> over(120u * 2u, 0.5f);
    const uint32_t accepted = ring.PushInterleavedFloat(over.data(), 120u);
    EXPECT(accepted == 96u); // 32 already queued, capacity 128 -> 96 free
    EXPECT(ring.DroppedFrameCount() == 24u);

    // Int16 push check
    ring.Clear();
    EXPECT(ring.AvailableReadFrames() == 0u);
    std::array<int16_t, 8> pcm16{16384, -16384, 8192, -8192, 0, 32767, -32768, 4096};
    EXPECT(ring.PushInterleavedInt16(pcm16.data(), 4u) == 4u);
    std::array<float, 8> flt{};
    EXPECT(ring.PopInterleavedFloat(flt.data(), 4u) == 4u);
    EXPECT(std::fabs(flt[0] - 0.5f) < 1e-4f);
    EXPECT(std::fabs(flt[1] + 0.5f) < 1e-4f);
    EXPECT(std::fabs(flt[6] + 1.0f) < 1e-4f);

    // Concurrent SPSC producer/consumer transfer test
    LockFreePcmRingBuffer spsc;
    EXPECT(spsc.Initialize(512u, 1u));
    constexpr uint32_t kTotalFrames = 20000u;
    std::atomic<bool> producerDone{false};
    std::thread producer([&]() {
        uint32_t sent = 0u;
        float block[32]{};
        while (sent < kTotalFrames) {
            const uint32_t n = std::min<uint32_t>(32u, kTotalFrames - sent);
            for (uint32_t i = 0u; i < n; ++i) {
                block[i] = static_cast<float>(sent + i);
            }
            const uint32_t pushed = spsc.PushInterleavedFloat(block, n);
            sent += pushed;
            if (pushed == 0u) {
                std::this_thread::yield();
            }
        }
        producerDone.store(true, std::memory_order_release);
    });

    uint32_t received = 0u;
    bool orderOk = true;
    float rblock[29]{};
    while (received < kTotalFrames) {
        const uint32_t popped = spsc.PopInterleavedFloat(rblock, 29u);
        for (uint32_t i = 0u; i < popped; ++i) {
            if (std::fabs(rblock[i] - static_cast<float>(received + i)) > 1e-3f) {
                orderOk = false;
            }
        }
        received += popped;
        if (popped == 0u && !producerDone.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }
    producer.join();
    EXPECT(received == kTotalFrames);
    EXPECT(orderOk);
    ++gPassed;
}

void TestDecoders() {
    std::printf("--- Test 2: Reused Multi-Codec Decoders (PCM16, FFT-IR, XMA2, Opus RFC 6716) ---\n");
    EXPECT(IsCodecNativelyDecodable(CodecId::Pcm16));
    EXPECT(IsCodecNativelyDecodable(CodecId::FftIr));
    EXPECT(IsCodecNativelyDecodable(CodecId::Xma2));
    EXPECT(IsCodecNativelyDecodable(CodecId::Opus));
    EXPECT(!IsCodecNativelyDecodable(CodecId::Unknown));

    // 2a. PCM16 stereo decode
    std::vector<int16_t> pcmIn(256u * 2u);
    for (uint32_t i = 0u; i < 256u; ++i) {
        const double s = std::sin(kTwoPi * 440.0 * static_cast<double>(i) / 48000.0);
        pcmIn[i * 2u] = static_cast<int16_t>(std::lrint(s * 16384.0));
        pcmIn[i * 2u + 1u] = static_cast<int16_t>(std::lrint(-s * 16384.0));
    }
    std::vector<float> pcmOut;
    DecodeResult dr{};
    EXPECT(Succeeded(DecodeUnifiedToFloat(
        CodecId::Pcm16,
        reinterpret_cast<const uint8_t*>(pcmIn.data()),
        pcmIn.size() * sizeof(int16_t),
        48000u, 2u, 256u, pcmOut, &dr)));
    EXPECT(dr.framesDecoded == 256u);
    EXPECT(pcmOut.size() == 512u);
    EXPECT(std::fabs(pcmOut[2] + pcmOut[3]) < 1e-4f);

    // 2b. FFT-IR 2048-pt real half-spectrum forward + inverse decode round-trip
    std::array<float, 2048> timePartition{};
    timePartition[1024] = 0.80f;
    timePartition[1025] = 0.40f;
    timePartition[1026] = 0.20f;
    timePartition[1040] = -0.15f;
    std::array<float, 2048> halfSpec{};
    ForwardFft2048RealHalfSpec(timePartition.data(), halfSpec.data());

    std::vector<float> decodedIr;
    DecodeResult irInfo{};
    EXPECT(Succeeded(DecodeFftIrToFloat(
        reinterpret_cast<const uint8_t*>(halfSpec.data()),
        halfSpec.size() * sizeof(float),
        64u, decodedIr, &irInfo)));
    EXPECT(decodedIr.size() == 64u);
    EXPECT(std::fabs(decodedIr[0] - 0.80f) < 1e-3f);
    EXPECT(std::fabs(decodedIr[1] - 0.40f) < 1e-3f);
    EXPECT(std::fabs(decodedIr[2] - 0.20f) < 1e-3f);
    EXPECT(std::fabs(decodedIr[16] + 0.15f) < 1e-3f);

    std::vector<uint8_t> shortBuf(128u, 0x55u);
    EXPECT(DecodeFftIrToFloat(shortBuf.data(), shortBuf.size(), 0u, decodedIr) == AudioStatus::MalformedData);

    // 2c. Real RFC 6716 Opus encode -> inspect -> stream decode + ADAT 2048-byte page decode
    constexpr uint32_t kNumOpusPackets = 6u;
    constexpr uint32_t kFrameSize = 960u;
    std::vector<uint8_t> adatPage(2048u, 0u);
    size_t pagePos = 0u;

    OpusStreamDecoder opusDec;
    EXPECT(Succeeded(opusDec.Initialize(48000u, 2u)));
    std::vector<float> streamDecodedAll;

    for (uint32_t p = 0u; p < kNumOpusPackets; ++p) {
        std::vector<float> sine960;
        const double phaseStart = kTwoPi * 440.0 * static_cast<double>(p * kFrameSize) / 48000.0;
        GenerateSineInterleaved(sine960, kFrameSize, 2u, 48000u, 440.0, 0.55f, phaseStart);

        std::vector<uint8_t> pkt;
        EXPECT(Succeeded(EncodeTestOpusCelt20msPacket(sine960.data(), 2u, pkt)));
        EXPECT(pkt.size() > 4u && pkt.size() < 256u);

        OpusPacketInfo info{};
        EXPECT(InspectOpusPacket(pkt.data(), pkt.size(), 48000u, info));
        EXPECT(info.valid && info.channels == 2u && info.samplesPerFrame == 960u && info.frameCount == 1u);

        const uint16_t plen = static_cast<uint16_t>(pkt.size());
        EXPECT(pagePos + 2u + plen <= adatPage.size());
        adatPage[pagePos]     = static_cast<uint8_t>(plen & 0xFFu);
        adatPage[pagePos + 1] = static_cast<uint8_t>((plen >> 8u) & 0xFFu);
        std::memcpy(adatPage.data() + pagePos + 2u, pkt.data(), pkt.size());
        pagePos += 2u + pkt.size();

        std::vector<float> outF(kFrameSize * 2u, 0.0f);
        uint32_t decodedFrames = 0u;
        EXPECT(Succeeded(opusDec.DecodeFloat(pkt.data(), pkt.size(), outF.data(), kFrameSize, decodedFrames)));
        EXPECT(decodedFrames == kFrameSize);
        streamDecodedAll.insert(streamDecodedAll.end(), outF.begin(), outF.end());
    }

    std::vector<float> pageDecoded;
    DecodeResult opusPageRes{};
    std::vector<const uint8_t*> pages{adatPage.data()};
    std::vector<size_t> pageSizes{adatPage.size()};
    EXPECT(Succeeded(DecodeOpusPagesToFloat(pages, pageSizes, 2u, 0u, true, pageDecoded, 0u, &opusPageRes)));
    EXPECT(opusPageRes.framesDecoded >= (kNumOpusPackets * kFrameSize - 312u));

    OfflineCaptureSink opusCheckSink(48000u);
    AudioMixBus opusBus(48000u);
    const PcmStreamHandle opusStream = opusBus.CreatePcmStream(48000u, 2u, 8192u);
    EXPECT(opusStream != kInvalidPcmStreamHandle);
    EXPECT(opusBus.PushPcmStreamFloat(opusStream, pageDecoded.data(), opusPageRes.framesDecoded) == opusPageRes.framesDecoded);
    EXPECT(Succeeded(opusCheckSink.PullFromBus(opusBus, opusPageRes.framesDecoded)));
    const WaveformAnalysis opusWave = opusCheckSink.AnalyzeWaveform();
    EXPECT(opusWave.nanOrInfCount == 0u);
    EXPECT(opusWave.outOfRangeCount == 0u);
    EXPECT(opusWave.rmsL > 0.15f && opusWave.rmsR > 0.15f);
    const float mag440 = opusCheckSink.MeasureFrequencyMagnitudeGoertzel(440.0f, 0u);
    const float mag1200 = opusCheckSink.MeasureFrequencyMagnitudeGoertzel(1200.0f, 0u);
    EXPECT(mag440 > 0.25f && mag440 > mag1200 * 5.0f);
    EXPECT(opusBus.DestroyPcmStream(opusStream));

    uint32_t badFrames = 0u;
    std::vector<float> badOut(960u * 2u, 0.0f);
    const std::array<uint8_t, 2> corruptOpus{0xFFu, 0xFFu};
    EXPECT(opusDec.DecodeFloat(corruptOpus.data(), 0u, badOut.data(), 960u, badFrames) == AudioStatus::MalformedData);

    // 2d. XMA2 valid 2048-byte 2-frame packet decode + malformed/short graceful handling
    std::vector<int16_t> xmaOut;
    const std::vector<uint8_t> validXma = BuildValidMonoXma2Packet();
    DecodeResult validXmaRes{};
    EXPECT(Succeeded(DecodeXma2ToInt16(validXma.data(), validXma.size(), 32000u, 1u, 0u, xmaOut, &validXmaRes)));
    EXPECT(validXmaRes.framesDecoded == 448u && xmaOut.size() == 448u);

    // 2d-2. Stateful Xma2StreamDecoder incremental packet-by-packet continuity check
    {
        std::vector<uint8_t> twoPkts(4096u, 0u);
        std::memcpy(twoPkts.data(), validXma.data(), 2048u);
        std::memcpy(twoPkts.data() + 2048u, validXma.data(), 2048u);
        std::vector<int16_t> wholeOut;
        EXPECT(Succeeded(DecodeXma2ToInt16(twoPkts.data(), twoPkts.size(), 32000u, 1u, 0u, wholeOut)));
        EXPECT(wholeOut.size() == 448u + 1024u);

        Xma2StreamDecoder xmaStream;
        EXPECT(Succeeded(xmaStream.Initialize(32000u, 1u)));
        std::vector<int16_t> p0, p1;
        DecodeResult dr0{}, dr1{};
        EXPECT(Succeeded(xmaStream.DecodePackets(twoPkts.data(), 1u, p0, &dr0)));
        EXPECT(Succeeded(xmaStream.DecodePackets(twoPkts.data() + 2048u, 1u, p1, &dr1)));
        EXPECT(p0.size() == 448u && dr0.framesDecoded == 448u);
        EXPECT(p1.size() == 1024u && dr1.framesDecoded == 1024u);
        std::vector<int16_t> combined = p0;
        combined.insert(combined.end(), p1.begin(), p1.end());
        EXPECT(combined == wholeOut);
    }

    std::vector<uint8_t> shortXma(512u, 0xAAu);
    EXPECT(DecodeXma2ToInt16(shortXma.data(), shortXma.size(), 32000u, 1u, 0u, xmaOut) == AudioStatus::MalformedData);

    std::vector<uint8_t> corruptXma(2048u, 0xFFu);
    DecodeResult xmaRes{};
    const AudioStatus xmaSt = DecodeXma2ToInt16(corruptXma.data(), corruptXma.size(), 32000u, 2u, 512u, xmaOut, &xmaRes);
    EXPECT(xmaSt == AudioStatus::MalformedData);

    // 2e. Unsupported codec ID returns UnsupportedCodec cleanly
    std::vector<float> unsupportedOut;
    DecodeResult unsupportedInfo{};
    EXPECT(DecodeUnifiedToFloat(
        CodecId::Unknown, shortXma.data(), shortXma.size(), 48000u, 2u, 0u, unsupportedOut, &unsupportedInfo)
        == AudioStatus::UnsupportedCodec);
    EXPECT(unsupportedInfo.status == AudioStatus::UnsupportedCodec);

    ++gPassed;
}

void TestAudioMixBusAndOfflineSink() {
    std::printf("--- Test 3: AudioMixBus (5.1 downmix, Hermite4 pitch, pan, soft limiter, direct PCM stream) ---\n");
    AudioMixBus bus(48000u);
    OfflineCaptureSink sink(48000u);

    std::array<float, 6> frame51{0.4f, 0.2f, 0.2f, 0.0f, 0.0f, 0.0f};
    float dmL = 0.0f, dmR = 0.0f;
    dsp::DownmixFrameToStereo(frame51.data(), 6u, dmL, dmR);
    EXPECT(std::fabs(dmL - (0.4f + 0.70710678f * 0.2f)) < 1e-4f);
    EXPECT(std::fabs(dmR - (0.2f + 0.70710678f * 0.2f)) < 1e-4f);

    std::vector<float> tone24k;
    GenerateSineInterleaved(tone24k, 2400u, 1u, 24000u, 440.0, 0.5f);
    VoiceParams vpLeft{};
    vpLeft.gain = 0.7f;
    vpLeft.pan = -1.0f;
    vpLeft.pitch = 2.0f;
    vpLeft.resample = ResampleQuality::Hermite4;
    const PcmStreamHandle toneStream = bus.CreatePcmStream(24000u, 1u, 4096u, vpLeft);
    EXPECT(toneStream != kInvalidPcmStreamHandle);
    EXPECT(bus.PushPcmStreamFloat(toneStream, tone24k.data(), 2400u) == 2400u);

    EXPECT(Succeeded(sink.PullFromBus(bus, 2048u)));
    const WaveformAnalysis panStats = sink.AnalyzeWaveform();
    EXPECT(panStats.rmsL > 0.20f);
    EXPECT(panStats.rmsR < 1e-5f);
    const float mag880 = sink.MeasureFrequencyMagnitudeGoertzel(880.0f, 0u);
    const float mag440 = sink.MeasureFrequencyMagnitudeGoertzel(440.0f, 0u);
    EXPECT(mag880 > 0.30f && mag880 > mag440 * 8.0f);

    EXPECT(bus.DestroyPcmStream(toneStream));
    sink.ResetCapture();
    std::vector<float> hotSignal(1024u * 2u, 3.5f);
    hotSignal[10] = std::numeric_limits<float>::quiet_NaN();
    hotSignal[11] = std::numeric_limits<float>::infinity();
    VoiceParams vpHot{};
    vpHot.gain = 2.0f;
    const PcmStreamHandle hotStream = bus.CreatePcmStream(48000u, 2u, 4096u, vpHot);
    EXPECT(hotStream != kInvalidPcmStreamHandle);
    EXPECT(bus.PushPcmStreamFloat(hotStream, hotSignal.data(), 1024u) == 1024u);
    EXPECT(Succeeded(sink.PullFromBus(bus, 1024u)));

    const WaveformAnalysis limStats = sink.AnalyzeWaveform();
    EXPECT(limStats.nanOrInfCount == 0u);
    EXPECT(limStats.outOfRangeCount == 0u);
    EXPECT(limStats.peakAbsL <= 0.985f && limStats.peakAbsL > 0.90f);
    EXPECT(limStats.peakAbsR <= 0.985f && limStats.peakAbsR > 0.90f);

    EXPECT(bus.DestroyPcmStream(hotStream));
    sink.ResetCapture();
    VoiceParams binkParams{};
    binkParams.bus = MixBusId::BinkVideo;
    binkParams.gain = 0.8f;
    const PcmStreamHandle binkStream = bus.CreatePcmStream(48000u, 2u, 8192u, binkParams);
    EXPECT(binkStream != kInvalidPcmStreamHandle);
    std::vector<float> binkTone;
    GenerateSineInterleaved(binkTone, 2048u, 2u, 48000u, 660.0, 0.5f);
    EXPECT(bus.PushPcmStreamFloat(binkStream, binkTone.data(), 2048u) == 2048u);
    EXPECT(bus.GetPcmStreamBufferedFrames(binkStream) == 2048u);
    EXPECT(Succeeded(sink.PullFromBus(bus, 2048u)));
    EXPECT(bus.GetPcmStreamBufferedFrames(binkStream) == 0u);
    EXPECT(sink.MeasureFrequencyMagnitudeGoertzel(660.0f, 0u) > 0.30f);
    EXPECT(bus.DestroyPcmStream(binkStream));

    // 3b. Resampled 32 kHz -> 48 kHz StreamVoice: zero startup pop, smooth underrun fade, and clean recovery
    {
        AudioMixBus rbus(48000u);
        OfflineCaptureSink rsink(48000u);
        VoiceParams rvp{};
        rvp.bus = MixBusId::Sfx;
        rvp.resample = ResampleQuality::Hermite4;
        const PcmStreamHandle s32 = rbus.CreatePcmStream(32000u, 1u, 4096u, rvp);
        EXPECT(s32 != kInvalidPcmStreamHandle);

        // Constant +0.5f signal at 32 kHz (160 frames = 5 ms -> ~240 frames @ 48 kHz)
        std::vector<float> dc32(160u, 0.5f);
        EXPECT(rbus.PushPcmStreamFloat(s32, dc32.data(), 160u) == 160u);
        // Pull 512 frames @ 48 kHz: first ~240 frames hold 0.5f (including sample 0!), then underrun fades smoothly to 0.
        EXPECT(Succeeded(rsink.PullFromBus(rbus, 512u)));
        const auto& cap = rsink.GetCapturedSamples();
        EXPECT(cap.size() == 512u * 2u);
        EXPECT(std::fabs(cap[0] - 0.5f) < 1e-3f);
        EXPECT(std::fabs(cap[2] - 0.5f) < 1e-3f);

        // Check no sharp step-to-zero > 0.03f per sample during underrun fade.
        float maxDiff = 0.0f;
        for (uint32_t i = 1u; i < 512u; ++i) {
            maxDiff = std::max(maxDiff, std::fabs(cap[i * 2u] - cap[(i - 1u) * 2u]));
        }
        EXPECT(maxDiff < 0.03f);
        const WaveformAnalysis rsWave = rsink.AnalyzeWaveform();
        EXPECT(std::fabs(rsWave.peakAbsL - 0.5f) < 1e-3f && rsWave.rmsL > 0.20f);
        uint32_t fadeFrames = 0u;
        uint32_t silentTailFrames = 0u;
        for (uint32_t i = 0u; i < 512u; ++i) {
            const float v = cap[i * 2u];
            if (v > 0.0f && v < 0.49f) {
                ++fadeFrames;
            } else if (v == 0.0f) {
                ++silentTailFrames;
            }
        }
        EXPECT(fadeFrames > 0u && silentTailFrames > 0u);
        EXPECT(rbus.GetPcmStreamBufferedFrames(s32) == 0u);

        // Push fresh 32 kHz frames after underrun and verify clean recovery.
        rsink.ResetCapture();
        EXPECT(rbus.PushPcmStreamFloat(s32, dc32.data(), 160u) == 160u);
        EXPECT(Succeeded(rsink.PullFromBus(rbus, 128u)));
        EXPECT(std::fabs(rsink.GetCapturedSamples()[0] - 0.5f) < 1e-3f);
        EXPECT(rbus.DestroyPcmStream(s32));
    }

    // 3c. Concurrent SPSC stream push + RenderInterleavedStereo without lock contention failures
    {
        AudioMixBus cbus(48000u);
        const PcmStreamHandle ch = cbus.CreatePcmStream(48000u, 2u, 16384u);
        EXPECT(ch != kInvalidPcmStreamHandle);
        std::atomic<bool> stop{false};
        std::thread prod([&]() {
            std::vector<float> blk(480u * 2u, 0.25f);
            for (int iter = 0; iter < 50; ++iter) {
                (void)cbus.PushPcmStreamFloat(ch, blk.data(), 480u);
                std::this_thread::yield();
            }
            stop.store(true, std::memory_order_release);
        });
        std::vector<float> out(480u * 2u, 0.0f);
        while (!stop.load(std::memory_order_acquire)) {
            cbus.RenderInterleavedStereo(out.data(), 480u);
        }
        prod.join();
        EXPECT(cbus.DestroyPcmStream(ch));
    }

    ++gPassed;
}

void TestAcpShapeBackend() {
    std::printf("--- Test 4: AcpShapeBackend (APU VA<->APU mapping, 350 SHAPE contexts, Scarlett cmds & DSP) ---\n");
    AcpShapeBackend acp;
    AudioMixBus bus(48000u);
    OfflineCaptureSink sink(48000u);
    acp.AttachMixBus(&bus, true);


    void* bufA = nullptr;
    ApuAddress apuA = 0u;
    void* bufB = nullptr;
    ApuAddress apuB = 0u;
    EXPECT(Succeeded(acp.ApuAlloc(&bufA, &apuA, 8192u, 2048u, kApuAllocNonCached)));
    EXPECT(Succeeded(acp.ApuAlloc(&bufB, &apuB, 8192u, 64u, kApuAllocCached)));
    EXPECT(bufA != nullptr && apuA >= kApuAddressBaseDefault && (apuA % 2048u) == 0u);
    EXPECT(acp.IsVirtualAddressValid(bufA));
    EXPECT(acp.MapVirtualAddress(static_cast<uint8_t*>(bufA) + 123u) == apuA + 123u);
    EXPECT(acp.MapApuAddress(apuA + 123u) == static_cast<uint8_t*>(bufA) + 123u);
    EXPECT(acp.MapVirtualAddress(static_cast<uint8_t*>(bufA) + 8192u) == kApuInvalidAddress);

    std::array<uint8_t, 512> extMem{};
    constexpr ApuAddress kExtApu = 0x50000000u;
    EXPECT(Succeeded(acp.RegisterExternalMapping(extMem.data(), kExtApu, static_cast<uint32_t>(extMem.size()))));
    EXPECT(acp.MapVirtualAddress(extMem.data() + 77u) == kExtApu + 77u);
    EXPECT(acp.MapApuAddress(kExtApu + 77u) == extMem.data() + 77u);
    EXPECT(Succeeded(acp.UnregisterExternalMapping(extMem.data())));
    EXPECT(!acp.IsVirtualAddressValid(extMem.data()));

    ShapeContextCounts counts{};
    counts.numSrcContexts  = 350u;
    counts.numEqContexts   = 350u;
    counts.numFiltContexts = 350u;
    counts.numDmaContexts  = 350u;
    counts.numPcmContexts  = 350u;
    counts.numXmaContexts  = 350u;
    EXPECT(Succeeded(acp.AllocateShapeContexts(counts)));
    EXPECT(acp.GetXmaContext(349u) != nullptr);
    EXPECT(acp.GetXmaContext(350u) == nullptr);
    EXPECT(acp.GetShapeContextApuAddress(AcpShapeContextType::Xma, 349u) != kApuInvalidAddress);
    EXPECT((reinterpret_cast<uintptr_t>(acp.GetXmaContext(0u)) % 64u) == 0u);

    EXPECT(Succeeded(acp.Connect(4096u, 4096u)));
    const uint32_t startupWord = 0xC0u;
    EXPECT(Succeeded(acp.SubmitScarlettCommand(2u, 0xF0F0F0F0u, 0xFFFFFFFFu, &startupWord, 0u)));

    AcpMessage msg{};
    EXPECT(Succeeded(acp.PopMessage(msg)));
    EXPECT(msg.type == AcpMsgCommandCompleted);
    EXPECT(msg.commandCompleted.commandId == 0xF0F0F0F0u);
    EXPECT(msg.commandCompleted.flowgraphId == 0xC0u);

    const uint32_t voiceIdx = 12u;
    EXPECT(Succeeded(acp.SubmitScarlettCommand(5u, 0xF6F6F6F6u, 0u, &voiceIdx, 0u)));
    if (auto* xma12 = acp.GetXmaContext(voiceIdx)) {
        xma12->outputBufferBytes = 4096u;
    }
    const ScarlettXmaConsumePayload consume{voiceIdx, 4u};
    EXPECT(Succeeded(acp.SubmitScarlettCommand(0x12u, 0xF1F1F1F1u, 0u, &consume, 0u)));
    EXPECT(acp.GetXmaContext(voiceIdx)->outputBufferReadOffsetBytes == 1024u);
    EXPECT(Succeeded(acp.SubmitScarlettCommand(7u, voiceIdx + 1u, 0u, &voiceIdx, 0u)));

    std::memset(bufA, 0x5Au, 1024u);
    std::memset(bufB, 0x00u, 1024u);
    AcpDmaCommandData dmaCmd{apuA, apuB, 1024u, 0u};
    EXPECT(Succeeded(acp.SubmitDesktopCommand(AcpCmdDma, 1001u, 0u, &dmaCmd)));
    EXPECT(std::memcmp(bufA, bufB, 1024u) == 0);

    std::vector<float> pcmTone;
    GenerateSineInterleaved(pcmTone, 1024u, 2u, 48000u, 523.25, 0.5f);
    std::memcpy(bufA, pcmTone.data(), 1024u * 2u * sizeof(float));
    std::memset(bufB, 0, 1024u * 2u * sizeof(float));

    ShapePcmContext* pcmCtx = acp.GetPcmContext(0u);
    pcmCtx->apuInputBuffer = apuA;
    pcmCtx->apuOutputBuffer = apuB;
    pcmCtx->inputBufferBytes = 1024u * 2u * sizeof(float);
    pcmCtx->outputBufferBytes = 1024u * 2u * sizeof(float);
    pcmCtx->sampleFormat = 1u;
    pcmCtx->channelCount = 2u;

    AcpShapeCommandData shapeCmd{acp.GetShapeContextApuAddress(AcpShapeContextType::Pcm, 0u), 0u,
                                 static_cast<uint32_t>(AcpShapeContextType::Pcm), 0u};
    EXPECT(Succeeded(acp.SubmitDesktopCommand(AcpCmdShapeProcess, 1002u, 0u, &shapeCmd)));
    EXPECT(std::memcmp(bufA, bufB, 1024u * 2u * sizeof(float)) == 0);

    EXPECT(Succeeded(sink.PullFromBus(bus, 1024u)));
    EXPECT(sink.AnalyzeWaveform().rmsL > 0.25f);
    EXPECT(sink.MeasureFrequencyMagnitudeGoertzel(523.25f, 0u) > 0.35f);

    std::vector<float> src24k;
    GenerateSineInterleaved(src24k, 512u, 1u, 24000u, 440.0, 0.6f);
    std::memcpy(bufA, src24k.data(), 512u * sizeof(float));
    ShapeSrcContext* srcCtx = acp.GetSrcContext(0u);
    srcCtx->inputSampleRate = 24000u;
    srcCtx->outputSampleRate = 48000u;
    srcCtx->channelCount = 1u;
    srcCtx->apuInputBuffer = apuA;
    srcCtx->inputBufferBytes = 512u * sizeof(float);
    srcCtx->apuOutputBuffer = apuB;
    srcCtx->outputBufferBytes = 1024u * sizeof(float);
    uint32_t srcBytes = 0u;
    EXPECT(Succeeded(acp.ProcessShapeContext(AcpShapeContextType::Src, 0u, &srcBytes)));
    EXPECT(srcBytes == 1024u * sizeof(float));

    // SHAPE XMA context real 2048-byte XMA2 packet decode via APU addresses
    const std::vector<uint8_t> xmaPkt = BuildValidMonoXma2Packet();
    std::memcpy(bufA, xmaPkt.data(), xmaPkt.size());
    std::memset(bufB, 0xCC, 2048u);
    ShapeXmaContext* xmaCtx = acp.GetXmaContext(1u);
    xmaCtx->apuInputBuffer0 = apuA;
    xmaCtx->inputBuffer0Bytes = static_cast<uint32_t>(xmaPkt.size());
    xmaCtx->apuOutputBuffer = apuB;
    xmaCtx->outputBufferBytes = 2048u;
    xmaCtx->validFlags = 1u;
    xmaCtx->sampleRateAndChannels = 32000u | (1u << 24u);
    uint32_t xmaOutBytes = 0u;
    EXPECT(Succeeded(acp.ProcessShapeContext(AcpShapeContextType::Xma, 1u, &xmaOutBytes)));
    EXPECT(xmaCtx->errorStatus == 0u);
    EXPECT(xmaOutBytes == 448u * sizeof(int16_t));
    EXPECT(xmaCtx->outputBufferWriteOffsetBytes == 448u * sizeof(int16_t));

    // SHAPE FILT biquad context (gain=0.5 pass-through filter)
    std::array<float, 16> filtSamples{};
    filtSamples.fill(0.8f);
    std::memcpy(bufA, filtSamples.data(), filtSamples.size() * sizeof(float));
    ShapeFiltContext* filtCtx = acp.GetFiltContext(0u);
    filtCtx->b0 = 0.5f;
    filtCtx->reserved[0] = apuA;
    filtCtx->reserved[1] = static_cast<uint32_t>(filtSamples.size() * sizeof(float));
    EXPECT(Succeeded(acp.ProcessShapeContext(AcpShapeContextType::Filt, 0u)));
    EXPECT(std::fabs(static_cast<const float*>(bufA)[4] - 0.4f) < 1e-4f);

    // SHAPE EQ 3-band context (+6 dB across all bands)
    std::array<float, 64> eqSamples{};
    eqSamples.fill(0.25f);
    std::memcpy(bufA, eqSamples.data(), eqSamples.size() * sizeof(float));
    ShapeEqContext* eqCtx = acp.GetEqContext(0u);
    eqCtx->bandEnableMask = 7u;
    eqCtx->lowGainDb = 6.0206f;
    eqCtx->midGainDb = 6.0206f;
    eqCtx->highGainDb = 6.0206f;
    eqCtx->lowFreqHz = 250.0f;
    eqCtx->highFreqHz = 4000.0f;
    eqCtx->apuStateBuffer = apuA;
    eqCtx->reserved[0] = static_cast<uint32_t>(eqSamples.size() * sizeof(float));
    EXPECT(Succeeded(acp.ProcessShapeContext(AcpShapeContextType::Eq, 0u)));
    EXPECT(std::fabs(static_cast<const float*>(bufA)[60] - 0.50f) < 0.02f);

    const AcpShapeStats stats = acp.GetStats();
    EXPECT(stats.startupConfigWord == 0xC0u);
    EXPECT(stats.dmaBytesTransferred >= 1024u);
    EXPECT(stats.pcmFramesProcessed >= 1024u);
    EXPECT(stats.xmaFramesDecoded >= 448u);
    EXPECT(stats.srcFramesProcessed >= 1024u);
    EXPECT(stats.filtFramesProcessed >= 16u);
    EXPECT(stats.eqFramesProcessed >= 64u);

    EXPECT(Succeeded(acp.ApuFree(bufA)));
    EXPECT(Succeeded(acp.ApuFree(bufB)));
    acp.Disconnect();
    acp.ReleaseShapeContexts();
    ++gPassed;
}

void TestXApuQueueBackend() {
    std::printf("--- Test 5: XApuQueueBackend (0x104000 shared mem + real Opus decode + result ring) ---\n");
    XApuQueueBackend xapu;
    AudioMixBus bus(48000u);
    OfflineCaptureSink sink(48000u);
    xapu.AttachMixBus(&bus, true);

    XApuConnectConfig cfg{};
    XApuSharedMemory shm{};
    EXPECT(Succeeded(xapu.Connect(&cfg, &shm)));
    EXPECT(shm.baseAddress != nullptr);
    EXPECT(shm.sizeBytes == kXApuDefaultSharedMemBytes);

    EXPECT(Succeeded(xapu.OpenStream(3u, 2u, 0x11u)));
    EXPECT(xapu.GetResultCount() == 1u);
    XApuResult openRes{};
    EXPECT(Succeeded(xapu.DequeueResult(openRes)));
    EXPECT(openRes.opcode == XApuCmdOpenStream && openRes.voiceIndex == 3u && openRes.status == 0);

    auto* shmBase = static_cast<uint8_t*>(shm.baseAddress);
    uint8_t* slotInPtr  = shmBase + 3u * kXApuInputSlotStride;
    float*   slotOutPtr = reinterpret_cast<float*>(shmBase + kXApuOutputRegionOffset + 3u * kXApuOutputSlotStride);

    double totalOutSq = 0.0;
    for (uint32_t f = 0u; f < 4u; ++f) {
        std::vector<float> sine;
        const double phase = kTwoPi * 440.0 * static_cast<double>(f * 960u) / 48000.0;
        GenerateSineInterleaved(sine, 960u, 2u, 48000u, 440.0, 0.6f, phase);
        std::vector<uint8_t> pkt;
        EXPECT(Succeeded(EncodeTestOpusCelt20msPacket(sine.data(), 2u, pkt)));
        EXPECT(pkt.size() <= kXApuInputSlotStride);
        std::memcpy(slotInPtr, pkt.data(), pkt.size());
        std::memset(slotOutPtr, 0, kXApuOutputSlotStride);

        XApuDecodeCommand decCmd{};
        decCmd.opcode = XApuCmdDecodePacket;
        decCmd.voiceIndex = 3u;
        decCmd.frameSamples = 960u;
        decCmd.inputBytes = static_cast<uint32_t>(pkt.size());
        decCmd.inputPtr = slotInPtr;
        decCmd.outputBytes = 2u * 0xF00u;
        decCmd.outputPtr = slotOutPtr;

        EXPECT(Succeeded(xapu.DecodePacket(decCmd, 0x22u)));
        EXPECT(xapu.GetResultCount() == 1u);

        XApuResult decRes{};
        EXPECT(Succeeded(xapu.DequeueResult(decRes)));
        EXPECT(decRes.opcode == XApuCmdDecodePacket);
        EXPECT(decRes.voiceIndex == 3u);
        EXPECT(decRes.status == 0);
        EXPECT(decRes.outputBytes == 7680u);
        EXPECT(decRes.outputPtr == slotOutPtr);

        for (size_t i = 0; i < 960u * 2u; ++i) {
            totalOutSq += static_cast<double>(slotOutPtr[i]) * static_cast<double>(slotOutPtr[i]);
        }
    }
    EXPECT(totalOutSq > 100.0);

    EXPECT(Succeeded(sink.PullFromBus(bus, 4u * 960u)));
    const WaveformAnalysis w = sink.AnalyzeWaveform();
    EXPECT(w.nanOrInfCount == 0u && w.outOfRangeCount == 0u);
    EXPECT(w.rmsL > 0.20f && w.rmsR > 0.20f);
    EXPECT(sink.MeasureFrequencyMagnitudeGoertzel(440.0f, 0u) > 0.30f);

    std::memset(slotOutPtr, 0x7F, kXApuOutputSlotStride);
    XApuDecodeCommand badCmd{};
    badCmd.voiceIndex = 3u;
    badCmd.frameSamples = 960u;
    badCmd.inputBytes = 0u;
    badCmd.inputPtr = slotInPtr;
    badCmd.outputBytes = 7680u;
    badCmd.outputPtr = slotOutPtr;
    EXPECT(Succeeded(xapu.DecodePacket(badCmd)));
    XApuResult badRes{};
    EXPECT(Succeeded(xapu.DequeueResult(badRes)));
    EXPECT(badRes.status != 0);
    EXPECT(slotOutPtr[0] == 0.0f && slotOutPtr[100] == 0.0f);

    EXPECT(Succeeded(xapu.ResetStream(3u)));
    EXPECT(Succeeded(xapu.CloseStream(3u)));
    EXPECT(xapu.GetResultCount() == 2u);
    const XApuBackendStats st = xapu.GetStats();
    EXPECT(st.packetsDecodedOk == 4u && st.packetsFailed == 1u && st.totalDecodedFrames == 3840u);
    EXPECT(Succeeded(xapu.Disconnect()));
    ++gPassed;
}

void TestChadXdspBackend() {
    std::printf("--- Test 6: ChadXdspBackend (30 streams, limit enforcement, overlap-add conv + mix bus) ---\n");
    ChadXdspBackend chad;
    AudioMixBus bus(48000u);
    OfflineCaptureSink sink(48000u);
    chad.AttachMixBus(&bus, true);

    std::vector<uint8_t> dspMem(kXDspDefaultMemBytes, 0u);
    EXPECT(Succeeded(chad.Connect(dspMem.data(), static_cast<uint32_t>(dspMem.size()), 30u, 256u, 0u)));

    std::vector<XDspStreamId> ids(30u, kInvalidXDspStreamId);
    std::vector<XDspStreamStatus*> statuses(30u, nullptr);
    for (uint32_t i = 0u; i < 30u; ++i) {
        XDspActivateConfig cfg{};
        cfg.streamType = 1u;
        cfg.mode = 0u;
        cfg.blockSize = 1024u;
        cfg.channels = 2u;
        EXPECT(Succeeded(chad.Activate(&cfg, &statuses[i], ids[i])));
        EXPECT(ids[i] != kInvalidXDspStreamId && statuses[i] != nullptr && statuses[i]->state == 1u);
    }

    XDspStreamId extraId = kInvalidXDspStreamId;
    XDspStreamStatus* extraStatus = nullptr;
    EXPECT(chad.Activate(nullptr, &extraStatus, extraId) == AudioStatus::LimitReached);
    EXPECT(chad.GetStats().streamLimitRejections == 1u);

    std::vector<float> s440, s660;
    GenerateSineInterleaved(s440, 1024u, 2u, 48000u, 440.0, 0.35f);
    GenerateSineInterleaved(s660, 1024u, 2u, 48000u, 660.0, 0.35f);
    std::vector<float> out0(1024u * 2u, 0.0f);
    std::vector<float> out1(1024u * 2u, 0.0f);

    uint32_t cmdId0 = 0u, cmdId1 = 0u;
    XDspSubmitCommandDesc d0{1.0f, 0.0f, s440.data(), out0.data(), 0u};
    XDspSubmitCommandDesc d1{1.0f, 0.0f, s660.data(), out1.data(), 0u};
    EXPECT(Succeeded(chad.SubmitCommand(ids[0], d0, &cmdId0)));
    EXPECT(Succeeded(chad.SubmitCommand(ids[1], d1, &cmdId1)));
    EXPECT(cmdId0 == 1u && statuses[0]->completedCommandId == 1u && statuses[0]->errorCode == 0u);
    EXPECT(cmdId1 == 1u && statuses[1]->completedCommandId == 1u && statuses[1]->errorCode == 0u);

    EXPECT(Succeeded(sink.PullFromBus(bus, 1024u)));
    const WaveformAnalysis mixW = sink.AnalyzeWaveform();
    EXPECT(mixW.nanOrInfCount == 0u && mixW.outOfRangeCount == 0u);
    EXPECT(mixW.rmsL > 0.25f && mixW.peakAbsL <= 0.985f);
    EXPECT(sink.MeasureFrequencyMagnitudeGoertzel(440.0f, 0u) > 0.25f);
    EXPECT(sink.MeasureFrequencyMagnitudeGoertzel(660.0f, 0u) > 0.25f);

    EXPECT(Succeeded(chad.Deactivate(ids[29])));
    EXPECT(statuses[29]->state == 0u);

    std::array<float, 3> ir{0.5f, 0.25f, 0.125f};
    XDspActivateConfig convCfg{};
    convCfg.streamType = 1u;
    convCfg.mode = 0u;
    convCfg.blockSize = 4u;
    convCfg.channels = 1u;
    convCfg.irSamples = 3u;
    convCfg.irDataPtr = ir.data();

    XDspStreamId convId = kInvalidXDspStreamId;
    XDspStreamStatus* convStatus = nullptr;
    EXPECT(Succeeded(chad.Activate(&convCfg, &convStatus, convId)));

    std::array<float, 4> inBlk1{0.0f, 0.0f, 0.0f, 1.0f};
    std::array<float, 4> outBlk1{};
    XDspSubmitCommandDesc cd1{1.0f, 0.0f, inBlk1.data(), outBlk1.data(), 0u};
    EXPECT(Succeeded(chad.SubmitCommand(convId, cd1)));
    EXPECT(std::fabs(outBlk1[3] - 0.5f) < 1e-5f);

    std::array<float, 4> inBlk2{0.0f, 0.0f, 0.0f, 0.0f};
    std::array<float, 4> outBlk2{};
    XDspSubmitCommandDesc cd2{1.0f, 0.0f, inBlk2.data(), outBlk2.data(), 0u};
    EXPECT(Succeeded(chad.SubmitCommand(convId, cd2)));
    EXPECT(std::fabs(outBlk2[0] - 0.25f) < 1e-5f);
    EXPECT(std::fabs(outBlk2[1] - 0.125f) < 1e-5f);
    EXPECT(std::fabs(outBlk2[2]) < 1e-5f);

    // FFT-IR mode=2 activation test in CHAD: encodes impulse [0.75, 0.25] as 2048-pt real half-spec
    EXPECT(Succeeded(chad.Deactivate(convId)));
    std::array<float, 2048> fftIrTime{};
    fftIrTime[1024] = 0.75f;
    fftIrTime[1025] = 0.25f;
    std::array<float, 2048> fftIrSpec{};
    ForwardFft2048RealHalfSpec(fftIrTime.data(), fftIrSpec.data());
    XDspActivateConfig fftCfg{};
    fftCfg.streamType = 1u;
    fftCfg.mode = 2u;
    fftCfg.blockSize = 4u;
    fftCfg.channels = 1u;
    fftCfg.irSamples = 2048u;
    fftCfg.irDataPtr = fftIrSpec.data();
    XDspStreamId fftId = kInvalidXDspStreamId;
    XDspStreamStatus* fftStatus = nullptr;
    EXPECT(Succeeded(chad.Activate(&fftCfg, &fftStatus, fftId)));
    std::array<float, 4> impIn{1.0f, 0.0f, 0.0f, 0.0f};
    std::array<float, 4> impOut{};
    XDspSubmitCommandDesc fftDesc{1.0f, 0.0f, impIn.data(), impOut.data(), 0u};
    EXPECT(Succeeded(chad.SubmitCommand(fftId, fftDesc)));
    EXPECT(std::fabs(impOut[0] - 0.75f) < 1e-3f);
    EXPECT(std::fabs(impOut[1] - 0.25f) < 1e-3f);

    const ChadXdspStats cs = chad.GetStats();
    EXPECT(cs.peakActiveStreams == 30u);
    EXPECT(cs.convolutionCommands == 3u);
    EXPECT(Succeeded(chad.Disconnect()));
    ++gPassed;
}

void TestWasapiProbeAndHostIntegration() {
    std::printf("--- Test 7: WASAPI Endpoint Probe + AudioBackendHost (WASAPI & Offline E2E) ---\n");
    const WasapiEndpointProbe probe = WasapiAudioSink::ProbeDefaultEndpoint();
    std::printf("  [WASAPI Probe] available=%d hr=0x%08lX rate=%u ch=%u bits=%u float=%d diag=\"%s\"\n",
                probe.available ? 1 : 0,
                static_cast<unsigned long>(probe.hresult),
                probe.mixSampleRate,
                probe.mixChannels,
                probe.mixBitsPerSample,
                probe.isFloatFormat ? 1 : 0,
                probe.diagnostic.c_str());

    {
        AudioBackendHost wasapiHost;
        AudioBackendHostConfig cfg{};
        cfg.outputSampleRate = 48000u;
        cfg.allowHeadlessFallback = true;
        EXPECT(Succeeded(wasapiHost.InitializeWithWasapi(cfg)));
        EXPECT(wasapiHost.IsInitialized());
        EXPECT(wasapiHost.WasapiSink() != nullptr);

        const SinkState st = wasapiHost.WasapiSink()->GetState();
        EXPECT(st == SinkState::Running || st == SinkState::RunningHeadlessFallback);
        std::this_thread::sleep_for(std::chrono::milliseconds(45));
        const uint64_t rendered = wasapiHost.WasapiSink()->GetRenderedFrames();
        const WasapiRuntimeStats rstats = wasapiHost.WasapiSink()->GetRuntimeStats();
        std::printf("  [WASAPI Live] state=%u renderedFrames=%llu diag=\"%s\"\n",
                    static_cast<unsigned>(st),
                    static_cast<unsigned long long>(rendered),
                    wasapiHost.WasapiSink()->GetDiagnosticMessage().c_str());
        EXPECT(rstats.maxCallbackUs < 100000u);
        EXPECT(rendered > 0u);
        wasapiHost.Shutdown();
        EXPECT(!wasapiHost.IsInitialized());
    }

    {
        AudioBackendHost host;
        AudioBackendHostConfig cfg{};
        cfg.outputSampleRate = 48000u;
        cfg.tapAcpShapeToMixBus = true;
        cfg.tapXApuToMixBus = true;
        cfg.tapChadXdspToMixBus = true;
        EXPECT(Succeeded(host.InitializeOffline(cfg)));

        const PcmStreamHandle bink = host.CreateDirectPcmStream(48000u, 2u, MixBusId::BinkVideo, 8192u, 0.30f);
        EXPECT(bink != kInvalidPcmStreamHandle);
        std::vector<float> binkSine;
        GenerateSineInterleaved(binkSine, 1920u, 2u, 48000u, 330.0, 0.8f);
        EXPECT(host.MixBus().PushPcmStreamFloat(bink, binkSine.data(), 1920u) == 1920u);

        XApuSharedMemory shm{};
        EXPECT(Succeeded(host.XApu().Connect(nullptr, &shm)));
        EXPECT(Succeeded(host.XApu().OpenStream(0u, 2u)));
        auto* shmBase = static_cast<uint8_t*>(shm.baseAddress);
        for (uint32_t f = 0u; f < 2u; ++f) {
            std::vector<float> opusSine;
            const double phase = kTwoPi * 550.0 * static_cast<double>(f * 960u) / 48000.0;
            GenerateSineInterleaved(opusSine, 960u, 2u, 48000u, 550.0, 0.35f, phase);
            std::vector<uint8_t> pkt;
            EXPECT(Succeeded(EncodeTestOpusCelt20msPacket(opusSine.data(), 2u, pkt)));
            std::memcpy(shmBase, pkt.data(), pkt.size());
            XApuDecodeCommand dc{};
            dc.voiceIndex = 0u;
            dc.frameSamples = 960u;
            dc.inputBytes = static_cast<uint32_t>(pkt.size());
            dc.inputPtr = shmBase;
            dc.outputBytes = 7680u;
            dc.outputPtr = shmBase + kXApuOutputRegionOffset;
            EXPECT(Succeeded(host.XApu().DecodePacket(dc)));
        }

        std::vector<uint8_t> chadMem(65536u, 0u);
        EXPECT(Succeeded(host.ChadXdsp().Connect(chadMem.data(), static_cast<uint32_t>(chadMem.size()), 30u)));
        XDspActivateConfig ac{};
        ac.blockSize = 1920u;
        ac.channels = 2u;
        XDspStreamId sid = kInvalidXDspStreamId;
        XDspStreamStatus* stPtr = nullptr;
        EXPECT(Succeeded(host.ChadXdsp().Activate(&ac, &stPtr, sid)));
        std::vector<float> chadIn, chadOut(1920u * 2u, 0.0f);
        GenerateSineInterleaved(chadIn, 1920u, 2u, 48000u, 880.0, 0.25f);
        XDspSubmitCommandDesc sc{1.0f, 0.0f, chadIn.data(), chadOut.data(), 0u};
        EXPECT(Succeeded(host.ChadXdsp().SubmitCommand(sid, sc)));

        EXPECT(Succeeded(host.OfflineSink()->PullFrames(1920u)));
        const WaveformAnalysis combined = host.OfflineSink()->AnalyzeWaveform();
        EXPECT(combined.nanOrInfCount == 0u && combined.outOfRangeCount == 0u);
        EXPECT(combined.rmsL > 0.20f && combined.peakAbsL <= 0.985f);
        EXPECT(host.OfflineSink()->MeasureFrequencyMagnitudeGoertzel(330.0f, 0u) > 0.15f);
        EXPECT(host.OfflineSink()->MeasureFrequencyMagnitudeGoertzel(550.0f, 0u) > 0.15f);
        EXPECT(host.OfflineSink()->MeasureFrequencyMagnitudeGoertzel(880.0f, 0u) > 0.15f);

        // Verify OfflineCaptureSink RIFF/WAVE export inside isolated build folder, then clean up
        const std::wstring wavPath = L"audio_backend_test_capture.wav";
        EXPECT(host.OfflineSink()->WriteWavPcm16(wavPath));
        FILE* f = nullptr;
        EXPECT(_wfopen_s(&f, wavPath.c_str(), L"rb") == 0 && f != nullptr);
        if (f) {
            uint8_t riffHdr[12]{};
            EXPECT(std::fread(riffHdr, 1u, sizeof(riffHdr), f) == sizeof(riffHdr));
            EXPECT(std::memcmp(riffHdr, "RIFF", 4u) == 0 && std::memcmp(riffHdr + 8, "WAVE", 4u) == 0);
            std::fseek(f, 0, SEEK_END);
            const long fsize = std::ftell(f);
            EXPECT(fsize == static_cast<long>(44u + 1920u * 2u * sizeof(int16_t)));
            std::fclose(f);
        }
        _wremove(wavPath.c_str());
        host.Shutdown();
    }

    ++gPassed;
}

void TestSharedHostAndFftOverlapAdd() {
    std::printf("--- Test 8: ProcessSharedAudioHost C-ABI (Auto->WASAPI, Telemetry) & 2048-tap FFT Overlap-Add ---\n");

    // 1. Verify 2048-tap FFT overlap-add matches exact linear convolution across 3 consecutive 1024-sample blocks.
    {
        ChadXdspBackend chad;
        EXPECT(Succeeded(chad.Connect(nullptr, 0u, 4u, 64u, 0u)));
        std::vector<float> ir(2048u, 0.0f);
        ir[0] = 0.5f;
        ir[1] = 0.25f;
        ir[1023] = -0.375f;
        ir[1024] = 0.625f;
        ir[2047] = 0.125f;

        XDspActivateConfig cfg{};
        cfg.streamType = 1u;
        cfg.mode = 0u;
        cfg.blockSize = 1024u;
        cfg.channels = 1u;
        cfg.irSamples = static_cast<uint32_t>(ir.size());
        cfg.irDataPtr = ir.data();

        XDspStreamStatus* status = nullptr;
        XDspStreamId sid = kInvalidXDspStreamId;
        EXPECT(Succeeded(chad.Activate(&cfg, &status, sid)));

        std::vector<float> impulse(1024u, 0.0f);
        impulse[0] = 1.0f;
        std::vector<float> silence(1024u, 0.0f);
        std::vector<float> out0(1024u, 0.0f), out1(1024u, 0.0f), out2(1024u, 0.0f);

        EXPECT(Succeeded(chad.SubmitCommand(sid, XDspSubmitCommandDesc{1.0f, 0.0f, impulse.data(), out0.data(), 0u})));
        EXPECT(Succeeded(chad.SubmitCommand(sid, XDspSubmitCommandDesc{1.0f, 0.0f, silence.data(), out1.data(), 0u})));
        EXPECT(Succeeded(chad.SubmitCommand(sid, XDspSubmitCommandDesc{1.0f, 0.0f, silence.data(), out2.data(), 0u})));

        EXPECT(std::fabs(out0[0] - 0.5f) < 1e-4f);
        EXPECT(std::fabs(out0[1] - 0.25f) < 1e-4f);
        EXPECT(std::fabs(out0[1023] - (-0.375f)) < 1e-4f);
        EXPECT(std::fabs(out1[0] - 0.625f) < 1e-4f);
        EXPECT(std::fabs(out1[1023] - 0.125f) < 1e-4f);
        EXPECT(std::fabs(out2[0]) < 1e-5f);

        // Dense 2048-tap IR + multi-block input verified against exact time-domain reference convolution.
        std::vector<float> denseIr(2048u);
        for (size_t i = 0; i < denseIr.size(); ++i) {
            denseIr[i] = 0.02f * std::sin(0.17f * static_cast<float>(i)) * std::exp(-0.002f * static_cast<float>(i));
        }
        XDspActivateConfig denseCfg{};
        denseCfg.streamType = 1u;
        denseCfg.mode = 0u;
        denseCfg.blockSize = 1024u;
        denseCfg.channels = 1u;
        denseCfg.irSamples = static_cast<uint32_t>(denseIr.size());
        denseCfg.irDataPtr = denseIr.data();
        XDspStreamStatus* denseStatus = nullptr;
        XDspStreamId denseId = kInvalidXDspStreamId;
        EXPECT(Succeeded(chad.Activate(&denseCfg, &denseStatus, denseId)));

        std::vector<float> blkA(1024u), blkB(1024u), outA(1024u), outB(1024u);
        for (size_t i = 0; i < 1024u; ++i) {
            blkA[i] = std::cos(0.11f * static_cast<float>(i));
            blkB[i] = std::sin(0.23f * static_cast<float>(i));
        }
        EXPECT(Succeeded(chad.SubmitCommand(denseId, XDspSubmitCommandDesc{1.0f, 0.0f, blkA.data(), outA.data(), 0u})));
        EXPECT(Succeeded(chad.SubmitCommand(denseId, XDspSubmitCommandDesc{1.0f, 0.0f, blkB.data(), outB.data(), 0u})));

        std::vector<float> combinedIn = blkA;
        combinedIn.insert(combinedIn.end(), blkB.begin(), blkB.end());
        float maxConvErr = 0.0f;
        for (size_t n = 0; n < 2048u; ++n) {
            double ref = 0.0;
            const size_t maxK = std::min(n + 1u, denseIr.size());
            for (size_t k = 0; k < maxK; ++k) {
                ref += static_cast<double>(combinedIn[n - k]) * static_cast<double>(denseIr[k]);
            }
            const float got = (n < 1024u) ? outA[n] : outB[n - 1024u];
            maxConvErr = std::max(maxConvErr, static_cast<float>(std::fabs(ref - static_cast<double>(got))));
        }
        EXPECT(maxConvErr < 1e-4f);
        EXPECT(Succeeded(chad.Disconnect()));
    }

    // 1b. Verify SubmitSingleStreamFast + silence/tail fast-skip matches exact reference convolution
    //     across active -> tail drain (2 silent blocks) -> pure zero fast-skip -> re-activated block.
    {
        ChadXdspBackend chad;
        EXPECT(Succeeded(chad.Connect(nullptr, 0u, 1u, 16u, 1u)));
        std::vector<float> denseIr(2048u, 0.0f);
        for (size_t i = 0; i < denseIr.size(); ++i) {
            denseIr[i] = std::exp(-static_cast<float>(i) / 350.0f) * std::sin(0.21f * static_cast<float>(i)) * 0.12f;
        }
        XDspActivateConfig cfg{1u, 0u, 1024u, 1u, static_cast<uint32_t>(denseIr.size()), denseIr.data()};
        XDspStreamId sid = kInvalidXDspStreamId;
        EXPECT(Succeeded(chad.Activate(&cfg, nullptr, sid)));

        std::vector<float> activeBlock(1024u, 0.0f);
        for (size_t i = 0; i < 1024u; ++i) {
            activeBlock[i] = 0.4f * std::sin(0.05f * static_cast<float>(i));
        }
        std::vector<float> silentBlock(1024u, 0.0f);
        std::vector<float> out0(1024u, 0.0f), out1(1024u, 0.0f), out2(1024u, 0.0f), out3(1024u, 0.0f);

        bool nz0 = false, sk0 = true;
        bool nz1 = false, sk1 = false;
        bool nz2 = false, sk2 = false;
        bool nz3 = true,  sk3 = false;
        EXPECT(Succeeded(chad.SubmitSingleStreamFast(sid, 1.0f, 0.0f, activeBlock.data(), out0.data(), 1024u, &nz0, &sk0)));
        EXPECT(Succeeded(chad.SubmitSingleStreamFast(sid, 1.0f, 0.0f, silentBlock.data(), out1.data(), 1024u, &nz1, &sk1)));
        EXPECT(Succeeded(chad.SubmitSingleStreamFast(sid, 1.0f, 0.0f, silentBlock.data(), out2.data(), 1024u, &nz2, &sk2)));
        EXPECT(Succeeded(chad.SubmitSingleStreamFast(sid, 1.0f, 0.0f, silentBlock.data(), out3.data(), 1024u, &nz3, &sk3)));

        EXPECT(nz0 && !sk0);
        EXPECT(nz1 && sk1);
        EXPECT(sk2);
        EXPECT(!nz3 && sk3);

        float maxTailErr = 0.0f;
        for (size_t n = 0; n < 4096u; ++n) {
            double ref = 0.0;
            const size_t maxK = std::min(n + 1u, denseIr.size());
            for (size_t k = 0; k < maxK; ++k) {
                const size_t inIdx = n - k;
                if (inIdx < 1024u) {
                    ref += static_cast<double>(activeBlock[inIdx]) * static_cast<double>(denseIr[k]);
                }
            }
            const float got = (n < 1024u) ? out0[n]
                            : (n < 2048u) ? out1[n - 1024u]
                            : (n < 3072u) ? out2[n - 2048u]
                                          : out3[n - 3072u];
            maxTailErr = std::max(maxTailErr, static_cast<float>(std::fabs(ref - static_cast<double>(got))));
        }
        EXPECT(maxTailErr < 1e-4f);
        EXPECT(Succeeded(chad.Disconnect()));
    }

    // 2. Verify ProcessSharedAudioHost C-ABI: Auto standby stays idle (no WASAPI) until real PCM is pushed,
    //    then transitions cleanly to WASAPI (or headless fallback) while accumulating cross-subsystem telemetry.
    {
        ProcessSharedAudioHost shared(true);
        EXPECT(Succeeded(shared.EnsureInitialized(PcCompatAudioOutputAuto)));
        const PcCompatAudioSharedHostV1* abi = shared.GetAbiTable();
        EXPECT(abi != nullptr && abi->abiVersion == kPcCompatAudioSharedHostAbiVersion);
        EXPECT(abi->GetOutputMode() == PcCompatAudioOutputAuto);

        PcCompatAudioTelemetrySnapshot snap{};
        EXPECT(abi->GetTelemetrySnapshot(&snap) == static_cast<int32_t>(AudioStatus::Ok));
        EXPECT(snap.wasapiActivated == 0u);
        EXPECT(snap.sharedProviderOwner == 1u);

        abi->ReportSubsystemActivity(PcCompatAudioSubsysAcpHal, 512u, 512u, 2u);
        abi->ReportSubsystemActivity(PcCompatAudioSubsysXApu, 960u, 960u, 4u);
        abi->ReportSubsystemActivity(PcCompatAudioSubsysChad, 1024u, 1024u, 8u);

        // Reporting offload telemetry alone must NOT open an idle WASAPI stream in Auto mode.
        EXPECT(abi->GetTelemetrySnapshot(&snap) == static_cast<int32_t>(AudioStatus::Ok));
        EXPECT(snap.wasapiActivated == 0u);
        EXPECT(snap.acphalFramesDecoded == 512u && snap.acphalActiveVoices == 2u);
        EXPECT(snap.xapuFramesDecoded == 960u && snap.xapuActiveVoices == 4u);
        EXPECT(snap.chadFramesProcessed == 1024u && snap.chadActiveStreams == 8u);

        // Pushing real final-mix PCM activates WASAPI (or headless fallback) cleanly on demand.
        const uint32_t streamH = abi->CreatePcmStream(48000u, 2u, static_cast<uint32_t>(MixBusId::BinkVideo), 48000u, 0.25f);
        EXPECT(streamH != kInvalidPcmStreamHandle);
        std::vector<float> quietTone(480u * 2u, 0.0f);
        EXPECT(abi->PushPcmStreamFloat(streamH, quietTone.data(), 480u) == 480u);
        EXPECT(abi->GetTelemetrySnapshot(&snap) == static_cast<int32_t>(AudioStatus::Ok));
        EXPECT(snap.wasapiActivated == 1u);
        EXPECT(snap.directPcmFramesPushed == 480u);
        EXPECT(abi->DestroyPcmStream(streamH) == 1);
        shared.Shutdown();

        // Offline mode must never activate WASAPI even when PCM is pushed.
        EXPECT(Succeeded(shared.EnsureInitialized(PcCompatAudioOutputOffline)));
        const uint32_t offStream = abi->CreatePcmStream(48000u, 2u, static_cast<uint32_t>(MixBusId::Master), 48000u, 0.25f);
        EXPECT(offStream != kInvalidPcmStreamHandle);
        EXPECT(abi->PushPcmStreamFloat(offStream, quietTone.data(), 480u) == 480u);
        EXPECT(abi->GetTelemetrySnapshot(&snap) == static_cast<int32_t>(AudioStatus::Ok));
        EXPECT(snap.outputMode == PcCompatAudioOutputOffline);
        EXPECT(snap.wasapiActivated == 0u);
        EXPECT(abi->DestroyPcmStream(offStream) == 1);
        shared.Shutdown();
    }

    ++gPassed;
}

void TestXma2HardwareCursorAndChadPlanar() {
    std::printf("--- Test 9: XMA2 Hardware Cursor (PacketSkipCount / 0x7FFF Continuation / Loop / Overlap512) & CHAD Planar/Pure-Wet ---\n");

    // 1. Spanning frame across a continuation packet (firstOff == 0x7FFF) with PacketSkipCount=1 skipping an interleaved packet!
    //    Layout of 4 packets (8192 bytes):
    //    - Pkt 0 (skip=1 -> next is Pkt 2): firstOff=16336 (last 16 bits of payload), holds first 16 bits of 32-bit Frame 0 (0x0041)
    //    - Pkt 1 (belongs to another interleaved voice: garbage/different frames)
    //    - Pkt 2 (skip=1 -> next is Pkt 3/end, actually skip=0 -> Pkt 3): firstOff=0x7FFF (continuation-only, holds remaining 16 bits 0x0001 of Frame 0)
    //    - Pkt 3 (skip=0): firstOff=0, holds complete 32-bit Frame 1 (0x00410000) -> emits 448 frames!
    {
        std::vector<uint8_t> buf(4u * 2048u, 0u);
        // Pkt 0: frameCount=1, firstOff=16336 (0x3FD0), skip=1
        // hdr = (1 << 26) | (16336 << 11) | 1 = 0x04000000 | 0x01FE8000 | 1 = 0x05FE8001
        buf[0] = 0x05u; buf[1] = 0xFEu; buf[2] = 0x80u; buf[3] = 0x01u;
        // Last 2 bytes of Pkt 0 payload (byte 2046..2047) = first 16 bits of Frame 0 (0x0041)
        buf[2046] = 0x00u; buf[2047] = 0x41u;

        // Pkt 1 (interleaved other voice): fill with 0xFF so reading it would corrupt decoding
        std::memset(buf.data() + 2048u, 0xFF, 2048u);

        // Pkt 2: continuation-only packet: frameCount=0, firstOff=0x7FFF, skip=0
        // hdr = (0x7FFF << 11) = 0x03FFF800
        uint8_t* p2 = buf.data() + 2u * 2048u;
        p2[0] = 0x03u; p2[1] = 0xFFu; p2[2] = 0xF8u; p2[3] = 0x00u;
        // First 2 bytes of Pkt 2 payload = remaining 16 bits of Frame 0 (0x0001 -> more=1, or 0x0000 -> more=0)
        p2[4] = 0x00u; p2[5] = 0x00u;

        // Pkt 3: complete Frame 1: frameCount=1, firstOff=0, skip=0
        uint8_t* p3 = buf.data() + 3u * 2048u;
        p3[0] = 0x04u; p3[1] = 0x00u; p3[2] = 0x00u; p3[3] = 0x00u;
        p3[4] = 0x00u; p3[5] = 0x41u; p3[6] = 0x00u; p3[7] = 0x00u;

        Xma2StreamDecoder dec;
        EXPECT(Succeeded(dec.Initialize(32000u, 1u)));
        Xma2HardwareDecodeCursor cur{};
        cur.bitOffset = 0x20u;
        std::vector<int16_t> pcm;
        DecodeResult dr{};
        EXPECT(Succeeded(dec.DecodeHardwareBuffer(buf.data(), buf.size(), cur, 512u, pcm, &dr)));
        EXPECT(pcm.size() == 448u);
        EXPECT(cur.reachedEnd);

        // Verify 512-byte overlap save/restore round-trip on initialized decoder.
        std::array<uint8_t, 512> ov{};
        EXPECT(dec.SaveOverlapBuffer512(ov.data()));
        // Non-zero overlap restore succeeds and clears priming skip.
        std::array<int16_t, 256> nonZeroOv{};
        nonZeroOv.fill(2048);
        Xma2StreamDecoder dec2;
        EXPECT(Succeeded(dec2.Initialize(32000u, 1u)));
        EXPECT(dec2.RestoreOverlapBuffer512(nonZeroOv.data()));
        Xma2HardwareDecodeCursor cur2{};
        cur2.bitOffset = 3u * 16384u + 32u; // Single frame at Pkt 3
        std::vector<int16_t> pcm2;
        EXPECT(Succeeded(dec2.DecodeHardwareBuffer(buf.data(), buf.size(), cur2, 512u, pcm2)));
        EXPECT(pcm2.size() == 512u); // Full 512 frames emitted immediately (no priming drop!)
    }

    // 2. ChadXdspBackend planar stereo convolution + pure-wet param1=1.0f zero dry leak + mode=8/10 FFT-IR.
    {
        ChadXdspBackend chad;
        EXPECT(Succeeded(chad.Connect(nullptr, 0u, 1u, 16u, 1u)));
        std::array<float, 3> ir{0.5f, 0.25f, 0.125f};
        XDspActivateConfig cfg{1u, 2u, 4u, 2u, static_cast<uint32_t>(ir.size()), ir.data()};
        XDspStreamId sid = kInvalidXDspStreamId;
        EXPECT(Succeeded(chad.Activate(&cfg, nullptr, sid)));

        // Planar input: ch0=[1,0,0,0], ch1=[0,0,1,0]
        const std::array<float, 8> inP{1.0f, 0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 1.0f, 0.0f};
        std::array<float, 8> outP{};
        bool nz = false, sk = true;
        EXPECT(Succeeded(chad.SubmitSingleStreamFast(sid, 0.5f, 1.0f, inP.data(), outP.data(), 4u, &nz, &sk, true)));
        EXPECT(nz && !sk);
        // Pure wet: wet * 0.5f (zero dry leak despite param1 == 1.0f!)
        EXPECT(std::fabs(outP[0] - 0.25f) < 1e-5f);
        EXPECT(std::fabs(outP[1] - 0.125f) < 1e-5f);
        EXPECT(std::fabs(outP[2] - 0.0625f) < 1e-5f);
        EXPECT(std::fabs(outP[3] - 0.0f) < 1e-5f);
        EXPECT(std::fabs(outP[4] - 0.0f) < 1e-5f);
        EXPECT(std::fabs(outP[5] - 0.0f) < 1e-5f);
        EXPECT(std::fabs(outP[6] - 0.25f) < 1e-5f);
        EXPECT(std::fabs(outP[7] - 0.125f) < 1e-5f);
        EXPECT(Succeeded(chad.Disconnect()));
    }

    ++gPassed;
}

} // namespace

int main() {
    std::printf("=== pc_compat audio_backend standalone offline test suite ===\n");
    TestLockFreeRingBuffer();
    TestDecoders();
    TestAudioMixBusAndOfflineSink();
    TestAcpShapeBackend();
    TestXApuQueueBackend();
    TestChadXdspBackend();
    TestWasapiProbeAndHostIntegration();
    TestSharedHostAndFftOverlapAdd();
    TestXma2HardwareCursorAndChadPlanar();

    std::printf("=== Summary: %d test groups passed, %d check failures ===\n", gPassed, gFailed);
    return (gFailed == 0) ? 0 : 1;
}
