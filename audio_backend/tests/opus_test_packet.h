#pragma once

#include "pc_compat_audio/audio_types.h"

#include <array>
#include <vector>

namespace pc_compat::audio::detail {
// The vendor bridge lives with the CELT encoder and is linked only by tests.
int OpusEncodeCeltTestPacketFloat(
    const float* pcm960, int channels, uint8_t* outPacket, int maxBytes) noexcept;
} // namespace pc_compat::audio::detail

namespace pc_compat::audio {

// Generate a deterministic RFC 6716 Fullband CELT packet from 20 ms of PCM.
inline AudioStatus EncodeTestOpusCelt20msPacket(
    const float* interleavedFloat960, uint32_t channels, std::vector<uint8_t>& outPacket) {
    outPacket.clear();
    if (!interleavedFloat960 || (channels != 1u && channels != 2u)) {
        return AudioStatus::InvalidArg;
    }
    std::array<uint8_t, 256u> buffer{};
    const int encoded = detail::OpusEncodeCeltTestPacketFloat(
        interleavedFloat960, static_cast<int>(channels), buffer.data(), static_cast<int>(buffer.size()));
    if (encoded <= 1) {
        return AudioStatus::InternalError;
    }
    outPacket.assign(buffer.begin(), buffer.begin() + encoded);
    return AudioStatus::Ok;
}

} // namespace pc_compat::audio
