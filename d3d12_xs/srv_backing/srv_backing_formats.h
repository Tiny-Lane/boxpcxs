#pragma once

#include "../../common/srw_lock.h"
#include "../descriptors/stride_layout.h"
#include "../scarlett_resource_format_policy.h"
#include "../uma_upload/uma_upload_memory.h"

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace pc_compat { namespace physical_budget { class PhysicalMemoryAccount; } }

namespace pc_compat::srv_backing {

inline bool SafeSehCopyMemory(void* dest, const void* src, SIZE_T byteCount) noexcept
{
    if (!dest || !src || byteCount == 0u) {
        return false;
    }
    return pc_compat::uma_upload_detail::CopyUmaBytesGuarded(src, dest, byteCount);
}

inline bool SafeSehReadAddress(UINT64 address, void* dest, SIZE_T byteCount) noexcept
{
    if (address == 0u || !dest || byteCount == 0u) {
        return false;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if constexpr (sizeof(uintptr_t) < sizeof(UINT64)) {
        if (address > maxAddress) {
            return false;
        }
    }
    if (static_cast<UINT64>(byteCount - 1u) > maxAddress - address) {
        return false;
    }
    return SafeSehCopyMemory(
        dest,
        reinterpret_cast<const void*>(static_cast<uintptr_t>(address)),
        byteCount);
}

template <class T>
inline T ReadPodUnaligned(const std::byte* p, size_t off) noexcept
{
    T v{};
    std::memcpy(&v, p + off, sizeof(v));
    return v;
}

inline UINT32 ReadU32(const std::byte* p, size_t off) noexcept { return ReadPodUnaligned<UINT32>(p, off); }
inline UINT16 ReadU16(const std::byte* p, size_t off) noexcept { return ReadPodUnaligned<UINT16>(p, off); }
inline UINT64 ReadU64(const std::byte* p, size_t off) noexcept { return ReadPodUnaligned<UINT64>(p, off); }
inline float ReadF32(const std::byte* p, size_t off) noexcept { return ReadPodUnaligned<float>(p, off); }

inline UINT64 AlignUp256(UINT64 bytes) noexcept
{
    if (bytes == 0ull) {
        return 256ull;
    }
    if (bytes > UINT64_MAX - 255ull) {
        return bytes;
    }
    return (bytes + 255ull) & ~255ull;
}

inline UINT SanitizeComponentMapping(UINT mapping) noexcept
{
    return SanitizeShader4ComponentMapping(mapping);
}

inline float SanitizeMinLod(float value) noexcept
{
    return (std::isfinite(value) && value >= 0.0f && value <= 16.0f) ? value : 0.0f;
}

inline DXGI_FORMAT TranslateScarlettSrvFormat(DXGI_FORMAT format) noexcept
{
    return MapDepthFormatToSrvFormat(
        TranslateScarlettFormatToDesktop(format, ScarlettFormatUse::ShaderResource));
}

inline bool IsPlanarDepthStencilSrvFormat(DXGI_FORMAT fmt) noexcept
{
    return IsDepthStencilSrvViewFormat(fmt);
}

inline DXGI_FORMAT ResolvePlaceholderCreateFormat(D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT& viewFmt) noexcept
{
    if (viewFmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || viewFmt == DXGI_FORMAT_X24_TYPELESS_G8_UINT) {
        if (dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return DXGI_FORMAT_R24G8_TYPELESS;
        }
        viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        return viewFmt;
    }
    if (viewFmt == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || viewFmt == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) {
        if (dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return DXGI_FORMAT_R32G8X24_TYPELESS;
        }
        viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        return viewFmt;
    }
    return viewFmt;
}

inline DXGI_FORMAT DefaultTypedSrvForTypeless(DXGI_FORMAT fmt) noexcept
{
    const DXGI_FORMAT typed = DefaultTypedFormatForTypeless(fmt);
    return (typed != DXGI_FORMAT_UNKNOWN) ? typed : fmt;
}

inline bool IsTypelessFormat(DXGI_FORMAT fmt) noexcept
{
    return IsTypelessResourceFormat(fmt);
}

inline bool IsCompatibleWithTypeless(DXGI_FORMAT typeless, DXGI_FORMAT viewFmt) noexcept
{
    return IsTypelessResourceFormat(typeless) &&
           !IsTypelessResourceFormat(viewFmt) &&
           !IsDepthStencilDxgiFormat(viewFmt) &&
           GetDxgiTypelessFamily(viewFmt) == typeless;
}

inline DXGI_FORMAT ReconcileTextureSrvFormat(DXGI_FORMAT nativeFmt, DXGI_FORMAT desiredSrvFmt) noexcept
{
    const bool wantStencil =
        desiredSrvFmt == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
        desiredSrvFmt == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT ||
        static_cast<UINT>(desiredSrvFmt) == 120u; // kScarlettDxgiFormatX16_TYPELESS_G8_UINT
    if (nativeFmt == DXGI_FORMAT_D24_UNORM_S8_UINT || nativeFmt == DXGI_FORMAT_R24G8_TYPELESS) {
        return wantStencil ? DXGI_FORMAT_X24_TYPELESS_G8_UINT : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    }
    if (nativeFmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || nativeFmt == DXGI_FORMAT_R32G8X24_TYPELESS) {
        return wantStencil ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    }
    if (nativeFmt == DXGI_FORMAT_D32_FLOAT) {
        return DXGI_FORMAT_R32_FLOAT;
    }
    if (nativeFmt == DXGI_FORMAT_D16_UNORM) {
        return DXGI_FORMAT_R16_UNORM;
    }
    if (IsTypelessFormat(nativeFmt)) {
        if (IsCompatibleWithTypeless(nativeFmt, desiredSrvFmt)) {
            return desiredSrvFmt;
        }
        return DefaultTypedSrvForTypeless(nativeFmt);
    }
    // Desktop D3D12 requires a non-typeless texture's SRV format to match
    // the resource's exact typed format (except depth formats mapped to R*).
    return nativeFmt;
}

inline bool IsStandInFormatAlias(DXGI_FORMAT nativeFmt, DXGI_FORMAT desiredSrvFmt) noexcept
{
    if ((desiredSrvFmt == DXGI_FORMAT_B4G4R4A4_UNORM ||
         desiredSrvFmt == DXGI_FORMAT_B5G5R5A1_UNORM) &&
        (nativeFmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
         nativeFmt == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
         nativeFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) {
        return true;
    }
    if (desiredSrvFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
        (nativeFmt == DXGI_FORMAT_R11G11B10_FLOAT ||
         nativeFmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
         nativeFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS)) {
        return true;
    }
    return false;
}

// Returns true when a raw bit-copy between two differently-formatted native textures
// would corrupt texels because either side is a host stand-in format (e.g. R11G11B10_FLOAT
// or RGBA16F backing R9G9B9E5_SHAREDEXP, or RGBA8 backing B4G4R4A4/B5G5R5A1), or because
// the pair mixes incompatible packed HDR encodings (R11G11B10_FLOAT <-> R9G9B9E5_SHAREDEXP).
inline bool IsIncompatibleStandInBitCopy(
    DXGI_FORMAT dstNativeFmt,
    DXGI_FORMAT dstScarlettFmt,
    DXGI_FORMAT srcNativeFmt,
    DXGI_FORMAT srcScarlettFmt) noexcept
{
    if (dstNativeFmt == DXGI_FORMAT_UNKNOWN || srcNativeFmt == DXGI_FORMAT_UNKNOWN ||
        dstNativeFmt == srcNativeFmt) {
        return false;
    }
    if (IsStandInFormatAlias(dstNativeFmt, srcNativeFmt) ||
        IsStandInFormatAlias(srcNativeFmt, dstNativeFmt)) {
        return true;
    }
    if (dstScarlettFmt != DXGI_FORMAT_UNKNOWN &&
        IsStandInFormatAlias(dstNativeFmt, dstScarlettFmt)) {
        return true;
    }
    if (srcScarlettFmt != DXGI_FORMAT_UNKNOWN &&
        IsStandInFormatAlias(srcNativeFmt, srcScarlettFmt)) {
        return true;
    }
    return false;
}

inline bool IsDepthOrStencilResourceFormat(DXGI_FORMAT fmt) noexcept
{
    return IsDepthStencilDxgiFormat(fmt) ||
           fmt == DXGI_FORMAT_R24G8_TYPELESS ||
           fmt == DXGI_FORMAT_R32G8X24_TYPELESS;
}

inline UINT TextureFormatBytesPerPixel(DXGI_FORMAT fmt) noexcept
{
    if (IsDepthOrStencilResourceFormat(fmt) || IsDepthStencilSrvViewFormat(fmt)) {
        return 0u;
    }
    return GetUncompressedDxgiFormatBytes(fmt);
}

inline UINT TextureFormatBlockBytes(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        return 8u;
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return 16u;
    default:
        return TextureFormatBytesPerPixel(fmt);
    }
}

// Maps GPU-target and GPU-copied texture formats to their canonical DXGI typeless
// family (or self-family for packed HDR formats R11G11B10_FLOAT / R9G9B9E5_SHAREDEXP).
// Supports both uncompressed and block-compressed (BC1-BC7) same-block-size aliases.
inline DXGI_FORMAT CrossFormatAliasFamily(DXGI_FORMAT fmt) noexcept
{
    if (fmt == DXGI_FORMAT_R11G11B10_FLOAT || fmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
        return fmt;
    }
    if (IsDepthOrStencilResourceFormat(fmt) || IsDepthStencilSrvViewFormat(fmt)) {
        return DXGI_FORMAT_UNKNOWN;
    }
    return GetDxgiTypelessFamily(fmt);
}

inline bool IsSrgbLinearFormatPair(DXGI_FORMAT a, DXGI_FORMAT b) noexcept
{
    auto pairMatch = [a, b](DXGI_FORMAT x, DXGI_FORMAT y) noexcept {
        return (a == x && b == y) || (a == y && b == x);
    };
    return pairMatch(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ||
           pairMatch(DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) ||
           pairMatch(DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) ||
           pairMatch(DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB) ||
           pairMatch(DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM_SRGB) ||
           pairMatch(DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM_SRGB) ||
           pairMatch(DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM_SRGB);
}

// Returns true when a live native GPU-written texture and a requested SRV format
// have identical texel or 4x4 BC block storage size but cannot be viewed directly
// on desktop D3D12 (e.g. R32_UINT -> R9G9B9E5_SHAREDEXP, BC3 -> BC7, BC1 -> BC4,
// or non-typeless UNORM <-> UNORM_SRGB fallback), requiring a GPU bit-copy
// to a typed alias twin texture.
inline bool NeedsCrossFormatGpuAliasTwin(
    DXGI_FORMAT nativeFmt,
    DXGI_FORMAT desiredSrvFmt,
    DXGI_FORMAT scarlettFmt = DXGI_FORMAT_UNKNOWN,
    UINT sampleCount = 1u,
    bool isGpuWrittenTarget = false) noexcept
{
    if (!isGpuWrittenTarget ||
        sampleCount > 1u ||
        nativeFmt == DXGI_FORMAT_UNKNOWN ||
        desiredSrvFmt == DXGI_FORMAT_UNKNOWN ||
        nativeFmt == desiredSrvFmt) {
        return false;
    }
    if (IsTypelessFormat(desiredSrvFmt) ||
        IsDepthOrStencilResourceFormat(nativeFmt) ||
        IsPlanarDepthStencilSrvFormat(desiredSrvFmt) ||
        IsDepthOrStencilResourceFormat(desiredSrvFmt)) {
        return false;
    }
    if (IsTypelessFormat(nativeFmt) && IsCompatibleWithTypeless(nativeFmt, desiredSrvFmt)) {
        return false;
    }
    // Never bit-copy a host stand-in target (e.g., R9G9B9E5 promoted to R11G11B10/RGBA16F,
    // or B5G5R5A1/B4G4R4A4 promoted to RGBA8): its texels are not laid out in the title format.
    if (scarlettFmt != DXGI_FORMAT_UNKNOWN && IsStandInFormatAlias(nativeFmt, scarlettFmt)) {
        return false;
    }
    // Never bit-copy between R11G11B10_FLOAT and R9G9B9E5_SHAREDEXP or between
    // RGBA8 and 16-bit BGRA stand-in formats in either direction.
    if (IsStandInFormatAlias(nativeFmt, desiredSrvFmt) ||
        IsStandInFormatAlias(desiredSrvFmt, nativeFmt)) {
        return false;
    }
    const bool srcBc = IsBlockCompressedDxgiFormat(nativeFmt);
    const bool dstBc = IsBlockCompressedDxgiFormat(desiredSrvFmt);
    if (srcBc != dstBc) {
        return false;
    }
    const DXGI_FORMAT srcFamily = CrossFormatAliasFamily(nativeFmt);
    const DXGI_FORMAT dstFamily = CrossFormatAliasFamily(desiredSrvFmt);
    if (srcFamily == DXGI_FORMAT_UNKNOWN || dstFamily == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    if (srcFamily == dstFamily) {
        // Same family on a non-typeless resource: only twin when preserving an sRGB
        // view cast that desktop D3D12 would otherwise drop on a typed resource.
        if (IsTypelessFormat(nativeFmt) || !IsSrgbLinearFormatPair(nativeFmt, desiredSrvFmt)) {
            return false;
        }
        return ReconcileTextureSrvFormat(nativeFmt, desiredSrvFmt) != desiredSrvFmt;
    }
    const bool srcBgra = (srcFamily == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                          srcFamily == DXGI_FORMAT_B8G8R8X8_TYPELESS);
    const bool dstBgra = (dstFamily == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                          dstFamily == DXGI_FORMAT_B8G8R8X8_TYPELESS);
    const bool srcRgba = (srcFamily == DXGI_FORMAT_R8G8B8A8_TYPELESS);
    const bool dstRgba = (dstFamily == DXGI_FORMAT_R8G8B8A8_TYPELESS);
    if ((srcBgra && dstRgba) || (srcRgba && dstBgra) || (srcBgra && dstBgra)) {
        return false;
    }
    const UINT srcBlockBytes = TextureFormatBlockBytes(nativeFmt);
    const UINT dstBlockBytes = TextureFormatBlockBytes(desiredSrvFmt);
    if (srcBlockBytes == 0u || srcBlockBytes != dstBlockBytes) {
        return false;
    }
    return ReconcileTextureSrvFormat(nativeFmt, desiredSrvFmt) != desiredSrvFmt;
}

inline bool IsBlockCompressedFormat(DXGI_FORMAT fmt) noexcept
{
    return IsBlockCompressedDxgiFormat(fmt);
}

inline UINT TypedBufferElementBytes(DXGI_FORMAT fmt) noexcept
{
    if (IsTypelessDxgiFormat(fmt) || fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) {
        return 0u;
    }
    return TextureFormatBytesPerPixel(fmt);
}

enum class IntegerFormatKind : uint8_t { None, Uint, Sint };

inline constexpr IntegerFormatKind ClassifyIntegerUmaSrvFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R8_UINT:
        return IntegerFormatKind::Uint;
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_SINT:
        return IntegerFormatKind::Sint;
    default:
        return IntegerFormatKind::None;
    }
}

inline bool IsIntegerUmaSrvFormat(DXGI_FORMAT fmt) noexcept
{
    return ClassifyIntegerUmaSrvFormat(fmt) != IntegerFormatKind::None;
}

// Encoded buffer stride core: integer kind bits in 31:30 (00 float/raw,
// 10 UINT, 11 SINT) over a masked element byte count. Callers select the
// byte count (structured stride or typed element size); raw views bypass
// this core and carry plain byte stride 1 with no kind bits.
inline constexpr UINT EncodeBufferStride(IntegerFormatKind kind, UINT elementBytes) noexcept
{
    const UINT kindBits = kind == IntegerFormatKind::Uint ? (1u << 31u)
                        : kind == IntegerFormatKind::Sint ? ((1u << 31u) | (1u << 30u))
                        : 0u;
    return (elementBytes & stride_layout::structuredStrideMask) | kindBits;
}

inline bool IsImmediateUmaDeferralBypassFormat(DXGI_FORMAT createFmt, DXGI_FORMAT scarlettFmt) noexcept
{
    // Phase 6 parity: only tiny UI glyph atlases (A8_UNORM) bypass lazyWorldTextures_
    // deferral at descriptor-write time. All other world/data textures defer cleanly
    // with 0 VRAM / 0 detile work until their first real draw/dispatch access.
    return createFmt == DXGI_FORMAT_A8_UNORM || scarlettFmt == DXGI_FORMAT_A8_UNORM;
}

inline bool IsPinnedUmaTextureDimension(D3D12_RESOURCE_DIMENSION dim) noexcept
{
    // 1D textures (LUTs, tint palettes) are tiny and shaders depend on their exact
    // Width via GetDimensions(); substituting a Width==1 neutral placeholder breaks
    // palette indexing and produces OOB (0,0,0,0) samples.
    return dim == D3D12_RESOURCE_DIMENSION_TEXTURE1D;
}

inline bool IsImmediateUmaDeferralBypassTexture(
    D3D12_RESOURCE_DIMENSION expectedDim, DXGI_FORMAT createFmt, DXGI_FORMAT scarlettFmt) noexcept
{
    return IsPinnedUmaTextureDimension(expectedDim) ||
           IsImmediateUmaDeferralBypassFormat(createFmt, scarlettFmt);
}

inline bool IsPinnedUmaTextureFormat(DXGI_FORMAT createFmt, DXGI_FORMAT scarlettFmt) noexcept
{
    // Unconditionally eviction-pinned formats: glyph atlases and integer tables/masks
    // that can never be safely substituted with neutral gray or mip-demoted.
    return IsImmediateUmaDeferralBypassFormat(createFmt, scarlettFmt) ||
           IsIntegerUmaSrvFormat(createFmt) || IsIntegerUmaSrvFormat(scarlettFmt);
}

inline bool IsDataOrMaskUmaFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    // Terrain heightmaps, cutout/control masks, LUTs, and single/two-channel or
    // float data formats: eviction-pinned only when small (<= 256 KiB total),
    // while multi-MB world maps stream via 64 KiB Reserved tiles (zero gray).
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return true;
    default:
        return false;
    }
}

inline bool IsSmallCriticalUmaTexture(
    UINT64 width, UINT height, UINT16 depthOrArray,
    UINT elemBytes, UINT texels, bool isBc) noexcept
{
    if (elemBytes == 0u || texels == 0u) {
        return false;
    }
    const UINT64 ew = (width + texels - 1u) / texels;
    const UINT64 eh = (static_cast<UINT64>(height) + texels - 1u) / texels;
    const UINT64 slices = (std::max)(UINT64{1ull}, static_cast<UINT64>(depthOrArray));
    if (ew > UINT64_MAX / (std::max)(UINT64{1ull}, eh)) {
        return false;
    }
    const UINT64 elems = ew * eh;
    if (elems > UINT64_MAX / slices) {
        return false;
    }
    const UINT64 totalElems = elems * slices;
    if (totalElems > UINT64_MAX / elemBytes) {
        return false;
    }
    const UINT64 mip0Bytes = totalElems * elemBytes;
    return mip0Bytes <= (isBc ? (64ull * 1024ull) : (256ull * 1024ull));
}

inline bool IsHdrOrIblUmaFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return true;
    default:
        return false;
    }
}

inline constexpr UINT64 kMaxPinnedDataOrSmallUmaBytes = 256ull * 1024ull;
inline constexpr UINT64 kMaxPinnedIblOrVolumeUmaBytes = 4ull * 1024ull * 1024ull;

inline bool IsPinnedIblOrVolumeUmaTexture(
    D3D12_RESOURCE_DIMENSION expectedDim, UINT16 depthOrArray,
    DXGI_FORMAT createFmt, DXGI_FORMAT scarlettFmt, UINT64 totalBytes) noexcept
{
    if (totalBytes == 0ull || totalBytes > kMaxPinnedIblOrVolumeUmaBytes) {
        return false;
    }
    if (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        return true;
    }
    if (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        depthOrArray >= 6u && (depthOrArray % 6u) == 0u) {
        return true;
    }
    return IsHdrOrIblUmaFormat(createFmt) || IsHdrOrIblUmaFormat(scarlettFmt);
}

inline bool ShouldPinUmaTextureFromEviction(
    DXGI_FORMAT createFmt, DXGI_FORMAT scarlettFmt, UINT64 totalLayoutBytes,
    UINT64 width, UINT height, UINT16 depthOrArray,
    UINT elemBytes, UINT texels, bool isBc,
    D3D12_RESOURCE_DIMENSION expectedDim = D3D12_RESOURCE_DIMENSION_UNKNOWN) noexcept
{
    if (IsPinnedUmaTextureDimension(expectedDim) ||
        IsPinnedUmaTextureFormat(createFmt, scarlettFmt)) {
        return true;
    }
    if (IsPinnedIblOrVolumeUmaTexture(expectedDim, depthOrArray, createFmt, scarlettFmt, totalLayoutBytes)) {
        return true;
    }
    if (totalLayoutBytes == 0ull || totalLayoutBytes > kMaxPinnedDataOrSmallUmaBytes) {
        return false;
    }
    return IsDataOrMaskUmaFormat(createFmt) || IsDataOrMaskUmaFormat(scarlettFmt) ||
           IsSmallCriticalUmaTexture(width, height, depthOrArray, elemBytes, texels, isBc);
}

inline D3D12_RESOURCE_DIMENSION ExpectedResourceDim(D3D12_SRV_DIMENSION viewDim) noexcept
{
    switch (viewDim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        return D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        return D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        return D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    default:
        return D3D12_RESOURCE_DIMENSION_UNKNOWN;
    }
}

inline UINT StencilPlaneSlice(DXGI_FORMAT fmt) noexcept
{
    return IsStencilSrvViewFormat(fmt) ? 1u : 0u;
}

void BuildTextureSrvDesc(const D3D12_RESOURCE_DESC& nativeDesc, DXGI_FORMAT fmt,
                         D3D12_SRV_DIMENSION reqDim, UINT mapping,
                         UINT reqMostDetailedMip, UINT reqMipLevels,
                         UINT reqField18, UINT reqField1C,
                         const std::byte* rawViewBuf,
                         D3D12_SHADER_RESOURCE_VIEW_DESC& outDesc,
                         DXGI_FORMAT originalDesiredFmt = DXGI_FORMAT_UNKNOWN) noexcept;

// A same-VA packed alias can only reuse the writer's native subresource if it
// denotes the same guest bytes. This helper reports proven mismatches only.
bool PackedHdrAliasHasDifferentGuestSubresource(
    const D3D12_RESOURCE_DESC& writer, const D3D12_RESOURCE_DESC& reader,
    const D3D12_SHADER_RESOURCE_VIEW_DESC& view) noexcept;

struct CrossFormatAliasTwinPairSample {
    UINT32 srcFmt = 0u;
    UINT32 dstFmt = 0u;
    UINT32 width = 0u;
    UINT32 height = 0u;
    UINT32 count = 0u;
};

struct CrossFormatAliasTwinStats {
    UINT64 created = 0ull;
    UINT64 copied = 0ull;
    UINT64 skippedClean = 0ull;
    UINT64 skippedUnsupported = 0ull;
    UINT32 pairSampleCount = 0u;
    std::array<CrossFormatAliasTwinPairSample, 16u> pairSamples{};
};

// Thread-safe registry of GPU cross-format alias twins (e.g., R32_UINT / R32_TYPELESS
// UAV textures sampled via R9G9B9E5_SHAREDEXP SRV at the exact same Xbox GPU address).
// Typed packed HDR uses one whole-resource reinterpret copy. Other supported
// pairs use matching buffer footprints across all mips, slices and volume depth.
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional 64-byte cache-line alignment for per-list sync shards.
class CrossFormatAliasTwinRegistry final {
public:
    static constexpr UINT kMaxSubresources = 256u;
    static constexpr UINT64 kMaxStagingBytes = 64ull * 1024ull * 1024ull;
    static constexpr size_t kListShardCount = 64u;

    using StateLookupFn = D3D12_RESOURCE_STATES (*)(void* ctx, ID3D12Resource* res,
        std::span<const D3D12_RESOURCE_STATES>& subresources) noexcept;
    using RetainExtraFn = void (*)(void* ctx, IUnknown* obj) noexcept;

    static CrossFormatAliasTwinRegistry& Instance() noexcept;

    bool HasActiveTwins() const noexcept
    {
        return twinBloomMask_.load(std::memory_order_acquire) != 0ull;
    }

    bool MayBeTrackedTwin(const ID3D12Resource* res) const noexcept
    {
        if (!res) {
            return false;
        }
        const uint64_t bits = PointerBloomBits(res);
        return (twinBloomMask_.load(std::memory_order_acquire) & bits) == bits;
    }

    bool MayBeTrackedSource(const ID3D12Resource* res) const noexcept
    {
        if (!res) {
            return false;
        }
        const uint64_t bits = PointerBloomBits(res);
        return (sourceBloomMask_.load(std::memory_order_acquire) & bits) == bits;
    }

    bool IsTrackedTwin(const ID3D12Resource* res) const noexcept;
    bool IsTrackedSource(const ID3D12Resource* res) const noexcept;
    CrossFormatAliasTwinStats GetStats() const noexcept;

    // Keep the source owner alive across publication. The owner must call
    // OnSourceDestroyed after it becomes unavailable to new resolutions.
    bool GetOrCreateTwin(
        ID3D12Device* device,
        ID3D12Resource* srcNative,
        const D3D12_RESOURCE_DESC& srcDesc,
        DXGI_FORMAT desiredFmt,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outTwin,
        D3D12_RESOURCE_DESC& outTwinDesc) noexcept;

    // From the source wrapper's destruction hook, before releasing its native
    // resource. Drops cache ownership.
    void OnSourceDestroyed(ID3D12Resource* srcNative) noexcept;

    void MarkSourceWritten(ID3D12Resource* srcNative) noexcept;

    // Marks all active tracked alias sources as potentially written. Used when a
    // compute dispatch writes via untracked/bindless/indirect UAVs (global UAV
    // barrier) so subsequent same-list reads of R9G9B9E5 twins do not clean-skip.
    void MarkAllActiveSourcesWritten() noexcept;

    // Also call when abandoning a recording on reset or release.
    void OnCommandListClosing(ID3D12GraphicsCommandList* desktopList, UINT64 recGen) noexcept;

    // Syncs ONLY the exact twin resources referenced as SRVs by the upcoming draw/dispatch,
    // deduplicated per open recording while the source write epoch is unchanged.
    // Cross-list skipping is unsafe because Close order can differ from GPU
    // execution order. Serialize recording and closing of each native list.
    // A null lookup requires a known COMMON source. Otherwise supply its uniform
    // state, or borrow all mip/slice states until SyncBoundTwins returns; the
    // scalar is ignored for a nonempty span. Exclude active graphics attachments.
    // Raw bindings only sync cache-owned twins.
    // If no transfer vector is supplied, the caller must retain the copy
    // operands through GPU completion.
    UINT SyncBoundTwins(
        ID3D12Device* expectedDevice,
        ID3D12GraphicsCommandList* desktopList,
        UINT64 recGen,
        ID3D12Resource* const* boundTwinResources,
        UINT boundTwinCount,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* outTransferResources,
        ID3D12Resource* const* excludedResources = nullptr,
        UINT excludedCount = 0u,
        StateLookupFn stateLookupFn = nullptr,
        void* stateLookupCtx = nullptr,
        RetainExtraFn retainExtraFn = nullptr,
        void* retainExtraCtx = nullptr,
        // When the recording is predicated, recorded copies may not execute;
        // they still record (a true predicate needs current twin contents)
        // but must not be journaled as synced.
        bool predicated = false) noexcept;

private:
    static uint64_t MixPointerHash(const void* ptr) noexcept
    {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr)) >> 4u;
        x ^= x >> 33u;
        x *= 0xFF51AFD7ED558CCDull;
        x ^= x >> 33u;
        return x;
    }

    static uint64_t PointerBloomBits(const ID3D12Resource* ptr) noexcept
    {
        const uint64_t x = MixPointerHash(ptr);
        const uint32_t b0 = static_cast<uint32_t>(x & 63u);
        const uint32_t b1 = static_cast<uint32_t>((x >> 11u) & 63u);
        return (1ull << b0) | (1ull << b1);
    }

    struct TwinEntry {
        ID3D12Device* device = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> sourceNative;
        D3D12_RESOURCE_DESC srcDesc{};
        D3D12_RESOURCE_DESC twinDesc{};
        UINT64 totalStagingBytes = 0ull;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> sourceFootprints;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> twinFootprints;
        pc_compat::SrwLock stagingInitLock{};
        Microsoft::WRL::ComPtr<ID3D12Resource> stagingBufferDirect;
        Microsoft::WRL::ComPtr<ID3D12Resource> stagingBufferCompute;
        std::atomic<bool> stagingReadyDirect{false};
        std::atomic<bool> stagingReadyCompute{false};
        // Immutable after registration. Replacing the current primary later
        // cannot redirect this allocation's charges or retirement to another budget.
        std::shared_ptr<physical_budget::PhysicalMemoryAccount> chargeOwner;
        UINT64 accountedTwinL1Bytes = 0ull;
        std::atomic<UINT64> accountedStagingDirectL1Bytes{0ull};
        std::atomic<UINT64> accountedStagingComputeL1Bytes{0ull};
        UINT64 identity = 0ull;
        bool cacheOwned = false; // Guarded by lock_.
        bool useDirectTextureCopy = false;
    };

    class TwinLifetimeTag;

    struct CachedTwin {
        TwinEntry* entry = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    };

    struct SourceTwins {
        std::vector<CachedTwin> cached;
        std::vector<TwinEntry*> live;
    };

    struct SyncedTwinRecord {
        UINT64 identity = 0ull;
        UINT64 syncedEpoch = 0ull;
    };

    struct OpenListSyncState {
        UINT64 recGen = 0ull;
        std::unordered_map<const ID3D12Resource*, SyncedTwinRecord> synced;
    };

    struct alignas(64) ListSyncShard {
        mutable pc_compat::SrwLock lock{};
        std::unordered_map<const ID3D12GraphicsCommandList*, OpenListSyncState> lists;
    };

    const CachedTwin* FindCachedTwinLocked(
        ID3D12Device* device, ID3D12Resource* source, DXGI_FORMAT format) const noexcept;
    void OnTwinDestroyed(const ID3D12Resource* twin, const TwinEntry& entry) noexcept;
    UINT SyncTwins(
        ID3D12Device* expectedDevice,
        ID3D12GraphicsCommandList* desktopList,
        UINT64 recGen,
        std::span<ID3D12Resource* const> rawTwins,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* outTransferResources,
        ID3D12Resource* const* excludedResources,
        UINT excludedCount,
        StateLookupFn stateLookupFn,
        void* stateLookupCtx,
        RetainExtraFn retainExtraFn,
        void* retainExtraCtx,
        bool predicated) noexcept;

    mutable pc_compat::SrwLock lock_{};
    std::unordered_map<const ID3D12Resource*, SourceTwins> sourceToTwins_;
    // The native twin owns its entry through private data. The cache owns the
    // twin only until OnSourceDestroyed. The reverse index never owns either.
    std::unordered_map<const ID3D12Resource*, TwinEntry*> twinToEntry_;
    std::array<ListSyncShard, kListShardCount> listShards_{};
    std::atomic<UINT64> creationEpoch_{0ull};
    std::atomic<uint64_t> twinBloomMask_{0ull};
    std::atomic<uint64_t> sourceBloomMask_{0ull};
    std::atomic<UINT64> aliasTwinCreated_{0ull};
    std::atomic<UINT64> aliasTwinCopied_{0ull};
    std::atomic<UINT64> aliasTwinSkippedClean_{0ull};
    std::atomic<UINT64> aliasTwinSkippedUnsupported_{0ull};
    UINT32 pairSampleCount_ = 0u;
    std::array<CrossFormatAliasTwinPairSample, 16u> pairSamples_{};
};
#pragma warning(pop)

} // namespace pc_compat::srv_backing
