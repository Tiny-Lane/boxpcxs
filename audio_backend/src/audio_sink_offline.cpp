#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pc_compat_audio/audio_mixer.h"
#include "pc_compat_audio/audio_sink.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace pc_compat::audio {

OfflineCaptureSink::OfflineCaptureSink(uint32_t sampleRate)
    : sampleRate_(sampleRate > 0u ? sampleRate : kDefaultSampleRate) {}

AudioStatus OfflineCaptureSink::Start(AudioRenderCallback callback) {
    if (!callback) {
        return AudioStatus::InvalidArg;
    }
    callback_ = std::move(callback);
    state_ = SinkState::Running;
    return AudioStatus::Ok;
}

void OfflineCaptureSink::Stop() {
    state_ = SinkState::Stopped;
    callback_ = nullptr;
}

AudioStatus OfflineCaptureSink::PullFrames(uint32_t frameCount) {
    if (state_ != SinkState::Running || !callback_) {
        return AudioStatus::NotReady;
    }
    if (frameCount == 0u) {
        return AudioStatus::Ok;
    }
    const size_t oldSize = captured_.size();
    captured_.resize(oldSize + static_cast<size_t>(frameCount) * kDefaultOutputChannels, 0.0f);
    callback_(captured_.data() + oldSize, frameCount);
    renderedFrames_ += frameCount;
    return AudioStatus::Ok;
}

AudioStatus OfflineCaptureSink::PullFromBus(AudioMixBus& bus, uint32_t frameCount) {
    if (frameCount == 0u) {
        return AudioStatus::Ok;
    }
    const size_t oldSize = captured_.size();
    captured_.resize(oldSize + static_cast<size_t>(frameCount) * kDefaultOutputChannels, 0.0f);
    bus.RenderInterleavedStereo(captured_.data() + oldSize, frameCount);
    renderedFrames_ += frameCount;
    return AudioStatus::Ok;
}

void OfflineCaptureSink::ResetCapture() noexcept {
    captured_.clear();
    renderedFrames_ = 0u;
}

uint32_t OfflineCaptureSink::GetCapturedFrames() const noexcept {
    return static_cast<uint32_t>(captured_.size() / kDefaultOutputChannels);
}

WaveformAnalysis OfflineCaptureSink::AnalyzeWaveform() const noexcept {
    WaveformAnalysis stats{};
    stats.channels = kDefaultOutputChannels;
    stats.frameCount = GetCapturedFrames();
    if (stats.frameCount == 0u) {
        return stats;
    }

    double sumSqL = 0.0;
    double sumSqR = 0.0;
    double sumL = 0.0;
    double sumR = 0.0;

    for (uint32_t i = 0u; i < stats.frameCount; ++i) {
        const float l = captured_[static_cast<size_t>(i) * 2u];
        const float r = captured_[static_cast<size_t>(i) * 2u + 1u];

        if (!std::isfinite(l)) {
            ++stats.nanOrInfCount;
        } else {
            const float al = std::fabs(l);
            if (al > 1.0f) ++stats.outOfRangeCount;
            stats.peakAbsL = std::max(stats.peakAbsL, al);
            sumL += static_cast<double>(l);
            sumSqL += static_cast<double>(l) * static_cast<double>(l);
        }

        if (!std::isfinite(r)) {
            ++stats.nanOrInfCount;
        } else {
            const float ar = std::fabs(r);
            if (ar > 1.0f) ++stats.outOfRangeCount;
            stats.peakAbsR = std::max(stats.peakAbsR, ar);
            sumR += static_cast<double>(r);
            sumSqR += static_cast<double>(r) * static_cast<double>(r);
        }
    }

    const double invN = 1.0 / static_cast<double>(stats.frameCount);
    stats.rmsL = static_cast<float>(std::sqrt(sumSqL * invN));
    stats.rmsR = static_cast<float>(std::sqrt(sumSqR * invN));
    stats.dcOffsetL = static_cast<float>(sumL * invN);
    stats.dcOffsetR = static_cast<float>(sumR * invN);
    return stats;
}

float OfflineCaptureSink::MeasureFrequencyMagnitudeGoertzel(float targetHz, uint32_t channel) const noexcept {
    const uint32_t frames = GetCapturedFrames();
    if (frames == 0u || channel >= kDefaultOutputChannels || targetHz <= 0.0f || sampleRate_ == 0u) {
        return 0.0f;
    }
    constexpr double kTwoPi = 6.283185307179586476925286766559;
    const double omega = kTwoPi * static_cast<double>(targetHz) / static_cast<double>(sampleRate_);
    const double coeff = 2.0 * std::cos(omega);

    double sPrev = 0.0;
    double sPrev2 = 0.0;
    for (uint32_t i = 0u; i < frames; ++i) {
        const float x = captured_[static_cast<size_t>(i) * kDefaultOutputChannels + channel];
        const double sample = std::isfinite(x) ? static_cast<double>(x) : 0.0;
        const double s = sample + coeff * sPrev - sPrev2;
        sPrev2 = sPrev;
        sPrev = s;
    }

    const double power = sPrev2 * sPrev2 + sPrev * sPrev - coeff * sPrev * sPrev2;
    const double magnitude = (power > 0.0) ? (2.0 * std::sqrt(power) / static_cast<double>(frames)) : 0.0;
    return static_cast<float>(magnitude);
}

bool OfflineCaptureSink::WriteWavPcm16(const std::wstring& outputPath) const {
    if (outputPath.empty() || captured_.empty()) {
        return false;
    }
    std::vector<int16_t> pcm(captured_.size());
    for (size_t i = 0; i < captured_.size(); ++i) {
        const float clamped = std::clamp(captured_[i], -1.0f, 1.0f);
        pcm[i] = static_cast<int16_t>(std::lrintf(clamped * 32767.0f));
    }

    const uint32_t dataBytes = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
    const uint32_t riffSize = 36u + dataBytes;
    const uint16_t channels16 = static_cast<uint16_t>(kDefaultOutputChannels);
    const uint16_t bitsPerSample = 16u;
    const uint16_t blockAlign = static_cast<uint16_t>(channels16 * (bitsPerSample / 8u));
    const uint32_t byteRate = sampleRate_ * blockAlign;
    const uint32_t fmtSize = 16u;
    const uint16_t audioFmt = 1u;

    uint8_t hdr[44]{};
    std::memcpy(hdr + 0,  "RIFF", 4);
    std::memcpy(hdr + 4,  &riffSize, 4);
    std::memcpy(hdr + 8,  "WAVEfmt ", 8);
    std::memcpy(hdr + 16, &fmtSize, 4);
    std::memcpy(hdr + 20, &audioFmt, 2);
    std::memcpy(hdr + 22, &channels16, 2);
    std::memcpy(hdr + 24, &sampleRate_, 4);
    std::memcpy(hdr + 28, &byteRate, 4);
    std::memcpy(hdr + 32, &blockAlign, 2);
    std::memcpy(hdr + 34, &bitsPerSample, 2);
    std::memcpy(hdr + 36, "data", 4);
    std::memcpy(hdr + 40, &dataBytes, 4);

    HANDLE hf = CreateFileW(outputPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD w1 = 0u;
    DWORD w2 = 0u;
    const bool ok = WriteFile(hf, hdr, 44u, &w1, nullptr) && w1 == 44u &&
                    WriteFile(hf, pcm.data(), dataBytes, &w2, nullptr) && w2 == dataBytes;
    CloseHandle(hf);
    return ok;
}

} // namespace pc_compat::audio
