#pragma once
#include <cstdint>

namespace pc_compat::stride_layout {
// Both the generated heap index and the visible heap must use this ABI.
// The last descriptor in each bank is reserved for out-of-range clamps.
inline constexpr uint32_t rawTwinBase = 1u << 10;
inline constexpr uint32_t primaryLimit = rawTwinBase - 1u;
// t255 contains direct, leased and auxiliary slots. Only the prefix
// recorded in the trailer can be addressed by a guest heap byte offset.
// Resolved buffers use 00 (float/raw), 10 (UINT) or 11 (SINT) in bits
// 31:30. Reserve 01 for images. Neither typed buffer access bit can
// appear in an image tag, even when the view has an integer format.
inline constexpr uint32_t texture2D = 1u << 30;
inline constexpr uint32_t texture1D = texture2D | (1u << 28);
inline constexpr uint32_t texture2DArray = texture2D | (1u << 27);
inline constexpr uint32_t textureCube = texture2D | (1u << 26);
inline constexpr uint32_t texture3D = texture2D | (1u << 25);
// Within image tags, floating-point and normalized SRVs retain the
// original dimension encoding. Integer SRVs also carry their signedness.
inline constexpr uint32_t textureUint = 1u << 23;
inline constexpr uint32_t textureSint = 1u << 22;
// These bits are meaningful only in the image class. A single R32 lane
// permits a scalar store, independently of the numeric conversion.
inline constexpr uint32_t textureUav = 1u << 21;
inline constexpr uint32_t textureR32 = 1u << 20;
// Bits 31:30 retain UINT/SINT. A typed SRV needs a separate bit:
// an untagged float stride is indistinguishable from a RAW projection
// of a structure of that size. UAVs never set this bit.
inline constexpr uint32_t typedSrv = 1u << 29;
// A writable typed view must be positively identified. Neither an SRV
// nor a structured UAV projected as RAW can be used with RWBuffer<T>.
// Bit 24 is disjoint from all texture tags and the numeric class.
inline constexpr uint32_t typedUav = 1u << 24;
inline constexpr uint32_t elementBytes = typedUav-1;
// Bits 31:30 carry the integer kind (00 float/raw, 10 UINT, 11 SINT).
// The structured-stride field excludes the two numeric-class bits.
inline constexpr uint32_t kindBitsMask = 0xC0000000u;
inline constexpr uint32_t structuredStrideMask = ~kindBitsMask;
static_assert(((texture1D | texture2D | texture2DArray | textureCube | texture3D |
                textureUint | textureSint | textureUav | textureR32) &
               (kindBitsMask | typedSrv | typedUav)) == texture2D);
// Only resolved SRV/UAV metadata may use this test. Pending raw
// descriptors store a heap identity in the same token field.
constexpr bool IsBuffer(uint32_t encoded) noexcept
{
    return encoded != 0 && (encoded >> 30) != 1u;
}
constexpr bool IsTextureUav(uint32_t encoded) noexcept
{
    return (encoded & (kindBitsMask | textureUav)) == (texture2D | textureUav);
}
// A typed null or an unresolved lazy view cannot serve as an image.
// Buffer projections retain their element stride independently of backing.
constexpr uint32_t PublishedStride(uint32_t encoded, bool backed) noexcept
{
    return backed || IsBuffer(encoded) ? encoded : 0u;
}
// Decoding helpers for resolved buffer strides. ElementBytes keeps only
// bits 23:0; the Without* variants clear exactly the named tag bits.
constexpr uint32_t ElementBytes(uint32_t encoded) noexcept { return encoded & elementBytes; }
constexpr bool IsTypedSrv(uint32_t encoded) noexcept { return (encoded & typedSrv) != 0; }
constexpr uint32_t WithoutTypedSrv(uint32_t encoded) noexcept { return encoded & ~typedSrv; }
constexpr uint32_t WithoutTypedUav(uint32_t encoded) noexcept { return encoded & ~typedUav; }
constexpr uint32_t WithoutKindBitsAndTypedUav(uint32_t encoded) noexcept { return encoded & ~(kindBitsMask | typedUav); }

inline constexpr uint32_t slots = 1u << 21;
inline constexpr uint32_t directCountOffset = slots * sizeof(uint32_t);
inline constexpr uint32_t bytes = directCountOffset + sizeof(uint32_t);
// t251 stores one uint64 per slot and the same direct prefix length in
// the trailer qword immediately after the last entry. Entry indices stay
// below viewAddressEntries, so no direct or leased slot write can
// overwrite the trailer.
inline constexpr uint32_t viewAddressEntries = slots;
inline constexpr uint32_t viewAddressDirectCountEntry = viewAddressEntries;
inline constexpr uint32_t viewAddressDirectCountOffset =
    viewAddressEntries * sizeof(uint64_t);
inline constexpr uint64_t viewAddressBytes =
    uint64_t{viewAddressDirectCountOffset} + sizeof(uint64_t);
} // namespace pc_compat::stride_layout
