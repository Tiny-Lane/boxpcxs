#pragma once
#include <windows.h>
#include <dxgiformat.h>
#include <dxgitype.h>
#include <cstddef>
#include <cstdint>

// Swizzle IDs used by the supported RDNA2 tiling patterns.
enum XG_SWIZZLE_MODE : UINT {
    XG_SWIZZLE_MODE_LINEAR = 0,
    XG_SWIZZLE_MODE_256B_S = 1, XG_SWIZZLE_MODE_256B_D = 2, XG_SWIZZLE_MODE_256B_R = 3,
    XG_SWIZZLE_MODE_4KB_Z = 4, XG_SWIZZLE_MODE_4KB_S = 5, XG_SWIZZLE_MODE_4KB_D = 6, XG_SWIZZLE_MODE_4KB_R = 7,
    XG_SWIZZLE_MODE_64KB_Z = 8, XG_SWIZZLE_MODE_64KB_S = 9, XG_SWIZZLE_MODE_64KB_D = 10, XG_SWIZZLE_MODE_64KB_R = 11,
    XG_SWIZZLE_MODE_VAR_Z = 12, XG_SWIZZLE_MODE_VAR_S = 13, XG_SWIZZLE_MODE_VAR_D = 14, XG_SWIZZLE_MODE_VAR_R = 15,
    XG_SWIZZLE_MODE_64KB_Z_T = 16, XG_SWIZZLE_MODE_64KB_S_T = 17, XG_SWIZZLE_MODE_64KB_D_T = 18, XG_SWIZZLE_MODE_64KB_R_T = 19,
    XG_SWIZZLE_MODE_4KB_Z_X = 20, XG_SWIZZLE_MODE_4KB_S_X = 21, XG_SWIZZLE_MODE_4KB_D_X = 22, XG_SWIZZLE_MODE_4KB_R_X = 23,
    XG_SWIZZLE_MODE_64KB_Z_X = 24, XG_SWIZZLE_MODE_64KB_S_X = 25, XG_SWIZZLE_MODE_64KB_D_X = 26, XG_SWIZZLE_MODE_64KB_R_X = 27,
    XG_SWIZZLE_MODE_VAR_Z_X = 28, XG_SWIZZLE_MODE_VAR_S_X = 29, XG_SWIZZLE_MODE_VAR_D_X = 30, XG_SWIZZLE_MODE_VAR_R_X = 31,
    XG_SWIZZLE_MODE_INVALID = 0xFFFFFFFFu
};

enum XG_TEXTURE_LAYOUT : UINT {
    XG_TEXTURE_LAYOUT_UNKNOWN = 0,
    XG_TEXTURE_LAYOUT_DEFAULT = XG_TEXTURE_LAYOUT_UNKNOWN,
    XG_TEXTURE_LAYOUT_ROW_MAJOR = 1,
    XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE = 2,
    XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE = 3,
    XG_TEXTURE_LAYOUT_SWIZZLE_MODE_LINEAR = (0x100u | XG_SWIZZLE_MODE_LINEAR),
    XG_TEXTURE_LAYOUT_SWIZZLE_MODE_MASK = 0x11Fu
};

enum XG_SUGGEST_SWIZZLE_MODE_FLAGS : UINT {
    XG_SUGGEST_SWIZZLE_MODE_FLAG_NONE = 0,
    XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_PERFORMANCE = 1,
    XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_MEMORY_FOOTPRINT = 2
};

enum XG12_RESOURCE_MISC_FLAG : UINT {
    XG12_RESOURCE_MISC_NONE = 0,
    XG12_RESOURCE_MISC_ALLOW_RENDER_TARGET = 0x1,
    XG12_RESOURCE_MISC_ALLOW_DEPTH_STENCIL = 0x2,
    XG12_RESOURCE_MISC_ALLOW_UNORDERED_ACCESS = 0x4,
    XG12_RESOURCE_MISC_DENY_SHADER_RESOURCE = 0x8,
    XG12_RESOURCE_MISC_ALLOW_SIMULTANEOUS_ACCESS = 0x20,
    XG12_RESOURCE_MISC_DENY_COMPRESSION_DATA = 0x300000,
    XG12_RESOURCE_MISC_ALLOW_DCC = 0x400000,
    XG12_RESOURCE_MISC_FORCE_TEXTURE_COMPATIBILITY = 0x800000,
    XG12_RESOURCE_MISC_FLAG_DENY_DEPTH_STENCIL_HTILE = 0x80000000u
};

enum XG_RESOURCE_DIMENSION : UINT {
    XG_RESOURCE_DIMENSION_UNKNOWN, XG_RESOURCE_DIMENSION_BUFFER,
    XG_RESOURCE_DIMENSION_TEXTURE1D, XG_RESOURCE_DIMENSION_TEXTURE2D,
    XG_RESOURCE_DIMENSION_TEXTURE3D
};

enum XG_PLANE_USAGE : UINT {
    XG_PLANE_USAGE_UNUSED = 0,
    XG_PLANE_USAGE_DEFAULT = 1,
    XG_PLANE_USAGE_COLOR_MASK = 2,
    XG_PLANE_USAGE_FRAGMENT_MASK = 3,
    XG_PLANE_USAGE_HTILE = 4,
    XG_PLANE_USAGE_LUMA = 5,
    XG_PLANE_USAGE_CHROMA = 6,
    XG_PLANE_USAGE_DEPTH = 7,
    XG_PLANE_USAGE_STENCIL = 8,
    XG_PLANE_USAGE_DELTA_COLOR_COMPRESSION = 9
};

struct XG_TEXTURE2D_DESC {
    UINT Width, Height, MipLevels, ArraySize;
    DXGI_FORMAT Format;
    DXGI_SAMPLE_DESC SampleDesc;
    UINT Usage, BindFlags, CPUAccessFlags, MiscFlags;
    XG_SWIZZLE_MODE SwizzleMode;
    UINT Pitch;
};
struct XG_RESOURCE_DESC {
    XG_RESOURCE_DIMENSION Dimension;
    UINT Reserved04{};
    uint64_t Reserved08{};
    uint64_t Width;
    UINT Height;
    uint16_t ArraySize, MipLevels; // ArraySize holds depth for TEXTURE3D.
    DXGI_FORMAT Format;
    UINT SampleCount, SampleQuality;
    UINT EncodedSwizzle;
    UINT BindFlags;
    UINT Reserved34{};
};
inline constexpr UINT XG_MAX_MIPS = 15;
inline constexpr size_t XG_INVALID_OFFSET = size_t(-1);

struct XG_MIPLEVEL_LAYOUT {
    UINT64 SizeBytes;
    UINT64 OffsetBytes;
    UINT64 Slice2DSizeBytes;
    UINT32 PitchPixels;
    UINT32 PitchBytes;
    UINT32 AlignmentBytes;
    UINT32 PaddedWidthElements;
    UINT32 PaddedHeightElements;
    UINT32 PaddedDepthOrArraySize;
    UINT32 WidthElements;
    UINT32 HeightElements;
    UINT32 WidthPixels;
    UINT32 HeightPixels;
    UINT32 DepthOrArraySize;
    UINT32 SampleCount;
    XG_SWIZZLE_MODE SwizzleMode;
    UINT64 BankRotationAddressBitMask;
    UINT64 BankRotationBytesPerSlice;
    UINT32 SliceDepthElements;
    UINT32 IsMipTail;
    UINT32 MipTailOffsetElementsX : 11;
    UINT32 MipTailOffsetElementsY : 11;
    UINT32 MipTailOffsetElementsZ : 10;
};
struct XG_PLANE_LAYOUT {
    XG_PLANE_USAGE Usage;
    UINT64 SizeBytes;
    UINT64 SliceSizeBytes;
    UINT64 BaseOffsetBytes;
    UINT64 BaseAlignmentBytes;
    UINT32 BytesPerElement;
    UINT32 StandardMipCount;
    UINT32 MipTailMipCount;
    XG_MIPLEVEL_LAYOUT MipLayout[XG_MAX_MIPS];
};
struct XG_RESOURCE_LAYOUT {
    UINT64 SizeBytes;
    UINT64 BaseAlignmentBytes;
    UINT32 MipLevels;
    UINT32 Planes;
    XG_PLANE_LAYOUT Plane[4];
    XG_RESOURCE_DIMENSION Dimension;
};
struct XG_PACKED_MIP_DESC {
    uint8_t NumStandardMips;
    uint8_t NumPackedMips;
    uint16_t Reserved;
    UINT NumTilesForPackedMips;
    UINT StartTileIndexInOverallResource;
};
using XG_PACKED_MIP_INFO = XG_PACKED_MIP_DESC;
struct XG_TILE_SHAPE {
    UINT WidthInTexels;
    UINT HeightInTexels;
    UINT DepthInTexels;
};
struct XG_SUBRESOURCE_TILING {
    UINT WidthInTiles;
    uint16_t HeightInTiles;
    uint16_t DepthInTiles;
    UINT StartTileIndexInOverallResource;
};
struct XG_DESCRIPTOR_TEXTURE_VIEW {
    UINT32 Dword[8];
};
struct XG_SWIZZLE_PATTERN_INFO {
    UINT32 EquationIndex;
    UINT32 BlockWidth;
    UINT32 BlockHeight;
    UINT32 BlockSlices;
};
inline constexpr UINT XG_PACKED_TILE = 0xFFFFFFFFu;

static_assert(sizeof(XG_RESOURCE_DESC) == 0x38);
static_assert(offsetof(XG_RESOURCE_DESC, Width) == 0x10);
static_assert(offsetof(XG_RESOURCE_DESC, ArraySize) == 0x1c);
static_assert(offsetof(XG_RESOURCE_DESC, EncodedSwizzle) == 0x2c);

static_assert(offsetof(XG_RESOURCE_LAYOUT, SizeBytes) == 0x00);
static_assert(offsetof(XG_RESOURCE_LAYOUT, BaseAlignmentBytes) == 0x08);
static_assert(offsetof(XG_RESOURCE_LAYOUT, MipLevels) == 0x10);
static_assert(offsetof(XG_RESOURCE_LAYOUT, Planes) == 0x14);
static_assert(offsetof(XG_RESOURCE_LAYOUT, Plane) == 0x18);
static_assert(offsetof(XG_RESOURCE_LAYOUT, Dimension) == 0x1b38);
static_assert(sizeof(XG_RESOURCE_LAYOUT) == 0x1b40);

static_assert(offsetof(XG_PLANE_LAYOUT, Usage) == 0x00);
static_assert(offsetof(XG_PLANE_LAYOUT, SizeBytes) == 0x08);
static_assert(offsetof(XG_PLANE_LAYOUT, SliceSizeBytes) == 0x10);
static_assert(offsetof(XG_PLANE_LAYOUT, BaseOffsetBytes) == 0x18);
static_assert(offsetof(XG_PLANE_LAYOUT, BaseAlignmentBytes) == 0x20);
static_assert(offsetof(XG_PLANE_LAYOUT, BytesPerElement) == 0x28);
static_assert(offsetof(XG_PLANE_LAYOUT, StandardMipCount) == 0x2c);
static_assert(offsetof(XG_PLANE_LAYOUT, MipTailMipCount) == 0x30);
static_assert(offsetof(XG_PLANE_LAYOUT, MipLayout) == 0x38);
static_assert(sizeof(XG_PLANE_LAYOUT) == 0x6c8);

static_assert(offsetof(XG_MIPLEVEL_LAYOUT, SizeBytes) == 0x00);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, OffsetBytes) == 0x08);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, Slice2DSizeBytes) == 0x10);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, PitchPixels) == 0x18);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, PitchBytes) == 0x1c);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, AlignmentBytes) == 0x20);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, PaddedWidthElements) == 0x24);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, PaddedHeightElements) == 0x28);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, PaddedDepthOrArraySize) == 0x2c);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, WidthElements) == 0x30);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, HeightElements) == 0x34);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, WidthPixels) == 0x38);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, HeightPixels) == 0x3c);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, DepthOrArraySize) == 0x40);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, SampleCount) == 0x44);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, SwizzleMode) == 0x48);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, BankRotationAddressBitMask) == 0x50);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, BankRotationBytesPerSlice) == 0x58);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, SliceDepthElements) == 0x60);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, IsMipTail) == 0x64);
static_assert(sizeof(XG_MIPLEVEL_LAYOUT) == 0x70);

static_assert(sizeof(XG_PACKED_MIP_DESC) == 12);
static_assert(sizeof(XG_TILE_SHAPE) == 12);
static_assert(sizeof(XG_SUBRESOURCE_TILING) == 12);
static_assert(sizeof(XG_DESCRIPTOR_TEXTURE_VIEW) == 32);
static_assert(sizeof(XG_SWIZZLE_PATTERN_INFO) == 16);

struct IXGTextureAddressComputer {
    virtual ULONG STDMETHODCALLTYPE AddRef() = 0;                                         // 0x00
    virtual ULONG STDMETHODCALLTYPE Release() = 0;                                        // 0x08
    virtual HRESULT STDMETHODCALLTYPE GetResourceLayout(XG_RESOURCE_LAYOUT*) = 0;         // 0x10
    virtual UINT64 STDMETHODCALLTYPE GetResourceSizeBytes() = 0;                          // 0x18
    virtual UINT64 STDMETHODCALLTYPE GetResourceBaseAlignmentBytes() = 0;                 // 0x20
    virtual UINT64 STDMETHODCALLTYPE GetMipLevelOffsetBytes(
        UINT32 plane, UINT32 mip) = 0;                                                    // 0x28
    virtual UINT64 STDMETHODCALLTYPE GetTexelElementOffsetBytes(
        UINT32 plane, UINT32 mip, UINT64 x, UINT32 y, UINT32 slice,
        UINT32 sample, UINT32* bitPosition) = 0;                                          // 0x30
    virtual HRESULT STDMETHODCALLTYPE GetTexelCoordinate(
        UINT64 offset, UINT32* plane, UINT32* mip, UINT64* x, UINT32* y,
        UINT32* slice, UINT32* sample) = 0;                                               // 0x38
    virtual HRESULT STDMETHODCALLTYPE CopyIntoSubresource(
        void* tiled, UINT32 plane, UINT32 subresource, const void* linear,
        UINT32 rowPitch, UINT32 slicePitch) = 0;                                          // 0x40
    virtual HRESULT STDMETHODCALLTYPE CopyFromSubresource(
        void* linear, UINT32 plane, UINT32 subresource, UINT32 sample, const void* tiled,
        UINT32 rowPitch, UINT32 slicePitch) = 0;                                          // 0x48
    virtual HRESULT STDMETHODCALLTYPE GetResourceTiling(
        UINT32* tileCount, XG_PACKED_MIP_DESC* packedMipDesc, XG_TILE_SHAPE* tileShape,
        UINT32* numSubresourceTilings, UINT32 firstSubresourceTiling,
        XG_SUBRESOURCE_TILING* subresourceTilings) = 0;                                   // 0x50
    virtual HRESULT STDMETHODCALLTYPE GetTextureViewDescriptor(
        UINT32 planeIndex, XG_DESCRIPTOR_TEXTURE_VIEW* descriptor) = 0;                   // 0x58
    virtual bool STDMETHODCALLTYPE IsTiledResource() const = 0;                           // 0x60
    virtual HRESULT STDMETHODCALLTYPE GetSwizzlePatternInfo(
        UINT32 planeIndex, XG_SWIZZLE_PATTERN_INFO* info) const = 0;                      // 0x68
};
using XGTextureAddressComputer = IXGTextureAddressComputer;

extern "C" HRESULT WINAPI XGCreateTextureComputer(const XG_RESOURCE_DESC*, IXGTextureAddressComputer**);
extern "C" HRESULT WINAPI XGSuggestSwizzleMode(const XG_RESOURCE_DESC*, UINT flags, UINT* mode);
