#include "../common/rdna2/transfer.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <random>
#include <string>
#include <thread>
#include <vector>

#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #value); std::exit(1); } } while (false)

struct FormatCase {
    DXGI_FORMAT format;
    UINT bytes, texels, index4kS, index4kD, index64kS, index64kD;
};
constexpr FormatCase formats[] = {
    {DXGI_FORMAT_BC1_UNORM, 8, 4, 20, 24, 20, 24},
    {DXGI_FORMAT_BC2_UNORM, 16, 4, 34, 40, 34, 40},
    {DXGI_FORMAT_BC2_UNORM_SRGB, 16, 4, 34, 40, 34, 40},
    {DXGI_FORMAT_BC3_UNORM, 16, 4, 34, 40, 34, 40},
    {DXGI_FORMAT_BC4_UNORM, 8, 4, 20, 24, 20, 24},
    {DXGI_FORMAT_BC5_UNORM, 16, 4, 34, 40, 34, 40},
    {DXGI_FORMAT_BC6H_UF16, 16, 4, 34, 40, 34, 40},
    {DXGI_FORMAT_BC6H_SF16, 16, 4, 34, 40, 34, 40},
    {DXGI_FORMAT_BC7_UNORM, 16, 4, 34, 40, 34, 40},
    {DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1, 40, 24, 40, 24},
    {DXGI_FORMAT_B8G8R8A8_UNORM, 4, 1, 40, 24, 40, 24},
    {DXGI_FORMAT_R8_UNORM, 1, 1, 36, 12, 36, 12},
    {DXGI_FORMAT_R16_FLOAT, 2, 1, 20, 20, 20, 20},
    {DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 1, 20, 24, 20, 24}
};

void verifyPatternBijectionsAnd3DEquations() {
    auto check2D = [](const rdna2::Pattern& pat, UINT tileBytes, UINT bpe) {
        CHECK(rdna2::verifyPattern2DBijection(pat, tileBytes, bpe));
        const UINT w = pat.width(), h = pat.height();
        const UINT elems = w * h;
        std::vector<bool> seen(elems, false);
        for (UINT y = 0u; y < h; ++y) {
            for (UINT x = 0u; x < w; ++x) {
                const UINT idx = pat.encode(x, y);
                CHECK(idx < elems && !seen[idx]);
                seen[idx] = true;
                UINT dx = 9999u, dy = 9999u;
                pat.decode(idx, dx, dy);
                CHECK(dx == x && dy == y);
            }
        }
    };
    auto check3D = [](const rdna2::Pattern3D& pat, UINT tileBytes, UINT bpe) {
        CHECK(rdna2::verifyPattern3DBijection(pat, tileBytes, bpe));
        const UINT w = pat.width(), h = pat.height(), d = pat.depth();
        const UINT elems = pat.elements();
        CHECK(elems == w * h * d && elems * bpe == tileBytes);
        std::vector<bool> seen(elems, false);
        for (UINT z = 0u; z < d; ++z) {
            for (UINT y = 0u; y < h; ++y) {
                for (UINT x = 0u; x < w; ++x) {
                    const UINT idx = pat.encode(x, y, z);
                    CHECK(idx < elems && !seen[idx]);
                    seen[idx] = true;
                    UINT dx = 9999u, dy = 9999u, dz = 9999u;
                    pat.decode(idx, dx, dy, dz);
                    CHECK(dx == x && dy == y && dz == z);
                }
            }
        }
    };

    for (UINT idx = 0u; idx < 5u; ++idx) {
        const UINT bpe = 1u << idx;
        check2D(rdna2::tile256B_S[idx], 256u, bpe);
        check2D(rdna2::tile256B_D[idx], 256u, bpe);
        check2D(rdna2::tile4KiB_S[idx], 4096u, bpe);
        check2D(rdna2::tile4KiB_D[idx], 4096u, bpe);
        check2D(rdna2::tile64KiB_S[idx], 65536u, bpe);
        check2D(rdna2::tile64KiB_D[idx], 65536u, bpe);
        check3D(rdna2::tile256B_3D[idx], 256u, bpe);
        check3D(rdna2::tile4KiB_3D[idx], 4096u, bpe);
        check3D(rdna2::tile64KiB_3D[idx], 65536u, bpe);
    }

    // Direct bit-exact cross-check of tile4KiB_3D[0..4] against RDNA2 3D SW_4KB_S bit equations.
    for (UINT idx = 0u; idx < 5u; ++idx) {
        const UINT bpe = 1u << idx;
        const auto& pat = rdna2::tile4KiB_3D[idx];
        const UINT tileElems = 4096u / bpe;
        for (UINT i = 0u; i < tileElems; ++i) {
            UINT ex = 0u, ey = 0u, ez = 0u;
            if (bpe == 16u) {
                ez = ((i >> 0) & 1u) | (((i >> 3) & 1u) << 1) | (((i >> 6) & 1u) << 2);
                ey = ((i >> 1) & 1u) | (((i >> 4) & 1u) << 1) | (((i >> 7) & 1u) << 2);
                ex = ((i >> 2) & 1u) | (((i >> 5) & 1u) << 1);
            } else if (bpe == 8u) {
                ex = ((i >> 0) & 1u) | (((i >> 3) & 1u) << 1) | (((i >> 6) & 1u) << 2);
                ez = ((i >> 1) & 1u) | (((i >> 4) & 1u) << 1) | (((i >> 7) & 1u) << 2);
                ey = ((i >> 2) & 1u) | (((i >> 5) & 1u) << 1) | (((i >> 8) & 1u) << 2);
            } else if (bpe == 4u) {
                ex = ((i >> 0) & 1u) | (((i >> 4) & 1u) << 1) | (((i >> 7) & 1u) << 2);
                ey = ((i >> 1) & 1u) | (((i >> 3) & 1u) << 1) | (((i >> 6) & 1u) << 2) | (((i >> 9) & 1u) << 3);
                ez = ((i >> 2) & 1u) | (((i >> 5) & 1u) << 1) | (((i >> 8) & 1u) << 2);
            } else if (bpe == 2u) {
                ex = ((i >> 0) & 1u) | (((i >> 5) & 1u) << 1) | (((i >> 8) & 1u) << 2);
                ez = ((i >> 1) & 1u) | (((i >> 3) & 1u) << 1) | (((i >> 6) & 1u) << 2) | (((i >> 9) & 1u) << 3);
                ey = ((i >> 2) & 1u) | (((i >> 4) & 1u) << 1) | (((i >> 7) & 1u) << 2) | (((i >> 10) & 1u) << 3);
            } else {
                ex = ((i >> 0) & 1u) | (((i >> 1) & 1u) << 1) | (((i >> 6) & 1u) << 2) | (((i >> 9) & 1u) << 3);
                ez = ((i >> 2) & 1u) | (((i >> 4) & 1u) << 1) | (((i >> 7) & 1u) << 2) | (((i >> 10) & 1u) << 3);
                ey = ((i >> 3) & 1u) | (((i >> 5) & 1u) << 1) | (((i >> 8) & 1u) << 2) | (((i >> 11) & 1u) << 3);
            }
            UINT gx = 9999u, gy = 9999u, gz = 9999u;
            pat.decode(i, gx, gy, gz);
            CHECK(gx == ex && gy == ey && gz == ez);
            CHECK(pat.encode(ex, ey, ez) == i);
        }
    }
}

// Targeted boundary regressions for the unified layout core, swizzle plan
// strictness, GF(2) XOR inverse/GPU packing, and shared CPU transfer engine.
void verifyLayoutCoreAndTransferBoundaries() {
    // 1. Every Gen9 XOR equation must invert across tile corners and non-zero
    //    high tile/array/slab coordinates, and pack cleanly for GPU cbuffer layout.
    for (const auto& eq : rdna2::kGen9XorEquations) {
        const auto mode = static_cast<XG_SWIZZLE_MODE>(eq.mode);
        const UINT bpeShift = static_cast<UINT>(std::countr_zero(eq.bytes));
        UINT xBits = 0u, yBits = 0u, zBits = 0u, tileBytes = 0u;
        if (eq.dimension == XG_RESOURCE_DIMENSION_TEXTURE2D) {
            const auto* fp = rdna2::geometryFastPattern2D(mode, eq.bytes);
            CHECK(fp != nullptr);
            xBits = fp->xShift; yBits = fp->yShift; zBits = 0u; tileBytes = fp->tileBytes;
        } else {
            const auto* fp = rdna2::geometryFastPattern3D(mode, eq.bytes);
            CHECK(fp != nullptr);
            xBits = fp->xShift; yBits = fp->yShift; zBits = fp->zShift; tileBytes = fp->tileBytes;
        }
        rdna2::XorInverse inv{};
        CHECK(rdna2::buildXorInverse(eq, bpeShift, xBits, yBits, zBits, inv));
        const UINT tw = 1u << xBits, th = 1u << yBits, td = 1u << zBits;
        const UINT hiX = tw * 3u, hiY = th * 5u, hiZ = td * 3u;
        const UINT hiContrib = eq.encode(hiX, hiY, hiZ);
        for (UINT lz : {0u, td > 1u ? 1u : 0u, td - 1u}) {
            for (UINT ly : {0u, th > 1u ? 1u : 0u, th - 1u}) {
                for (UINT lx : {0u, tw > 1u ? 1u : 0u, tw - 1u}) {
                    const UINT local = eq.encode(hiX + lx, hiY + ly, hiZ + lz);
                    CHECK(local < tileBytes && (local & (eq.bytes - 1u)) == 0u);
                    const UINT packed = inv.decodePacked(local ^ hiContrib, bpeShift);
                    const UINT dx = packed & (tw - 1u);
                    const UINT dy = (packed >> xBits) & (th - 1u);
                    const UINT dz = packed >> (xBits + yBits);
                    CHECK(dx == lx && dy == ly && dz == lz);
                }
            }
        }
        uint32_t gpuMasks[16]{};
        rdna2::packXorMasksForGpu(eq, gpuMasks);
        for (UINT i = 0u; i < 11u; ++i) {
            CHECK(((gpuMasks[0u + (i >> 1u)] >> ((i & 1u) * 16u)) & 0xFFFFu) == eq.x[i]);
            CHECK(((gpuMasks[6u + (i >> 1u)] >> ((i & 1u) * 16u)) & 0xFFFFu) == eq.y[i]);
        }
        for (UINT i = 0u; i < 8u; ++i) {
            CHECK(((gpuMasks[12u + (i >> 1u)] >> ((i & 1u) * 16u)) & 0xFFFFu) == eq.z[i]);
        }
    }
    // Verify z[7] = 0x0100 for 3D 1B/2B 64KB_S_X (depth >= 128).
    {
        const auto* eq1 = rdna2::xorEquation(XG_RESOURCE_DIMENSION_TEXTURE3D, 1u, XG_SWIZZLE_MODE_64KB_S_X);
        const auto* eq2 = rdna2::xorEquation(XG_RESOURCE_DIMENSION_TEXTURE3D, 2u, XG_SWIZZLE_MODE_64KB_S_X);
        CHECK(eq1 && eq2 && eq1->z[7] == 0x0100u && eq2->z[7] == 0x0100u);
        CHECK(eq1->encode(0u, 0u, 128u) == 0x0100u && eq2->encode(0u, 0u, 128u) == 0x0100u);
    }

    // 2. Unified extent validation & diagnostic mappings at boundary limits.
    {
        rdna2::ValidatedTextureExtents ext{};
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_BUFFER, 64, 1, 1, 1, 1, 0, false, ext) == rdna2::LayoutStatus::UnsupportedDimension);
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 1, 1, 1, 0, false, ext) == rdna2::LayoutStatus::InvalidWidth);
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_TEXTURE2D, 16385, 64, 1, 1, 1, 0, false, ext) == rdna2::LayoutStatus::InvalidWidth);
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_TEXTURE1D, 64, 2, 1, 1, 1, 0, false, ext) == rdna2::LayoutStatus::InvalidHeight);
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_TEXTURE2D, 64, 64, 0, 1, 1, 0, false, ext) == rdna2::LayoutStatus::InvalidArrayOrDepth);
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_TEXTURE2D, 64, 64, 2049, 1, 1, 0, false, ext) == rdna2::LayoutStatus::InvalidArrayOrDepth);
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_TEXTURE2D, 64, 64, 1, 1, 0, 0, false, ext) == rdna2::LayoutStatus::InvalidSampleDesc);
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_TEXTURE2D, 64, 64, 1, 1, 0, 0, true, ext) == rdna2::LayoutStatus::Ok);
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_TEXTURE2D, 64, 64, 1, 1, 2, 0, true, ext) == rdna2::LayoutStatus::InvalidSampleDesc);
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_TEXTURE2D, 64, 64, 1, 8, 1, 0, false, ext) == rdna2::LayoutStatus::InvalidMipCount);
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_TEXTURE2D, 16384, 16384, 1, 0, 1, 0, false, ext) == rdna2::LayoutStatus::Ok);
        CHECK(ext.mipLevels == XG_MAX_MIPS && ext.maxMips == XG_MAX_MIPS);
        CHECK(rdna2::validateTextureExtents(XG_RESOURCE_DIMENSION_TEXTURE3D, 1, 1, 2048, 0, 1, 0, false, ext) == rdna2::LayoutStatus::Ok);
        CHECK(ext.volume && ext.slices == 1u && ext.mipLevels == 12u);
        CHECK(rdna2::layoutStatusToXgHresult(rdna2::LayoutStatus::Unsupported1DSwizzle) == E_NOTIMPL);
        CHECK(rdna2::layoutStatusToD3dHresult(rdna2::LayoutStatus::Unsupported1DSwizzle) == DXGI_ERROR_UNSUPPORTED);
        CHECK(rdna2::layoutStatusToD3dHresult(rdna2::LayoutStatus::InvalidMipCount) == E_INVALIDARG);
        CHECK(std::strcmp(rdna2::layoutStatusReason(rdna2::LayoutStatus::InvalidArrayOrDepth, true), "depth") == 0);
        CHECK(std::strcmp(rdna2::swizzleModeName(XG_SWIZZLE_MODE_64KB_R_X), "64KB_R_X") == 0);
    }

    // 3. Explicit texture layout decoding boundaries.
    {
        CHECK(rdna2::decodeExplicitTextureLayout(XG_TEXTURE_LAYOUT_UNKNOWN) == XG_SWIZZLE_MODE_INVALID);
        CHECK(rdna2::decodeExplicitTextureLayout(XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE) == XG_SWIZZLE_MODE_INVALID);
        CHECK(rdna2::decodeExplicitTextureLayout(XG_TEXTURE_LAYOUT_ROW_MAJOR) == XG_SWIZZLE_MODE_LINEAR);
        CHECK(rdna2::decodeExplicitTextureLayout(XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) == XG_SWIZZLE_MODE_64KB_S);
        CHECK(rdna2::decodeExplicitTextureLayout(0x100u | XG_SWIZZLE_MODE_64KB_R_X) == XG_SWIZZLE_MODE_64KB_R_X);
        CHECK(rdna2::decodeExplicitTextureLayout(4u) == XG_SWIZZLE_MODE_INVALID);
        CHECK(rdna2::decodeExplicitTextureLayout(0x120u) == XG_SWIZZLE_MODE_INVALID);
    }

    // 4. Strict swizzle plan resolution: zero approximate fallbacks.
    {
        rdna2::SwizzlePlan plan{};
        // Strict D3D12 mode (allowMetadataOnly=false): 1D shares the verified
        // thin-2D addressable swizzle plans (LINEAR, Standard 2D microtiles,
        // and verified 2D XOR), matching GDKX 261000 gen9/xg_xs.dll 1D==2D(H=1)
        // parity and RDNA2 hardware.
        CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE1D, XG_SWIZZLE_MODE_LINEAR, 4u, false, plan) == rdna2::LayoutStatus::Ok);
        CHECK(plan.addressKind == rdna2::SwizzleAddressKind::Linear && !plan.tiled);
        for (auto mode : {XG_SWIZZLE_MODE_256B_S, XG_SWIZZLE_MODE_256B_D,
                          XG_SWIZZLE_MODE_4KB_S, XG_SWIZZLE_MODE_4KB_D,
                          XG_SWIZZLE_MODE_64KB_S, XG_SWIZZLE_MODE_64KB_D}) {
            rdna2::SwizzlePlan plan2d{};
            CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE1D, mode, 4u, false, plan) == rdna2::LayoutStatus::Ok);
            CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE2D, mode, 4u, false, plan2d) == rdna2::LayoutStatus::Ok);
            CHECK(plan.addressKind == rdna2::SwizzleAddressKind::Standard && plan.tiled);
            CHECK(plan.fast2d == plan2d.fast2d && plan.blockW == plan2d.blockW &&
                  plan.blockH == plan2d.blockH && plan.baseAlignmentBytes == plan2d.baseAlignmentBytes);
        }
        for (auto mode : {XG_SWIZZLE_MODE_64KB_S_T, XG_SWIZZLE_MODE_64KB_D_T,
                          XG_SWIZZLE_MODE_4KB_S_X, XG_SWIZZLE_MODE_4KB_D_X,
                          XG_SWIZZLE_MODE_64KB_Z_X, XG_SWIZZLE_MODE_64KB_S_X,
                          XG_SWIZZLE_MODE_64KB_D_X, XG_SWIZZLE_MODE_64KB_R_X}) {
            rdna2::SwizzlePlan plan2d{};
            CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE1D, mode, 4u, false, plan) == rdna2::LayoutStatus::Ok);
            CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE2D, mode, 4u, false, plan2d) == rdna2::LayoutStatus::Ok);
            CHECK(plan.addressKind == rdna2::SwizzleAddressKind::Xor && plan.tiled && plan.xorEq == plan2d.xorEq);
            CHECK(plan.fast2d == plan2d.fast2d && plan.blockW == plan2d.blockW &&
                  plan.blockH == plan2d.blockH && plan.baseAlignmentBytes == plan2d.baseAlignmentBytes);
        }
        for (UINT m : {3u, 4u, 7u, 8u, 11u, 12u, 13u, 14u, 15u, 16u, 19u, 20u, 23u, 28u, 29u, 30u, 31u}) {
            CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE1D, static_cast<XG_SWIZZLE_MODE>(m), 4u, false, plan) != rdna2::LayoutStatus::Ok);
        }
        // 1D 64KB_Z_X (<16B) and 64KB_R_X are addressable XOR modes; 16B Z_X remains rejected.
        CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE1D, XG_SWIZZLE_MODE_64KB_Z_X, 4u, true, plan) == rdna2::LayoutStatus::Ok);
        CHECK(plan.addressKind == rdna2::SwizzleAddressKind::Xor);
        CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE1D, XG_SWIZZLE_MODE_64KB_Z_X, 16u, true, plan) == rdna2::LayoutStatus::UnsupportedZSwizzleElementSize);
        // Z-order 16B is rejected for 4KB_Z, 64KB_Z, and 64KB_Z_X even in metadata mode.
        for (auto zMode : {XG_SWIZZLE_MODE_4KB_Z, XG_SWIZZLE_MODE_64KB_Z, XG_SWIZZLE_MODE_64KB_Z_X}) {
            CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE2D, zMode, 16u, true, plan) == rdna2::LayoutStatus::UnsupportedZSwizzleElementSize);
        }
        // 2D 4KB_Z / 64KB_Z fail cleanly in strict D3D12 mode; 3D 64KB_D_X 8B/16B fail cleanly in strict mode.
        CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE2D, XG_SWIZZLE_MODE_64KB_Z, 4u, false, plan) == rdna2::LayoutStatus::UnsupportedSwizzle);
        CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE3D, XG_SWIZZLE_MODE_64KB_D_X, 8u, false, plan) == rdna2::LayoutStatus::UnsupportedSwizzle);
        CHECK(rdna2::resolveSwizzlePlan(XG_RESOURCE_DIMENSION_TEXTURE3D, XG_SWIZZLE_MODE_64KB_D_X, 8u, true, plan) == rdna2::LayoutStatus::Ok);
        CHECK(plan.addressKind == rdna2::SwizzleAddressKind::Unavailable);
        // Every accepted strict-mode plan must be genuinely addressable (never Unavailable).
        for (auto dim : {XG_RESOURCE_DIMENSION_TEXTURE1D, XG_RESOURCE_DIMENSION_TEXTURE2D, XG_RESOURCE_DIMENSION_TEXTURE3D}) {
            for (UINT bpe : {1u, 2u, 4u, 8u, 16u}) {
                for (UINT m = 0u; m <= 31u; ++m) {
                    const auto status = rdna2::resolveSwizzlePlan(dim, static_cast<XG_SWIZZLE_MODE>(m), bpe, false, plan);
                    if (status == rdna2::LayoutStatus::Ok) {
                        CHECK(plan.addressKind != rdna2::SwizzleAddressKind::Unavailable);
                    }
                }
            }
        }
    }

    // 5. Unified linear mip-chain planner boundaries.
    {
        const auto lin = rdna2::planLinearMipChain(3u, 257u, 129u, {4u, 1u}, 0u);
        CHECK(lin.valid);
        CHECK(lin.mips[2].offsetBytes == 0u && lin.mips[2].pitchElements == 128u && lin.mips[2].paddedHeight == 33u);
        CHECK(lin.mips[1].offsetBytes == lin.mips[2].sliceBytes);
        CHECK(lin.mips[0].offsetBytes == lin.mips[1].offsetBytes + lin.mips[1].sliceBytes);
        CHECK(lin.sliceStrideBytes == lin.mips[0].offsetBytes + lin.mips[0].sliceBytes);
        // Explicit mip0 pitch rejects misaligned or undersized pitches.
        CHECK(!rdna2::planLinearMipChain(1u, 64u, 8u, {4u, 1u}, 255u).valid);
        CHECK(!rdna2::planLinearMipChain(1u, 64u, 8u, {4u, 1u}, 254u).valid);
        CHECK(rdna2::planLinearMipChain(1u, 64u, 8u, {4u, 1u}, 512u).valid);
        CHECK(!rdna2::planLinearMipChain(0u, 64u, 8u, {4u, 1u}, 0u).valid);
    }

    // 6. Unified CPU transfer core: B4G4R4A4->RGBA8 expansion, tight Packed linear
    //    volume stride, 2D tailBaseBytes subtraction, unaligned tailX, and truncation guards.
    {
        auto expectedRgba = [](uint16_t packed) -> std::array<std::byte, 4> {
            std::array<std::byte, 4> out{};
            rdna2::convertB4G4R4A4ToR8G8B8A8(packed, out.data());
            return out;
        };
        // 6a. Linear volume with Packed tight stride ((H-1)*rowPitch + rowBytes) + B4G4R4A4 expansion.
        {
            const UINT w = 5u, h = 3u, d = 2u;
            const size_t srcRowPitch = 256u;
            const size_t packedSlice = (h - 1u) * srcRowPitch + w * 2u;
            std::vector<std::byte> src(packedSlice * d, std::byte{0xEE});
            for (UINT z = 0u; z < d; ++z) {
                for (UINT y = 0u; y < h; ++y) {
                    for (UINT x = 0u; x < w; ++x) {
                        const uint16_t val = static_cast<uint16_t>((z << 12u) | (y << 8u) | (x << 4u) | ((x + y + z) & 0xFu));
                        std::memcpy(src.data() + z * packedSlice + y * srcRowPitch + x * 2u, &val, 2u);
                    }
                }
            }
            const size_t dstRowPitch = w * 4u + 8u;
            const size_t dstSlicePitch = dstRowPitch * h;
            std::vector<std::byte> dst(dstSlicePitch * d, std::byte{0});
            rdna2::LinearTransferDesc td{};
            td.widthElements = w; td.heightElements = h; td.depthSlices = d;
            td.srcElemBytes = 2u; td.linearElemBytes = 4u;
            td.tiledRowPitchBytes = srcRowPitch; td.tiledSliceStrideBytes = packedSlice;
            td.tiledCapacityBytes = src.size();
            td.linearRowPitchBytes = dstRowPitch; td.linearSlicePitchBytes = dstSlicePitch;
            td.linearCapacityBytes = dst.size();
            CHECK((rdna2::transferLinearSubresource<false, true>(td, src.data(), dst.data())));
            for (UINT z = 0u; z < d; ++z) {
                for (UINT y = 0u; y < h; ++y) {
                    for (UINT x = 0u; x < w; ++x) {
                        const uint16_t val = static_cast<uint16_t>((z << 12u) | (y << 8u) | (x << 4u) | ((x + y + z) & 0xFu));
                        const auto exp = expectedRgba(val);
                        CHECK(std::memcmp(dst.data() + z * dstSlicePitch + y * dstRowPitch + x * 4u, exp.data(), 4u) == 0);
                    }
                }
            }
            td.tiledCapacityBytes = src.size() - 1u;
            CHECK((!rdna2::transferLinearSubresource<false, true>(td, src.data(), dst.data())));
        }
        // 6b. 2D additive mip tail with non-zero tailBaseBytes + B4G4R4A4 expansion + unaligned tailX fallback.
        {
            const auto* layout = rdna2::geometryFastPattern2D(XG_SWIZZLE_MODE_4KB_D, 2u);
            CHECK(layout != nullptr);
            const auto& pat = *layout;
            const auto chain = rdna2::planTiledMipChain(6u, 64u, 64u, {2u, 1u},
                pat.tileW, pat.tileH, 1u, false, false, XG_SWIZZLE_MODE_4KB_D);
            CHECK(chain.valid && chain.tail.first < 6u);
            const UINT lv = chain.tail.first;
            const auto& ms = chain.mips[lv];
            const UINT w = rdna2::mipElements(64u, lv, 1u);
            const UINT h = rdna2::mipElements(64u, lv, 1u);
            CHECK(ms.offsetBytes > 0u);
            std::vector<std::byte> subBuf(ms.nominalSliceBytes, std::byte{0x55});
            std::vector<std::byte> lin2(size_t(w) * h * 2u);
            for (UINT y = 0u; y < h; ++y) {
                for (UINT x = 0u; x < w; ++x) {
                    const uint16_t val = static_cast<uint16_t>(0xA000u | (y << 4u) | (x & 0xFu));
                    std::memcpy(lin2.data() + (size_t(y) * w + x) * 2u, &val, 2u);
                }
            }
            rdna2::Tiled2DTransferDesc td{};
            td.widthElements = w; td.heightElements = h; td.depthSlices = 1u;
            td.linearElemBytes = 2u; td.tiledSliceLimitBytes = subBuf.size();
            td.tiledCapacityBytes = subBuf.size(); td.tailBaseBytes = ms.offsetBytes;
            td.linearRowPitchBytes = size_t(w) * 2u; td.linearSlicePitchBytes = lin2.size();
            td.linearCapacityBytes = lin2.size();
            td.tailX = ms.tailLocation.x; td.tailY = ms.tailLocation.y; td.inMipTail = true;
            CHECK((rdna2::transferTiled2DSubresource<true, false>(pat, td, subBuf.data(), lin2.data())));
            std::vector<std::byte> round2(lin2.size(), std::byte{0});
            CHECK((rdna2::transferTiled2DSubresource<false, false>(pat, td, subBuf.data(), round2.data())));
            CHECK(round2 == lin2);
            // Expand B4G4R4A4 -> RGBA8 directly from the tail sub-window.
            std::vector<std::byte> rgba(size_t(w) * h * 4u, std::byte{0});
            td.linearElemBytes = 4u; td.linearRowPitchBytes = size_t(w) * 4u;
            td.linearSlicePitchBytes = rgba.size(); td.linearCapacityBytes = rgba.size();
            CHECK((rdna2::transferTiled2DSubresource<false, true>(pat, td, subBuf.data(), rgba.data())));
            for (UINT y = 0u; y < h; ++y) {
                for (UINT x = 0u; x < w; ++x) {
                    const uint16_t val = static_cast<uint16_t>(0xA000u | (y << 4u) | (x & 0xFu));
                    const auto exp = expectedRgba(val);
                    CHECK(std::memcmp(rgba.data() + (size_t(y) * w + x) * 4u, exp.data(), 4u) == 0);
                }
            }
            // Tail base underflow and truncated buffer must fail cleanly.
            std::fill(rgba.begin(), rgba.end(), std::byte{0x7F});
            td.tailBaseBytes = ms.offsetBytes + 256u;
            CHECK((!rdna2::transferTiled2DSubresource<false, true>(pat, td, subBuf.data(), rgba.data())));
            td.tailBaseBytes = ms.offsetBytes;
            td.tiledCapacityBytes = subBuf.size() - 1u;
            CHECK((!rdna2::transferTiled2DSubresource<false, true>(pat, td, subBuf.data(), rgba.data())));
            CHECK(std::all_of(rgba.begin(), rgba.end(), [](std::byte byte) { return byte == std::byte{0x7F}; }));
            // Unaligned synthetic tailX (= 1, not a multiple of contigElems=8) must stay bit-exact.
            std::vector<std::byte> fullTile(pat.tileBytes, std::byte{0});
            rdna2::Tiled2DTransferDesc unaligned{};
            unaligned.widthElements = 9u; unaligned.heightElements = 3u; unaligned.depthSlices = 1u;
            unaligned.linearElemBytes = 2u; unaligned.tiledSliceLimitBytes = fullTile.size();
            unaligned.tiledCapacityBytes = fullTile.size(); unaligned.tailBaseBytes = 0u;
            unaligned.linearRowPitchBytes = 18u; unaligned.linearSlicePitchBytes = 54u;
            unaligned.linearCapacityBytes = 54u;
            unaligned.tailX = 1u; unaligned.tailY = 1u; unaligned.inMipTail = true;
            std::vector<std::byte> uIn(54u), uOut(54u, std::byte{0});
            for (size_t i = 0u; i < uIn.size(); ++i) uIn[i] = static_cast<std::byte>((i * 29u + 7u) & 0xFFu);
            CHECK((rdna2::transferTiled2DSubresource<true, false>(pat, unaligned, fullTile.data(), uIn.data())));
            CHECK((rdna2::transferTiled2DSubresource<false, false>(pat, unaligned, fullTile.data(), uOut.data())));
            CHECK(uOut == uIn);
        }
        // 6c. 3D thick additive mip tail + B4G4R4A4 expansion + truncation guard.
        {
            const auto* layout = rdna2::geometryFastPattern3D(XG_SWIZZLE_MODE_4KB_S, 2u);
            CHECK(layout != nullptr);
            const auto& pat3 = *layout;
            const auto chain = rdna2::planTiledMipChain(4u, 16u, 32u, {2u, 1u},
                pat3.tileW, pat3.tileH, pat3.tileD, true, true, XG_SWIZZLE_MODE_4KB_S);
            CHECK(chain.valid && chain.tail.first < 4u);
            const UINT lv = chain.tail.first;
            const auto& ms = chain.mips[lv];
            const UINT w = rdna2::mipElements(16u, lv, 1u);
            const UINT h = rdna2::mipElements(32u, lv, 1u);
            const UINT d = 5u;
            std::vector<std::byte> tile3(pat3.tileBytes, std::byte{0x33});
            const size_t row2 = size_t(w) * 2u;
            const size_t slice2 = row2 * h;
            std::vector<std::byte> lin2(slice2 * d);
            for (UINT z = 0u; z < d; ++z) {
                for (UINT y = 0u; y < h; ++y) {
                    for (UINT x = 0u; x < w; ++x) {
                        const uint16_t val = static_cast<uint16_t>((z << 12u) | (y << 6u) | (x & 0x3Fu));
                        std::memcpy(lin2.data() + z * slice2 + y * row2 + x * 2u, &val, 2u);
                    }
                }
            }
            rdna2::Tiled3DTransferDesc td3{};
            td3.widthElements = w; td3.heightElements = h; td3.depthSlices = d;
            td3.linearElemBytes = 2u; td3.tiledSlabStrideBytes = pat3.tileBytes;
            td3.tiledSlabLimitBytes = pat3.tileBytes; td3.tiledCapacityBytes = tile3.size();
            td3.linearRowPitchBytes = row2; td3.linearSlicePitchBytes = slice2;
            td3.linearCapacityBytes = lin2.size();
            td3.tailX = ms.tailLocation.x; td3.tailY = ms.tailLocation.y; td3.inMipTail = true;
            CHECK((rdna2::transferTiled3DSubresource<true, false>(pat3, td3, tile3.data(), lin2.data())));
            std::vector<std::byte> round2(lin2.size(), std::byte{0});
            CHECK((rdna2::transferTiled3DSubresource<false, false>(pat3, td3, tile3.data(), round2.data())));
            CHECK(round2 == lin2);
            // Expand B4G4R4A4 -> RGBA8 directly from the 3D tail tile.
            const size_t row4 = size_t(w) * 4u;
            const size_t slice4 = row4 * h;
            std::vector<std::byte> rgba3(slice4 * d, std::byte{0});
            td3.linearElemBytes = 4u; td3.linearRowPitchBytes = row4;
            td3.linearSlicePitchBytes = slice4; td3.linearCapacityBytes = rgba3.size();
            CHECK((rdna2::transferTiled3DSubresource<false, true>(pat3, td3, tile3.data(), rgba3.data())));
            for (UINT z = 0u; z < d; ++z) {
                for (UINT y = 0u; y < h; ++y) {
                    for (UINT x = 0u; x < w; ++x) {
                        const uint16_t val = static_cast<uint16_t>((z << 12u) | (y << 6u) | (x & 0x3Fu));
                        const auto exp = expectedRgba(val);
                        CHECK(std::memcmp(rgba3.data() + z * slice4 + y * row4 + x * 4u, exp.data(), 4u) == 0);
                    }
                }
            }
            // Truncated 3D tile capacity must fail cleanly without partial writes.
            std::vector<std::byte> sentinel3(rgba3.size(), std::byte{0x77});
            td3.tiledCapacityBytes = pat3.tileBytes - 1u;
            CHECK((!rdna2::transferTiled3DSubresource<false, true>(pat3, td3, tile3.data(), sentinel3.data())));
            CHECK(std::all_of(sentinel3.begin(), sentinel3.end(), [](std::byte b) { return b == std::byte{0x77}; }));
        }
        // 6d. XOR 2D array (slice=3, mip tail) B4G4R4A4 expansion + atomic bounds rejection.
        {
            const auto* eq = rdna2::xorEquation(XG_RESOURCE_DIMENSION_TEXTURE2D, 2u, XG_SWIZZLE_MODE_64KB_S_X);
            const auto* fp = rdna2::geometryFastPattern2D(XG_SWIZZLE_MODE_64KB_S_X, 2u);
            CHECK(eq != nullptr && fp != nullptr);
            std::vector<std::byte> tile(fp->tileBytes, std::byte{0});
            const UINT w = 7u, h = 5u;
            std::vector<std::byte> lin2(size_t(w) * h * 2u);
            for (UINT y = 0u; y < h; ++y) {
                for (UINT x = 0u; x < w; ++x) {
                    const uint16_t val = static_cast<uint16_t>(0xF000u | (y << 8u) | (x << 4u) | 0x3u);
                    std::memcpy(lin2.data() + (size_t(y) * w + x) * 2u, &val, 2u);
                }
            }
            rdna2::XorTransferDesc xd{};
            xd.widthElements = w; xd.heightElements = h; xd.depthSlices = 1u;
            xd.tileW = fp->tileW; xd.tileH = fp->tileH; xd.tileD = 1u; xd.tileBytes = fp->tileBytes;
            xd.srcElemBytes = 2u; xd.linearElemBytes = 2u; xd.tiledCapacityBytes = tile.size();
            xd.linearRowPitchBytes = size_t(w) * 2u; xd.linearSlicePitchBytes = lin2.size();
            xd.linearCapacityBytes = lin2.size();
            xd.arraySlice = 3u; xd.tailX = 16u; xd.tailY = 8u; xd.inMipTail = true;
            CHECK((rdna2::transferXorSubresource<true, false>(*eq, xd, tile.data(), lin2.data())));
            std::vector<std::byte> rgba(size_t(w) * h * 4u, std::byte{0});
            xd.linearElemBytes = 4u; xd.linearRowPitchBytes = size_t(w) * 4u;
            xd.linearSlicePitchBytes = rgba.size(); xd.linearCapacityBytes = rgba.size();
            CHECK((rdna2::transferXorSubresource<false, true>(*eq, xd, tile.data(), rgba.data())));
            for (UINT y = 0u; y < h; ++y) {
                for (UINT x = 0u; x < w; ++x) {
                    const uint16_t val = static_cast<uint16_t>(0xF000u | (y << 8u) | (x << 4u) | 0x3u);
                    const auto exp = expectedRgba(val);
                    CHECK(std::memcmp(rgba.data() + (size_t(y) * w + x) * 4u, exp.data(), 4u) == 0);
                }
            }
            std::vector<std::byte> sentinel(rgba.size(), std::byte{0x66});
            xd.tiledCapacityBytes = 1024u;
            CHECK((!rdna2::transferXorSubresource<false, true>(*eq, xd, tile.data(), sentinel.data())));
            CHECK(std::all_of(sentinel.begin(), sentinel.end(), [](std::byte b) { return b == std::byte{0x66}; }));
            xd.tiledCapacityBytes = tile.size();
            xd.depthSlices = 2u; // non-volume XOR must reject depthSlices != 1
            CHECK((!rdna2::transferXorSubresource<false, true>(*eq, xd, tile.data(), sentinel.data())));
        }
    }
    std::puts("PASS: unified rdna2_layout_core XOR bijection/GPU-pack, validation boundaries, strict swizzle plans, linear chain, and CPU transfer bounds/B4G4R4A4 expansion.");
}

using Create = decltype(&XGCreateTextureComputer);
using Suggest = decltype(&XGSuggestSwizzleMode);

template<class Function>
Function resolve(HMODULE module, const char* name) {
    const auto address = GetProcAddress(module, name);
    CHECK(address);
    static_assert(sizeof(Function) == sizeof(address));
    Function result;
    std::memcpy(&result, &address, sizeof(result));
    return result;
}

template <typename Function>
Function slot(IXGTextureAddressComputer* texture, size_t offset) {
    const std::byte* table;
    std::memcpy(&table, texture, sizeof(table));
    Function function;
    std::memcpy(&function, table + offset, sizeof(function));
    return function;
}

void roundTrip(Create create, const FormatCase& format, XG_SWIZZLE_MODE mode,
               UINT width, UINT height, UINT mips, UINT slices,
               XG_RESOURCE_DIMENSION dimension = XG_RESOURCE_DIMENSION_TEXTURE2D) {
    XG_RESOURCE_DESC desc{dimension, 0, 0, width, height,
                          static_cast<uint16_t>(slices), static_cast<uint16_t>(mips),
                          format.format, 1, 0, 0x100u | mode, 8};
    IXGTextureAddressComputer* texture = nullptr;
    CHECK(create(&desc, &texture) == S_OK);
    CHECK(texture->AddRef() == 2);
    CHECK(texture->Release() == 1);

    XG_RESOURCE_LAYOUT layout{};
    XG_SWIZZLE_PATTERN_INFO swizzleInfo{};
    using Layout = HRESULT (STDMETHODCALLTYPE*)(IXGTextureAddressComputer*, XG_RESOURCE_LAYOUT*);
    using CopyInto = HRESULT (STDMETHODCALLTYPE*)(IXGTextureAddressComputer*, void*, UINT, UINT, const void*, UINT, UINT);
    using Release = ULONG (STDMETHODCALLTYPE*)(IXGTextureAddressComputer*);
    CHECK(slot<Layout>(texture, 0x10)(texture, &layout) == S_OK);
    const auto copyInto = slot<CopyInto>(texture, 0x40);
    CHECK(texture->GetSwizzlePatternInfo(0, &swizzleInfo) == S_OK);
    if (mode==XG_SWIZZLE_MODE_LINEAR) {
        CHECK(swizzleInfo.EquationIndex==UINT32_MAX && swizzleInfo.BlockWidth==256u/format.bytes);
    } else {
        CHECK(swizzleInfo.EquationIndex!=UINT32_MAX);
    }
    CHECK(layout.Planes == 1 && layout.MipLevels == mips && layout.Dimension == dimension);
    CHECK(layout.SizeBytes == texture->GetResourceSizeBytes());
    CHECK(layout.BaseAlignmentBytes == texture->GetResourceBaseAlignmentBytes());
    const bool is4k = (mode == XG_SWIZZLE_MODE_4KB_S || mode == XG_SWIZZLE_MODE_4KB_D);
    const bool is64k = (mode == XG_SWIZZLE_MODE_64KB_S || mode == XG_SWIZZLE_MODE_64KB_D);
    CHECK(layout.BaseAlignmentBytes == (mode == XG_SWIZZLE_MODE_LINEAR ? 256u :
        is4k ? 4096u : 65536u));
    const auto& plane = layout.Plane[0];
    CHECK(plane.Usage == XG_PLANE_USAGE_DEFAULT);
    CHECK(plane.BaseOffsetBytes == 0u);
    CHECK(plane.BaseAlignmentBytes == layout.BaseAlignmentBytes);
    CHECK(plane.SizeBytes == plane.SliceSizeBytes * slices);
    CHECK(plane.BytesPerElement == format.bytes);
    CHECK(plane.StandardMipCount + plane.MipTailMipCount == mips);
    for (UINT level = 0; level < mips; ++level) {
        CHECK(plane.MipLayout[level].SizeBytes == plane.MipLayout[level].Slice2DSizeBytes);
    }
    if (is64k && mips > 1) {
        CHECK(plane.StandardMipCount < mips && plane.MipTailMipCount > 0u);
        CHECK(plane.MipLayout[plane.StandardMipCount].OffsetBytes == 32768u);
        CHECK(plane.MipLayout[plane.StandardMipCount].IsMipTail == 1u);
    }
    if (is4k && mips > 1) {
        CHECK(plane.StandardMipCount < mips && plane.MipTailMipCount > 0u);
        CHECK(plane.MipLayout[plane.StandardMipCount].OffsetBytes == 2048u);
        CHECK(plane.MipLayout[plane.StandardMipCount].IsMipTail == 1u);
    }
    const UINT testY = dimension == XG_RESOURCE_DIMENSION_TEXTURE1D ? 0 : 2;
    const UINT expectedTiledIndex =
        mode == XG_SWIZZLE_MODE_4KB_S ? format.index4kS :
        mode == XG_SWIZZLE_MODE_4KB_D ? format.index4kD :
        mode == XG_SWIZZLE_MODE_64KB_S ? format.index64kS : format.index64kD;
    const auto expected = plane.MipLayout[0].OffsetBytes +
        (mode == XG_SWIZZLE_MODE_LINEAR ? size_t(testY) * plane.MipLayout[0].PitchBytes + 4 * format.bytes :
         size_t(expectedTiledIndex) * format.bytes);
    CHECK(texture->GetTexelElementOffsetBytes(0, 0, 4, testY, 0, 0, nullptr) == expected);
    CHECK(texture->GetTexelElementOffsetBytes(1, 0, 0, 0, 0, 0, nullptr) == XG_INVALID_OFFSET);

    std::vector<unsigned char> tiled(layout.SizeBytes, 0xCD);
    std::vector<bool> occupied(layout.SizeBytes / format.bytes);
    std::mt19937 random(0x1234u);
    std::vector<std::vector<unsigned char>> inputs;
    for (UINT slice = 0; slice < slices; ++slice) {
        for (UINT level = 0; level < mips; ++level) {
            const auto& mip = plane.MipLayout[level];
            CHECK(mip.PitchPixels == mip.PaddedWidthElements * format.texels);
            CHECK(mip.PitchBytes == mip.PaddedWidthElements * format.bytes);
            CHECK(mip.WidthPixels == (std::max)(1u, width >> level));
            CHECK(mip.HeightPixels == (std::max)(1u, height >> level));
            CHECK(mip.DepthOrArraySize == slices);
            CHECK(mip.SampleCount == 1u);
            CHECK(mip.SwizzleMode == mode);
            CHECK(mip.SliceDepthElements == 1u);
            const UINT pitch = mip.WidthElements * format.bytes + 7;
            const UINT bytes = pitch * mip.HeightElements;
            auto& input = inputs.emplace_back(bytes, static_cast<unsigned char>(0xCD));
            for (UINT y = 0; y < mip.HeightElements; ++y) {
                for (UINT x = 0; x < mip.WidthElements; ++x) {
                    const auto offset = texture->GetTexelElementOffsetBytes(0, level, x, y, slice, 0, nullptr);
                    CHECK(offset % format.bytes == 0 && offset < layout.SizeBytes);
                    CHECK(!occupied[offset / format.bytes]);
                    occupied[offset / format.bytes] = true;
                    UINT32 foundPlane = 99, foundMip = 99, foundY = 99, foundSlice = 99, foundSample = 99;
                    UINT64 foundX = 99;
                    CHECK(texture->GetTexelCoordinate(offset, &foundPlane, &foundMip, &foundX, &foundY, &foundSlice, &foundSample) == S_OK);
                    CHECK(foundPlane == 0 && foundMip == level && foundX == x && foundY == y && foundSlice == slice && foundSample == 0);
                    for (UINT b = 0; b < format.bytes; ++b)
                        input[size_t(y) * pitch + x * format.bytes + b] = static_cast<unsigned char>(random());
                }
            }
            if (slice == 0) {
                CHECK(texture->GetMipLevelOffsetBytes(0, level) == mip.OffsetBytes);
            }
            CHECK(copyInto(texture, tiled.data(), 0, slice * mips + level, input.data(), pitch, bytes) == S_OK);
            if (slice == 0) {
                CHECK(std::memcmp(tiled.data() + texture->GetMipLevelOffsetBytes(0, level),
                                  input.data(), format.bytes) == 0);
            }
        }
    }
    for (UINT sub = 0; sub < slices * mips; ++sub) {
        const auto& mip = plane.MipLayout[sub % mips];
        const UINT pitch = mip.WidthElements * format.bytes + 7;
        const UINT bytes = pitch * mip.HeightElements;
        std::vector<unsigned char> output(bytes, 0xCD);
        CHECK(texture->CopyFromSubresource(output.data(), 0, sub, 0, tiled.data(), pitch, bytes) == S_OK);
        CHECK(output == inputs[sub]);
    }
    CHECK(slot<Release>(texture, 0x08)(texture) == 0);
}

void checkVolume(Create create, UINT width, UINT height, UINT depth, UINT mips, UINT pitch, UINT slicePitch) {
    const XG_RESOURCE_DESC desc{XG_RESOURCE_DIMENSION_TEXTURE3D, 0, 0, width, height,
                                static_cast<uint16_t>(depth), static_cast<uint16_t>(mips),
                                DXGI_FORMAT_R8G8B8A8_UNORM, 1, 0, 0x100, 0};
    IXGTextureAddressComputer* texture = nullptr;
    CHECK(create(&desc, &texture) == S_OK && texture);
    XG_RESOURCE_LAYOUT layout{};
    CHECK(texture->GetResourceLayout(&layout) == S_OK && layout.MipLevels == mips);
    std::vector<unsigned char> tiled(layout.SizeBytes, 0xcd);
    size_t nextMip = layout.Plane[0].SliceSizeBytes;
    for (UINT level = 0; level < mips; ++level) {
        const auto& mip = layout.Plane[0].MipLayout[level];
        const UINT rows = (std::max)(1u, height >> level);
        const UINT slices = (std::max)(1u, depth >> level);
        const UINT rowBytes = (std::max)(1u, width >> level) * 4;
        const UINT paddedRows = (height + (1u << level) - 1u) >> level;
        CHECK(mip.PaddedDepthOrArraySize == depth);
        CHECK(mip.Slice2DSizeBytes == 256 * paddedRows && mip.SizeBytes == mip.Slice2DSizeBytes * depth);
        nextMip -= mip.Slice2DSizeBytes;
        CHECK(mip.OffsetBytes == nextMip);
        std::vector<unsigned char> input(size_t(slicePitch) * slices, 0xcd);
        std::vector<unsigned char> output(input);
        for (UINT z = 0; z < slices; ++z) {
            for (UINT y = 0; y < rows; ++y) {
                std::memset(input.data() + z * slicePitch + y * pitch, 1 + level + 8 * z + y, rowBytes);
            }
        }
        if (slices > 1) {
            CHECK(texture->CopyIntoSubresource(tiled.data(), 0, level, input.data(), pitch, 0) == E_INVALIDARG);
            CHECK(texture->CopyIntoSubresource(tiled.data(), 0, level, input.data(), pitch,
                                               (rows - 1) * pitch + rowBytes - 1) == E_INVALIDARG);
        }
        CHECK(texture->CopyIntoSubresource(tiled.data(), 0, level, input.data(), pitch, slicePitch) == S_OK);
        for (UINT z = 0; z < slices; ++z) {
            for (UINT y = 0; y < rows; ++y) {
                const auto offset = mip.OffsetBytes + z * layout.Plane[0].SliceSizeBytes + y * 256;
                CHECK(std::memcmp(tiled.data() + offset, input.data() + z * slicePitch + y * pitch, rowBytes) == 0);
                CHECK(texture->GetTexelElementOffsetBytes(0, level, 0, y, z, 0, nullptr) == offset);
                UINT32 foundPlane = 99, foundMip = 99, foundY = 99, foundZ = 99, foundSample = 99;
                UINT64 foundX = 99;
                CHECK(texture->GetTexelCoordinate(offset, &foundPlane, &foundMip, &foundX, &foundY, &foundZ, &foundSample) == S_OK);
                CHECK(foundPlane == 0 && foundMip == level && foundX == 0 && foundY == y && foundZ == z && foundSample == 0);
            }
        }
        CHECK(texture->CopyFromSubresource(output.data(), 0, level, 0, tiled.data(), pitch, slicePitch) == S_OK);
        CHECK(output == input);
    }
    CHECK(nextMip == 0 && layout.SizeBytes == layout.Plane[0].SliceSizeBytes * depth);
    CHECK(texture->Release() == 0);
}

static int ProbeSdkLayout() {
    wchar_t root[32768]{};
    const DWORD length = GetEnvironmentVariableW(L"GameDKXboxLatest", root, 32768);
    if (!length || length >= 32768) return 1;
    std::wstring path(root, length);
    if (path.back() != L'\\' && path.back() != L'/') path += L'\\';
    path += L"xbox\\bin\\devpctools\\gen9\\xg_xs.dll";
    const HMODULE sdk = LoadLibraryExW(path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!sdk) return 1;
    wchar_t localPath[MAX_PATH]{};
    const DWORD localLength = GetModuleFileNameW(nullptr, localPath, MAX_PATH);
    CHECK(localLength && localLength < MAX_PATH);
    wchar_t* name = std::wcsrchr(localPath, L'\\');
    CHECK(name && wcscpy_s(name + 1, static_cast<size_t>(localPath + MAX_PATH - name - 1), L"xg_xs.dll") == 0);
    const HMODULE local = LoadLibraryW(localPath);
    CHECK(local && local != sdk);
    const auto referenceCreate = resolve<Create>(sdk, "XGCreateTextureComputer");
    const auto localCreate = resolve<Create>(local, "XGCreateTextureComputer");
    UINT checked = 0;
    struct LayoutCase {
        XG_RESOURCE_DIMENSION dimension;
        UINT width, height, slices, mips;
        DXGI_FORMAT format;
        UINT layout;
    };
    const LayoutCase cases[] = {
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 256, 256, 1, 9, DXGI_FORMAT_BC5_UNORM, 0x10Au},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 256, 256, 2, 9, DXGI_FORMAT_BC5_UNORM, 0x10Au},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 256, 256, 32, 9, DXGI_FORMAT_BC5_UNORM, 0x10Au},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 256, 256, 1, 9, DXGI_FORMAT_BC5_UNORM, 2u},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 256, 256, 2, 9, DXGI_FORMAT_BC5_UNORM, 2u},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 256, 256, 32, 9, DXGI_FORMAT_BC5_UNORM, 2u},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 2048, 1024, 1, 9, DXGI_FORMAT_BC1_UNORM, 0x10Au},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 512, 512, 2, 10, DXGI_FORMAT_BC7_UNORM, 0x10Au},
        {XG_RESOURCE_DIMENSION_TEXTURE2D, 512, 512, 1, 8, DXGI_FORMAT_R8G8B8A8_UNORM, 0x10Au},
    };
    for (const auto& c : cases) {
            XG_RESOURCE_DESC d{c.dimension, 0, 0, c.width, c.height,
                static_cast<uint16_t>(c.slices), static_cast<uint16_t>(c.mips), c.format, 1, 0, c.layout, 0x300000};
            IXGTextureAddressComputer* ref = nullptr;
            IXGTextureAddressComputer* tex = nullptr;
            CHECK(referenceCreate(&d, &ref) == S_OK && ref);
            CHECK(localCreate(&d, &tex) == S_OK && tex);
            CHECK(ref->GetResourceSizeBytes() == tex->GetResourceSizeBytes());
            CHECK(ref->IsTiledResource() == tex->IsTiledResource());
            for (UINT requested : {0u, 3u, 16u}) {
                for (UINT first : {0u, 8u, 9u, 300u}) {
                    for (bool withOutput : {false, true}) {
                        UINT refCount = requested, localCount = requested;
                        UINT refTiles = 0, localTiles = 0;
                        XG_PACKED_MIP_DESC refPacked{}, localPacked{};
                        XG_TILE_SHAPE refShape{}, localShape{};
                        XG_SUBRESOURCE_TILING refRanges[16]{}, localRanges[16]{};
                        for (auto& r : refRanges) r = {0x12345678u, 0x1234u, 0x1234u, 0x12345678u};
                        std::memcpy(localRanges, refRanges, sizeof(refRanges));
                        const HRESULT rh = ref->GetResourceTiling(&refTiles, &refPacked, &refShape,
                            &refCount, first, withOutput ? refRanges : nullptr);
                        const HRESULT lh = tex->GetResourceTiling(&localTiles, &localPacked, &localShape,
                            &localCount, first, withOutput ? localRanges : nullptr);
                        if (rh != lh || refCount != localCount || refTiles != localTiles) {
                            std::printf("first=%u requested=%u with=%u SDK hr=%08lX n=%u tiles=%u local hr=%08lX n=%u tiles=%u\n",
                                first, requested, static_cast<UINT>(withOutput), static_cast<DWORD>(rh), refCount, refTiles,
                                static_cast<DWORD>(lh), localCount, localTiles);
                        }
                        CHECK(rh == lh && refCount == localCount && refTiles == localTiles);
                        CHECK(refPacked.NumStandardMips == localPacked.NumStandardMips &&
                              refPacked.NumPackedMips == localPacked.NumPackedMips &&
                              refPacked.NumTilesForPackedMips == localPacked.NumTilesForPackedMips &&
                              refPacked.StartTileIndexInOverallResource == localPacked.StartTileIndexInOverallResource);
                        CHECK(std::memcmp(&refShape, &localShape, sizeof(refShape)) == 0);
                        CHECK(std::memcmp(refRanges, localRanges, sizeof(refRanges)) == 0);
                        ++checked;
                    }
                }
            }
            tex->Release();
            ref->Release();
    }
    FreeLibrary(local);
    FreeLibrary(sdk);
    std::printf("PASS: %u Gen9 SDK tiling-window comparisons.\n", checked);
    return 0;
}

// Optional local SDK probe. Never loads the official DLL in the runtime shim.
static int probeSdk(unsigned extended = 0) {
    wchar_t root[32768]{};
    const DWORD length = GetEnvironmentVariableW(L"GameDKXboxLatest", root, 32768);
    if (!length || length >= 32768) {
        std::fprintf(stderr, "GameDKXboxLatest is missing or too long.\n");
        return 1;
    }
    std::wstring path(root, length);
    if (path.back() != L'\\' && path.back() != L'/') path += L'\\';
    path += L"xbox\\bin\\devpctools\\gen9\\xg_xs.dll";
    const HMODULE module = LoadLibraryExW(path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) {
        std::fprintf(stderr, "Official XG load failed: %lu\n", GetLastError());
        return 1;
    }
    const Create create = resolve<Create>(module, "XGCreateTextureComputer");
    wchar_t localPath[MAX_PATH]{};
    const DWORD localLength = GetModuleFileNameW(nullptr, localPath, MAX_PATH);
    CHECK(localLength && localLength < MAX_PATH);
    wchar_t* localName = std::wcsrchr(localPath, L'\\');
    CHECK(localName && wcscpy_s(localName + 1, static_cast<size_t>(localPath + MAX_PATH - localName - 1), L"xg_xs.dll") == 0);
    const HMODULE local = LoadLibraryW(localPath);
    CHECK(local && local != module);
    const Create localCreate = resolve<Create>(local, "XGCreateTextureComputer");
    UINT comparedViews = 0;
    constexpr auto dim = XG_RESOURCE_DIMENSION_TEXTURE2D;
    if (extended == 8u) {
        // Query ordinary Z/R equations and geometry from the installed PC tools.
        for (auto dimension : {XG_RESOURCE_DIMENSION_TEXTURE2D, XG_RESOURCE_DIMENSION_TEXTURE3D})
            for (auto fmt : {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
                             DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT})
                for (UINT mode : {3u,4u,7u,8u,11u,2u,6u,10u}) {
                    XG_RESOURCE_DESC d{dimension,0,0,1024,1024,16,1,fmt,1,0,0x100u|mode,0};
                    IXGTextureAddressComputer* t=nullptr;
                    HRESULT hr=create(&d,&t);
                    if (FAILED(hr) && (mode==3u || mode==7u || mode==11u)) { d.BindFlags=1u; hr=create(&d,&t); }
                    if (FAILED(hr) && (mode==4u || mode==8u)) {
                        d.BindFlags=2u;
                        if (fmt==DXGI_FORMAT_R16_FLOAT) d.Format=DXGI_FORMAT_D16_UNORM;
                        if (fmt==DXGI_FORMAT_R8G8B8A8_UNORM) d.Format=DXGI_FORMAT_D32_FLOAT;
                        hr=create(&d,&t);
                    }
                    std::printf("ORD %u %u %u hr=%08lX", UINT(dimension),rdna2::describe(fmt).bytes,mode,DWORD(hr));
                    if (FAILED(hr)||!t) { std::puts(""); continue; }
                    XG_RESOURCE_LAYOUT l{}; CHECK(t->GetResourceLayout(&l)==S_OK);
                    XG_SWIZZLE_PATTERN_INFO p{}; t->GetSwizzlePatternInfo(0,&p);
                    std::printf(" geom=%u,%u,%u eq=%u off0=%llu",p.BlockWidth,p.BlockHeight,p.BlockSlices,p.EquationIndex,t->GetTexelElementOffsetBytes(0,0,0,0,0,0,nullptr));
                    const UINT mask=mode<=3u?255u:mode<=7u?4095u:65535u;
                    for(UINT axis=0;axis<3;++axis) {
                        for(UINT bit=0;bit<(axis==2?4u:10u);++bit) {
                            const UINT v=1u<<bit;
                            const auto off=t->GetTexelElementOffsetBytes(0,0,axis==0?v:0,axis==1?v:0,axis==2?v:0,0,nullptr);
                            std::printf(" %04X",UINT(off&mask));
                        }
                    }
                    std::puts(""); t->Release();
                }
        FreeLibrary(local); FreeLibrary(module); return 0;
    }
    if (extended == 7u) {
        UINT count=0;
        for (auto dimension : {XG_RESOURCE_DIMENSION_TEXTURE1D,XG_RESOURCE_DIMENSION_TEXTURE2D,XG_RESOURCE_DIMENSION_TEXTURE3D}) {
            for (auto fmt : {DXGI_FORMAT_R8_UNORM,DXGI_FORMAT_R16_FLOAT,DXGI_FORMAT_R8G8B8A8_UNORM,
                             DXGI_FORMAT_R16G16B16A16_FLOAT,DXGI_FORMAT_R32G32B32A32_FLOAT}) {
                for (UINT mode : {0u,1u,2u,3u,4u,5u,6u,7u,8u,9u,10u,11u,16u,17u,18u,19u,20u,21u,22u,23u,24u,25u,26u,27u}) {
                    XG_RESOURCE_DESC d{dimension,0,0,256,dimension==XG_RESOURCE_DIMENSION_TEXTURE1D?1u:128u,
                        static_cast<uint16_t>(dimension==XG_RESOURCE_DIMENSION_TEXTURE3D?16:2),1,fmt,1,0,0x100u|mode,0};
                    IXGTextureAddressComputer* t=nullptr;
                    if(FAILED(create(&d,&t))||!t) continue;
                    XG_RESOURCE_LAYOUT l{};CHECK(t->GetResourceLayout(&l)==S_OK);
                    XG_SWIZZLE_PATTERN_INFO p{},lp{};const HRESULT hr=t->GetSwizzlePatternInfo(0,&p);
                    IXGTextureAddressComputer* lt=nullptr;
                    CHECK(localCreate(&d,&lt)==S_OK && lt);
                    const HRESULT lh=lt->GetSwizzlePatternInfo(0,&lp);
                    if (dimension==XG_RESOURCE_DIMENSION_TEXTURE1D && mode!=0u) {
                        XG_RESOURCE_LAYOUT ll{}; CHECK(lt->GetResourceLayout(&ll)==S_OK);
                        CHECK(l.SizeBytes==ll.SizeBytes && l.Plane[0].SliceSizeBytes==ll.Plane[0].SliceSizeBytes);
                        XG_DESCRIPTOR_TEXTURE_VIEW sv{}, lv{};
                        CHECK(t->GetTextureViewDescriptor(0,&sv)==S_OK && lt->GetTextureViewDescriptor(0,&lv)==S_OK);
                        CHECK(std::memcmp(&sv,&lv,sizeof(sv))==0);
                        for (UINT s=0u; s<2u; ++s) {
                            for (UINT x : {0u, 1u, 3u, 7u, 15u, 32u, 127u, 255u}) {
                                const auto ra = t->GetTexelElementOffsetBytes(0,0,x,0,s,0,nullptr);
                                const auto la = lt->GetTexelElementOffsetBytes(0,0,x,0,s,0,nullptr);
                                CHECK(ra!=XG_INVALID_OFFSET && ra==la);
                            }
                        }
                    }
                    if (hr!=lh || std::memcmp(&p,&lp,sizeof(p))!=0)
                        std::printf("PATTERN FAIL dim=%u bpe=%u mode=%u SDK %u %u %u %u local %u %u %u %u\n",UINT(dimension),l.Plane[0].BytesPerElement,mode,p.EquationIndex,p.BlockWidth,p.BlockHeight,p.BlockSlices,lp.EquationIndex,lp.BlockWidth,lp.BlockHeight,lp.BlockSlices);
                    CHECK(hr==lh && std::memcmp(&p,&lp,sizeof(p))==0);
                    ++count;
                    lt->Release();t->Release();
                }
            }
        }
        std::printf("PASS: %u SDK swizzle pattern info comparisons.\n",count);
        FreeLibrary(local);FreeLibrary(module);return count?0:1;
    }
    if (extended == 6u) {
        for (auto fmt : {DXGI_FORMAT_R8_UNORM,DXGI_FORMAT_R16_FLOAT,DXGI_FORMAT_R8G8B8A8_UNORM,
            DXGI_FORMAT_R16G16B16A16_FLOAT,DXGI_FORMAT_R32G32B32A32_FLOAT}) {
            for (UINT mode : {24u,26u,27u}) {
                XG_RESOURCE_DESC d{XG_RESOURCE_DIMENSION_TEXTURE3D,0,0,257,129,17,4,fmt,1,0,0x100u|mode,0};
                IXGTextureAddressComputer* t=nullptr;
                if (FAILED(create(&d,&t))||!t) continue;
                XG_RESOURCE_LAYOUT l{}; CHECK(t->GetResourceLayout(&l)==S_OK);
                XG_SWIZZLE_PATTERN_INFO info{};
                const HRESULT ph=t->GetSwizzlePatternInfo(0,&info);
                std::printf("3D fmt=%u mode=%u total=%llu stride=%llu pattern=%08lX %u,%u,%u eq=%u\n",UINT(fmt),mode,l.SizeBytes,l.Plane[0].SliceSizeBytes,DWORD(ph),info.BlockWidth,info.BlockHeight,info.BlockSlices,info.EquationIndex);
                for (UINT m=0;m<l.MipLevels;++m) {
                    const auto& a=l.Plane[0].MipLayout[m];
                    std::printf(" m%u whd=%u,%u,%u padded=%u,%u,%u slabD=%u off=%llu size=%llu 2D=%llu tail=%u xy=%u,%u bank=%llu,%llu\n",
                        m,a.WidthElements,a.HeightElements,a.DepthOrArraySize,a.PaddedWidthElements,a.PaddedHeightElements,a.PaddedDepthOrArraySize,a.SliceDepthElements,a.OffsetBytes,a.SizeBytes,a.Slice2DSizeBytes,a.IsMipTail,a.MipTailOffsetElementsX,a.MipTailOffsetElementsY,a.BankRotationAddressBitMask,a.BankRotationBytesPerSlice);
                    for (UINT z : {0u,1u,2u,4u,8u,16u})
                        std::printf(" z%u=%llu",z,t->GetTexelElementOffsetBytes(0,m,0,0,z,0,nullptr));
                    std::puts("");
                }
                t->Release();
            }
        }
        FreeLibrary(local);FreeLibrary(module);return 0;
    }
    if (extended == 5u) {
        for (auto dimension : {XG_RESOURCE_DIMENSION_TEXTURE2D,XG_RESOURCE_DIMENSION_TEXTURE3D}) {
            for (auto fmt : {DXGI_FORMAT_R8_UNORM,DXGI_FORMAT_R16_FLOAT,DXGI_FORMAT_R8G8B8A8_UNORM,
                             DXGI_FORMAT_R16G16B16A16_FLOAT,DXGI_FORMAT_R32G32B32A32_FLOAT}) {
                for (UINT mode : {17u,18u,21u,22u,23u,24u,25u,26u,27u}) {
                    XG_RESOURCE_DESC d{dimension,0,0,2048,2048,static_cast<uint16_t>(dimension==XG_RESOURCE_DIMENSION_TEXTURE3D?128:32),1,fmt,1,0,0x100u|mode,0};
                    IXGTextureAddressComputer *t=nullptr,*lt=nullptr;
                    if(FAILED(create(&d,&t))||!t) continue;
                    CHECK(localCreate(&d,&lt)==S_OK && lt);
                    XG_RESOURCE_LAYOUT l{},ll{};
                    CHECK(t->GetResourceLayout(&l)==S_OK && lt->GetResourceLayout(&ll)==S_OK);
                    const auto& a=l.Plane[0].MipLayout[0]; const auto& b=ll.Plane[0].MipLayout[0];
                    const UINT mask=(mode>=21u&&mode<=23u)?4095u:65535u;
                    std::printf("BASIS %u %u %u %llu %llu %u %u %u %u %llu %llu",UINT(dimension),l.Plane[0].BytesPerElement,mode,l.SizeBytes,ll.SizeBytes,a.PitchBytes,b.PitchBytes,a.PaddedDepthOrArraySize,b.PaddedDepthOrArraySize,a.BankRotationAddressBitMask,a.BankRotationBytesPerSlice);
                    for (UINT axis=0;axis<3;++axis) {
                        const UINT bits=axis==2?(dimension==XG_RESOURCE_DIMENSION_TEXTURE3D?7u:5u):11u;
                        for(UINT bit=0;bit<bits;++bit) {
                            const UINT v=1u<<bit;
                            const auto off=t->GetTexelElementOffsetBytes(0,0,axis==0?v:0,axis==1?v:0,axis==2?v:0,0,nullptr);
                            std::printf(" %04X",UINT(off&mask));
                        }
                    }
                    std::puts("");
                    lt->Release();t->Release();
                }
            }
        }
        FreeLibrary(local);FreeLibrary(module);return 0;
    }
    if (extended == 4u) {
        UINT tested=0, differing=0, samples=0, mismatches=0, invalid=0, inverse=0, copies=0;
        for (const auto dimension : {XG_RESOURCE_DIMENSION_TEXTURE2D,XG_RESOURCE_DIMENSION_TEXTURE3D}) {
            for (const auto fmt : {DXGI_FORMAT_R8_UNORM,DXGI_FORMAT_R16_FLOAT,DXGI_FORMAT_R8G8B8A8_UNORM,
                                   DXGI_FORMAT_R16G16B16A16_FLOAT,DXGI_FORMAT_R32G32B32A32_FLOAT}) {
                for (UINT mode : {17u,18u,21u,22u,23u,24u,25u,26u,27u}) {
                    XG_RESOURCE_DESC d{dimension,0,0,257,129,4,3,fmt,1,0,0x100u|mode,0};
                    IXGTextureAddressComputer *t=nullptr,*lt=nullptr;
                    if (FAILED(create(&d,&t))||!t) continue;
                    CHECK(localCreate(&d,&lt)==S_OK && lt);
                    XG_RESOURCE_LAYOUT l{}, ll{}; CHECK(t->GetResourceLayout(&l)==S_OK && lt->GetResourceLayout(&ll)==S_OK);
                    CHECK(l.SizeBytes==ll.SizeBytes && l.Plane[0].SliceSizeBytes==ll.Plane[0].SliceSizeBytes);
                    XG_DESCRIPTOR_TEXTURE_VIEW v{}, lv{};
                    CHECK(t->GetTextureViewDescriptor(0,&v)==S_OK && lt->GetTextureViewDescriptor(0,&lv)==S_OK);
                    CHECK(std::memcmp(&v,&lv,sizeof(v))==0);
                    UINT failed=0, count=0, valid=0;
                    for (UINT m=0;m<l.MipLevels;++m) {
                        const auto& a=l.Plane[0].MipLayout[m]; const auto& b=ll.Plane[0].MipLayout[m];
                        CHECK(a.BankRotationAddressBitMask==b.BankRotationAddressBitMask && a.BankRotationBytesPerSlice==b.BankRotationBytesPerSlice);
                        if (a.OffsetBytes!=b.OffsetBytes || a.Slice2DSizeBytes!=b.Slice2DSizeBytes ||
                            a.PaddedDepthOrArraySize!=b.PaddedDepthOrArraySize || a.SizeBytes!=b.SizeBytes ||
                            a.IsMipTail!=b.IsMipTail) {
                            std::fprintf(stderr,
                                "XOR mip mismatch dim=%u bpe=%u mode=%u m=%u tail=%u/%u off=%llu/%llu s2d=%llu/%llu padD=%u/%u sz=%llu/%llu\n",
                                UINT(dimension), l.Plane[0].BytesPerElement, mode, m,
                                a.IsMipTail, b.IsMipTail, a.OffsetBytes, b.OffsetBytes,
                                a.Slice2DSizeBytes, b.Slice2DSizeBytes,
                                a.PaddedDepthOrArraySize, b.PaddedDepthOrArraySize,
                                a.SizeBytes, b.SizeBytes);
                        }
                        CHECK(a.OffsetBytes==b.OffsetBytes && a.Slice2DSizeBytes==b.Slice2DSizeBytes &&
                              a.PaddedDepthOrArraySize==b.PaddedDepthOrArraySize && a.SizeBytes==b.SizeBytes &&
                              a.IsMipTail==b.IsMipTail);
                        for (UINT z=0;z<a.DepthOrArraySize;++z)
                            for (UINT y=0;y<a.HeightElements;y+=7u)
                                for (UINT x=0;x<a.WidthElements;x+=11u) {
                                    const auto ra=t->GetTexelElementOffsetBytes(0,m,x,y,z,0,nullptr);
                                    const auto la=lt->GetTexelElementOffsetBytes(0,m,x,y,z,0,nullptr);
                                    ++count; if (ra!=la) ++failed;
                                    if (ra==XG_INVALID_OFFSET) { ++invalid; continue; }
                                    if (ra==la) {
                                        UINT32 p=99,mm=99,yy=99,zz=99;UINT64 xx=99;
                                        CHECK(lt->GetTexelCoordinate(ra,&p,&mm,&xx,&yy,&zz,nullptr)==S_OK);
                                        CHECK(p==0 && mm==m && xx==x && yy==y && zz==z);
                                        ++inverse;
                                    }
                                    ++valid;
                                }
                    }
                    if (valid && !failed) {
                        const UINT bpe=l.Plane[0].BytesPerElement;
                        std::vector<unsigned char> tiled(l.SizeBytes,0xCDu), expected(l.SizeBytes,0xCDu);
                        for (UINT m=0;m<l.MipLevels;++m) {
                            const auto& a=l.Plane[0].MipLayout[m];
                            const bool vol=dimension==XG_RESOURCE_DIMENSION_TEXTURE3D;
                            const UINT depth=vol?a.DepthOrArraySize:1u;
                            const UINT slice=vol?0u:3u;
                            const UINT pitch=a.WidthElements*bpe+7u, slicePitch=pitch*a.HeightElements+13u;
                            std::vector<unsigned char> input(size_t(slicePitch)*depth,0xA5u),output(input.size(),0xA5u);
                            for (UINT z=0;z<depth;++z) for (UINT y=0;y<a.HeightElements;++y)
                                for (UINT x=0;x<a.WidthElements;++x) {
                                    const auto addr=t->GetTexelElementOffsetBytes(0,m,x,y,vol?z:slice,0,nullptr);
                                    CHECK(addr!=XG_INVALID_OFFSET && addr+bpe<=expected.size());
                                    const size_t lin=size_t(z)*slicePitch+size_t(y)*pitch+size_t(x)*bpe;
                                    for (UINT b=0;b<bpe;++b) input[lin+b]=static_cast<unsigned char>(x*17u+y*31u+z*53u+m*79u+b*7u);
                                    std::memcpy(expected.data()+addr,input.data()+lin,bpe);
                                }
                            const UINT sub=m+slice*l.MipLevels;
                            CHECK(lt->CopyIntoSubresource(tiled.data(),0,sub,input.data(),pitch,slicePitch)==S_OK);
                            CHECK(tiled==expected);
                            CHECK(lt->CopyFromSubresource(output.data(),0,sub,0,tiled.data(),pitch,slicePitch)==S_OK);
                            CHECK(input==output);
                            ++copies;
                        }
                    }
                    if (!valid && !failed) {
                        const auto& a=l.Plane[0].MipLayout[0];
                        const UINT pitch=a.WidthElements*l.Plane[0].BytesPerElement, slicePitch=pitch*a.HeightElements;
                        std::vector<unsigned char> tiled(l.SizeBytes,0xCDu), input(size_t(slicePitch)*a.DepthOrArraySize,0xA5u);
                        CHECK(lt->CopyIntoSubresource(tiled.data(),0,0,input.data(),pitch,slicePitch)==E_NOTIMPL);
                        CHECK(lt->CopyFromSubresource(input.data(),0,0,0,tiled.data(),pitch,slicePitch)==E_NOTIMPL);
                        CHECK(std::all_of(tiled.begin(),tiled.end(),[](unsigned char x){return x==0xCDu;}));
                        CHECK(std::all_of(input.begin(),input.end(),[](unsigned char x){return x==0xA5u;}));
                    }
                    ++tested; if(failed) ++differing;
                    samples+=count; mismatches+=failed;
                    std::printf("XOR dim=%u fmt=%u mode=%u mismatches=%u/%u\n",UINT(dimension),UINT(fmt),mode,failed,count);
                    lt->Release();t->Release();
                }
            }
        }
        // Extra SDK XOR regressions: 3D 64KB_S_X depth >= 128 (z[7] = 0x0100) and
        // 3D 64KB_D_X / 64KB_S_X packed mip tails + odd-depth thick 3D metadata.
        struct ExtraXorSdkCase {
            DXGI_FORMAT fmt;
            UINT w, h, d, mips, mode;
        };
        const ExtraXorSdkCase extraCases[] = {
            {DXGI_FORMAT_R8_UNORM,           16, 16, 130, 1, 25u},
            {DXGI_FORMAT_R16_FLOAT,          16, 16, 130, 1, 25u},
            {DXGI_FORMAT_R8_UNORM,           65, 33,  37, 7, 26u},
            {DXGI_FORMAT_R16_FLOAT,          65, 33,  37, 7, 26u},
            {DXGI_FORMAT_R8G8B8A8_UNORM,     65, 33,  37, 7, 26u},
            {DXGI_FORMAT_R16G16B16A16_FLOAT, 65, 33,  37, 7, 26u},
            {DXGI_FORMAT_R8_UNORM,           16, 16,  16, 5, 26u},
            {DXGI_FORMAT_R8G8B8A8_UNORM,     16, 16,  16, 5, 26u},
            {DXGI_FORMAT_R8_UNORM,           64, 64,  33, 4, 25u},
            {DXGI_FORMAT_R8G8B8A8_UNORM,     64, 64,  33, 4, 25u},
            {DXGI_FORMAT_R8G8B8A8_UNORM,     64, 64,  33, 4, 26u},
        };
        for (const auto& ec : extraCases) {
            XG_RESOURCE_DESC d{XG_RESOURCE_DIMENSION_TEXTURE3D, 0, 0, ec.w, ec.h,
                               static_cast<uint16_t>(ec.d), static_cast<uint16_t>(ec.mips),
                               ec.fmt, 1, 0, 0x100u | ec.mode, 0};
            IXGTextureAddressComputer *t = nullptr, *lt = nullptr;
            CHECK(create(&d, &t) == S_OK && t);
            CHECK(localCreate(&d, &lt) == S_OK && lt);
            XG_RESOURCE_LAYOUT l{}, ll{};
            CHECK(t->GetResourceLayout(&l) == S_OK && lt->GetResourceLayout(&ll) == S_OK);
            CHECK(l.SizeBytes == ll.SizeBytes && l.Plane[0].SliceSizeBytes == ll.Plane[0].SliceSizeBytes);
            CHECK(l.Plane[0].StandardMipCount == ll.Plane[0].StandardMipCount);
            CHECK(l.Plane[0].MipTailMipCount == ll.Plane[0].MipTailMipCount);
            const UINT bpe = l.Plane[0].BytesPerElement;
            UINT failed = 0, count = 0, valid = 0;
            for (UINT m = 0; m < l.MipLevels; ++m) {
                const auto& a = l.Plane[0].MipLayout[m];
                const auto& b = ll.Plane[0].MipLayout[m];
                CHECK(a.OffsetBytes == b.OffsetBytes && a.Slice2DSizeBytes == b.Slice2DSizeBytes &&
                      a.PaddedDepthOrArraySize == b.PaddedDepthOrArraySize && a.SizeBytes == b.SizeBytes &&
                      a.IsMipTail == b.IsMipTail && a.MipTailOffsetElementsX == b.MipTailOffsetElementsX &&
                      a.MipTailOffsetElementsY == b.MipTailOffsetElementsY);
                const UINT zStep = (a.DepthOrArraySize > 64u) ? 31u : 3u;
                for (UINT z = 0; z < a.DepthOrArraySize; z = (z + zStep < a.DepthOrArraySize ? z + zStep : (z + 1u == a.DepthOrArraySize ? a.DepthOrArraySize : a.DepthOrArraySize - 1u))) {
                    for (UINT y = 0; y < a.HeightElements; y += 5u) {
                        for (UINT x = 0; x < a.WidthElements; x += 7u) {
                            const auto ra = t->GetTexelElementOffsetBytes(0, m, x, y, z, 0, nullptr);
                            const auto la = lt->GetTexelElementOffsetBytes(0, m, x, y, z, 0, nullptr);
                            ++count;
                            if (ra != la) ++failed;
                            if (ra == XG_INVALID_OFFSET) { ++invalid; continue; }
                            if (ra == la) {
                                UINT32 p = 99, mm = 99, yy = 99, zz = 99; UINT64 xx = 99;
                                CHECK(lt->GetTexelCoordinate(ra, &p, &mm, &xx, &yy, &zz, nullptr) == S_OK);
                                CHECK(p == 0 && mm == m && xx == x && yy == y && zz == z);
                                ++inverse;
                            }
                            ++valid;
                        }
                    }
                }
            }
            if (valid && !failed && l.SizeBytes <= 2u * 1024u * 1024u) {
                std::vector<unsigned char> tiled(l.SizeBytes, 0xCDu), expected(l.SizeBytes, 0xCDu);
                for (UINT m = 0; m < l.MipLevels; ++m) {
                    const auto& a = l.Plane[0].MipLayout[m];
                    const UINT depth = a.DepthOrArraySize;
                    const UINT pitch = a.WidthElements * bpe + 5u;
                    const UINT slicePitch = pitch * a.HeightElements + 7u;
                    std::vector<unsigned char> input(size_t(slicePitch) * depth, 0xA5u), output(input.size(), 0xA5u);
                    for (UINT z = 0; z < depth; ++z)
                        for (UINT y = 0; y < a.HeightElements; ++y)
                            for (UINT x = 0; x < a.WidthElements; ++x) {
                                const auto addr = t->GetTexelElementOffsetBytes(0, m, x, y, z, 0, nullptr);
                                CHECK(addr != XG_INVALID_OFFSET && addr + bpe <= expected.size());
                                const size_t lin = size_t(z) * slicePitch + size_t(y) * pitch + size_t(x) * bpe;
                                for (UINT b = 0; b < bpe; ++b) input[lin + b] = static_cast<unsigned char>(x * 13u + y * 29u + z * 47u + m * 71u + b * 3u);
                                std::memcpy(expected.data() + addr, input.data() + lin, bpe);
                            }
                    CHECK(lt->CopyIntoSubresource(tiled.data(), 0, m, input.data(), pitch, slicePitch) == S_OK);
                    CHECK(tiled == expected);
                    CHECK(lt->CopyFromSubresource(output.data(), 0, m, 0, tiled.data(), pitch, slicePitch) == S_OK);
                    CHECK(input == output);
                    ++copies;
                }
            }
            ++tested; if (failed) ++differing;
            samples += count; mismatches += failed;
            lt->Release(); t->Release();
        }
        std::printf("XOR parity: %u/%u configurations differ, %u/%u address queries differ; %u SDK-invalid queries, %u inverse checks, %u copy round trips.\n",differing,tested,mismatches,samples,invalid,inverse,copies);
        FreeLibrary(local);FreeLibrary(module);return mismatches || !tested ? 1 : 0;
    }
    if (extended == 2u) {
        UINT addresses = 0;
        for (auto dimension : {XG_RESOURCE_DIMENSION_TEXTURE1D, XG_RESOURCE_DIMENSION_TEXTURE3D}) {
            for (auto size : {std::array<UINT,4>{128,64,1,1}, {258,130,7,3}, {64,32,16,4}}) {
                for (UINT layout : {1u,0x105u,0x109u,0x118u,0x11Bu}) {
                    if (dimension == XG_RESOURCE_DIMENSION_TEXTURE1D && layout != 1u && layout != 0x118u && layout != 0x11Bu) continue;
                    if (dimension == XG_RESOURCE_DIMENSION_TEXTURE3D && (layout == 0x118u || layout == 0x11Bu)) continue;
                    XG_RESOURCE_DESC d{dimension,0,0,size[0],dimension == XG_RESOURCE_DIMENSION_TEXTURE1D ? 1u : size[1],
                        static_cast<uint16_t>(size[2]),static_cast<uint16_t>(size[3]),DXGI_FORMAT_R8G8B8A8_UNORM,1,0,layout,0};
                    IXGTextureAddressComputer *t=nullptr, *lt=nullptr;
                    CHECK(create(&d,&t)==S_OK && t);
                    CHECK(localCreate(&d,&lt)==S_OK && lt);
                    XG_RESOURCE_LAYOUT l{}, ll{};
                    CHECK(t->GetResourceLayout(&l)==S_OK && lt->GetResourceLayout(&ll)==S_OK);
                    CHECK(l.SizeBytes==ll.SizeBytes && l.Plane[0].SliceSizeBytes==ll.Plane[0].SliceSizeBytes);
                    XG_DESCRIPTOR_TEXTURE_VIEW v{}, lv{};
                    CHECK(t->GetTextureViewDescriptor(0,&v)==S_OK && lt->GetTextureViewDescriptor(0,&lv)==S_OK);
                    CHECK(std::memcmp(&v,&lv,sizeof(v))==0);
                    ++comparedViews;
                    for (UINT m=0;m<l.MipLevels;++m) {
                        const auto& a=l.Plane[0].MipLayout[m]; const auto& b=ll.Plane[0].MipLayout[m];
                        CHECK(a.OffsetBytes==b.OffsetBytes && a.PitchBytes==b.PitchBytes);
                        CHECK(a.PaddedDepthOrArraySize==b.PaddedDepthOrArraySize);
                        CHECK(a.MipTailOffsetElementsX==b.MipTailOffsetElementsX && a.MipTailOffsetElementsY==b.MipTailOffsetElementsY);
                        CHECK(t->GetMipLevelOffsetBytes(0,m)==lt->GetMipLevelOffsetBytes(0,m));
                        for (UINT z : {0u,a.DepthOrArraySize-1u}) for (UINT y : {0u,a.HeightElements-1u})
                            for (UINT x : {0u,a.WidthElements-1u}) {
                                const auto addr=t->GetTexelElementOffsetBytes(0,m,x,y,z,0,nullptr);
                                CHECK(addr==lt->GetTexelElementOffsetBytes(0,m,x,y,z,0,nullptr) && addr!=XG_INVALID_OFFSET);
                                UINT32 p=99,mm=99,yy=99,zz=99; UINT64 xx=99;
                                CHECK(lt->GetTexelCoordinate(addr,&p,&mm,&xx,&yy,&zz,nullptr)==S_OK);
                                CHECK(p==0 && mm==m && xx==x && yy==y && zz==z);
                                ++addresses;
                            }
                    }
                    lt->Release(); t->Release();
                }
            }
        }
        std::printf("PASS: %u SDK 1D/3D views and layouts, %u coordinate comparisons.\n",comparedViews,addresses);
        FreeLibrary(local); FreeLibrary(module); return 0;
    }
    if (extended == 3u) {
        for (UINT fmt=1;fmt<=115;++fmt) {
            const auto f=static_cast<DXGI_FORMAT>(fmt);
            // Depth/stencil view-only aliases have distinct plane semantics,
            // not yet implemented by the local resource factory.
            if ((fmt>=19u && fmt<=22u) || fmt==44u || fmt==46u || fmt==47u) continue;
            if (!rdna2::describe(f).bytes && fmt!=103u && fmt!=104u && fmt!=105u && fmt!=110u) continue;
            for (UINT layout : {1u,0x109u}) {
                if (fmt>=103u && layout!=1u) continue; // video tiling not validated
                XG_RESOURCE_DESC d{dim,0,0,128,64,1,1,f,1,0,layout,0};
                IXGTextureAddressComputer *t=nullptr,*lt=nullptr;
                if(FAILED(create(&d,&t))||!t) continue;
                const HRESULT createHr=localCreate(&d,&lt);
                if (FAILED(createHr)||!lt) std::printf("CREATE FAIL fmt=%u layout=%03X hr=%08lX\n",fmt,layout,DWORD(createHr));
                CHECK(createHr==S_OK && lt);
                XG_RESOURCE_LAYOUT l{},ll{};
                CHECK(t->GetResourceLayout(&l)==S_OK && lt->GetResourceLayout(&ll)==S_OK);
                CHECK(l.SizeBytes==ll.SizeBytes && l.Planes==ll.Planes);
                for(UINT p=0;p<l.Planes;++p) {
                    XG_DESCRIPTOR_TEXTURE_VIEW v{},lv{};
                    CHECK(t->GetTextureViewDescriptor(p,&v)==S_OK);
                    HRESULT hr=lt->GetTextureViewDescriptor(p,&lv);
                    if (hr!=S_OK || std::memcmp(&v,&lv,sizeof(v))!=0) std::printf("FAIL fmt=%u layout=%03X p=%u hr=%08lX\n",fmt,layout,p,DWORD(hr));
                    CHECK(hr==S_OK && std::memcmp(&v,&lv,sizeof(v))==0);
                    ++comparedViews;
                }
                t->Release();lt->Release();
            }
        }
        std::printf("PASS: %u SDK format view comparisons.\n",comparedViews);
        FreeLibrary(local);FreeLibrary(module);return 0;
    }
    if (extended) {
        UINT viewFailures = 0, layoutDifferences = 0;
        for (const auto fmt : {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R16_FLOAT,
            DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
            DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_BC1_UNORM,
            DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC6H_UF16,
            DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D32_FLOAT}) {
            for (const auto& size : {std::array<UINT,4>{258,130,2,3}, {128,64,1,1}, {1024,512,4,5}}) {
            for (UINT layout : {1u, 0x101u, 0x105u, 0x106u, 0x109u, 0x10Au, 2u}) {
                XG_RESOURCE_DESC d{dim, 0, 0, size[0], size[1], static_cast<uint16_t>(size[2]), static_cast<uint16_t>(size[3]), fmt, 1, 0, layout, 0};
                IXGTextureAddressComputer* t = nullptr;
                const HRESULT h = create(&d, &t);
                if (FAILED(h) || !t) continue;
                XG_RESOURCE_LAYOUT l{};
                CHECK(t->GetResourceLayout(&l) == S_OK);
                IXGTextureAddressComputer* lt = nullptr;
                CHECK(localCreate(&d, &lt) == S_OK && lt);
                XG_RESOURCE_LAYOUT ll{};
                CHECK(lt->GetResourceLayout(&ll) == S_OK && ll.Planes == l.Planes);
                bool sameLayout = ll.SizeBytes == l.SizeBytes;
                for (UINT p = 0; p < l.Planes; ++p) {
                    XG_DESCRIPTOR_TEXTURE_VIEW v{}, lv{};
                    const HRESULT vh = t->GetTextureViewDescriptor(p, &v);
                    const HRESULT lh = lt->GetTextureViewDescriptor(p, &lv);
                    if (vh != lh || (SUCCEEDED(vh) && std::memcmp(&v, &lv, sizeof(v)) != 0)) {
                        ++viewFailures;
                        std::printf("VIEW FAIL fmt=%u layout=%03X %ux%u p=%u SDK=%08lX local=%08lX\n", UINT(fmt), layout, size[0], size[1], p, DWORD(vh), DWORD(lh));
                        for (auto word : v.Dword) std::printf(" %08X", word);
                        std::puts("");
                        for (auto word : lv.Dword) std::printf(" %08X", word);
                        std::puts("");
                    } else if (SUCCEEDED(vh)) ++comparedViews;
                    const auto& rp = l.Plane[p]; const auto& lp = ll.Plane[p];
                    sameLayout = sameLayout && rp.BaseOffsetBytes == lp.BaseOffsetBytes && rp.SliceSizeBytes == lp.SliceSizeBytes;
                    for (UINT m = 0; m < l.MipLevels; ++m) {
                        const auto& a = rp.MipLayout[m]; const auto& b = lp.MipLayout[m];
                        sameLayout = sameLayout && a.OffsetBytes == b.OffsetBytes && a.PitchBytes == b.PitchBytes &&
                            a.Slice2DSizeBytes == b.Slice2DSizeBytes && a.SizeBytes == b.SizeBytes &&
                            a.PaddedDepthOrArraySize == b.PaddedDepthOrArraySize && a.IsMipTail == b.IsMipTail;
                    }
                }
                if (!sameLayout) {
                    ++layoutDifferences;
                    if (layoutDifferences <= 20) {
                        std::printf("LAYOUT DIFFERENCE fmt=%u layout=%03X %ux%u SDK=%llu local=%llu\n", UINT(fmt), layout, size[0], size[1], l.SizeBytes, ll.SizeBytes);
                        for (UINT p = 0; p < l.Planes; ++p) for (UINT m = 0; m < l.MipLevels; ++m) {
                            const auto& a = l.Plane[p].MipLayout[m]; const auto& b = ll.Plane[p].MipLayout[m];
                            std::printf(" p%u m%u SDK %ux%u pitch=%u off=%llu s2d=%llu sz=%llu padD=%u tail=%u local %ux%u pitch=%u off=%llu s2d=%llu sz=%llu padD=%u tail=%u\n",
                                p,m,a.WidthElements,a.HeightElements,a.PitchBytes,a.OffsetBytes,a.Slice2DSizeBytes,a.SizeBytes,a.PaddedDepthOrArraySize,a.IsMipTail,
                                b.WidthElements,b.HeightElements,b.PitchBytes,b.OffsetBytes,b.Slice2DSizeBytes,b.SizeBytes,b.PaddedDepthOrArraySize,b.IsMipTail);
                        }
                    }
                }
                lt->Release(); t->Release();
            }
            }
        }
        std::printf("SDK view parity: %u passed, %u failed; layout differences: %u resources.\n", comparedViews, viewFailures, layoutDifferences);
        FreeLibrary(local); FreeLibrary(module); return viewFailures || layoutDifferences || !comparedViews ? 1 : 0;
    }
    for (const auto fmt : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_NV12,
                           DXGI_FORMAT_P010, DXGI_FORMAT_P016, DXGI_FORMAT_NV11}) {
        for (const auto& size : {std::array<UINT, 4>{128, 64, 1, 1}, {258, 130, 1, 1}, {128, 64, 2, 1}, {128, 64, 1, 3}, {1024, 512, 4, 5}}) {
        XG_RESOURCE_DESC d{dim, 0, 0, size[0], size[1], static_cast<uint16_t>(size[2]),
                           static_cast<uint16_t>(size[3]), fmt, 1, 0, XG_TEXTURE_LAYOUT_ROW_MAJOR, 0};
        IXGTextureAddressComputer* tex = nullptr;
        const HRESULT hr = create(&d, &tex);
        std::printf("format=%u %ux%u array=%u mips=%u create=%08lX", static_cast<UINT>(fmt),
                    size[0], size[1], size[2], size[3], static_cast<DWORD>(hr));
        if (SUCCEEDED(hr) && tex) {
            XG_RESOURCE_LAYOUT layout{};
            const HRESULT layoutHr = tex->GetResourceLayout(&layout);
            std::printf(" layout=%08lX planes=%u size=%llu", static_cast<DWORD>(layoutHr),
                        layout.Planes, layout.SizeBytes);
            if (SUCCEEDED(layoutHr) && layout.Planes <= 4u) {
                IXGTextureAddressComputer* localTex = nullptr;
                CHECK(localCreate(&d, &localTex) == S_OK && localTex);
                XG_RESOURCE_LAYOUT localLayout{};
                CHECK(localTex->GetResourceLayout(&localLayout) == S_OK);
                CHECK(localLayout.Planes == layout.Planes && localLayout.SizeBytes == layout.SizeBytes);
                for (UINT p = 0; p < layout.Planes; ++p) {
                    const auto& plane = layout.Plane[p];
                    const auto& mip = plane.MipLayout[0];
                    XG_DESCRIPTOR_TEXTURE_VIEW desc{};
                    const HRESULT viewHr = tex->GetTextureViewDescriptor(p, &desc);
                    std::printf(" p%u=%ux%u bpe=%u pitch=%u base=%llu view=%08lX",
                                p, mip.WidthElements, mip.HeightElements, plane.BytesPerElement,
                                mip.PitchBytes, plane.BaseOffsetBytes, static_cast<DWORD>(viewHr));
                    if (SUCCEEDED(viewHr)) {
                        std::printf(" [");
                        for (const auto word : desc.Dword) std::printf(" %08X", word);
                        std::printf(" ]");
                        XG_DESCRIPTOR_TEXTURE_VIEW localView{};
                        CHECK(localTex->GetTextureViewDescriptor(p, &localView) == S_OK);
                        CHECK(std::memcmp(&localView, &desc, sizeof(desc)) == 0);
                        ++comparedViews;
                    }
                    const auto& localPlane = localLayout.Plane[p];
                    CHECK(localPlane.BaseOffsetBytes == plane.BaseOffsetBytes);
                    CHECK(localPlane.BytesPerElement == plane.BytesPerElement);
                    for (UINT level = 0; level < layout.MipLevels; ++level) {
                        const auto& a = localPlane.MipLayout[level];
                        const auto& b = plane.MipLayout[level];
                        CHECK(a.WidthElements == b.WidthElements && a.HeightElements == b.HeightElements);
                        CHECK(a.PitchBytes == b.PitchBytes && a.OffsetBytes == b.OffsetBytes);
                    }
                }
                localTex->Release();
            }
            tex->Release();
        }
        std::puts("");
        }
    }
    std::printf("PASS: %u SDK texture view templates and plane layouts matched.\n", comparedViews);
    FreeLibrary(local);
    FreeLibrary(module);
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--sdk-tiling") == 0) return ProbeSdkLayout();
    if (argc == 2 && std::strcmp(argv[1], "--sdk-probe") == 0) return probeSdk();
    if (argc == 2 && std::strcmp(argv[1], "--sdk-views") == 0) return probeSdk(true);
    if (argc == 2 && std::strcmp(argv[1], "--sdk-dimensions") == 0) return probeSdk(2u);
    if (argc == 2 && std::strcmp(argv[1], "--sdk-formats") == 0) return probeSdk(3u);
    if (argc == 2 && std::strcmp(argv[1], "--sdk-xor") == 0) return probeSdk(4u);
    if (argc == 2 && std::strcmp(argv[1], "--sdk-xor-basis") == 0) return probeSdk(5u);
    if (argc == 2 && std::strcmp(argv[1], "--sdk-xor-volume") == 0) return probeSdk(6u);
    if (argc == 2 && std::strcmp(argv[1], "--sdk-patterns") == 0) return probeSdk(7u);
    if (argc == 2 && std::strcmp(argv[1], "--sdk-ordinary") == 0) return probeSdk(8u);
    verifyPatternBijectionsAnd3DEquations();
    verifyLayoutCoreAndTransferBoundaries();

    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    CHECK(length && length < MAX_PATH);
    wchar_t* name = std::wcsrchr(path, L'\\');
    CHECK(name && wcscpy_s(name + 1, static_cast<size_t>(path + MAX_PATH - name - 1), L"xg_xs.dll") == 0);
    const auto module = LoadLibraryW(path);
    CHECK(module);
    const Create create = resolve<Create>(module, "XGCreateTextureComputer");
    const Suggest suggest = resolve<Suggest>(module, "XGSuggestSwizzleMode");
    CHECK(create(nullptr, nullptr) == E_POINTER);
    constexpr auto dim = XG_RESOURCE_DIMENSION_TEXTURE2D;
    constexpr auto rgba = DXGI_FORMAT_R8G8B8A8_UNORM;
    const auto checkSuggestion = [&](UINT width, UINT height, DXGI_FORMAT fmt, UINT samples, UINT bind, XG_SWIZZLE_MODE expected) {
        XG_RESOURCE_DESC desc{dim, 0, 0, width, height, 1, 1, fmt, samples, 0, 0, bind};
        UINT encoded = 0;
        CHECK(suggest(&desc, 0, &encoded) == S_OK);
        CHECK(encoded == (0x100u | expected));
        UINT encodedPerf = 0;
        CHECK(suggest(&desc, XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_PERFORMANCE, &encodedPerf) == S_OK);
        CHECK(encodedPerf == encoded);
        if (samples == 1) {
            IXGTextureAddressComputer* texture = nullptr;
            CHECK(create(&desc, &texture) == S_OK);
            XG_RESOURCE_LAYOUT layout{};
            CHECK(texture->GetResourceLayout(&layout) == S_OK);
            CHECK(layout.BaseAlignmentBytes == (expected == XG_SWIZZLE_MODE_LINEAR ? 256u :
                                                (expected == XG_SWIZZLE_MODE_4KB_S || expected == XG_SWIZZLE_MODE_4KB_D) ? 4096u : 65536u));
            CHECK(texture->Release() == 0);
        }
    };
    checkSuggestion(8, 8, rgba, 1, 8, XG_SWIZZLE_MODE_LINEAR);
    checkSuggestion(32, 32, rgba, 1, 8, XG_SWIZZLE_MODE_4KB_S);
    checkSuggestion(16, 16, DXGI_FORMAT_BC1_UNORM, 1, 8, XG_SWIZZLE_MODE_4KB_S);
    checkSuggestion(32, 32, DXGI_FORMAT_BC7_UNORM, 1, 8, XG_SWIZZLE_MODE_4KB_S);
    checkSuggestion(128, 128, rgba, 1, 8, XG_SWIZZLE_MODE_64KB_D);
    checkSuggestion(128, 128, rgba, 4, 8, XG_SWIZZLE_MODE_LINEAR);
    checkSuggestion(128, 128, rgba, 1, 0x40, XG_SWIZZLE_MODE_LINEAR);
    // GDKX 261000 XGSuggestSwizzleMode flags regression (PERFORMANCE=1, MEMORY_FOOTPRINT=2, invalid=3).
    {
        XG_RESOURCE_DESC d128{dim, 0, 0, 128, 128, 1, 1, rgba, 1, 0, 0, 0};
        UINT modeMem = 0;
        CHECK(suggest(&d128, XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_MEMORY_FOOTPRINT, &modeMem) == S_OK);
        CHECK(modeMem == (0x100u | XG_SWIZZLE_MODE_4KB_S));
        CHECK(suggest(&d128, 3u, &modeMem) == E_INVALIDARG);
        XG_RESOURCE_DESC d512{dim, 0, 0, 512, 512, 1, 1, rgba, 1, 0, 0, 0};
        CHECK(suggest(&d512, XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_MEMORY_FOOTPRINT, &modeMem) == S_OK);
        CHECK(modeMem == (0x100u | XG_SWIZZLE_MODE_64KB_D));
        XG_RESOURCE_DESC d16{dim, 0, 0, 16, 16, 1, 1, rgba, 1, 0, 0, 0};
        CHECK(suggest(&d16, XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_MEMORY_FOOTPRINT, &modeMem) == S_OK);
        CHECK(modeMem == (0x100u | XG_SWIZZLE_MODE_256B_D));
        XG_RESOURCE_DESC dTiled{dim, 0, 0, 128, 128, 1, 1, rgba, 1, 0, XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE, 0};
        CHECK(suggest(&dTiled, XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_MEMORY_FOOTPRINT, &modeMem) == S_OK);
        CHECK(modeMem == (0x100u | XG_SWIZZLE_MODE_64KB_D));
        IXGTextureAddressComputer* tiledTex = nullptr;
        CHECK(create(&dTiled, &tiledTex) == S_OK && tiledTex);
        CHECK(tiledTex->IsTiledResource());
        CHECK(tiledTex->Release() == 0);
        XG_RESOURCE_DESC dDepth{dim, 0, 0, 256, 256, 1, 1, DXGI_FORMAT_D32_FLOAT, 1, 0, 0, XG12_RESOURCE_MISC_ALLOW_DEPTH_STENCIL};
        UINT modeDepth = 0;
        CHECK(suggest(&dDepth, XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_PERFORMANCE, &modeDepth) == S_OK);
        CHECK(modeDepth == (0x100u | XG_SWIZZLE_MODE_64KB_Z));
        XG_RESOURCE_DESC d3d{XG_RESOURCE_DIMENSION_TEXTURE3D, 0, 0, 32, 32, 16, 1, rgba, 1, 0, 0, 0};
        UINT mode3d = 0;
        CHECK(suggest(&d3d, XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_PERFORMANCE, &mode3d) == S_OK);
        CHECK(mode3d == (0x100u | XG_SWIZZLE_MODE_64KB_S));
        CHECK(suggest(&d3d, XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_MEMORY_FOOTPRINT, &mode3d) == S_OK);
        CHECK(mode3d == (0x100u | XG_SWIZZLE_MODE_4KB_S));
        // Size products at the dimension guards must not wrap in 32 bits:
        // 16384*16384*16 and 16384*16384*2048*1 both exceed 2^32.
        XG_RESOURCE_DESC dHuge{dim, 0, 0, 16384, 16384, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 0, 0, 0};
        CHECK(suggest(&dHuge, 0, &modeMem) == S_OK);
        CHECK(modeMem == (0x100u | XG_SWIZZLE_MODE_64KB_D));
        XG_RESOURCE_DESC dHuge3d{XG_RESOURCE_DIMENSION_TEXTURE3D, 0, 0, 16384, 16384, 2048, 1, DXGI_FORMAT_R8_UNORM, 1, 0, 0, 0};
        CHECK(suggest(&dHuge3d, 0, &modeMem) == S_OK);
        CHECK(modeMem == (0x100u | XG_SWIZZLE_MODE_64KB_S));
    }
    // Gen9 SDK row-major video reference cases, independently checked on each plane.
    {
        struct VideoCase { DXGI_FORMAT format; UINT width, height, slices, pitch; UINT64 uvBase, total; UINT uvPitch = 0; UINT mips = 1; };
        constexpr VideoCase cases[] = {
            {DXGI_FORMAT_NV12, 128, 64, 1, 256, 16384, 24576},
            {DXGI_FORMAT_NV12, 258, 130, 1, 512, 66560, 99840},
            {DXGI_FORMAT_NV12, 128, 64, 2, 256, 32768, 49152},
            {DXGI_FORMAT_P010, 128, 64, 1, 256, 16384, 24576},
            {DXGI_FORMAT_P010, 258, 130, 1, 768, 99840, 149760},
            {DXGI_FORMAT_P010, 128, 64, 2, 256, 32768, 49152},
            {DXGI_FORMAT_NV12, 128, 64, 1, 256, 28672, 43008, 256, 3},
            {DXGI_FORMAT_P010, 128, 64, 1, 256, 28672, 43008, 256, 3},
            {DXGI_FORMAT_P016, 128, 64, 1, 256, 16384, 49152, 512},
            {DXGI_FORMAT_P016, 258, 130, 1, 768, 99840, 266240, 1280},
            {DXGI_FORMAT_P016, 128, 64, 2, 256, 32768, 98304, 512},
            {DXGI_FORMAT_P016, 128, 64, 1, 256, 28672, 73728, 512, 3},
            {DXGI_FORMAT_NV11, 128, 64, 1, 256, 16384, 32768, 256},
            {DXGI_FORMAT_NV11, 258, 130, 1, 512, 66560, 166400, 768},
            {DXGI_FORMAT_NV11, 128, 64, 2, 256, 32768, 65536, 256},
            {DXGI_FORMAT_NV11, 128, 64, 1, 256, 28672, 57344, 256, 3},
        };
        for (const auto& c : cases) {
            XG_RESOURCE_DESC d{dim, 0, 0, c.width, c.height, static_cast<uint16_t>(c.slices),
                               static_cast<uint16_t>(c.mips), c.format, 1, 0, XG_TEXTURE_LAYOUT_ROW_MAJOR, 0};
            IXGTextureAddressComputer* tex = nullptr;
            CHECK(create(&d, &tex) == S_OK && tex);
            XG_RESOURCE_LAYOUT layout{};
            CHECK(tex->GetResourceLayout(&layout) == S_OK);
            CHECK(layout.Planes == 2u && layout.SizeBytes == c.total);
            CHECK(layout.Plane[0].Usage == XG_PLANE_USAGE_LUMA);
            CHECK(layout.Plane[1].Usage == XG_PLANE_USAGE_CHROMA);
            CHECK(layout.Plane[1].BaseOffsetBytes == c.uvBase);
            std::vector<unsigned char> tiled(static_cast<size_t>(layout.SizeBytes), 0xCDu);
            for (UINT p = 0; p < 2u; ++p) {
                const auto& plane = layout.Plane[p];
                const bool subsampled = c.format == DXGI_FORMAT_NV12 || c.format == DXGI_FORMAT_P010;
                const UINT bpe = ((c.format == DXGI_FORMAT_NV12 || c.format == DXGI_FORMAT_NV11) ? 1u : 2u) << p;
                CHECK(plane.BytesPerElement == bpe);
                CHECK(plane.MipLayout[0].PitchBytes == (p && c.uvPitch ? c.uvPitch : c.pitch));
                for (UINT level = 0; level < c.mips; ++level) {
                const auto& mip = plane.MipLayout[level];
                const UINT shift = level + (subsampled ? p : 0u);
                CHECK(mip.WidthElements == (std::max)(1u, c.width >> shift));
                CHECK(mip.HeightElements == (std::max)(1u, c.height >> shift));
                const UINT pitch = mip.WidthElements * bpe;
                const UINT bytes = pitch * mip.HeightElements;
                for (UINT slice = 0; slice < c.slices; ++slice) {
                    std::vector<unsigned char> input(bytes), output(bytes);
                    for (size_t i = 0; i < input.size(); ++i)
                        input[i] = static_cast<unsigned char>((i * 17u + p * 71u + slice * 31u) & 255u);
                    const UINT sub = slice * c.mips + level;
                    CHECK(tex->CopyIntoSubresource(tiled.data(), p, sub, input.data(), pitch, bytes) == S_OK);
                    const UINT x = mip.WidthElements - 1u, y = mip.HeightElements - 1u;
                    const UINT64 expected = plane.BaseOffsetBytes + slice * plane.SliceSizeBytes + mip.OffsetBytes +
                                            UINT64(y) * mip.PitchBytes + UINT64(x) * bpe;
                    CHECK(tex->GetTexelElementOffsetBytes(p, level, x, y, slice, 0, nullptr) == expected);
                    UINT32 fp = ~0u, fy = ~0u, fs = ~0u;
                    UINT64 fx = ~0ull;
                    CHECK(tex->GetTexelCoordinate(expected, &fp, nullptr, &fx, &fy, &fs, nullptr) == S_OK);
                    CHECK(fp == p && fx == x && fy == y && fs == slice);
                    CHECK(tex->CopyFromSubresource(output.data(), p, sub, 0, tiled.data(), pitch, bytes) == S_OK);
                    CHECK(output == input);
                }
                }
            }
            CHECK(tex->Release() == 0);
        }
        XG_RESOURCE_DESC unsupported{dim, 0, 0, 128, 64, 1, 1, DXGI_FORMAT_NV12, 1, 0,
                                    0x100u | XG_SWIZZLE_MODE_64KB_D, 0};
        IXGTextureAddressComputer* tex = nullptr;
        CHECK(create(&unsupported, &tex) == E_NOTIMPL && !tex);
        unsupported.EncodedSwizzle = XG_TEXTURE_LAYOUT_ROW_MAJOR;
        unsupported.Width = 127;
        CHECK(create(&unsupported, &tex) == E_NOTIMPL && !tex);
        std::puts("PASS: NV12/P010/P016/NV11 row-major plane layouts, mip/array addressing and copies.");
    }
    // NPOT mip storage uses ceil dimensions, while copy bounds use floor
    // dimensions. A tightly packed caller buffer must not include pad rows.
    {
        XG_RESOURCE_DESC d{dim, 0, 0, 1024, 130, 2, 3, rgba, 1, 0, XG_TEXTURE_LAYOUT_ROW_MAJOR, 0};
        IXGTextureAddressComputer* tex = nullptr;
        CHECK(create(&d, &tex) == S_OK && tex);
        XG_RESOURCE_LAYOUT l{};
        CHECK(tex->GetResourceLayout(&l) == S_OK);
        const auto& mip = l.Plane[0].MipLayout[2];
        CHECK(mip.WidthElements == 256u && mip.HeightElements == 32u);
        CHECK(mip.PitchBytes == 1024u && mip.PaddedHeightElements == 33u);
        CHECK(mip.Slice2DSizeBytes == 33792u);
        const size_t bytes = 32768u;
        std::vector<unsigned char> input(bytes + 1024u, 0xA5u), output(bytes + 1024u, 0xCCu);
        std::fill_n(input.begin(), bytes, static_cast<unsigned char>(0x31u));
        std::vector<unsigned char> storage(l.SizeBytes, 0xCDu);
        CHECK(tex->CopyIntoSubresource(storage.data(), 0, 5, input.data(), 1024, static_cast<UINT>(bytes)) == S_OK);
        const size_t base = l.Plane[0].SliceSizeBytes + mip.OffsetBytes;
        for (size_t i = 0; i < bytes; ++i) CHECK(storage[base+i] == 0x31u);
        for (size_t i = bytes; i < bytes+1024u; ++i) CHECK(storage[base+i] == 0xCDu);
        CHECK(tex->CopyFromSubresource(output.data(), 0, 5, 0, storage.data(), 1024, static_cast<UINT>(bytes)) == S_OK);
        for (size_t i = 0; i < bytes; ++i) CHECK(output[i] == 0x31u);
        for (size_t i = bytes; i < output.size(); ++i) CHECK(output[i] == 0xCCu);
        CHECK(tex->Release() == 0);
        std::puts("PASS: NPOT linear mip padding and tight-copy guard bytes.");
    }
    constexpr XG_SWIZZLE_MODE modes[]{
        XG_SWIZZLE_MODE_LINEAR, XG_SWIZZLE_MODE_4KB_S, XG_SWIZZLE_MODE_4KB_D,
        XG_SWIZZLE_MODE_64KB_S, XG_SWIZZLE_MODE_64KB_D
    };
    for (auto mode : modes) {
        for (const auto& format : formats) {
            roundTrip(create, format, mode, 1024, 512, 1, 1);
            roundTrip(create, format, mode, 521, 269, 10, 2);
        }
    }
    const FormatCase rgba1D{rgba, 4, 1, 0, 0, 0, 0};
    roundTrip(create, rgba1D, XG_SWIZZLE_MODE_LINEAR, 521, 1, 10, 2, XG_RESOURCE_DIMENSION_TEXTURE1D);
    for (auto format : {DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R32_FLOAT}) {
        XG_RESOURCE_DESC liveDesc{dim, 0, 0, 1, 1, 1, 1, format, 1, 0, 0x100, 0};
        IXGTextureAddressComputer* liveTexture = nullptr;
        CHECK(create(&liveDesc, &liveTexture) == S_OK && liveTexture);
        std::vector<unsigned char> tiledPixel(liveTexture->GetResourceSizeBytes());
        const unsigned char pixel[]{0x01, 0x7f, 0x80, 0xff};
        CHECK(liveTexture->CopyIntoSubresource(tiledPixel.data(), 0, 0, pixel, 4, 0x1000) == S_OK);
        CHECK(std::memcmp(tiledPixel.data(), pixel, sizeof(pixel)) == 0);
        CHECK(liveTexture->Release() == 0);
    }
    checkVolume(create, 1, 1, 1, 1, 4, 0x1000);
    checkVolume(create, 3, 2, 5, 3, 20, 64);

    // Live game regression: 2x2 R32G32B32A32_FLOAT with XG_SWIZZLE_MODE_256B_D (0x102)
    // plus verified 256B_D/256B_S round-trip across all 5 element sizes (1B..16B).
    {
        const DXGI_FORMAT bpeFormats[] = {
            DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
            DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT
        };
        for (auto swizzle : {XG_SWIZZLE_MODE_256B_S, XG_SWIZZLE_MODE_256B_D}) {
            for (auto fmt : bpeFormats) {
                XG_RESOURCE_DESC d{dim, 0, 0, 2, 2, 1, 1, fmt, 1, 0, 0x100u | swizzle, 4};
                IXGTextureAddressComputer* tex = nullptr;
                CHECK(create(&d, &tex) == S_OK && tex);
                XG_RESOURCE_LAYOUT layout{};
                CHECK(tex->GetResourceLayout(&layout) == S_OK);
                CHECK(layout.BaseAlignmentBytes == 256u && layout.SizeBytes == 256u);
                const UINT bpe = layout.Plane[0].BytesPerElement;
                const UINT pitch = 2u * bpe;
                std::vector<unsigned char> src(pitch * 2u);
                for (size_t i = 0; i < src.size(); ++i) src[i] = static_cast<unsigned char>(0xA0u + i);
                std::vector<unsigned char> tiled(layout.SizeBytes, 0xCCu);
                std::vector<unsigned char> dst(src.size(), 0x00u);
                CHECK(tex->CopyIntoSubresource(tiled.data(), 0, 0, src.data(), pitch, static_cast<UINT>(src.size())) == S_OK);
                CHECK(tex->CopyFromSubresource(dst.data(), 0, 0, 0, tiled.data(), pitch, static_cast<UINT>(src.size())) == S_OK);
                CHECK(dst == src);
                CHECK(tex->Release() == 0);
            }
        }
    }
    // Unsupported swizzles must not alias a supported equation. Metadata-only
    // objects preserve queries, but cannot read/write or report texel addresses.
    {
        const auto rejectMode = [&](XG_RESOURCE_DIMENSION dimension, UINT mode, DXGI_FORMAT fmt) {
            XG_RESOURCE_DESC d{dimension,0,0,64,dimension==XG_RESOURCE_DIMENSION_TEXTURE1D?1u:32u,4,1,fmt,1,0,0x100u|mode,0};
            IXGTextureAddressComputer* t=reinterpret_cast<IXGTextureAddressComputer*>(1);
            CHECK(create(&d,&t)==E_NOTIMPL && !t);
        };
        for (UINT mode : {3u,7u,11u,12u,13u,14u,15u,16u,19u,20u,23u,28u,29u,30u,31u}) {
            rejectMode(dim,mode,rgba);
            rejectMode(XG_RESOURCE_DIMENSION_TEXTURE1D,mode,rgba);
        }
        for (UINT mode : {2u,3u,4u,6u,7u,8u,10u,11u,18u,22u})
            rejectMode(XG_RESOURCE_DIMENSION_TEXTURE3D,mode,rgba);
        rejectMode(dim,24u,DXGI_FORMAT_R32G32B32A32_FLOAT);
        rejectMode(XG_RESOURCE_DIMENSION_TEXTURE1D,24u,DXGI_FORMAT_R32G32B32A32_FLOAT);
        for (const auto dimension : {XG_RESOURCE_DIMENSION_TEXTURE2D,XG_RESOURCE_DIMENSION_TEXTURE3D}) {
            for (UINT mode : {4u,8u,26u}) {
                const bool vol=dimension==XG_RESOURCE_DIMENSION_TEXTURE3D;
                if (!(!vol&&(mode==4u||mode==8u)) && !(vol&&mode==26u)) continue;
                const DXGI_FORMAT fmt=vol?DXGI_FORMAT_R16G16B16A16_FLOAT:rgba;
                XG_RESOURCE_DESC d{dimension,0,0,64,32u,4,1,fmt,1,0,0x100u|mode,0};
                IXGTextureAddressComputer* t=nullptr;
                CHECK(create(&d,&t)==S_OK && t);
                XG_RESOURCE_LAYOUT l{}; CHECK(t->GetResourceLayout(&l)==S_OK && l.SizeBytes>0);
                CHECK(t->GetTexelElementOffsetBytes(0,0,0,0,0,0,nullptr)==XG_INVALID_OFFSET);
                CHECK(t->GetTexelCoordinate(0,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr)==E_NOTIMPL);
                const UINT pitch=64u*l.Plane[0].BytesPerElement, slicePitch=pitch*d.Height;
                std::vector<unsigned char> tiled(l.SizeBytes,0xCDu), linear(size_t(slicePitch)*(vol?4u:1u),0xA5u);
                CHECK(t->CopyIntoSubresource(tiled.data(),0,0,linear.data(),pitch,slicePitch)==E_NOTIMPL);
                CHECK(t->CopyFromSubresource(linear.data(),0,0,0,tiled.data(),pitch,slicePitch)==E_NOTIMPL);
                CHECK(std::all_of(tiled.begin(),tiled.end(),[](unsigned char x){return x==0xCDu;}));
                CHECK(std::all_of(linear.begin(),linear.end(),[](unsigned char x){return x==0xA5u;}));
                t->Release();
            }
        }
        std::puts("PASS: unsupported swizzles reject creation or preserve metadata only, without touching copy buffers.");
    }
    // Tiled TEXTURE1D parity vs thin TEXTURE2D (H=1) across Standard + XOR swizzles,
    // multi-mip arrays, mip-tails, view descriptors, pattern info, and copy round-trips.
    {
        const XG_SWIZZLE_MODE tiled1dModes[] = {
            XG_SWIZZLE_MODE_256B_S, XG_SWIZZLE_MODE_256B_D,
            XG_SWIZZLE_MODE_4KB_S, XG_SWIZZLE_MODE_4KB_D,
            XG_SWIZZLE_MODE_64KB_S, XG_SWIZZLE_MODE_64KB_D,
            XG_SWIZZLE_MODE_64KB_S_T, XG_SWIZZLE_MODE_64KB_D_T,
            XG_SWIZZLE_MODE_4KB_S_X, XG_SWIZZLE_MODE_4KB_D_X,
            XG_SWIZZLE_MODE_64KB_Z_X, XG_SWIZZLE_MODE_64KB_S_X,
            XG_SWIZZLE_MODE_64KB_D_X, XG_SWIZZLE_MODE_64KB_R_X,
        };
        const DXGI_FORMAT tiled1dFormats[] = {
            DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
            DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
        };
        UINT tiled1dCases = 0u;
        for (auto mode : tiled1dModes) {
            for (auto fmt : tiled1dFormats) {
                if (mode == XG_SWIZZLE_MODE_64KB_Z_X && fmt == DXGI_FORMAT_R32G32B32A32_FLOAT) continue;
                XG_RESOURCE_DESC d1{XG_RESOURCE_DIMENSION_TEXTURE1D, 0, 0, 257, 1, 4, 6, fmt, 1, 0, 0x100u | mode, 0};
                XG_RESOURCE_DESC d2{XG_RESOURCE_DIMENSION_TEXTURE2D, 0, 0, 257, 1, 4, 6, fmt, 1, 0, 0x100u | mode, 0};
                IXGTextureAddressComputer *t1 = nullptr, *t2 = nullptr;
                CHECK(create(&d1, &t1) == S_OK && t1);
                CHECK(create(&d2, &t2) == S_OK && t2);
                XG_RESOURCE_LAYOUT l1{}, l2{};
                CHECK(t1->GetResourceLayout(&l1) == S_OK && t2->GetResourceLayout(&l2) == S_OK);
                CHECK(l1.Dimension == XG_RESOURCE_DIMENSION_TEXTURE1D);
                CHECK(l1.SizeBytes == l2.SizeBytes && l1.BaseAlignmentBytes == l2.BaseAlignmentBytes);
                CHECK(l1.Plane[0].SliceSizeBytes == l2.Plane[0].SliceSizeBytes);
                CHECK(l1.Plane[0].StandardMipCount == l2.Plane[0].StandardMipCount);
                CHECK(l1.Plane[0].MipTailMipCount == l2.Plane[0].MipTailMipCount);
                XG_SWIZZLE_PATTERN_INFO p1{}, p2{};
                CHECK(t1->GetSwizzlePatternInfo(0, &p1) == S_OK && t2->GetSwizzlePatternInfo(0, &p2) == S_OK);
                CHECK(p1.EquationIndex == UINT32_MAX);
                CHECK(p1.BlockWidth == p2.BlockWidth && p1.BlockHeight == p2.BlockHeight && p1.BlockSlices == p2.BlockSlices);
                XG_DESCRIPTOR_TEXTURE_VIEW v1{}, v2{};
                const HRESULT vh1 = t1->GetTextureViewDescriptor(0, &v1);
                const HRESULT vh2 = t2->GetTextureViewDescriptor(0, &v2);
                CHECK(vh1 == vh2);
                if (mode != XG_SWIZZLE_MODE_256B_D) {
                    CHECK(vh1 == S_OK);
                    CHECK((v1.Dword[3] & 0xF0000000u) == 0xC0000000u);
                    CHECK((v2.Dword[3] & 0xF0000000u) == 0xD0000000u);
                    v2.Dword[3] = (v2.Dword[3] & 0x0FFFFFFFu) | 0xC0000000u;
                    CHECK(std::memcmp(&v1, &v2, sizeof(v1)) == 0);
                }
                const UINT bpe = l1.Plane[0].BytesPerElement;
                std::vector<unsigned char> tiled1(l1.SizeBytes, 0xCCu), tiled2(l2.SizeBytes, 0xCCu);
                for (UINT m = 0u; m < l1.MipLevels; ++m) {
                    const auto& m1 = l1.Plane[0].MipLayout[m];
                    const auto& m2 = l2.Plane[0].MipLayout[m];
                    CHECK(m1.OffsetBytes == m2.OffsetBytes && m1.PitchBytes == m2.PitchBytes &&
                          m1.IsMipTail == m2.IsMipTail &&
                          m1.MipTailOffsetElementsX == m2.MipTailOffsetElementsX &&
                          m1.MipTailOffsetElementsY == m2.MipTailOffsetElementsY);
                    CHECK(t1->GetMipLevelOffsetBytes(0, m) == t2->GetMipLevelOffsetBytes(0, m));
                    const UINT rowPitch = m1.WidthElements * bpe + 5u;
                    for (UINT s = 0u; s < 4u; ++s) {
                        std::vector<unsigned char> in(rowPitch, 0xA5u), out(rowPitch, 0xA5u);
                        for (UINT x = 0u; x < m1.WidthElements; ++x) {
                            const auto a1 = t1->GetTexelElementOffsetBytes(0, m, x, 0, s, 0, nullptr);
                            const auto a2 = t2->GetTexelElementOffsetBytes(0, m, x, 0, s, 0, nullptr);
                            CHECK(a1 != XG_INVALID_OFFSET && a1 == a2 && a1 + bpe <= l1.SizeBytes);
                            if (x == 0u || x == m1.WidthElements - 1u || (x & 31u) == 13u) {
                                UINT32 fp = 99u, fm = 99u, fy = 99u, fs = 99u;
                                UINT64 fx = 99u;
                                CHECK(t1->GetTexelCoordinate(a1, &fp, &fm, &fx, &fy, &fs, nullptr) == S_OK);
                                CHECK(fp == 0u && fm == m && fx == x && fy == 0u && fs == s);
                            }
                            for (UINT b = 0u; b < bpe; ++b) {
                                in[size_t(x) * bpe + b] = static_cast<unsigned char>((m * 37u + s * 19u + x * 7u + b * 3u) & 0xFFu);
                            }
                        }
                        const UINT sub = m + s * l1.MipLevels;
                        CHECK(t1->CopyIntoSubresource(tiled1.data(), 0, sub, in.data(), rowPitch, rowPitch) == S_OK);
                        CHECK(t2->CopyIntoSubresource(tiled2.data(), 0, sub, in.data(), rowPitch, rowPitch) == S_OK);
                        CHECK(t1->CopyFromSubresource(out.data(), 0, sub, 0, tiled1.data(), rowPitch, rowPitch) == S_OK);
                        CHECK(out == in);
                    }
                }
                CHECK(tiled1 == tiled2);
                CHECK(t1->Release() == 0 && t2->Release() == 0);
                ++tiled1dCases;
            }
        }
        std::printf("PASS: %u tiled TEXTURE1D cases match thin TEXTURE2D (H=1) layout, views, addresses, and copies.\n", tiled1dCases);
    }
    // Thin 3D volume XOR tail-mip metadata & round-trip regression (64KB_Z_X / 64KB_R_X).
    // GDKX 261000 reports PaddedDepthOrArraySize == 1 and SizeBytes == 65536 for thin 3D tail mips.
    {
        struct ThinVolCase { XG_SWIZZLE_MODE mode; DXGI_FORMAT fmt; };
        const ThinVolCase thinCases[] = {
            {XG_SWIZZLE_MODE_64KB_Z_X, DXGI_FORMAT_R8_UNORM},
            {XG_SWIZZLE_MODE_64KB_Z_X, DXGI_FORMAT_R8G8B8A8_UNORM},
            {XG_SWIZZLE_MODE_64KB_R_X, DXGI_FORMAT_R8_UNORM},
            {XG_SWIZZLE_MODE_64KB_R_X, DXGI_FORMAT_R8G8B8A8_UNORM},
            {XG_SWIZZLE_MODE_64KB_R_X, DXGI_FORMAT_R32G32B32A32_FLOAT},
        };
        for (const auto& tc : thinCases) {
            XG_RESOURCE_DESC d{XG_RESOURCE_DIMENSION_TEXTURE3D, 0, 0, 257, 129, 17, 6,
                               tc.fmt, 1, 0, 0x100u | tc.mode, 0};
            IXGTextureAddressComputer* tex = nullptr;
            CHECK(create(&d, &tex) == S_OK && tex);
            XG_RESOURCE_LAYOUT l{};
            CHECK(tex->GetResourceLayout(&l) == S_OK);
            CHECK(l.Plane[0].MipTailMipCount > 0u);
            const UINT bpe = l.Plane[0].BytesPerElement;
            std::vector<unsigned char> tiled(l.SizeBytes, 0xCCu);
            for (UINT m = l.Plane[0].StandardMipCount; m < l.MipLevels; ++m) {
                const auto& mip = l.Plane[0].MipLayout[m];
                CHECK(mip.IsMipTail == 1u);
                CHECK(mip.OffsetBytes == 0u);
                CHECK(mip.PaddedDepthOrArraySize == 1u);
                CHECK(mip.Slice2DSizeBytes == 65536u);
                CHECK(mip.SizeBytes == 65536u);
                const UINT depth = mip.DepthOrArraySize;
                const UINT rowPitch = mip.WidthElements * bpe + 3u;
                const UINT slicePitch = rowPitch * mip.HeightElements + 5u;
                std::vector<unsigned char> in(size_t(slicePitch) * depth, 0xA5u);
                std::vector<unsigned char> out(in.size(), 0xA5u);
                for (UINT z = 0u; z < depth; ++z) {
                    for (UINT y = 0u; y < mip.HeightElements; ++y) {
                        for (UINT x = 0u; x < mip.WidthElements; ++x) {
                            for (UINT b = 0u; b < bpe; ++b) {
                                in[size_t(z) * slicePitch + size_t(y) * rowPitch + size_t(x) * bpe + b] =
                                    static_cast<unsigned char>((m * 43u + z * 19u + y * 7u + x * 5u + b) & 0xFFu);
                            }
                        }
                    }
                }
                CHECK(tex->CopyIntoSubresource(tiled.data(), 0, m, in.data(), rowPitch, slicePitch) == S_OK);
                CHECK(tex->CopyFromSubresource(out.data(), 0, m, 0, tiled.data(), rowPitch, slicePitch) == S_OK);
                CHECK(out == in);
                const UINT64 off = tex->GetTexelElementOffsetBytes(0, m, mip.WidthElements - 1u, mip.HeightElements - 1u, depth - 1u, 0, nullptr);
                CHECK(off != XG_INVALID_OFFSET && off + bpe <= l.SizeBytes);
                UINT32 fm = 99u, fy = 99u, fz = 99u;
                UINT64 fx = 99u;
                CHECK(tex->GetTexelCoordinate(off, nullptr, &fm, &fx, &fy, &fz, nullptr) == S_OK);
                CHECK(fm == m && fx == mip.WidthElements - 1u && fy == mip.HeightElements - 1u && fz == depth - 1u);
            }
            CHECK(tex->Release() == 0);
        }
        std::puts("PASS: thin 3D volume (64KB_Z_X / 64KB_R_X) tail-mip metadata and copy/inverse parity.");
    }
    // Live game regression: 64x64x64 R16G16B16A16_FLOAT TEXTURE3D with XG_SWIZZLE_MODE_4KB_S (0x105)
    // plus tiled 3D round-trip across 256B_S / 4KB_S / 64KB_S and non-multiple-of-tile mipmapped volumes.
    {
        XG_RESOURCE_DESC live3d{XG_RESOURCE_DIMENSION_TEXTURE3D, 0, 0, 64, 64, 64, 1,
                                DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 0, 0x100u | XG_SWIZZLE_MODE_4KB_S, 0x300004};
        IXGTextureAddressComputer* tex3d = nullptr;
        CHECK(create(&live3d, &tex3d) == S_OK && tex3d);
        XG_RESOURCE_LAYOUT layout{};
        CHECK(tex3d->GetResourceLayout(&layout) == S_OK);
        CHECK(layout.BaseAlignmentBytes == 4096u && layout.SizeBytes == 64ull * 64ull * 64ull * 8ull);
        // Verify voxel offsets against RDNA2 3D SW_4KB_S 8B equation [x0,z0,y0,x1,z1,y1,x2,z2,y2].
        for (UINT z = 0u; z < 8u; ++z) {
            for (UINT y = 0u; y < 8u; ++y) {
                for (UINT x = 0u; x < 8u; ++x) {
                    const UINT expectedInner =
                        (((x >> 0) & 1u) << 0) | (((z >> 0) & 1u) << 1) | (((y >> 0) & 1u) << 2) |
                        (((x >> 1) & 1u) << 3) | (((z >> 1) & 1u) << 4) | (((y >> 1) & 1u) << 5) |
                        (((x >> 2) & 1u) << 6) | (((z >> 2) & 1u) << 7) | (((y >> 2) & 1u) << 8);
                    CHECK(tex3d->GetTexelElementOffsetBytes(0, 0, x, y, z, 0, nullptr) == size_t(expectedInner) * 8u);
                }
            }
        }
        {
            const UINT x = 19u, y = 27u, z = 45u;
            const size_t tileId = (size_t(z / 8u) * 8u + size_t(y / 8u)) * 8u + size_t(x / 8u);
            const UINT mx = x % 8u, my = y % 8u, mz = z % 8u;
            const UINT inner =
                (((mx >> 0) & 1u) << 0) | (((mz >> 0) & 1u) << 1) | (((my >> 0) & 1u) << 2) |
                (((mx >> 1) & 1u) << 3) | (((mz >> 1) & 1u) << 4) | (((my >> 1) & 1u) << 5) |
                (((mx >> 2) & 1u) << 6) | (((mz >> 2) & 1u) << 7) | (((my >> 2) & 1u) << 8);
            CHECK(tex3d->GetTexelElementOffsetBytes(0, 0, x, y, z, 0, nullptr) == (tileId * 512u + inner) * 8u);
        }
        std::vector<unsigned char> linearIn(layout.SizeBytes);
        for (size_t i = 0; i < linearIn.size(); ++i) linearIn[i] = static_cast<unsigned char>((i * 131u + 17u) & 0xFFu);
        std::vector<unsigned char> tiled(layout.SizeBytes, 0xEEu);
        std::vector<unsigned char> linearOut(layout.SizeBytes, 0x00u);
        CHECK(tex3d->CopyIntoSubresource(tiled.data(), 0, 0, linearIn.data(), 64u * 8u, 64u * 64u * 8u) == S_OK);
        CHECK(tex3d->CopyFromSubresource(linearOut.data(), 0, 0, 0, tiled.data(), 64u * 8u, 64u * 64u * 8u) == S_OK);
        CHECK(linearOut == linearIn);
        CHECK(tex3d->Release() == 0);

        for (auto swizzle : {XG_SWIZZLE_MODE_256B_S, XG_SWIZZLE_MODE_4KB_S, XG_SWIZZLE_MODE_64KB_S, XG_SWIZZLE_MODE_64KB_S_X}) {
            for (auto fmt : {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
                             DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT}) {
                XG_RESOURCE_DESC d{XG_RESOURCE_DIMENSION_TEXTURE3D, 0, 0, 13, 11, 5, 3,
                                   fmt, 1, 0, 0x100u | swizzle, 4};
                IXGTextureAddressComputer* vol = nullptr;
                CHECK(create(&d, &vol) == S_OK && vol);
                XG_RESOURCE_LAYOUT vl{};
                CHECK(vol->GetResourceLayout(&vl) == S_OK && vl.MipLevels == 3);
                const UINT bpe = vl.Plane[0].BytesPerElement;
                std::vector<unsigned char> buf(vl.SizeBytes, 0xDDu);
                std::vector<bool> used(vl.SizeBytes / bpe);
                for (UINT level = 0; level < 3; ++level) {
                    const auto& mip = vl.Plane[0].MipLayout[level];
                    const UINT realDepth = (std::max)(1u, 5u >> level);
                    const UINT rowPitch = mip.WidthElements * bpe + 5u;
                    const UINT slicePitch = rowPitch * mip.HeightElements + 11u;
                    std::vector<unsigned char> in(size_t(slicePitch) * realDepth, 0xCCu);
                    std::vector<unsigned char> out(in.size(), 0xCCu);
                    for (UINT z = 0; z < realDepth; ++z) {
                        for (UINT y = 0; y < mip.HeightElements; ++y) {
                            for (UINT x = 0; x < mip.WidthElements; ++x) {
                                const auto off = vol->GetTexelElementOffsetBytes(0, level, x, y, z, 0, nullptr);
                                CHECK(off != XG_INVALID_OFFSET && off < vl.SizeBytes && (off % bpe) == 0);
                                CHECK(!used[off / bpe]);
                                used[off / bpe] = true;
                                UINT32 fp = 99, fm = 99, fy = 99, fz = 99, fs = 99;
                                UINT64 fx = 99;
                                CHECK(vol->GetTexelCoordinate(off, &fp, &fm, &fx, &fy, &fz, &fs) == S_OK);
                                CHECK(fp == 0 && fm == level && fx == x && fy == y && fz == z && fs == 0);
                                for (UINT b = 0; b < bpe; ++b) {
                                    in[size_t(z) * slicePitch + size_t(y) * rowPitch + size_t(x) * bpe + b] =
                                        static_cast<unsigned char>((level * 41u + z * 19u + y * 7u + x * 3u + b) & 0xFFu);
                                }
                            }
                        }
                    }
                    CHECK(vol->CopyIntoSubresource(buf.data(), 0, level, in.data(), rowPitch, slicePitch) == S_OK);
                    CHECK(vol->CopyFromSubresource(out.data(), 0, level, 0, buf.data(), rowPitch, slicePitch) == S_OK);
                    CHECK(out == in);
                }
                CHECK(vol->Release() == 0);
            }
        }
    }
    // Regression: IXGTextureAddressComputer::GetTileSummary (vtable +0x50 = GetResourceTiling)
    // and Scarlett RDNA2 Tail-First mipmap layout across standard BC and RGBA dimensions.
    {
        using GetTileSummaryFn = HRESULT (STDMETHODCALLTYPE*)(
            IXGTextureAddressComputer*, UINT*, XG_PACKED_MIP_INFO*, XG_TILE_SHAPE*,
            UINT*, UINT, XG_SUBRESOURCE_TILING*);
        struct TileCase {
            UINT width, height, slices, mips;
            DXGI_FORMAT fmt;
            UINT expectedTotalTiles;
            uint8_t expectedStdMips;
            uint8_t expectedPackedMips;
            UINT expectedMip0StartTile;
            UINT expectedMip0W, expectedMip0H;
        };
        const TileCase cases[] = {
            // Reference 64KB_D mip-tail layouts:
            {1024, 1024, 1, 9,  DXGI_FORMAT_BC7_UNORM,      22,  3, 6,  6, 4, 4},
            {2048, 2048, 1, 10, DXGI_FORMAT_BC7_UNORM_SRGB, 86,  4, 6, 22, 8, 8},
            {2048, 1024, 1, 9,  DXGI_FORMAT_BC7_UNORM,      44,  4, 5, 12, 8, 4},
            {2048,  512, 1, 8,  DXGI_FORMAT_BC7_UNORM,      24,  4, 4,  8, 8, 2},
            {2048, 1024, 1, 9,  DXGI_FORMAT_BC1_UNORM,      22,  3, 6,  6, 4, 4},
            {1024, 2048, 1, 9,  DXGI_FORMAT_BC1_UNORM_SRGB, 23,  3, 6,  7, 2, 8},
            {2048, 2048, 1, 10, DXGI_FORMAT_BC1_UNORM,      43,  3, 7, 11, 4, 8},
            {2048, 2048, 1, 1,  DXGI_FORMAT_BC7_UNORM,      64,  1, 0,  0, 8, 8},
            { 256,  256, 32, 9, DXGI_FORMAT_BC5_UNORM,      64,  1, 8,  1, 1, 1},
            { 512,  512, 32, 10, DXGI_FORMAT_BC7_UNORM,    192,  2, 8,  2, 2, 2},
            { 256,  256, 64, 9, DXGI_FORMAT_BC1_UNORM,      64,  0, 9,  0, 0, 0},
            { 512,  512, 1, 8,  DXGI_FORMAT_R8G8B8A8_UNORM, 22,  3, 5,  6, 4, 4},
        };
        for (const auto& tc : cases) {
            XG_RESOURCE_DESC d{dim, 0, 0, tc.width, tc.height,
                               static_cast<uint16_t>(tc.slices), static_cast<uint16_t>(tc.mips),
                               tc.fmt, 1, 0, 0x100u | XG_SWIZZLE_MODE_64KB_D, 0x300000};
            IXGTextureAddressComputer* tex = nullptr;
            CHECK(create(&d, &tex) == S_OK && tex);
            UINT totalTiles = 0;
            XG_PACKED_MIP_INFO packed{};
            XG_TILE_SHAPE shape{};
            UINT rangeCount = 16;
            XG_SUBRESOURCE_TILING subTilings[16]{};
            for (auto& entry : subTilings) entry = {0x12345678u, 0x1234u, 0x1234u, 0x12345678u};
            const auto fn = slot<GetTileSummaryFn>(tex, 0x50);
            CHECK(fn(tex, &totalTiles, &packed, &shape, &rangeCount, 0, subTilings) == S_OK);
            CHECK(totalTiles == tc.expectedTotalTiles);
            CHECK(tex->GetResourceSizeBytes() == size_t(tc.expectedTotalTiles) * 65536u);
            CHECK(packed.NumStandardMips == tc.expectedStdMips);
            CHECK(packed.NumPackedMips == tc.expectedPackedMips);
            CHECK(packed.NumTilesForPackedMips == (tc.expectedPackedMips ? 1u : 0u));
            CHECK(packed.StartTileIndexInOverallResource == 0u);
            CHECK(shape.WidthInTexels > 0 && shape.HeightInTexels > 0 && shape.DepthInTexels == 1);
            if (tc.expectedStdMips > 0) {
                CHECK(subTilings[0].StartTileIndexInOverallResource == tc.expectedMip0StartTile);
                CHECK(subTilings[0].WidthInTiles == tc.expectedMip0W);
                CHECK(subTilings[0].HeightInTiles == tc.expectedMip0H);
                CHECK(subTilings[0].DepthInTiles == 1);
            }
            UINT expectedWrites = 0;
            for (UINT i = 0; i < (std::min)(16u, tc.slices * tc.mips); ++i) {
                if (i % tc.mips < tc.expectedStdMips) {
                    ++expectedWrites;
                } else {
                    CHECK(subTilings[i].StartTileIndexInOverallResource == 0x12345678u);
                }
            }
            CHECK(rangeCount == expectedWrites);
            UINT nullCount = 16;
            CHECK(fn(tex, nullptr, nullptr, nullptr, &nullCount, 0, nullptr) == S_OK);
            CHECK(nullCount == 0u);
            CHECK(tex->Release() == 0);
        }
        // Reference 4KB non-square mipmap resource sizes:
        struct Case4K { UINT w, h, mips; DXGI_FORMAT fmt; size_t expectedBytes; };
        const Case4K cases4k[] = {
            { 512,  256, 7, DXGI_FORMAT_BC1_UNORM,  90112},
            { 256,  512, 7, DXGI_FORMAT_BC1_UNORM,  94208},
            { 512,  256, 7, DXGI_FORMAT_BC7_UNORM, 180224},
            { 256,  512, 7, DXGI_FORMAT_BC7_UNORM, 176128},
            {1024,  512, 8, DXGI_FORMAT_BC1_UNORM, 352256},
            { 512, 1024, 8, DXGI_FORMAT_BC1_UNORM, 356352},
            {1024,  512, 8, DXGI_FORMAT_BC7_UNORM, 704512},
            { 512, 1024, 8, DXGI_FORMAT_BC7_UNORM, 700416},
        };
        for (const auto& c4 : cases4k) {
            for (auto swz : {XG_SWIZZLE_MODE_4KB_S, XG_SWIZZLE_MODE_4KB_D}) {
                XG_RESOURCE_DESC d{dim, 0, 0, c4.w, c4.h, 1, static_cast<uint16_t>(c4.mips),
                                   c4.fmt, 1, 0, 0x100u | swz, 0x300000};
                IXGTextureAddressComputer* tex = nullptr;
                CHECK(create(&d, &tex) == S_OK && tex);
                CHECK(tex->GetResourceSizeBytes() == c4.expectedBytes);
                CHECK(tex->Release() == 0);
            }
        }
        // Sub-256B mip-tail safety (window < 256B + non-monotonic 4KB_D 8bpp yBits).
        {
            struct TailCase { UINT w, h, mips; DXGI_FORMAT fmt; XG_SWIZZLE_MODE mode; };
            const TailCase tailCases[] = {
                {256, 256,  9, DXGI_FORMAT_BC1_UNORM, XG_SWIZZLE_MODE_64KB_D},
                {256, 256,  9, DXGI_FORMAT_BC1_UNORM, XG_SWIZZLE_MODE_64KB_S},
                {512, 512, 10, DXGI_FORMAT_BC7_UNORM, XG_SWIZZLE_MODE_4KB_S},
                {512, 512, 10, DXGI_FORMAT_BC7_UNORM, XG_SWIZZLE_MODE_4KB_D},
                {192, 192,  8, DXGI_FORMAT_R8_UNORM,  XG_SWIZZLE_MODE_4KB_D},
                {192, 192,  8, DXGI_FORMAT_R8_UNORM,  XG_SWIZZLE_MODE_4KB_S},
            };
            for (const auto& tc : tailCases) {
                XG_RESOURCE_DESC d{dim, 0, 0, tc.w, tc.h, 1, static_cast<uint16_t>(tc.mips),
                                   tc.fmt, 1, 0, 0x100u | tc.mode, 0x8};
                IXGTextureAddressComputer* tex = nullptr;
                CHECK(create(&d, &tex) == S_OK && tex);
                XG_RESOURCE_LAYOUT layout{};
                CHECK(tex->GetResourceLayout(&layout) == S_OK);
                const UINT bpe = layout.Plane[0].BytesPerElement;
                bool sawTail256Slot = false;
                std::vector<bool> used(layout.SizeBytes / bpe, false);
                for (UINT lv = 0u; lv < tc.mips; ++lv) {
                    const auto& mip = layout.Plane[0].MipLayout[lv];
                    if (mip.IsMipTail != 0u && mip.Slice2DSizeBytes == 256u) {
                        sawTail256Slot = true;
                    }
                    for (UINT y = 0u; y < mip.HeightElements; ++y) {
                        for (UINT x = 0u; x < mip.WidthElements; ++x) {
                            const size_t off = tex->GetTexelElementOffsetBytes(0, lv, x, y, 0, 0, nullptr);
                            CHECK(off != XG_INVALID_OFFSET && off < layout.SizeBytes && (off % bpe) == 0u);
                            if (mip.IsMipTail != 0u) {
                                CHECK(off >= mip.OffsetBytes && off + bpe <= mip.OffsetBytes + mip.Slice2DSizeBytes);
                                CHECK(off + bpe <= layout.BaseAlignmentBytes);
                            }
                            CHECK(!used[off / bpe]);
                            used[off / bpe] = true;
                        }
                    }
                }
                CHECK(sawTail256Slot);
                CHECK(tex->Release() == 0);
            }
        }
        // Verify AMD addrlib golden layouts (sizes, first tail mip, FNV-1a element offset hashes),
        // including 4KB_S BC1 x>=16 and thick 3D mip tails.
        {
            struct AddrlibCase {
                XG_SWIZZLE_MODE swizzle;
                XG_RESOURCE_DIMENSION dimension;
                DXGI_FORMAT format;
                UINT w, h, d, mips;
                size_t expectedSize;
                UINT expectedFirstTail;
                uint64_t expectedHash;
            };
            const AddrlibCase addrCases[] = {
                {XG_SWIZZLE_MODE_256B_S, dim, DXGI_FORMAT_R8_UNORM,           83,  31,  1, 6,    5120u, 6u, 0x435e9cad96ffdd81ULL},
                {XG_SWIZZLE_MODE_256B_D, dim, DXGI_FORMAT_BC7_UNORM,         109,  71,  1, 6,   13824u, 6u, 0xbc2bb84fc5287cb3ULL},
                {XG_SWIZZLE_MODE_4KB_S,  dim, DXGI_FORMAT_R16G16B16A16_FLOAT,250, 175,  1, 8,  495616u, 4u, 0x1e8772404dcdc56eULL},
                {XG_SWIZZLE_MODE_4KB_S,  dim, DXGI_FORMAT_R32G32B32A32_FLOAT, 70,  70,  3, 4,  479232u, 4u, 0xf9486d1d511cd75cULL},
                {XG_SWIZZLE_MODE_4KB_D,  dim, DXGI_FORMAT_R8_UNORM,           33,  17,  1, 6,    8192u, 1u, 0xaae10e3f15a1892eULL},
                {XG_SWIZZLE_MODE_64KB_S, dim, DXGI_FORMAT_R16_FLOAT,          40,   9,  1, 3,   65536u, 0u, 0xf7a37fe641c2d565ULL},
                {XG_SWIZZLE_MODE_64KB_S, dim, DXGI_FORMAT_R8G8B8A8_UNORM,    100,  60,  6, 7,  786432u, 1u, 0xe6b750a0b65e09a3ULL},
                {XG_SWIZZLE_MODE_64KB_S, dim, DXGI_FORMAT_R16G16B16A16_FLOAT, 65,  33,  1, 7,  131072u, 1u, 0xdf0a7ddb9b9341eeULL},
                {XG_SWIZZLE_MODE_64KB_D, dim, DXGI_FORMAT_BC7_UNORM,         256, 256,  1, 9,  131072u, 1u, 0xe569763003d83e28ULL},
                {XG_SWIZZLE_MODE_64KB_D, dim, DXGI_FORMAT_R8G8B8A8_UNORM,    100,  60,  1, 7,  131072u, 1u, 0xb1db1641adaf77a6ULL},
                {XG_SWIZZLE_MODE_64KB_D, dim, DXGI_FORMAT_R8_UNORM,          255, 129,  2, 8,  262144u, 1u, 0xd70642f59a015115ULL},
                {XG_SWIZZLE_MODE_4KB_S,  XG_RESOURCE_DIMENSION_TEXTURE3D, DXGI_FORMAT_R8G8B8A8_UNORM,     64, 32, 16, 7,  188416u, 3u, 0xf06bd42a718390e6ULL},
                {XG_SWIZZLE_MODE_4KB_S,  XG_RESOURCE_DIMENSION_TEXTURE3D, DXGI_FORMAT_R8G8B8A8_UNORM,      4,  4, 16, 5,    8192u, 0u, 0xbf87001bad72d375ULL},
                {XG_SWIZZLE_MODE_4KB_S,  XG_RESOURCE_DIMENSION_TEXTURE3D, DXGI_FORMAT_R8_UNORM,            1,  1, 17, 2,    8192u, 0u, 0xcdf44ee333e5e03dULL},
                {XG_SWIZZLE_MODE_64KB_S, XG_RESOURCE_DIMENSION_TEXTURE3D, DXGI_FORMAT_R8G8B8A8_UNORM,     16, 16, 64, 4,  262144u, 0u, 0x5d1aa7afc371e8e5ULL},
                {XG_SWIZZLE_MODE_64KB_S, XG_RESOURCE_DIMENSION_TEXTURE3D, DXGI_FORMAT_R8_UNORM,            8,  8,128, 4,  262144u, 0u, 0x8fecf01065426225ULL},
                {XG_SWIZZLE_MODE_64KB_S, XG_RESOURCE_DIMENSION_TEXTURE3D, DXGI_FORMAT_R32G32B32A32_FLOAT, 33, 17, 40, 6, 1966080u, 3u, 0xec9cfd44b89c2fd5ULL},
            };
            for (const auto& ac : addrCases) {
                XG_RESOURCE_DESC d{ac.dimension, 0, 0, ac.w, ac.h,
                                   static_cast<uint16_t>(ac.d), static_cast<uint16_t>(ac.mips),
                                   ac.format, 1, 0, 0x100u | ac.swizzle, 0x8};
                IXGTextureAddressComputer* tex = nullptr;
                CHECK(create(&d, &tex) == S_OK && tex);
                XG_RESOURCE_LAYOUT layout{};
                CHECK(tex->GetResourceLayout(&layout) == S_OK);
                CHECK(layout.SizeBytes == ac.expectedSize);
                CHECK(layout.Plane[0].StandardMipCount == ac.expectedFirstTail);
                CHECK(layout.Plane[0].MipTailMipCount == ac.mips - ac.expectedFirstTail);
                CHECK(layout.Dimension == ac.dimension);
                uint64_t hval = 0xcbf29ce484222325ULL;
                for (UINT m = 0u; m < ac.mips; ++m) {
                    const auto& mip = layout.Plane[0].MipLayout[m];
                    const UINT slices = (ac.dimension == XG_RESOURCE_DIMENSION_TEXTURE3D)
                        ? (std::max)(1u, ac.d >> m) : ac.d;
                    for (UINT z = 0u; z < slices; ++z) {
                        for (UINT y = 0u; y < mip.HeightElements; ++y) {
                            for (UINT x = 0u; x < mip.WidthElements; ++x) {
                                const uint64_t off = tex->GetTexelElementOffsetBytes(0, m, x, y, z, 0, nullptr);
                                CHECK(off != XG_INVALID_OFFSET);
                                for (UINT b = 0u; b < 8u; ++b) {
                                    const uint8_t byteVal = static_cast<uint8_t>((off >> (b * 8u)) & 0xFFu);
                                    hval = (hval ^ byteVal) * 0x100000001b3ULL;
                                }
                            }
                        }
                    }
                }
                CHECK(hval == ac.expectedHash);
                CHECK(tex->Release() == 0);
            }
        }
        // Verify 4KB_S BC1 (8B/elem) places x=16..31 inside the first 4 KiB tile at offset 2048.
        {
            XG_RESOURCE_DESC d{dim, 0, 0, 128, 64, 1, 1, DXGI_FORMAT_BC1_UNORM, 1, 0, 0x100u | XG_SWIZZLE_MODE_4KB_S, 0x8};
            IXGTextureAddressComputer* tex = nullptr;
            CHECK(create(&d, &tex) == S_OK && tex);
            CHECK(tex->GetTexelElementOffsetBytes(0, 0, 16, 0, 0, 0, nullptr) == 2048u);
            CHECK(tex->Release() == 0);
        }
        // Verify 2-plane depth-stencil formats (D32_FLOAT_S8X24_UINT, D24_UNORM_S8_UINT, D16_UNORM_S8_UINT).
        {
            XG_RESOURCE_DESC d{dim, 0, 0, 1920, 1080, 1, 1, DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
                               1, 0, 0x100u | XG_SWIZZLE_MODE_64KB_Z_X, 0x40};
            IXGTextureAddressComputer* tex = nullptr;
            CHECK(create(&d, &tex) == S_OK && tex);
            XG_RESOURCE_LAYOUT layout{};
            CHECK(tex->GetResourceLayout(&layout) == S_OK);
            CHECK(layout.Planes == 2u);
            CHECK(layout.Plane[0].Usage == XG_PLANE_USAGE_DEPTH);
            CHECK(layout.Plane[1].Usage == XG_PLANE_USAGE_STENCIL);
            CHECK(layout.Plane[0].BytesPerElement == 4u && layout.Plane[1].BytesPerElement == 1u);
            CHECK(layout.Plane[0].SizeBytes == size_t(1920u) * 1152u * 4u);
            CHECK(layout.Plane[1].BaseOffsetBytes == layout.Plane[0].SizeBytes);
            CHECK(layout.Plane[1].SizeBytes == size_t(2048u) * 1280u);
            CHECK(layout.SizeBytes == layout.Plane[0].SizeBytes + layout.Plane[1].SizeBytes);
            CHECK(tex->GetMipLevelOffsetBytes(1, 0) == layout.Plane[1].BaseOffsetBytes);
            // Verify vtable +0x28 GetMipLevelOffsetBytes ignores garbage in 3rd arg register (r9).
            using Bogus3ArgMipOff = UINT64 (STDMETHODCALLTYPE*)(IXGTextureAddressComputer*, UINT32, UINT32, UINT32);
            CHECK(slot<Bogus3ArgMipOff>(tex, 0x28)(tex, 1u, 0u, 0xDEADBEEFu) == layout.Plane[1].BaseOffsetBytes);
            const UINT64 stencilOff = tex->GetTexelElementOffsetBytes(1, 0, 7, 5, 0, 0, nullptr);
            CHECK(stencilOff >= layout.Plane[1].BaseOffsetBytes && stencilOff < layout.SizeBytes);
            // Verify vtable +0x38 GetTexelCoordinate 7-param ABI including Plane=1 and nullable outputs.
            UINT32 foundPlane = 99, foundMip = 99, foundY = 99, foundSlice = 99, foundSample = 99;
            UINT64 foundX = 99;
            CHECK(tex->GetTexelCoordinate(stencilOff, &foundPlane, &foundMip, &foundX, &foundY, &foundSlice, &foundSample) == S_OK);
            CHECK(foundPlane == 1u && foundMip == 0u && foundX == 7u && foundY == 5u && foundSlice == 0u && foundSample == 0u);
            UINT32 onlyPlane = 99;
            CHECK(tex->GetTexelCoordinate(stencilOff, &onlyPlane, nullptr, nullptr, nullptr, nullptr, nullptr) == S_OK);
            CHECK(onlyPlane == 1u);
            CHECK(tex->GetTexelElementOffsetBytes(1, 0, 0, 0, 0, 0, nullptr) == layout.Plane[1].BaseOffsetBytes);
            CHECK(tex->GetTexelElementOffsetBytes(2, 0, 0, 0, 0, 0, nullptr) == XG_INVALID_OFFSET);
            // Verify vtable +0x58/+0x60/+0x68 (GetTextureViewDescriptor, IsTiledResource, GetSwizzlePatternInfo).
            XG_DESCRIPTOR_TEXTURE_VIEW viewDesc{};
            CHECK(tex->GetTextureViewDescriptor(0, &viewDesc) == E_NOTIMPL);
            CHECK(tex->GetTextureViewDescriptor(2, &viewDesc) == E_INVALIDARG);
            CHECK(!tex->IsTiledResource());
            XG_SWIZZLE_PATTERN_INFO pInfo{};
            CHECK(tex->GetSwizzlePatternInfo(1, &pInfo) == S_OK);
            CHECK(pInfo.EquationIndex == 50u); // 2D Z_X, 1-byte stencil plane
            CHECK(pInfo.BlockWidth > 0 && pInfo.BlockHeight > 0 && pInfo.BlockSlices == 1u);
            CHECK(tex->Release() == 0);

            for (DXGI_FORMAT dsFmt : {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_D24_UNORM_S8_UINT,
                                      static_cast<DXGI_FORMAT>(118)}) {
                XG_RESOURCE_DESC d2{dim, 0, 0, 67, 35, 1, 3, dsFmt, 1, 0, 0x100u | XG_SWIZZLE_MODE_64KB_S, 0x40};
                IXGTextureAddressComputer* ds = nullptr;
                CHECK(create(&d2, &ds) == S_OK && ds);
                XG_RESOURCE_LAYOUT dsl{};
                CHECK(ds->GetResourceLayout(&dsl) == S_OK && dsl.Planes == 2u);
                std::vector<unsigned char> tiled(dsl.SizeBytes, 0x55u);
                for (UINT p = 0u; p < 2u; ++p) {
                    const UINT bpe = dsl.Plane[p].BytesPerElement;
                    for (UINT m = 0u; m < 3u; ++m) {
                        const auto& mip = dsl.Plane[p].MipLayout[m];
                        const UINT pitch = mip.WidthElements * bpe + 3u;
                        const UINT sz = pitch * mip.HeightElements;
                        std::vector<unsigned char> in(sz, 0xAAu), out(sz, 0xAAu);
                        for (UINT y = 0u; y < mip.HeightElements; ++y) {
                            for (UINT x = 0u; x < mip.WidthElements; ++x) {
                                for (UINT b = 0u; b < bpe; ++b) {
                                    in[size_t(y) * pitch + size_t(x) * bpe + b] =
                                        static_cast<unsigned char>((p * 97u + m * 31u + y * 13u + x * 5u + b) & 0xFFu);
                                }
                            }
                        }
                        CHECK(ds->CopyIntoSubresource(tiled.data(), p, m, in.data(), pitch, sz) == S_OK);
                        CHECK(ds->CopyFromSubresource(out.data(), p, m, 0, tiled.data(), pitch, sz) == S_OK);
                        CHECK(out == in);
                    }
                }
                CHECK(ds->Release() == 0);
            }
        }
        // Bit-exact chunked tile-outer copy verification against scalar GetTexelElementOffsetBytes
        // across NPOT edge tiles, partial chunk remainders, mip-tails, and all 5 BPEs x 6 tiled modes.
        {
            const DXGI_FORMAT allBpe[] = {
                DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
                DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT
            };
            const XG_SWIZZLE_MODE allTiled[] = {
                XG_SWIZZLE_MODE_256B_S, XG_SWIZZLE_MODE_256B_D,
                XG_SWIZZLE_MODE_4KB_S,  XG_SWIZZLE_MODE_4KB_D,
                XG_SWIZZLE_MODE_64KB_S, XG_SWIZZLE_MODE_64KB_D
            };
            struct SizeSpec { UINT w, h, mips; };
            const SizeSpec sizes[] = {{131, 73, 6}, {13, 17, 4}, {3, 5, 2}, {1, 1, 1}};
            for (auto swz : allTiled) {
                for (auto fmt : allBpe) {
                    for (const auto& sz : sizes) {
                        XG_RESOURCE_DESC d{dim, 0, 0, sz.w, sz.h, 1, static_cast<uint16_t>(sz.mips),
                                           fmt, 1, 0, 0x100u | swz, 0x8};
                        IXGTextureAddressComputer* tex = nullptr;
                        CHECK(create(&d, &tex) == S_OK && tex);
                        XG_RESOURCE_LAYOUT layout{};
                        CHECK(tex->GetResourceLayout(&layout) == S_OK);
                        // Verify unused Planes[1..3] are strictly zeroed by GetResourceLayout.
                        const unsigned char zeroPlane[sizeof(XG_PLANE_LAYOUT)]{};
                        for (UINT p = 1u; p < 4u; ++p) {
                            CHECK(std::memcmp(&layout.Plane[p], zeroPlane, sizeof(XG_PLANE_LAYOUT)) == 0);
                        }
                        const UINT bpe = layout.Plane[0].BytesPerElement;
                        std::vector<unsigned char> tiledFast(layout.SizeBytes, 0xA5u);
                        std::vector<unsigned char> tiledRef(layout.SizeBytes, 0xA5u);
                        for (UINT lv = 0u; lv < sz.mips; ++lv) {
                            const auto& mip = layout.Plane[0].MipLayout[lv];
                            const UINT pitch = mip.WidthElements * bpe + 7u;
                            const UINT sliceBytes = pitch * mip.HeightElements;
                            std::vector<unsigned char> linIn(sliceBytes, 0xC3u);
                            for (UINT y = 0u; y < mip.HeightElements; ++y) {
                                for (UINT x = 0u; x < mip.WidthElements; ++x) {
                                    const size_t linOff = size_t(y) * pitch + size_t(x) * bpe;
                                    const size_t refOff = tex->GetTexelElementOffsetBytes(0, lv, x, y, 0, 0, nullptr);
                                    CHECK(refOff != XG_INVALID_OFFSET && refOff + bpe <= layout.SizeBytes);
                                    // The inverse must also work for NPOT mip tails and edge tiles.
                                    UINT32 foundMip = ~0u, foundY = ~0u, foundSlice = ~0u;
                                    UINT64 foundX = ~0ull;
                                    CHECK(tex->GetTexelCoordinate(refOff, nullptr, &foundMip, &foundX,
                                                                  &foundY, &foundSlice, nullptr) == S_OK);
                                    CHECK(foundMip == lv && foundX == x && foundY == y && foundSlice == 0u);
                                    for (UINT b = 0u; b < bpe; ++b) {
                                        const unsigned char v = static_cast<unsigned char>((lv * 53u + y * 19u + x * 7u + b * 3u + 11u) & 0xFFu);
                                        linIn[linOff + b] = v;
                                        tiledRef[refOff + b] = v;
                                    }
                                }
                            }
                            CHECK(tex->CopyIntoSubresource(tiledFast.data(), 0, lv, linIn.data(), pitch, sliceBytes) == S_OK);
                            std::vector<unsigned char> linOut(sliceBytes, 0xC3u);
                            CHECK(tex->CopyFromSubresource(linOut.data(), 0, lv, 0, tiledFast.data(), pitch, sliceBytes) == S_OK);
                            CHECK(linOut == linIn);
                        }
                        CHECK(tiledFast == tiledRef);
                        CHECK(tex->Release() == 0);
                    }
                }
            }
        }
        // Regression: 3D 64KB_S_X depth >= 128 (z[7] = 0x0100), 3D 64KB_D_X packed mip tails,
        // and thick-3D odd-depth PaddedDepthOrArraySize / tail Slice2DSizeBytes parity.
        {
            for (DXGI_FORMAT fmt : {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16_FLOAT}) {
                XG_RESOURCE_DESC d{XG_RESOURCE_DIMENSION_TEXTURE3D, 0, 0, 16, 16, 130, 1,
                                   fmt, 1, 0, 0x100u | XG_SWIZZLE_MODE_64KB_S_X, 0};
                IXGTextureAddressComputer* tex = nullptr;
                CHECK(create(&d, &tex) == S_OK && tex);
                XG_RESOURCE_LAYOUT l{};
                CHECK(tex->GetResourceLayout(&l) == S_OK);
                const UINT bpe = l.Plane[0].BytesPerElement;
                const UINT64 off0 = tex->GetTexelElementOffsetBytes(0, 0, 0, 0, 0, 0, nullptr);
                const UINT64 off128 = tex->GetTexelElementOffsetBytes(0, 0, 0, 0, 128, 0, nullptr);
                CHECK(off0 == 0u && (off128 % 65536u) == 0x0100u);
                UINT32 fm = 99, fy = 99, fz = 99; UINT64 fx = 99;
                CHECK(tex->GetTexelCoordinate(off128, nullptr, &fm, &fx, &fy, &fz, nullptr) == S_OK);
                CHECK(fm == 0u && fx == 0u && fy == 0u && fz == 128u);
                const UINT pitch = 16u * bpe + 3u;
                const UINT slicePitch = pitch * 16u + 5u;
                std::vector<unsigned char> linIn(size_t(slicePitch) * 130u, 0xA5u), linOut(linIn.size(), 0xA5u);
                std::vector<unsigned char> tiledFast(l.SizeBytes, 0x5Au), tiledRef(l.SizeBytes, 0x5Au);
                for (UINT z = 0u; z < 130u; ++z) {
                    for (UINT y = 0u; y < 16u; ++y) {
                        for (UINT x = 0u; x < 16u; ++x) {
                            const UINT64 off = tex->GetTexelElementOffsetBytes(0, 0, x, y, z, 0, nullptr);
                            CHECK(off != XG_INVALID_OFFSET && off + bpe <= l.SizeBytes);
                            const size_t lin = size_t(z) * slicePitch + size_t(y) * pitch + size_t(x) * bpe;
                            for (UINT b = 0u; b < bpe; ++b) {
                                const unsigned char v = static_cast<unsigned char>((z * 73u + y * 19u + x * 5u + b + 3u) & 0xFFu);
                                linIn[lin + b] = v;
                                tiledRef[off + b] = v;
                            }
                        }
                    }
                }
                CHECK(tex->CopyIntoSubresource(tiledFast.data(), 0, 0, linIn.data(), pitch, slicePitch) == S_OK);
                CHECK(tiledFast == tiledRef);
                CHECK(tex->CopyFromSubresource(linOut.data(), 0, 0, 0, tiledFast.data(), pitch, slicePitch) == S_OK);
                CHECK(linOut == linIn);
                CHECK(tex->Release() == 0);
            }

            // Thick 3D 64KB_D_X mip-tail & odd-depth metadata + bit-exact fast copy cross-check.
            struct VolTailExpect {
                DXGI_FORMAT fmt; XG_SWIZZLE_MODE mode; UINT w, h, d, mips;
                size_t expSize; UINT expStd; UINT expPadD[4]; size_t expTailS2D;
            };
            const VolTailExpect volExpects[] = {
                {DXGI_FORMAT_R8_UNORM,       XG_SWIZZLE_MODE_64KB_D_X, 64, 64, 33, 4,  393216u, 1u, {64, 24, 16, 8}, 2048u},
                {DXGI_FORMAT_R8G8B8A8_UNORM, XG_SWIZZLE_MODE_64KB_D_X, 64, 64, 33, 4, 1179648u, 2u, {48, 32, 12, 8}, 4096u},
                {DXGI_FORMAT_R8G8B8A8_UNORM, XG_SWIZZLE_MODE_64KB_S,   64, 64, 33, 4, 1179648u, 2u, {48, 32, 12, 8}, 4096u},
                {DXGI_FORMAT_R8G8B8A8_UNORM, XG_SWIZZLE_MODE_64KB_S_X, 64, 64, 33, 4, 1179648u, 2u, {48, 32, 12, 8}, 4096u},
                {DXGI_FORMAT_R8G8B8A8_UNORM, XG_SWIZZLE_MODE_64KB_D_X, 16, 16, 16, 4,   65536u, 0u, {16,  8,  4, 4}, 4096u},
            };
            for (const auto& ve : volExpects) {
                XG_RESOURCE_DESC d{XG_RESOURCE_DIMENSION_TEXTURE3D, 0, 0, ve.w, ve.h,
                                   static_cast<uint16_t>(ve.d), static_cast<uint16_t>(ve.mips),
                                   ve.fmt, 1, 0, 0x100u | ve.mode, 0};
                IXGTextureAddressComputer* tex = nullptr;
                CHECK(create(&d, &tex) == S_OK && tex);
                XG_RESOURCE_LAYOUT l{};
                CHECK(tex->GetResourceLayout(&l) == S_OK);
                CHECK(l.SizeBytes == ve.expSize && l.Plane[0].StandardMipCount == ve.expStd);
                const UINT bpe = l.Plane[0].BytesPerElement;
                std::vector<unsigned char> tiledFast(l.SizeBytes, 0x5Au), tiledRef(l.SizeBytes, 0x5Au);
                for (UINT m = 0u; m < ve.mips; ++m) {
                    const auto& mip = l.Plane[0].MipLayout[m];
                    CHECK(mip.PaddedDepthOrArraySize == ve.expPadD[m]);
                    if (mip.IsMipTail != 0u) CHECK(mip.Slice2DSizeBytes == ve.expTailS2D);
                    CHECK(mip.SizeBytes == mip.Slice2DSizeBytes * mip.PaddedDepthOrArraySize);
                    const UINT depth = mip.DepthOrArraySize;
                    const UINT pitch = mip.WidthElements * bpe + 5u;
                    const UINT slicePitch = pitch * mip.HeightElements + 7u;
                    std::vector<unsigned char> linIn(size_t(slicePitch) * depth, 0xC3u), linOut(linIn.size(), 0xC3u);
                    for (UINT z = 0u; z < depth; ++z) {
                        for (UINT y = 0u; y < mip.HeightElements; ++y) {
                            for (UINT x = 0u; x < mip.WidthElements; ++x) {
                                const UINT64 off = tex->GetTexelElementOffsetBytes(0, m, x, y, z, 0, nullptr);
                                CHECK(off != XG_INVALID_OFFSET && off + bpe <= l.SizeBytes);
                                const size_t lin = size_t(z) * slicePitch + size_t(y) * pitch + size_t(x) * bpe;
                                for (UINT b = 0u; b < bpe; ++b) {
                                    const unsigned char v = static_cast<unsigned char>((m * 61u + z * 23u + y * 11u + x * 5u + b) & 0xFFu);
                                    linIn[lin + b] = v;
                                    tiledRef[off + b] = v;
                                }
                            }
                        }
                    }
                    CHECK(tex->CopyIntoSubresource(tiledFast.data(), 0, m, linIn.data(), pitch, slicePitch) == S_OK);
                    CHECK(tex->CopyFromSubresource(linOut.data(), 0, m, 0, tiledFast.data(), pitch, slicePitch) == S_OK);
                    CHECK(linOut == linIn);
                }
                CHECK(tiledFast == tiledRef);
                CHECK(tex->Release() == 0);
            }
        }
        // Bit-exact verification of all SSE2/AVX2 2D XOR micro-tile kernels (including
        // Morton 64KB_Z_X, BC1-BC7, NPOT edges, packed mip tails, and non-zero array slices).
        {
            const DXGI_FORMAT xorFmts[] = {
                DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
                DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
                DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC4_UNORM,
                DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC7_UNORM
            };
            const XG_SWIZZLE_MODE xorModes[] = {
                XG_SWIZZLE_MODE_64KB_S_T, XG_SWIZZLE_MODE_64KB_D_T,
                XG_SWIZZLE_MODE_4KB_S_X,  XG_SWIZZLE_MODE_4KB_D_X,
                XG_SWIZZLE_MODE_64KB_Z_X, XG_SWIZZLE_MODE_64KB_S_X,
                XG_SWIZZLE_MODE_64KB_D_X, XG_SWIZZLE_MODE_64KB_R_X
            };
            for (auto swz : xorModes) {
                for (auto fmt : xorFmts) {
                    const auto f = rdna2::describe(fmt);
                    if (swz == XG_SWIZZLE_MODE_64KB_Z_X && (f.bytes == 16u || f.texels > 1u)) continue;
                    const UINT w = (f.texels > 1u) ? 132u : 131u;
                    const UINT h = (f.texels > 1u) ? 68u : 73u;
                    const UINT slices = 5u;
                    const UINT mips = 6u;
                    XG_RESOURCE_DESC d{dim, 0, 0, w, h, static_cast<uint16_t>(slices),
                                       static_cast<uint16_t>(mips), fmt, 1, 0, 0x100u | swz, 0x8};
                    IXGTextureAddressComputer* tex = nullptr;
                    CHECK(create(&d, &tex) == S_OK && tex);
                    XG_RESOURCE_LAYOUT layout{};
                    CHECK(tex->GetResourceLayout(&layout) == S_OK);
                    const UINT bpe = layout.Plane[0].BytesPerElement;
                    std::vector<unsigned char> tiledFast(layout.SizeBytes, 0x69u);
                    std::vector<unsigned char> tiledRef(layout.SizeBytes, 0x69u);
                    for (UINT sl : {0u, 3u, 4u}) {
                        for (UINT lv = 0u; lv < mips; ++lv) {
                            const auto& mip = layout.Plane[0].MipLayout[lv];
                            const UINT pitch = mip.WidthElements * bpe + 5u;
                            const UINT sliceBytes = pitch * mip.HeightElements;
                            std::vector<unsigned char> linIn(sliceBytes, 0xB4u);
                            for (UINT y = 0u; y < mip.HeightElements; ++y) {
                                for (UINT x = 0u; x < mip.WidthElements; ++x) {
                                    const size_t refOff = tex->GetTexelElementOffsetBytes(0, lv, x, y, sl, 0, nullptr);
                                    CHECK(refOff != XG_INVALID_OFFSET && refOff + bpe <= layout.SizeBytes);
                                    const size_t linOff = size_t(y) * pitch + size_t(x) * bpe;
                                    for (UINT b = 0u; b < bpe; ++b) {
                                        const unsigned char v = static_cast<unsigned char>(
                                            (sl * 83u + lv * 47u + y * 17u + x * 7u + b * 3u + 5u) & 0xFFu);
                                        linIn[linOff + b] = v;
                                        tiledRef[refOff + b] = v;
                                    }
                                }
                            }
                            const UINT sub = lv + sl * mips;
                            CHECK(tex->CopyIntoSubresource(tiledFast.data(), 0, sub, linIn.data(), pitch, sliceBytes) == S_OK);
                            std::vector<unsigned char> linOut(sliceBytes, 0xB4u);
                            CHECK(tex->CopyFromSubresource(linOut.data(), 0, sub, 0, tiledFast.data(), pitch, sliceBytes) == S_OK);
                            CHECK(linOut == linIn);
                        }
                    }
                    CHECK(tiledFast == tiledRef);
                    CHECK(tex->Release() == 0);
                }
            }
        }
        // Concurrent multi-threaded XGCreateTextureComputer / GetResourceLayout / Release stress test
        {
            std::vector<std::thread> workers;
            workers.reserve(4u);
            for (UINT t = 0u; t < 4u; ++t) {
                workers.emplace_back([create, t]() {
                    XG_RESOURCE_DESC d{dim, 0, 0, 512u << (t & 1u), 512u, 1, 9,
                                       (t & 2u) ? DXGI_FORMAT_BC7_UNORM : DXGI_FORMAT_BC1_UNORM,
                                       1, 0, 0x100u | XG_SWIZZLE_MODE_64KB_D, 0x8};
                    XG_RESOURCE_LAYOUT layout{};
                    for (UINT i = 0u; i < 2000u; ++i) {
                        IXGTextureAddressComputer* tex = nullptr;
                        CHECK(create(&d, &tex) == S_OK && tex);
                        CHECK(tex->GetResourceLayout(&layout) == S_OK);
                        CHECK(layout.SizeBytes > 0u && layout.Planes == 1u);
                        CHECK(tex->Release() == 0);
                    }
                });
            }
            for (auto& w : workers) w.join();
        }
    }
    CHECK(FreeLibrary(module));
    std::puts("PASS: 2D/3D table bijections, RDNA2 3D 4KB_S equations, 7 swizzle suggestions, 141 texture cases across LINEAR/4KB_S/4KB_D/64KB_S/64KB_D, and sub-256B mip-tail safety.");
    std::puts("PASS: 1x1x1 and mipmapped 3D linear/tiled (256B/4KB/64KB) volume copies + 256B 2x2 & 4KB_S 64^3 + GetTileSummary/RDNA2 Tail-First regressions.");
    std::puts("PASS: Bit-exact NPOT chunked tile-outer copy cross-check (120 cases across 256B/4KB/64KB x 5 BPEs) + 4-thread lock-free pool stress test.");
    std::puts("PASS: 3D 64KB_S_X z>=128, 3D 64KB_D_X mip-tail, thick-3D odd-depth metadata, and all-mode SSE2/AVX2 XOR/BC NPOT copy cross-checks.");
}


