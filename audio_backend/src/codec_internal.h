#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pc_compat::audio::detail {

struct OpusStreamHandle;
struct Xma2StreamHandle;

OpusStreamHandle* OpusStreamCreate(int sampleRate, int channels, int* outError) noexcept;
void              OpusStreamDestroy(OpusStreamHandle* handle) noexcept;
int               OpusStreamReset(OpusStreamHandle* handle) noexcept;
int               OpusStreamDecodeInt16(
                      OpusStreamHandle* handle,
                      const uint8_t*    data,
                      int               len,
                      int16_t*          outPcm,
                      int               maxFrameSize,
                      int               decodeFec) noexcept;
int               OpusStreamDecodeFloat(
                      OpusStreamHandle* handle,
                      const uint8_t*    data,
                      int               len,
                      float*            outPcm,
                      int               maxFrameSize,
                      int               decodeFec) noexcept;
bool              OpusInspectPacket(
                      const uint8_t* data,
                      int            len,
                      int            sampleRate,
                      int&           outChannels,
                      int&           outFrameCount,
                      int&           outSamplesPerFrame) noexcept;
int               OpusEncodeCeltTestPacketFloat(
                      const float* pcm960,
                      int          channels,
                      uint8_t*     outPacket,
                      int          maxBytes) noexcept;

bool DecodeXma2StreamInt16(
    const uint8_t*        data,
    size_t                dataSize,
    int                   sampleRate,
    int                   channels,
    uint32_t              declaredSamples,
    std::vector<int16_t>& outPcm);

Xma2StreamHandle* Xma2StreamCreate(int sampleRate, int channels) noexcept;
void              Xma2StreamDestroy(Xma2StreamHandle* handle) noexcept;
void              Xma2StreamReset(Xma2StreamHandle* handle) noexcept;
bool              Xma2StreamDecodePacketsInt16(
                      Xma2StreamHandle*     handle,
                      const uint8_t*        data,
                      size_t                packetCount,
                      std::vector<int16_t>& outPcm);

struct Xma2HwCursorInternal {
    uint32_t bitOffset        = 0u;
    uint32_t subframeSkip     = 0u;
    uint32_t loopCount        = 0u;
    uint32_t loopStartBit     = 0u;
    uint32_t loopEndBit       = 0u;
    uint32_t loopSubframeSkip = 0u;
    uint32_t loopSubframeEnd  = 3u;
    bool     reachedEnd       = false;
};

bool              Xma2StreamDecodeHardwareInt16(
                      Xma2StreamHandle*     handle,
                      const uint8_t*        bufferData,
                      size_t                bufferBytes,
                      Xma2HwCursorInternal& cursor,
                      uint32_t              minOutputFrames,
                      std::vector<int16_t>& outPcm);
bool              Xma2StreamSaveOverlap512(const Xma2StreamHandle* handle, void* out512Bytes) noexcept;
bool              Xma2StreamRestoreOverlap512(Xma2StreamHandle* handle, const void* in512Bytes) noexcept;

} // namespace pc_compat::audio::detail
