#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace pc_compat::audio {

// Real-time lock-free Single-Producer Single-Consumer (SPSC) interleaved float32 PCM ring buffer.
// Capacity in frames is rounded up to a power of two for bitmask wraparound without modulo stalls.
class LockFreePcmRingBuffer {
public:
    LockFreePcmRingBuffer() = default;

    bool Initialize(uint32_t minCapacityFrames, uint32_t channels) {
        if (minCapacityFrames == 0u || channels == 0u || channels > 8u) {
            return false;
        }
        uint32_t cap = 64u;
        while (cap < minCapacityFrames && cap < (1u << 24u)) {
            cap <<= 1u;
        }
        capacityFrames_ = cap;
        mask_ = cap - 1u;
        channels_ = channels;
        buffer_.assign(static_cast<size_t>(cap) * static_cast<size_t>(channels), 0.0f);
        writePos_.store(0u, std::memory_order_relaxed);
        readPos_.store(0u, std::memory_order_relaxed);
        droppedFrames_.store(0u, std::memory_order_relaxed);
        return true;
    }

    void Clear() noexcept {
        const uint64_t w = writePos_.load(std::memory_order_acquire);
        readPos_.store(w, std::memory_order_release);
    }

    uint32_t CapacityFrames() const noexcept { return capacityFrames_; }
    uint32_t Channels() const noexcept { return channels_; }

    uint32_t AvailableReadFrames() const noexcept {
        const uint64_t w = writePos_.load(std::memory_order_acquire);
        const uint64_t r = readPos_.load(std::memory_order_acquire);
        return (w >= r) ? static_cast<uint32_t>(w - r) : 0u;
    }

    uint32_t AvailableWriteFrames() const noexcept {
        const uint32_t used = AvailableReadFrames();
        return (capacityFrames_ > used) ? (capacityFrames_ - used) : 0u;
    }

    uint64_t DroppedFrameCount() const noexcept {
        return droppedFrames_.load(std::memory_order_relaxed);
    }

    uint32_t PushInterleavedFloat(const float* samples, uint32_t frameCount) noexcept {
        if (!samples || frameCount == 0u || capacityFrames_ == 0u) {
            return 0u;
        }
        const uint64_t w = writePos_.load(std::memory_order_relaxed);
        const uint64_t r = readPos_.load(std::memory_order_acquire);
        const uint64_t used = (w >= r) ? (w - r) : 0u;
        const uint32_t freeFrames = (used < capacityFrames_)
            ? static_cast<uint32_t>(capacityFrames_ - used)
            : 0u;
        const uint32_t toWrite = std::min(frameCount, freeFrames);
        if (toWrite < frameCount) {
            droppedFrames_.fetch_add(frameCount - toWrite, std::memory_order_relaxed);
        }
        if (toWrite == 0u) {
            return 0u;
        }

        const uint32_t startIdx = static_cast<uint32_t>(w & mask_);
        const uint32_t firstPart = std::min(toWrite, capacityFrames_ - startIdx);
        const uint32_t secondPart = toWrite - firstPart;

        std::memcpy(
            buffer_.data() + static_cast<size_t>(startIdx) * channels_,
            samples,
            static_cast<size_t>(firstPart) * channels_ * sizeof(float));

        if (secondPart > 0u) {
            std::memcpy(
                buffer_.data(),
                samples + static_cast<size_t>(firstPart) * channels_,
                static_cast<size_t>(secondPart) * channels_ * sizeof(float));
        }

        writePos_.store(w + toWrite, std::memory_order_release);
        return toWrite;
    }

    uint32_t PushInterleavedInt16(const int16_t* samples, uint32_t frameCount) noexcept {
        if (!samples || frameCount == 0u || capacityFrames_ == 0u) {
            return 0u;
        }
        constexpr float kScale = 1.0f / 32768.0f;
        const uint64_t w = writePos_.load(std::memory_order_relaxed);
        const uint64_t r = readPos_.load(std::memory_order_acquire);
        const uint64_t used = (w >= r) ? (w - r) : 0u;
        const uint32_t freeFrames = (used < capacityFrames_)
            ? static_cast<uint32_t>(capacityFrames_ - used)
            : 0u;
        const uint32_t toWrite = std::min(frameCount, freeFrames);
        if (toWrite < frameCount) {
            droppedFrames_.fetch_add(frameCount - toWrite, std::memory_order_relaxed);
        }
        if (toWrite == 0u) {
            return 0u;
        }

        for (uint32_t f = 0u; f < toWrite; ++f) {
            const uint32_t dstFrame = static_cast<uint32_t>((w + f) & mask_);
            float* dst = buffer_.data() + static_cast<size_t>(dstFrame) * channels_;
            const int16_t* src = samples + static_cast<size_t>(f) * channels_;
            for (uint32_t c = 0u; c < channels_; ++c) {
                dst[c] = static_cast<float>(src[c]) * kScale;
            }
        }

        writePos_.store(w + toWrite, std::memory_order_release);
        return toWrite;
    }

    uint32_t PopInterleavedFloat(float* outSamples, uint32_t frameCount) noexcept {
        if (!outSamples || frameCount == 0u || capacityFrames_ == 0u) {
            return 0u;
        }
        const uint64_t r = readPos_.load(std::memory_order_relaxed);
        const uint64_t w = writePos_.load(std::memory_order_acquire);
        const uint64_t avail = (w >= r) ? (w - r) : 0u;
        const uint32_t toRead = static_cast<uint32_t>(std::min<uint64_t>(frameCount, avail));
        if (toRead == 0u) {
            return 0u;
        }

        const uint32_t startIdx = static_cast<uint32_t>(r & mask_);
        const uint32_t firstPart = std::min(toRead, capacityFrames_ - startIdx);
        const uint32_t secondPart = toRead - firstPart;

        std::memcpy(
            outSamples,
            buffer_.data() + static_cast<size_t>(startIdx) * channels_,
            static_cast<size_t>(firstPart) * channels_ * sizeof(float));

        if (secondPart > 0u) {
            std::memcpy(
                outSamples + static_cast<size_t>(firstPart) * channels_,
                buffer_.data(),
                static_cast<size_t>(secondPart) * channels_ * sizeof(float));
        }

        readPos_.store(r + toRead, std::memory_order_release);
        return toRead;
    }

private:
    uint32_t capacityFrames_ = 0u;
    uint32_t mask_           = 0u;
    uint32_t channels_       = 0u;
    std::vector<float> buffer_;

    uint8_t               pad0_[56]{};
    std::atomic<uint64_t> writePos_{0u};
    uint8_t               pad1_[56]{};
    std::atomic<uint64_t> readPos_{0u};
    uint8_t               pad2_[56]{};
    std::atomic<uint64_t> droppedFrames_{0u};
};

} // namespace pc_compat::audio
