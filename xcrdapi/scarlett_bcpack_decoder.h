#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace pc_compat {

// =============================================================================
// Xbox Series X|S (Scarlett) Hardware BCPack Software Decoder (C++20)
//
// Decoupled, thread-safe implementation with paths for all seven Scarlett BCPack
// formats. Native BC6H/BC7 parity is incomplete; successful decoding alone
// is not proof of correct output.
//   - BC1 (0x04, 8B/block,  1 step/block,  12 channels)
//   - BC2 (0x08, 16B/block, 2 steps/block, 15 channels)
//   - BC3 (0x0C, 16B/block, 2 steps/block, 12 channels)
//   - BC4 (0x10, 8B/block,  1 step/block,  12 channels)
//   - BC5 (0x14, 16B/block, 2 steps/block, 12 channels)
//   - BC6H (0x18, 16B/block, 2 steps/block, 16 channels, all 14 modes)
//   - BC7  (0x1C, 16B/block, 2 steps/block, 16 channels, all 8 modes)
//
// Output bytes are raw RDNA2-tiled BC blocks (no RDNA2 unswizzle performed here).
// =============================================================================

enum class BcPackCodecId : uint8_t {
    Unknown = 0x00u,
    Bc1     = 0x04u,
    Bc2     = 0x08u,
    Bc3     = 0x0Cu,
    Bc4     = 0x10u,
    Bc5     = 0x14u,
    Bc6H    = 0x18u,
    Bc7     = 0x1Cu,
};

struct BcPackDecodeResult {
    bool        ok                 = false;
    uint32_t    bytesDecoded       = 0u;
    uint8_t     codec              = 0u;
    bool        outputIsRdna2Tiled = true;
    std::string diag;
};

// Human-readable name for a Scarlett BCPack RDS5 codec ID.
const char* BcPackCodecName(uint8_t rawCodec) noexcept;

// Block byte size (8 for BC1/BC4, 16 for BC3/BC5/BC6H/BC7, 0 if unknown).
uint32_t BcPackBlockBytes(uint8_t rawCodec) noexcept;

// Returns true for all 6 implemented Scarlett BCPack codec paths:
// BC1 (0x04), BC3 (0x0C), BC4 (0x10), BC5 (0x14), BC6H (0x18), BC7 (0x1C).
bool CanDecodeBcPackCodec(uint8_t rawCodec) noexcept;

// Fast zero-allocation S0..S7 header validator for all 6 Scarlett BCPack codecs.
bool ValidateScarlettBcPackHeader(
    const uint8_t* payload,
    size_t payloadBytes,
    uint8_t rawCodec,
    uint32_t expectedUncompBytes) noexcept;

// Decodes a verified Scarlett BCPack chunk (BC1 / BC3 / BC4 / BC5 / BC6H / BC7) directly
// into caller-provided dst[0..dstSize) without heap allocations or pre-zeroing.
// dstSize must equal expectedUncompBytes (> 0, multiple of BcPackBlockBytes(rawCodec)).
// Integrity guarantee: if validation or INIT fails before any block is emitted, dst is
// left untouched; if decode fails after writing any block, dst[0..dstSize) is zeroed cleanly.
bool DecodeScarlettBcPackChunkInto(
    const uint8_t* payload,
    size_t payloadBytes,
    uint8_t rawCodec,
    uint8_t* dst,
    size_t dstSize,
    BcPackDecodeResult* outResult = nullptr,
    bool* outTouchedDst = nullptr);

} // namespace pc_compat
